/*
 * Emulates what the VFS, devtmpfs and sysfs show of the fake devices, by interposing libc: the DRM and evdev nodes
 * open as pipes reporting themselves as character devices, their /sys paths lead into a tree under $TMPDIR, and
 * ioctl and mmap on them go to kms.c and evdev.c.
 *
 * Differences from the kernel:
 * - only calls made through libc symbols are seen: raw syscalls, libc internals, static and setuid programs
 *   find no devices;
 * - fds are recognized by pipe inode in the process that opened them: dup works, fds passed to another process are
 *   plain pipes, and they are always close-on-exec;
 * - a device is released once no read end is left, noticed on close and before writing to it; at most 64 are open;
 * - no permissions, seats or exclusive access.
 *
 * Concessions: LD_PRELOAD into every process of the session instead of a kernel driver, as an app can create
 * neither device nodes nor sysfs entries.
 */

#include "shim.h"
#include <dlfcn.h>
#include <poll.h>
#include <stdarg.h>
#include <sys/ioctl.h>

struct real real;

const struct fake_dev fake_devs[] = {
	{"/dev/dri/card0", makedev(226, 0), DEV_CARD, 0},
	{"/dev/dri/renderD128", makedev(226, 128), DEV_CARD, 1},
	{"/dev/input/event0", makedev(13, 64), DEV_EVENT, 0},
	{"/dev/input/event1", makedev(13, 65), DEV_EVENT, 1},
	{"/dev/input/event2", makedev(13, 66), DEV_EVENT, 2},
	{"/dev/input/event3", makedev(13, 67), DEV_EVENT, 3},
};
const int n_fake_devs = sizeof(fake_devs) / sizeof(fake_devs[0]);

static const char *const redirects[] = {"/dev/dri", "/dev/input", "/sys/dev/char/226:", "/sys/dev/char/13:", "/sys/class/drm", "/sys/class/input"};

struct file {
	ino_t ino;
	int wfd;
	const struct fake_dev *dev;
};

static struct file files[64];
static pid_t owner;
static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT, root_once = PTHREAD_ONCE_INIT;
static char root[256];
static size_t root_len;

void shim_log(const char *fmt, ...)
{
	char b[512];
	va_list a;
	va_start(a, fmt);
	int n = vsnprintf(b, sizeof(b) - 1, fmt, a);
	va_end(a);
	if (n < 0) return;
	if (n > (int)sizeof(b) - 2) n = sizeof(b) - 2;
	b[n++] = '\n';
	write(2, "lorie-shim: ", 12);
	write(2, b, n);
}

static void put(const char *rel, const char *content)
{
	char p[512];
	snprintf(p, sizeof(p), "%s%s", root, rel);
	int fd = real.open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return;
	write(fd, content, strlen(content));
	close(fd);
}

static void mkdirs(const char *rel)
{
	char p[512];
	snprintf(p, sizeof(p), "%s%s", root, rel);
	for (char *s = p + 1; *s; s++)
		if (*s == '/') {
			*s = 0;
			mkdir(p, 0755);
			*s = '/';
		}
	mkdir(p, 0755);
}

static void init(void)
{
#define R(n) *(void **)&real.n = dlsym(RTLD_NEXT, #n)
	R(open), R(openat), R(fopen), R(fstat), R(fstatat), R(faccessat), R(opendir), R(realpath), R(readlink), R(ioctl), R(mmap64), R(close);
}

#define INIT() pthread_once(&once, init)

static void fork_lock(void) { pthread_mutex_lock(&files_lock); }
static void fork_unlock(void) { pthread_mutex_unlock(&files_lock); }

/* A child must not inherit files_lock held by a thread it does not have */
__attribute__((constructor)) static void guard_fork(void)
{
	pthread_atfork(fork_lock, fork_unlock, fork_unlock);
}

/* Runs on the first redirected path, after libc has set up the environment */
static void make_root(void)
{
	const char *t = getenv("TMPDIR");
	root_len = snprintf(root, sizeof(root), "%s/lorie-drm-root", t ? t : "/data/data/com.termux/files/usr/tmp");
	mkdirs("/dev/dri");
	mkdirs("/dev/input");
	mkdirs("/sys/bus/platform");
	mkdirs("/sys/dev/char/226:0/device/drm/card0");
	mkdirs("/sys/dev/char/226:0/device/drm/renderD128");
	mkdirs("/sys/dev/char/226:128/device/drm/card0");
	mkdirs("/sys/dev/char/226:128/device/drm/renderD128");
	put("/dev/dri/card0", "");
	put("/dev/dri/renderD128", "");
	put("/dev/input/event0", "");
	put("/dev/input/event1", "");
	put("/dev/input/event2", "");
	put("/dev/input/event3", "");
	put("/sys/dev/char/226:0/uevent", "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n");
	put("/sys/dev/char/226:128/uevent", "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\nDEVTYPE=drm_minor\n");
	static const char *const minors[] = {"226:0", "226:128"};
	for (int i = 0; i < 2; i++) {
		char rel[64];
		snprintf(rel, sizeof(rel), "/sys/dev/char/%s/device/uevent", minors[i]);
		put(rel, "DRIVER=lorie\nOF_NAME=lorie\nOF_FULLNAME=/lorie\nOF_COMPATIBLE_0=termux,lorie\nOF_COMPATIBLE_N=1\nMODALIAS=of:NlorieT(null)Ctermux,lorie\n");
		char link[512], target[512];
		snprintf(link, sizeof(link), "%s/sys/dev/char/%s/device/subsystem", root, minors[i]);
		snprintf(target, sizeof(target), "%s/sys/bus/platform", root);
		unlink(link);
		symlink(target, link);
		struct stat st;
		if (real.fstatat(AT_FDCWD, link, &st, 0)) shim_log("cannot create %s: %s", root, strerror(errno));
	}
}

volatile pid_t shim_bypass_tid;

static int bypassed(void)
{
	return shim_bypass_tid && shim_bypass_tid == gettid();
}

static const struct fake_dev *fake_node(const char *p)
{
	for (int i = 0; p && !bypassed() && i < n_fake_devs; i++)
		if (!strcmp(p, fake_devs[i].node)) return &fake_devs[i];
	return NULL;
}

/* Returns the path inside the fake root for redirected paths, else the path itself */
static const char *redirect(const char *p, char *buf, size_t len)
{
	for (size_t i = 0; p && !bypassed() && i < sizeof(redirects) / sizeof(redirects[0]); i++) {
		size_t n = strlen(redirects[i]);
		if (!strncmp(p, redirects[i], n) && (redirects[i][n - 1] == ':' || p[n] == 0 || p[n] == '/')) {
			pthread_once(&root_once, make_root);
			snprintf(buf, len, "%s%s", root, p);
			return buf;
		}
	}
	return p;
}

static struct file *file_of(int fd)
{
	struct stat st;
	if (fd < 0 || real.fstat(fd, &st) || !S_ISFIFO(st.st_mode)) return NULL;
	for (int i = 0; i < 64; i++)
		if (files[i].dev && files[i].ino == st.st_ino) return &files[i];
	return NULL;
}

/* Frees the slot once no read end is left, which the write end reports as POLLERR; called with files_lock held */
static int alive(struct file *f)
{
	if (!f->dev) return 0;
	struct pollfd p = {f->wfd, 0, 0};
	if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLERR)) return 1;
	real.close(f->wfd);
	f->dev = NULL;
	return 0;
}

int close(int fd)
{
	INIT();
	if (getpid() != owner || !file_of(fd)) return real.close(fd);
	pthread_mutex_lock(&files_lock);
	struct file *f = file_of(fd);
	int r = real.close(fd), e = errno;
	if (f) alive(f);
	pthread_mutex_unlock(&files_lock);
	errno = e;
	return r;
}

ino_t shim_event_file(int fd)
{
	pthread_mutex_lock(&files_lock);
	struct file *f = file_of(fd);
	ino_t ino = f ? f->ino : 0;
	pthread_mutex_unlock(&files_lock);
	return ino;
}

void shim_event_write(ino_t file, const void *buf, size_t len)
{
	pthread_mutex_lock(&files_lock);
	for (int i = 0; i < 64; i++)
		if (files[i].ino == file && alive(&files[i])) write(files[i].wfd, buf, len);
	pthread_mutex_unlock(&files_lock);
}

void shim_input_write(int index, const void *buf, size_t len)
{
	pthread_mutex_lock(&files_lock);
	for (int i = 0; i < 64; i++)
		if (alive(&files[i]) && files[i].dev->kind == DEV_EVENT && files[i].dev->index == index) write(files[i].wfd, buf, len);
	pthread_mutex_unlock(&files_lock);
}

static int open_fake(const struct fake_dev *d, int flags)
{
	if (d->kind == DEV_CARD && !d->index && kms_connect()) {
		errno = ENODEV;
		return -1;
	}
	int p[2];
	if (pipe2(p, O_CLOEXEC)) return -1;
	if (flags & O_NONBLOCK) fcntl(p[0], F_SETFL, O_NONBLOCK);
	if (d->kind == DEV_EVENT) fcntl(p[1], F_SETFL, O_NONBLOCK);
	struct stat st;
	real.fstat(p[0], &st);
	pthread_mutex_lock(&files_lock);
	struct file *f = NULL;
	for (int i = 0; i < 64 && !f; i++)
		if (!alive(&files[i])) f = &files[i];
	if (f) *f = (struct file){st.st_ino, p[1], d}, owner = getpid();
	pthread_mutex_unlock(&files_lock);
	if (!f) {
		close(p[0]);
		close(p[1]);
		errno = EMFILE;
		return -1;
	}
	shim_log("opened %s as fd %d", d->node, p[0]);
	return p[0];
}

static void fake_stat(const struct fake_dev *d, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFCHR | 0666;
	st->st_rdev = d->rdev;
	st->st_ino = 0x10000 + (d - fake_devs);
	st->st_nlink = 1;
	st->st_blksize = 4096;
}

static int do_open(const char *p, int flags, mode_t mode)
{
	INIT();
	const struct fake_dev *d = fake_node(p);
	if (d) return open_fake(d, flags);
	char b[512];
	return real.open(redirect(p, b, sizeof(b)), flags, mode);
}

static mode_t mode_arg(int flags, va_list a)
{
	return (flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE ? va_arg(a, int) : 0;
}

int open(const char *p, int flags, ...)
{
	va_list a;
	va_start(a, flags);
	mode_t m = mode_arg(flags, a);
	va_end(a);
	return do_open(p, flags, m);
}

int open64(const char *p, int flags, ...) __attribute__((alias("open")));

int __open_2(const char *p, int flags) { return do_open(p, flags, 0); }

int openat(int dir, const char *p, int flags, ...)
{
	va_list a;
	va_start(a, flags);
	mode_t m = mode_arg(flags, a);
	va_end(a);
	INIT();
	if (p && p[0] == '/') return do_open(p, flags, m);
	return real.openat(dir, p, flags, m);
}

int openat64(int dir, const char *p, int flags, ...) __attribute__((alias("openat")));

int __openat_2(int dir, const char *p, int flags) { return openat(dir, p, flags); }

FILE *fopen(const char *p, const char *mode)
{
	INIT();
	char b[512];
	return real.fopen(redirect(p, b, sizeof(b)), mode);
}

FILE *fopen64(const char *p, const char *mode) __attribute__((alias("fopen")));

static void patch_fake_fd(int fd, struct stat *st)
{
	pthread_mutex_lock(&files_lock);
	struct file *f = S_ISFIFO(st->st_mode) ? file_of(fd) : NULL;
	if (f) {
		st->st_mode = S_IFCHR | 0666;
		st->st_rdev = f->dev->rdev;
	}
	pthread_mutex_unlock(&files_lock);
}

/* libc's stat/lstat/access call fstatat/faccessat through the PLT, so only the *at entry points forward to libc */
int fstatat(int dir, const char *p, struct stat *st, int flags)
{
	INIT();
	if (p && !p[0] && (flags & AT_EMPTY_PATH)) {
		int r = real.fstatat(dir, p, st, flags);
		if (!r) patch_fake_fd(dir, st);
		return r;
	}
	const struct fake_dev *d = p && p[0] == '/' ? fake_node(p) : NULL;
	if (d) return fake_stat(d, st), 0;
	char b[512];
	return real.fstatat(dir, p && p[0] == '/' ? redirect(p, b, sizeof(b)) : p, st, flags);
}

int fstatat64(int dir, const char *p, struct stat64 *st, int flags) { return fstatat(dir, p, (struct stat *)st, flags); }
int stat(const char *p, struct stat *st) { return fstatat(AT_FDCWD, p, st, 0); }
int stat64(const char *p, struct stat64 *st) { return fstatat(AT_FDCWD, p, (struct stat *)st, 0); }
int lstat(const char *p, struct stat *st) { return fstatat(AT_FDCWD, p, st, AT_SYMLINK_NOFOLLOW); }
int lstat64(const char *p, struct stat64 *st) { return fstatat(AT_FDCWD, p, (struct stat *)st, AT_SYMLINK_NOFOLLOW); }

int fstat(int fd, struct stat *st)
{
	INIT();
	int r = real.fstat(fd, st);
	if (!r) patch_fake_fd(fd, st);
	return r;
}

int fstat64(int fd, struct stat64 *st) { return fstat(fd, (struct stat *)st); }

int faccessat(int dir, const char *p, int m, int flags)
{
	INIT();
	if (p && p[0] == '/' && fake_node(p)) return 0;
	char b[512];
	return real.faccessat(dir, p && p[0] == '/' ? redirect(p, b, sizeof(b)) : p, m, flags);
}

int access(const char *p, int m) { return faccessat(AT_FDCWD, p, m, 0); }

DIR *opendir(const char *p)
{
	INIT();
	char b[512];
	return real.opendir(redirect(p, b, sizeof(b)));
}

char *realpath(const char *p, char *out)
{
	INIT();
	char b[512];
	const char *r = redirect(p, b, sizeof(b));
	if (r == p) return real.realpath(p, out);
	char *res = real.realpath(r, out);
	if (res && !strncmp(res, root, root_len)) memmove(res, res + root_len, strlen(res + root_len) + 1);
	return res;
}

ssize_t readlink(const char *p, char *out, size_t len)
{
	INIT();
	char b[512];
	return real.readlink(redirect(p, b, sizeof(b)), out, len);
}

int ioctl(int fd, int req, ...)
{
	va_list a;
	va_start(a, req);
	void *arg = va_arg(a, void *);
	va_end(a);
	INIT();
	const struct fake_dev *d = NULL;
	if (owner) {
		pthread_mutex_lock(&files_lock);
		struct file *f = file_of(fd);
		d = f ? f->dev : NULL;
		pthread_mutex_unlock(&files_lock);
	}
	if (!d) return real.ioctl(fd, req, arg);
	if (d->kind == DEV_CARD) return kms_ioctl(fd, (unsigned)req, arg);
	return evdev_ioctl(d->index, (unsigned)req, arg);
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off)
{
	INIT();
	int card = 0;
	if (owner && fd >= 0 && !(flags & MAP_ANONYMOUS)) {
		pthread_mutex_lock(&files_lock);
		struct file *f = file_of(fd);
		card = f && f->dev->kind == DEV_CARD;
		pthread_mutex_unlock(&files_lock);
	}
	if (card) return kms_mmap(addr, len, prot, flags, off);
	return real.mmap64(addr, len, prot, flags, fd, off);
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) { return mmap64(addr, len, prot, flags, fd, off); }
