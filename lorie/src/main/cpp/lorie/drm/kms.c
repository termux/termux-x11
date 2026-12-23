/*
 * Emulates DRM/KMS and the dumb/PRIME part of GEM: the card and render node uAPI of a display with one CRTC, one
 * virtual connector and one primary plane, with legacy and atomic modesetting, page flip events and DRM master.
 *
 * Differences from the kernel:
 * - no cursor or overlay planes; cursor, gamma and magic authentication calls do nothing or fail;
 * - the shown buffer is not scanned out continuously: it is read again only on a flip or DIRTYFB;
 * - the process exits when the daemon goes away;
 * - the only mode is the activity size; a change marks link-status bad and sends a hotplug event, and for Weston
 *   the connector also reads as disconnected for a moment;
 * - atomic TEST_ONLY checks little, plane position and scaling are ignored, a framebuffer of another size than
 *   the mode is shown as a black screen;
 * - no modifiers on framebuffers, sync objects, out-fences, leases, GETFB or CRTC sequences;
 * - no real vblank: a flip completes when the renderer takes the buffer, WAIT_VBLANK returns at once;
 * - all state is per process, not per device: handles, client caps and blobs are shared by every fd.
 *
 * Concessions:
 * - buffers are AHardwareBuffers, so the pitch and the real tiling are gralloc's even though IN_FORMATS says linear;
 * - an imported dmabuf is shown by putting it into the handle of a same-size gralloc buffer, which depends on the
 *   vendor handle layout and works only when the pitches match;
 * - atomic clients are offered only XBGR/ABGR, the R/B order shown without a swizzle, except Weston, which
 *   renders only XRGB/ARGB;
 * - without gralloc allocation dumb buffers come from dma-heap or ION and can only be shown by wrapping;
 * - fixed limits of 256 buffers and framebuffers and 32 property blobs.
 */

#include "shim.h"
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <poll.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stddef.h>
#include "protocol.h"

enum { CRTC_ID = 10, ENCODER_ID = 20, CONNECTOR_ID = 30, PLANE_ID = 40 };
enum {
	PROP_TYPE = 100, PROP_DPMS, PROP_CRTC_ID, PROP_FB_ID, PROP_IN_FORMATS,
	PROP_SRC_X, PROP_SRC_Y, PROP_SRC_W, PROP_SRC_H, PROP_CRTC_X, PROP_CRTC_Y, PROP_CRTC_W, PROP_CRTC_H,
	PROP_ACTIVE, PROP_MODE_ID, PROP_LINK_STATUS, PROP_IN_FENCE_FD,
};
enum { BLOB_IN_FORMATS = 200, BLOB_MODE = 300, BLOB_USER = 1000 };
enum { DRM_PLANE_TYPE_OVERLAY, DRM_PLANE_TYPE_PRIMARY, DRM_PLANE_TYPE_CURSOR };
enum { SUBPIXEL_NONE = 5 };

struct bo {
	uint32_t handle, refs;
	int fd;
	ino_t ino;
	uint64_t size;
	AHardwareBuffer *ahb;
};

struct dmb {
	uint32_t id, refs;
	ino_t ino;
	uint32_t w, h, pitch, format;
	int fd, sent;
};

struct fb {
	uint32_t id, w, h, pitch, format, handle, dmb;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t flip_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t master_cond = PTHREAD_COND_INITIALIZER;
static int master, master_pending, master_reply;
static struct bo bos[256];
static struct fb fbs[256];
static struct dmb dmbs[256];
static uint32_t next_handle = 1, next_fb = 1000, next_dmb = 1;
static int sock = -1;
static uint32_t mode_w = 1280, mode_h = 720, mode_refresh = 60000;
static uint32_t crtc_fb, crtc_active, dpms, atomic, link_bad, unplugged, unplug_seen;
static struct drm_mode_modeinfo crtc_mode;
static uint64_t plane_rect[8];
static struct {
	uint32_t id, len;
	void *data;
} blobs[32];
static uint32_t next_blob = BLOB_USER;
static struct {
	int busy, event;
	ino_t file;
	uint64_t user_data;
} flip;
static unsigned seq;

static void flip_event(ino_t file, uint64_t user_data);

static const uint32_t formats[] = {DRM_FMT_XBGR8888, DRM_FMT_ABGR8888, DRM_FMT_XRGB8888, DRM_FMT_ARGB8888};

static int is_weston(void)
{
	return !!dlsym(RTLD_DEFAULT, "weston_compositor_load_backend");
}

/* Atomic clients get only the R/B order shown without a swizzle; legacy KWin and Weston need XRGB8888 */
static uint32_t plane_format_count(void)
{
	return atomic && !is_weston() ? 2 : 4;
}

/* Weston keeps the mode of a connected output, so the connector is unplugged until Weston has seen it,
 * which takes long while it starts */
static void *replug(void *arg)
{
	for (int i = 0, seen = 0; i < 300 && !seen; i++) {
		udev_hotplug();
		usleep(100000);
		pthread_mutex_lock(&lock);
		seen = unplug_seen;
		pthread_mutex_unlock(&lock);
	}
	usleep(500000);
	pthread_mutex_lock(&lock);
	unplugged = 0;
	pthread_mutex_unlock(&lock);
	udev_hotplug();
	return NULL;
}

static int fail(int e)
{
	errno = e;
	return -1;
}

static void make_mode(struct drm_mode_modeinfo *m)
{
	memset(m, 0, sizeof(*m));
	m->hdisplay = mode_w, m->hsync_start = mode_w + 8, m->hsync_end = mode_w + 40, m->htotal = mode_w + 80;
	m->vdisplay = mode_h, m->vsync_start = mode_h + 3, m->vsync_end = mode_h + 8, m->vtotal = mode_h + 20;
	m->vrefresh = (mode_refresh + 500) / 1000;
	m->clock = (uint32_t)((uint64_t)m->htotal * m->vtotal * mode_refresh / 1000000);
	m->type = DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
	snprintf(m->name, sizeof(m->name), "%ux%u", mode_w, mode_h);
}

static void *reader(void *arg)
{
	struct drmd_msg m;
	while (recv(sock, &m, sizeof(m), 0) == sizeof(m)) {
		if (m.type == DRMD_INPUT) evdev_input(m.id, m.w, m.h, (int32_t)m.stride);
		if (m.type == DRMD_MODE) {
			int weston = is_weston();
			pthread_t t;
			pthread_mutex_lock(&lock);
			mode_w = m.w, mode_h = m.h, mode_refresh = m.stride, link_bad = 1;
			unplug_seen = 0;
			if (weston && !unplugged && !pthread_create(&t, NULL, replug, NULL)) {
				pthread_detach(t);
				unplugged = 1;
			}
			pthread_mutex_unlock(&lock);
			shim_log("daemon mode %ux%u@%u", mode_w, mode_h, mode_refresh);
			udev_hotplug();
		}
		if (m.type == DRMD_MASTER) {
			pthread_mutex_lock(&lock);
			master_reply = m.id, master_pending = 0;
			pthread_cond_broadcast(&master_cond);
			pthread_mutex_unlock(&lock);
		}
		if (m.type != DRMD_DONE) continue;
		pthread_mutex_lock(&lock);
		if (flip.event) flip_event(flip.file, flip.user_data);
		flip.busy = 0;
		pthread_cond_broadcast(&flip_cond);
		pthread_mutex_unlock(&lock);
	}
	/* The daemon stands for the kernel, nothing outlives it */
	shim_log("daemon connection lost, exiting");
	_exit(1);
}

int kms_connect(void)
{
	if (sock >= 0) return 0;
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = {AF_UNIX};
	memcpy(a.sun_path, DRMD_SOCKET, sizeof(DRMD_SOCKET));
	if (connect(s, (struct sockaddr *)&a, offsetof(struct sockaddr_un, sun_path) + sizeof(DRMD_SOCKET) - 1)) {
		shim_log("cannot connect to the daemon: %s", strerror(errno));
		close(s);
		return -1;
	}
	struct drmd_msg m = {.type = DRMD_HELLO};
	if (send(s, &m, sizeof(m), MSG_NOSIGNAL) != sizeof(m) || recv(s, &m, sizeof(m), 0) != sizeof(m) || m.type != DRMD_MODE) {
		close(s);
		return -1;
	}
	mode_w = m.w, mode_h = m.h, mode_refresh = m.stride;
	master = !!m.id;
	sock = s;
	shim_log("daemon mode %ux%u@%u%s (pid %d)", mode_w, mode_h, mode_refresh, master ? ", master" : ", not the master", getpid());
	pthread_t t;
	pthread_create(&t, NULL, reader, NULL);
	return 0;
}

static int send_fd(const struct drmd_msg *m, int fd)
{
	union {
		struct cmsghdr h;
		char b[CMSG_SPACE(sizeof(int))];
	} u;
	struct iovec io = {(void *)m, sizeof(*m)};
	struct msghdr mh = {.msg_iov = &io, .msg_iovlen = 1};
	if (fd >= 0) {
		mh.msg_control = u.b, mh.msg_controllen = sizeof(u.b);
		struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(c), &fd, sizeof(int));
	}
	return sendmsg(sock, &mh, MSG_NOSIGNAL) == sizeof(*m) ? 0 : -1;
}

static struct bo *bo_get(uint32_t h)
{
	for (int i = 0; i < 256; i++)
		if (bos[i].handle && bos[i].handle == h) return &bos[i];
	return NULL;
}

static struct {
	int (*allocate)(const AHardwareBuffer_Desc *, AHardwareBuffer **);
	void (*release)(AHardwareBuffer *);
	void (*describe)(const AHardwareBuffer *, AHardwareBuffer_Desc *);
	int (*send)(const AHardwareBuffer *, int);
	int (*recv)(int, AHardwareBuffer **);
	int (*lock)(AHardwareBuffer *, uint64_t, int32_t, const void *, void **);
	int (*unlock)(AHardwareBuffer *, int32_t *);
	const struct { int version, num_fds, num_ints, data[]; } *(*native_handle)(const AHardwareBuffer *);
} ahb_api;

static int ahb_load(void)
{
	if (ahb_api.allocate) return 0;
	void *lib = dlopen("libnativewindow.so", RTLD_NOW);
	if (!lib) return -1;
	*(void **)&ahb_api.release = dlsym(lib, "AHardwareBuffer_release");
	*(void **)&ahb_api.describe = dlsym(lib, "AHardwareBuffer_describe");
	*(void **)&ahb_api.send = dlsym(lib, "AHardwareBuffer_sendHandleToUnixSocket");
	*(void **)&ahb_api.recv = dlsym(lib, "AHardwareBuffer_recvHandleFromUnixSocket");
	*(void **)&ahb_api.native_handle = dlsym(lib, "AHardwareBuffer_getNativeHandle");
	*(void **)&ahb_api.lock = dlsym(lib, "AHardwareBuffer_lock");
	*(void **)&ahb_api.unlock = dlsym(lib, "AHardwareBuffer_unlock");
	if (ahb_api.release && ahb_api.describe && ahb_api.send && ahb_api.recv && ahb_api.native_handle)
		*(void **)&ahb_api.allocate = dlsym(lib, "AHardwareBuffer_allocate");
	return ahb_api.allocate ? 0 : -1;
}

static int ahb_new(uint32_t w, uint32_t h, AHardwareBuffer **out, uint32_t *pitch)
{
	if (ahb_load()) return -1;
	AHardwareBuffer_Desc desc = {
		.width = w, .height = h, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
		.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
			AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
	};
	shim_bypass_tid = gettid();
	int ar = ahb_api.allocate(&desc, out);
	shim_bypass_tid = 0;
	if (ar) return -1;
	ahb_api.describe(*out, &desc);
	*pitch = desc.stride * 4;
	return 0;
}

static int is_dmabuf(int fd)
{
	char path[64], link[64] = {0};
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	real.readlink(path, link, sizeof(link) - 1);
	return !strncmp(link, "/dmabuf:", 8) || !strncmp(link, "anon_inode:dmabuf", 17);
}

/* An AHardwareBuffer of a same-size gralloc buffer's handle with its dmabuf replaced by the given one */
static AHardwareBuffer *ahb_wrap_dmabuf(int dmabuf, uint32_t w, uint32_t h, uint32_t pitch)
{
	AHardwareBuffer *shell, *out = NULL;
	uint32_t shell_pitch;
	if (ahb_new(w, h, &shell, &shell_pitch)) return NULL;
	if (shell_pitch != pitch || lseek(dmabuf, 0, SEEK_END) < (off_t)pitch * h) {
		shim_log("cannot wrap a dmabuf with pitch %u for %ux%u (gralloc pitch %u)", pitch, w, h, shell_pitch);
		ahb_api.release(shell);
		return NULL;
	}
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
		ahb_api.release(shell);
		return NULL;
	}
	char data[4096], cbuf[CMSG_SPACE(sizeof(int) * 16)] = {0};
	struct iovec iov = {data, sizeof(data)};
	struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
	int fds[16], nfds = 0;
	if (!ahb_api.send(shell, sv[0]) && (iov.iov_len = recvmsg(sv[1], &m, 0)) > 0) {
		struct cmsghdr *c = CMSG_FIRSTHDR(&m);
		nfds = c ? (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int)) : 0;
		if (c) memcpy(fds, CMSG_DATA(c), sizeof(int) * nfds);
	}
	ahb_api.release(shell);
	int replaced = 0;
	for (int i = 0; i < nfds; i++)
		if (!replaced && is_dmabuf(fds[i])) {
			close(fds[i]);
			fds[i] = dmabuf;
			replaced = 1;
		}
	if (replaced) {
		memset(cbuf, 0, sizeof(cbuf));
		m.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
		struct cmsghdr *c = CMSG_FIRSTHDR(&m);
		c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
		memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
		if (sendmsg(sv[0], &m, 0) < 0 || ahb_api.recv(sv[1], &out)) out = NULL;
	}
	for (int i = 0; i < nfds; i++)
		if (fds[i] != dmabuf) close(fds[i]);
	close(sv[0]);
	close(sv[1]);
	if (!out) shim_log("cannot wrap a dmabuf into an AHardwareBuffer");
	return out;
}

/* Two fds refer to one file when a status flag set through one shows up on the other */
static int same_file(int a, int b)
{
	int fa = fcntl(a, F_GETFL), fb = fcntl(b, F_GETFL);
	if (fa < 0 || fb < 0) return 0;
	fcntl(a, F_SETFL, fa ^ O_NONBLOCK);
	int same = (fcntl(b, F_GETFL) ^ fb) & O_NONBLOCK;
	fcntl(a, F_SETFL, fa);
	return !!same;
}

static struct bo *bo_new(int fd, AHardwareBuffer *ahb)
{
	struct stat st;
	static ino_t next_fake_ino = (ino_t)1 << 62;
	real.fstat(fd, &st);
	/* Older kernels give every dmabuf one inode, so ino is made to identify the file */
	struct dmb *known = NULL;
	for (int i = 0; i < 256 && !known; i++)
		if (dmbs[i].id && same_file(fd, dmbs[i].fd)) known = &dmbs[i];
	int taken = 0;
	for (int i = 0; i < 256 && !known; i++)
		taken |= (bos[i].handle && bos[i].ino == st.st_ino) || (dmbs[i].id && dmbs[i].ino == st.st_ino);
	if (known) st.st_ino = known->ino;
	else if (taken) st.st_ino = next_fake_ino++;
	for (int i = 0; i < 256; i++)
		if (!bos[i].handle) {
			bos[i] = (struct bo){next_handle++, 1, fd, st.st_ino, (uint64_t)lseek(fd, 0, SEEK_END), ahb};
			return &bos[i];
		}
	close(fd);
	if (ahb) ahb_api.release(ahb);
	return NULL;
}

static struct fb *fb_get(uint32_t id)
{
	for (int i = 0; i < 256; i++)
		if (fbs[i].id && fbs[i].id == id) return &fbs[i];
	return NULL;
}

static struct dmb *dmb_get(uint32_t id)
{
	for (int i = 0; i < 256; i++)
		if (dmbs[i].id && dmbs[i].id == id) return &dmbs[i];
	return NULL;
}

static int dmb_send(struct dmb *d, struct bo *b);

/* Each buffer goes to the daemon once per geometry and stays there while its bo lives; only the master sends */
static uint32_t dmb_ref(struct bo *b, uint32_t w, uint32_t h, uint32_t pitch, uint32_t format)
{
	struct dmb *d = NULL;
	if (!b->ahb && !(b->ahb = ahb_wrap_dmabuf(b->fd, w, h, pitch))) return 0;
	for (int i = 0; i < 256 && !d; i++)
		if (dmbs[i].id && dmbs[i].ino == b->ino && dmbs[i].w == w && dmbs[i].h == h && dmbs[i].pitch == pitch && dmbs[i].format == format)
			d = &dmbs[i];
	if (d) {
		d->refs++;
		return d->id;
	}
	for (int i = 0; i < 256 && !d; i++)
		if (!dmbs[i].id) d = &dmbs[i];
	if (!d) return 0;
	*d = (struct dmb){next_dmb++, 1, b->ino, w, h, pitch, format, fcntl(b->fd, F_DUPFD_CLOEXEC, 0)};
	if (master && dmb_send(d, b)) {
		shim_log("cannot send buffer %u to the daemon", d->id);
		close(d->fd);
		memset(d, 0, sizeof(*d));
		return 0;
	}
	return d->id;
}

static int dmb_send(struct dmb *d, struct bo *b)
{
	struct drmd_msg m = {.type = DRMD_ADD, .id = d->id, .w = d->w, .h = d->h, .stride = d->pitch / 4, .format = d->format};
	if (send_fd(&m, -1) || ahb_api.send(b->ahb, sock)) return -1;
	d->sent = 1;
	return 0;
}

static void dmb_announce_all(void)
{
	for (int i = 0; i < 256; i++) {
		struct dmb *d = &dmbs[i];
		if (!d->id || d->sent) continue;
		for (int j = 0; j < 256; j++)
			if (bos[j].handle && bos[j].ino == d->ino && bos[j].ahb) {
				dmb_send(d, &bos[j]);
				break;
			}
	}
}

static void dmb_del(struct dmb *d)
{
	struct drmd_msg m = {.type = DRMD_DEL, .id = d->id};
	if (d->sent) send_fd(&m, -1);
	close(d->fd);
	memset(d, 0, sizeof(*d));
}

static int bo_alive(ino_t ino)
{
	for (int i = 0; i < 256; i++)
		if (bos[i].handle && bos[i].ino == ino) return 1;
	return 0;
}

static void dmb_unref(uint32_t id)
{
	struct dmb *d = dmb_get(id);
	if (d && !--d->refs && !bo_alive(d->ino)) dmb_del(d);
}

static void dmb_bo_gone(ino_t ino)
{
	if (bo_alive(ino)) return;
	for (int i = 0; i < 256; i++)
		if (dmbs[i].id && !dmbs[i].refs && dmbs[i].ino == ino) dmb_del(&dmbs[i]);
}

static int alloc_ahb(uint32_t w, uint32_t h, uint32_t *pitch, AHardwareBuffer **out)
{
	AHardwareBuffer *ahb;
	if (ahb_new(w, h, &ahb, pitch)) return -1;
	int fd = -1;
	for (int i = 0; i < ahb_api.native_handle(ahb)->num_fds && fd < 0; i++) {
		int f = ahb_api.native_handle(ahb)->data[i];
		if (lseek(f, 0, SEEK_END) >= (off_t)*pitch * h) fd = fcntl(f, F_DUPFD_CLOEXEC, 0);
	}
	if (fd < 0)
		ahb_api.release(ahb);
	else
		*out = ahb;
	return fd;
}

static int alloc_dmabuf(size_t len)
{
	int h = real.open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
	if (h >= 0) {
		struct dma_heap_allocation_data a = {.len = len, .fd_flags = O_RDWR | O_CLOEXEC};
		int r = real.ioctl(h, DMA_HEAP_IOCTL_ALLOC, &a);
		close(h);
		return r ? -1 : (int)a.fd;
	}
	struct ion_alloc {
		size_t len, align;
		unsigned heap_mask, flags;
		int handle;
	} a = {len, 4096, 1u << 10, 0, 0};
	struct {
		int handle, fd;
	} s = {0, -1};
	if ((h = real.open("/dev/ion", O_RDONLY | O_CLOEXEC)) < 0) return -1;
	static const unsigned masks[] = {1u << 10, 1u << 0, ~0u};
	for (int i = 0; i < 3 && s.fd < 0; i++) {
		a.heap_mask = masks[i];
		if (real.ioctl(h, _IOWR('I', 0, struct ion_alloc), &a)) continue;
		s.handle = a.handle;
		real.ioctl(h, _IOWR('I', 4, s), &s);
		real.ioctl(h, _IOWR('I', 1, int), &a.handle);
	}
	close(h);
	return s.fd;
}

static void flip_event(ino_t file, uint64_t user_data)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	struct drm_event_vblank e = {{DRM_EVENT_FLIP_COMPLETE, sizeof(e)}, user_data, t.tv_sec, t.tv_nsec / 1000, ++seq, CRTC_ID};
	shim_event_write(file, &e, sizeof(e));
}

/* Called with the lock held; a blocking commit returns once the flip is shown */
static void wait_flip(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_nsec += 500000000;
	t.tv_sec += t.tv_nsec / 1000000000;
	t.tv_nsec %= 1000000000;
	while (flip.busy && !pthread_cond_timedwait(&flip_cond, &lock, &t));
}

static int present(struct fb *f, ino_t file, int event, uint64_t user_data, int fence)
{
	while (flip.busy) pthread_cond_wait(&flip_cond, &lock);
	struct dmb *b = dmb_get(f->dmb);
	if (b) {
		struct dma_buf_sync s = {.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE};
		if (real.ioctl(b->fd, DMA_BUF_IOCTL_SYNC, &s) && ahb_api.lock && ahb_api.unlock)
			for (int i = 0; i < 256; i++)
				if (bos[i].handle && bos[i].ino == b->ino && bos[i].ahb) {
					void *p;
					if (!ahb_api.lock(bos[i].ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &p)) ahb_api.unlock(bos[i].ahb, NULL);
					break;
				}
	}
	struct drmd_msg m = {.type = DRMD_FLIP, .id = f->dmb, .seq = user_data};
	flip.busy = 1, flip.event = event, flip.file = file, flip.user_data = user_data;
	if (send_fd(&m, fence)) {
		flip.busy = 0;
		return fail(EIO);
	}
	crtc_fb = f->id;
	return 0;
}

#define COPY_OUT(ptr, count, have, src)                                                     \
	do {                                                                                     \
		if ((ptr) && (count) >= (have)) memcpy((void *)(uintptr_t)(ptr), (src), sizeof(*(src)) * (have)); \
		(count) = (have);                                                                    \
	} while (0)

static void str_out(char *dst, size_t *len, const char *s)
{
	size_t n = strlen(s);
	if (dst && *len) memcpy(dst, s, n < *len ? n : *len);
	*len = n;
}

static int get_props(struct drm_mode_obj_get_properties *p)
{
	uint32_t ids[16];
	uint64_t vals[16];
	uint32_t n = 0;
#define PROP(id, val) (ids[n] = (id), vals[n++] = (val))
	switch (p->obj_id) {
	case PLANE_ID:
		PROP(PROP_TYPE, DRM_PLANE_TYPE_PRIMARY);
		PROP(PROP_IN_FORMATS, BLOB_IN_FORMATS);
		if (!atomic) break;
		PROP(PROP_FB_ID, crtc_fb);
		PROP(PROP_CRTC_ID, crtc_active ? CRTC_ID : 0);
		for (int i = 0; i < 8; i++) PROP(PROP_SRC_X + i, plane_rect[i]);
		PROP(PROP_IN_FENCE_FD, (uint64_t)-1);
		break;
	case CONNECTOR_ID:
		PROP(PROP_DPMS, dpms);
		PROP(PROP_LINK_STATUS, link_bad);
		if (atomic) PROP(PROP_CRTC_ID, crtc_active ? CRTC_ID : 0);
		break;
	case CRTC_ID:
		if (!atomic) break;
		PROP(PROP_ACTIVE, crtc_active);
		PROP(PROP_MODE_ID, crtc_mode.hdisplay ? BLOB_MODE : 0);
		break;
	default:
		return fail(ENOENT);
	}
#undef PROP
	uint32_t c = p->count_props;
	COPY_OUT(p->props_ptr, c, n, ids);
	c = p->count_props;
	COPY_OUT(p->prop_values_ptr, c, n, vals);
	p->count_props = n;
	return 0;
}

static int get_property(struct drm_mode_get_property *p)
{
	struct drm_mode_property_enum e[4];
	uint64_t v[2];
	uint32_t ne = 0, nv = 0;
	memset(e, 0, sizeof(e));
	switch (p->prop_id) {
	case PROP_TYPE:
		strcpy(p->name, "type");
		p->flags = DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE;
		e[0].value = DRM_PLANE_TYPE_OVERLAY, strcpy(e[0].name, "Overlay");
		e[1].value = DRM_PLANE_TYPE_PRIMARY, strcpy(e[1].name, "Primary");
		e[2].value = DRM_PLANE_TYPE_CURSOR, strcpy(e[2].name, "Cursor");
		ne = 3;
		break;
	case PROP_DPMS:
		strcpy(p->name, "DPMS");
		p->flags = DRM_MODE_PROP_ENUM;
		e[0].value = 0, strcpy(e[0].name, "On");
		e[1].value = 1, strcpy(e[1].name, "Standby");
		e[2].value = 2, strcpy(e[2].name, "Suspend");
		e[3].value = 3, strcpy(e[3].name, "Off");
		ne = 4;
		break;
	case PROP_CRTC_ID:
		strcpy(p->name, "CRTC_ID");
		p->flags = DRM_MODE_PROP_OBJECT;
		v[nv++] = DRM_MODE_OBJECT_CRTC;
		break;
	case PROP_FB_ID:
		strcpy(p->name, "FB_ID");
		p->flags = DRM_MODE_PROP_OBJECT;
		v[nv++] = DRM_MODE_OBJECT_FB;
		break;
	case PROP_IN_FORMATS:
		strcpy(p->name, "IN_FORMATS");
		p->flags = DRM_MODE_PROP_BLOB | DRM_MODE_PROP_IMMUTABLE;
		break;
	case PROP_SRC_X ... PROP_CRTC_H: {
		static const char *const names[] = {"SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
		int i = p->prop_id - PROP_SRC_X;
		strcpy(p->name, names[i]);
		if (i == 4 || i == 5) {
			p->flags = DRM_MODE_PROP_SIGNED_RANGE;
			v[nv++] = (uint64_t)(int64_t)INT32_MIN, v[nv++] = INT32_MAX;
		} else {
			p->flags = DRM_MODE_PROP_RANGE;
			v[nv++] = 0, v[nv++] = i < 4 ? UINT32_MAX : INT32_MAX;
		}
		break;
	}
	case PROP_IN_FENCE_FD:
		strcpy(p->name, "IN_FENCE_FD");
		p->flags = DRM_MODE_PROP_SIGNED_RANGE;
		v[nv++] = (uint64_t)-1, v[nv++] = INT32_MAX;
		break;
	case PROP_ACTIVE:
		strcpy(p->name, "ACTIVE");
		p->flags = DRM_MODE_PROP_RANGE;
		v[nv++] = 0, v[nv++] = 1;
		break;
	case PROP_MODE_ID:
		strcpy(p->name, "MODE_ID");
		p->flags = DRM_MODE_PROP_BLOB;
		break;
	case PROP_LINK_STATUS:
		strcpy(p->name, "link-status");
		p->flags = DRM_MODE_PROP_ENUM;
		e[0].value = DRM_MODE_LINK_STATUS_GOOD, strcpy(e[0].name, "Good");
		e[1].value = DRM_MODE_LINK_STATUS_BAD, strcpy(e[1].name, "Bad");
		ne = 2;
		break;
	default:
		return fail(ENOENT);
	}
	if (p->prop_id == PROP_FB_ID || p->prop_id == PROP_CRTC_ID || p->prop_id >= PROP_SRC_X) p->flags |= DRM_MODE_PROP_ATOMIC;
	if (ne) {
		uint64_t vals[4];
		for (uint32_t i = 0; i < ne; i++) vals[i] = e[i].value;
		uint32_t c = p->count_values;
		COPY_OUT(p->values_ptr, c, ne, vals);
		p->count_values = ne;
		c = p->count_enum_blobs;
		COPY_OUT(p->enum_blob_ptr, c, ne, e);
		p->count_enum_blobs = ne;
	} else {
		uint32_t c = p->count_values;
		COPY_OUT(p->values_ptr, c, nv, v);
		p->count_values = nv;
		p->count_enum_blobs = 0;
	}
	return 0;
}

static void *blob_data(uint32_t id, uint32_t *len)
{
	for (int i = 0; i < 32; i++)
		if (blobs[i].id && blobs[i].id == id) {
			*len = blobs[i].len;
			return blobs[i].data;
		}
	return NULL;
}

static int get_blob(struct drm_mode_get_blob *b)
{
	uint32_t n = plane_format_count();
	struct {
		struct drm_format_modifier_blob h;
		uint32_t f[4];
		struct drm_format_modifier m;
	} in = {{FORMAT_BLOB_CURRENT, 0, n, sizeof(in.h), 1, sizeof(in.h) + sizeof(in.f)}, {0}, {(1u << n) - 1, 0, 0}};
	struct drm_mode_modeinfo mode;
	const void *src;
	uint32_t len;
	if (b->blob_id == BLOB_IN_FORMATS) {
		memcpy(in.f, formats, sizeof(in.f));
		src = &in, len = sizeof(in);
	} else if (b->blob_id == BLOB_MODE) {
		mode = crtc_mode;
		src = &mode, len = sizeof(mode);
	} else if (!(src = blob_data(b->blob_id, &len)))
		return fail(ENOENT);
	if (b->data && b->length >= len) memcpy((void *)(uintptr_t)b->data, src, len);
	b->length = len;
	return 0;
}

static int atomic_commit(int fd, struct drm_mode_atomic *a)
{
	uint32_t flags = a->flags;
	if ((flags & ~DRM_MODE_ATOMIC_FLAGS) || (flags & DRM_MODE_PAGE_FLIP_ASYNC) ||
	    ((flags & DRM_MODE_ATOMIC_TEST_ONLY) && (flags & DRM_MODE_PAGE_FLIP_EVENT)))
		return fail(EINVAL);
	const uint32_t *objs = (void *)(uintptr_t)a->objs_ptr, *counts = (void *)(uintptr_t)a->count_props_ptr,
		       *props = (void *)(uintptr_t)a->props_ptr;
	const uint64_t *vals = (void *)(uintptr_t)a->prop_values_ptr;
	uint32_t active = crtc_active, fb = crtc_fb, plane_crtc = crtc_active ? CRTC_ID : 0, conn_crtc = plane_crtc;
	struct drm_mode_modeinfo mode = crtc_mode;
	uint64_t rect[8];
	memcpy(rect, plane_rect, sizeof(rect));
	int fence = -1;
	for (uint32_t i = 0, k = 0; i < a->count_objs; i++)
		for (uint32_t j = 0; j < counts[i]; j++, k++) {
			uint32_t prop = props[k], len;
			uint64_t v = vals[k];
			const void *data;
			if (objs[i] == CRTC_ID && prop == PROP_ACTIVE)
				active = !!v;
			else if (objs[i] == CRTC_ID && prop == PROP_MODE_ID) {
				if (!v)
					memset(&mode, 0, sizeof(mode));
				else if (v == BLOB_MODE)
					mode = crtc_mode;
				else if ((data = blob_data(v, &len)) && len == sizeof(mode))
					memcpy(&mode, data, len);
				else
					return fail(EINVAL);
			} else if (objs[i] == PLANE_ID && prop == PROP_FB_ID) {
				if (v && !fb_get(v)) return fail(EINVAL);
				fb = v;
			} else if (objs[i] == PLANE_ID && prop == PROP_CRTC_ID && (!v || v == CRTC_ID))
				plane_crtc = v;
			else if (objs[i] == PLANE_ID && prop >= PROP_SRC_X && prop <= PROP_CRTC_H)
				rect[prop - PROP_SRC_X] = v;
			else if (objs[i] == PLANE_ID && prop == PROP_IN_FENCE_FD)
				fence = (int)v;
			else if (objs[i] == CONNECTOR_ID && prop == PROP_CRTC_ID && (!v || v == CRTC_ID))
				conn_crtc = v;
			else if (objs[i] != CONNECTOR_ID || (prop != PROP_DPMS && prop != PROP_LINK_STATUS))
				return fail(EINVAL);
		}
	int modeset = active != crtc_active || memcmp(&mode, &crtc_mode, sizeof(mode)) || !conn_crtc != !crtc_active;
	if (modeset && !(flags & DRM_MODE_ATOMIC_ALLOW_MODESET)) return fail(EINVAL);
	if (active && (!mode.hdisplay || !conn_crtc || !fb || !plane_crtc)) return fail(EINVAL);
	if (!active && ((fb && plane_crtc) || conn_crtc || ((flags & DRM_MODE_PAGE_FLIP_EVENT) && !crtc_active))) return fail(EINVAL);
	struct fb *f = fb ? fb_get(fb) : NULL;
	if (f && ((rect[0] + rect[2]) >> 16 > f->w || (rect[1] + rect[3]) >> 16 > f->h)) return fail(ENOSPC);
	if (flags & DRM_MODE_ATOMIC_TEST_ONLY) return 0;
	if ((flags & DRM_MODE_ATOMIC_NONBLOCK) && flip.busy) return fail(EBUSY);
	crtc_mode = mode;
	if (modeset && mode.hdisplay == mode_w && mode.vdisplay == mode_h) link_bad = 0;
	memcpy(plane_rect, rect, sizeof(rect));
	int event = !!(flags & DRM_MODE_PAGE_FLIP_EVENT);
	ino_t file = event ? shim_event_file(fd) : 0;
	if (active) {
		crtc_active = 1;
		int r = present(f, file, event, a->user_data, fence);
		if (!r && !(flags & DRM_MODE_ATOMIC_NONBLOCK)) wait_flip();
		return r;
	}
	crtc_active = 0, crtc_fb = 0;
	if (event) flip_event(file, a->user_data);
	return 0;
}

/* Called with the lock held; the reader thread answers through master_cond */
static int set_master(void)
{
	if (sock < 0) return fail(EACCES);
	struct drmd_msg m = {.type = DRMD_MASTER, .id = 1};
	master_pending = 1;
	if (send_fd(&m, -1)) return fail(EIO);
	while (master_pending) pthread_cond_wait(&master_cond, &lock);
	if (master_reply) return fail(master_reply);
	master = 1;
	dmb_announce_all();
	return 0;
}

static ino_t dropped[16];

static ino_t fd_ino(int fd)
{
	struct stat st;
	return real.fstat(fd, &st) ? 0 : st.st_ino;
}

static int file_master(int fd)
{
	if (!master) return 0;
	ino_t ino = fd_ino(fd);
	for (int i = 0; i < 16; i++)
		if (dropped[i] == ino) return 0;
	return 1;
}

static void file_set_master(int fd)
{
	ino_t ino = fd_ino(fd);
	for (int i = 0; i < 16; i++)
		if (dropped[i] == ino) dropped[i] = 0;
}

static int file_drop_master(int fd)
{
	ino_t ino = fd_ino(fd);
	for (int i = 0; i < 16; i++)
		if (!dropped[i]) return dropped[i] = ino, 0;
	return fail(ENOMEM);
}

static int master_only(unsigned long req)
{
	switch (req) {
	case DRM_IOCTL_MODE_SETCRTC:
	case DRM_IOCTL_MODE_PAGE_FLIP:
	case DRM_IOCTL_MODE_ATOMIC:
	case DRM_IOCTL_MODE_DIRTYFB:
	case DRM_IOCTL_MODE_CURSOR:
	case DRM_IOCTL_MODE_CURSOR2:
	case DRM_IOCTL_MODE_SETPROPERTY:
	case DRM_IOCTL_MODE_OBJ_SETPROPERTY:
	case DRM_IOCTL_MODE_SETGAMMA:
	case DRM_IOCTL_AUTH_MAGIC:
		return 1;
	}
	return 0;
}

int kms_ioctl(int fd, unsigned long req, void *arg)
{
	int r = 0;
	pthread_mutex_lock(&lock);
	if (master_only(req) && !file_master(fd)) {
		pthread_mutex_unlock(&lock);
		return fail(EACCES);
	}
	switch (req) {
	case DRM_IOCTL_VERSION: {
		struct drm_version *v = arg;
		v->version_major = 1, v->version_minor = 0, v->version_patchlevel = 0;
		str_out(v->name, &v->name_len, "lorie");
		str_out(v->date, &v->date_len, "20261204");
		str_out(v->desc, &v->desc_len, "termux-x11 KMS shim");
		break;
	}
	case DRM_IOCTL_GET_UNIQUE: {
		struct drm_unique *u = arg;
		str_out(u->unique, &u->unique_len, "lorie");
		break;
	}
	case DRM_IOCTL_GET_CAP: {
		struct drm_get_cap *c = arg;
		switch (c->capability) {
		case DRM_CAP_DUMB_BUFFER: c->value = 1; break;
		case DRM_CAP_DUMB_PREFERRED_DEPTH: c->value = 24; break;
		case DRM_CAP_DUMB_PREFER_SHADOW: c->value = 0; break;
		case DRM_CAP_PRIME: c->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT; break;
		case DRM_CAP_TIMESTAMP_MONOTONIC: c->value = 1; break;
		case DRM_CAP_CRTC_IN_VBLANK_EVENT: c->value = 1; break;
		case DRM_CAP_CURSOR_WIDTH:
		case DRM_CAP_CURSOR_HEIGHT: c->value = 64; break;
		case DRM_CAP_ASYNC_PAGE_FLIP:
		case DRM_CAP_ADDFB2_MODIFIERS:
		case DRM_CAP_SYNCOBJ:
		case DRM_CAP_SYNCOBJ_TIMELINE:
		case DRM_CAP_VBLANK_HIGH_CRTC:
		case DRM_CAP_PAGE_FLIP_TARGET: c->value = 0; break;
		default: r = fail(EINVAL);
		}
		break;
	}
	case DRM_IOCTL_SET_CLIENT_CAP: {
		struct drm_set_client_cap *c = arg;
		if (c->capability == DRM_CLIENT_CAP_ATOMIC)
			atomic = !!c->value;
		else if (c->capability == DRM_CLIENT_CAP_WRITEBACK_CONNECTORS || c->capability == DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT)
			r = fail(EOPNOTSUPP);
		break;
	}
	case DRM_IOCTL_SET_MASTER:
		if (!master) r = set_master();
		if (!r) file_set_master(fd);
		break;
	case DRM_IOCTL_DROP_MASTER:
		r = file_master(fd) ? file_drop_master(fd) : fail(EINVAL);
		break;
	case DRM_IOCTL_AUTH_MAGIC:
	case DRM_IOCTL_MODE_CURSOR:
	case DRM_IOCTL_MODE_CURSOR2:
		break;
	case DRM_IOCTL_MODE_DIRTYFB: {
		struct fb *f = fb_get(((struct drm_mode_fb_dirty_cmd *)arg)->fb_id);
		if (!f)
			r = fail(ENOENT);
		else if (crtc_active && f->id == crtc_fb && !(r = present(f, 0, 0, 0, -1)))
			wait_flip();
		break;
	}
	case DRM_IOCTL_GET_MAGIC:
		((struct drm_auth *)arg)->magic = 1;
		break;
	case DRM_IOCTL_MODE_GETRESOURCES: {
		struct drm_mode_card_res *res = arg;
		uint32_t crtc = CRTC_ID, enc = ENCODER_ID, conn = CONNECTOR_ID;
		COPY_OUT(res->crtc_id_ptr, res->count_crtcs, 1, &crtc);
		COPY_OUT(res->encoder_id_ptr, res->count_encoders, 1, &enc);
		COPY_OUT(res->connector_id_ptr, res->count_connectors, 1, &conn);
		res->count_fbs = 0;
		res->min_width = 1, res->max_width = 8192, res->min_height = 1, res->max_height = 8192;
		break;
	}
	case DRM_IOCTL_MODE_GETPLANERESOURCES: {
		struct drm_mode_get_plane_res *p = arg;
		uint32_t id = PLANE_ID;
		COPY_OUT(p->plane_id_ptr, p->count_planes, 1, &id);
		break;
	}
	case DRM_IOCTL_MODE_GETPLANE: {
		struct drm_mode_get_plane *p = arg;
		if (p->plane_id != PLANE_ID) {
			r = fail(ENOENT);
			break;
		}
		p->crtc_id = crtc_active ? CRTC_ID : 0, p->fb_id = crtc_fb, p->possible_crtcs = 1, p->gamma_size = 0;
		COPY_OUT(p->format_type_ptr, p->count_format_types, plane_format_count(), formats);
		break;
	}
	case DRM_IOCTL_MODE_GETCRTC: {
		struct drm_mode_crtc *c = arg;
		if (c->crtc_id != CRTC_ID) {
			r = fail(ENOENT);
			break;
		}
		c->fb_id = crtc_fb, c->x = c->y = 0, c->gamma_size = 0;
		c->mode_valid = crtc_active, c->mode = crtc_mode;
		break;
	}
	case DRM_IOCTL_MODE_SETCRTC: {
		struct drm_mode_crtc *c = arg;
		if (c->crtc_id != CRTC_ID) {
			r = fail(ENOENT);
			break;
		}
		if (!c->fb_id) {
			crtc_active = 0, crtc_fb = 0;
			break;
		}
		struct fb *f = fb_get(c->fb_id);
		if (!f) {
			r = fail(ENOENT);
			break;
		}
		crtc_active = 1;
		if (c->mode_valid) {
			crtc_mode = c->mode;
			if (c->mode.hdisplay == mode_w && c->mode.vdisplay == mode_h) link_bad = 0;
		}
		r = present(f, 0, 0, 0, -1);
		if (!r) wait_flip();
		break;
	}
	case DRM_IOCTL_MODE_PAGE_FLIP: {
		struct drm_mode_crtc_page_flip *p = arg;
		struct fb *f = fb_get(p->fb_id);
		if (p->crtc_id != CRTC_ID || !f)
			r = fail(ENOENT);
		else if (flip.busy && flip.event)
			r = fail(EBUSY);
		else
			r = present(f, shim_event_file(fd), p->flags & DRM_MODE_PAGE_FLIP_EVENT, p->user_data, -1);
		break;
	}
	case DRM_IOCTL_MODE_GETENCODER: {
		struct drm_mode_get_encoder *e = arg;
		if (e->encoder_id != ENCODER_ID) {
			r = fail(ENOENT);
			break;
		}
		e->encoder_type = DRM_MODE_ENCODER_VIRTUAL, e->crtc_id = crtc_active ? CRTC_ID : 0, e->possible_crtcs = 1, e->possible_clones = 0;
		break;
	}
	case DRM_IOCTL_MODE_GETCONNECTOR: {
		struct drm_mode_get_connector *c = arg;
		if (c->connector_id != CONNECTOR_ID) {
			r = fail(ENOENT);
			break;
		}
		struct drm_mode_modeinfo m;
		make_mode(&m);
		uint32_t enc = ENCODER_ID;
		struct drm_mode_obj_get_properties gp = {c->props_ptr, c->prop_values_ptr, c->count_props, CONNECTOR_ID, DRM_MODE_OBJECT_CONNECTOR};
		get_props(&gp);
		c->count_props = gp.count_props;
		COPY_OUT(c->modes_ptr, c->count_modes, 1, &m);
		COPY_OUT(c->encoders_ptr, c->count_encoders, 1, &enc);
		c->encoder_id = crtc_active ? ENCODER_ID : 0;
		c->connector_type = DRM_MODE_CONNECTOR_VIRTUAL, c->connector_type_id = 1;
		unplug_seen |= unplugged;
		c->connection = unplugged ? 2 : 1,c->mm_width = mode_w * 254 / 960, c->mm_height = mode_h * 254 / 960, c->subpixel = SUBPIXEL_NONE;
		break;
	}
	case DRM_IOCTL_MODE_OBJ_GETPROPERTIES:
		r = get_props(arg);
		break;
	case DRM_IOCTL_MODE_GETPROPERTY:
		r = get_property(arg);
		break;
	case DRM_IOCTL_MODE_GETPROPBLOB:
		r = get_blob(arg);
		break;
	case DRM_IOCTL_MODE_SETPROPERTY: {
		struct drm_mode_connector_set_property *s = arg;
		if (s->prop_id == PROP_DPMS) dpms = s->value;
		break;
	}
	case DRM_IOCTL_MODE_OBJ_SETPROPERTY: {
		struct drm_mode_obj_set_property *s = arg;
		if (s->prop_id == PROP_DPMS) dpms = s->value;
		break;
	}
	case DRM_IOCTL_MODE_CREATE_DUMB: {
		struct drm_mode_create_dumb *d = arg;
		if (!d->width || !d->height || d->bpp != 32) {
			r = fail(EINVAL);
			break;
		}
		AHardwareBuffer *ahb = NULL;
		int dfd = alloc_ahb(d->width, d->height, &d->pitch, &ahb);
		if (dfd < 0) {
			d->pitch = (d->width * 4 + 255) & ~255u;
			dfd = alloc_dmabuf(((uint64_t)d->pitch * d->height + 4095) & ~4095ull);
		}
		d->size = ((uint64_t)d->pitch * d->height + 4095) & ~4095ull;
		struct bo *b = dfd >= 0 ? bo_new(dfd, ahb) : NULL;
		if (!b)
			r = fail(ENOMEM);
		else
			d->handle = b->handle;
		break;
	}
	case DRM_IOCTL_MODE_MAP_DUMB: {
		struct drm_mode_map_dumb *m = arg;
		if (!bo_get(m->handle))
			r = fail(ENOENT);
		else
			m->offset = (uint64_t)m->handle << 12;
		break;
	}
	case DRM_IOCTL_MODE_DESTROY_DUMB:
	case DRM_IOCTL_GEM_CLOSE: {
		struct bo *b = bo_get(*(uint32_t *)arg);
		if (!b) {
			r = fail(ENOENT);
			break;
		}
		if (--b->refs) break;
		ino_t ino = b->ino;
		close(b->fd);
		if (b->ahb) ahb_api.release(b->ahb);
		memset(b, 0, sizeof(*b));
		dmb_bo_gone(ino);
		break;
	}
	case DRM_IOCTL_PRIME_HANDLE_TO_FD: {
		struct drm_prime_handle *p = arg;
		struct bo *b = bo_get(p->handle);
		if (!b)
			r = fail(ENOENT);
		else
			p->fd = fcntl(b->fd, (p->flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
		break;
	}
	case DRM_IOCTL_PRIME_FD_TO_HANDLE: {
		struct drm_prime_handle *p = arg;
		struct stat st;
		struct bo *b = NULL;
		if (real.fstat(p->fd, &st)) {
			r = fail(EBADF);
			break;
		}
		for (int i = 0; i < 256 && !b; i++)
			if (bos[i].handle && same_file(p->fd, bos[i].fd)) b = &bos[i];
		if (b)
			b->refs++;
		else
			b = bo_new(fcntl(p->fd, F_DUPFD_CLOEXEC, 0), NULL);
		if (!b)
			r = fail(ENOMEM);
		else
			p->handle = b->handle;
		break;
	}
	case DRM_IOCTL_MODE_ADDFB:
	case DRM_IOCTL_MODE_ADDFB2: {
		uint32_t w, h, pitch, format, handle;
		if (req == DRM_IOCTL_MODE_ADDFB) {
			struct drm_mode_fb_cmd *c = arg;
			w = c->width, h = c->height, pitch = c->pitch, handle = c->handle;
			format = c->bpp == 32 && c->depth == 32 ? DRM_FMT_ARGB8888 : DRM_FMT_XRGB8888;
		} else {
			struct drm_mode_fb_cmd2 *c = arg;
			w = c->width, h = c->height, pitch = c->pitches[0], handle = c->handles[0], format = c->pixel_format;
			if (c->offsets[0] || ((c->flags & DRM_MODE_FB_MODIFIERS) && c->modifier[0])) {
				r = fail(EINVAL);
				break;
			}
		}
		struct bo *b = bo_get(handle);
		struct fb *f = NULL;
		int known = 0;
		for (int i = 0; i < 4; i++) known |= formats[i] == format;
		for (int i = 0; i < 256 && !f; i++)
			if (!fbs[i].id) f = &fbs[i];
		if (!b || !known || pitch % 4 || (uint64_t)pitch * h > b->size || !f) {
			r = fail(EINVAL);
			break;
		}
		uint32_t d = dmb_ref(b, w, h, pitch, format);
		if (!d) {
			r = fail(EINVAL);
			break;
		}
		*f = (struct fb){next_fb++, w, h, pitch, format, handle, d};
		if (req == DRM_IOCTL_MODE_ADDFB)
			((struct drm_mode_fb_cmd *)arg)->fb_id = f->id;
		else
			((struct drm_mode_fb_cmd2 *)arg)->fb_id = f->id;
		break;
	}
	case DRM_IOCTL_MODE_RMFB:
	case DRM_IOCTL_MODE_CLOSEFB: {
		struct fb *f = fb_get(*(uint32_t *)arg);
		if (!f) {
			r = fail(ENOENT);
			break;
		}
		dmb_unref(f->dmb);
		if (crtc_fb == f->id) crtc_fb = 0;
		memset(f, 0, sizeof(*f));
		break;
	}
	case DRM_IOCTL_MODE_ATOMIC:
		r = atomic ? atomic_commit(fd, arg) : fail(EINVAL);
		break;
	case DRM_IOCTL_MODE_CREATEPROPBLOB: {
		struct drm_mode_create_blob *c = arg;
		int i = 0;
		while (i < 32 && blobs[i].id) i++;
		void *data = i < 32 && c->length ? malloc(c->length) : NULL;
		if (!data) {
			r = fail(i < 32 ? EINVAL : ENOMEM);
			break;
		}
		memcpy(data, (void *)(uintptr_t)c->data, c->length);
		blobs[i].id = c->blob_id = next_blob++, blobs[i].len = c->length, blobs[i].data = data;
		break;
	}
	case DRM_IOCTL_MODE_DESTROYPROPBLOB: {
		uint32_t id = ((struct drm_mode_destroy_blob *)arg)->blob_id;
		r = fail(ENOENT);
		for (int i = 0; i < 32; i++)
			if (blobs[i].id && blobs[i].id == id) {
				free(blobs[i].data);
				memset(&blobs[i], 0, sizeof(blobs[i]));
				r = 0;
			}
		break;
	}
	case DRM_IOCTL_MODE_GETFB:
	case DRM_IOCTL_MODE_GETFB2:
	case DRM_IOCTL_CRTC_GET_SEQUENCE:
	case DRM_IOCTL_CRTC_QUEUE_SEQUENCE:
	case DRM_IOCTL_MODE_CREATE_LEASE:
		r = fail(EOPNOTSUPP);
		break;
	case DRM_IOCTL_MODE_GETGAMMA:
	case DRM_IOCTL_MODE_SETGAMMA:
		r = fail(EINVAL);
		break;
	case DRM_IOCTL_WAIT_VBLANK: {
		union drm_wait_vblank *v = arg;
		struct timespec t;
		clock_gettime(CLOCK_MONOTONIC, &t);
		v->reply.sequence = seq, v->reply.tval_sec = t.tv_sec, v->reply.tval_usec = t.tv_nsec / 1000;
		break;
	}
	default:
		shim_log("unhandled DRM ioctl 0x%lx", req);
		r = fail(EINVAL);
	}
	pthread_mutex_unlock(&lock);
	return r;
}

void *kms_mmap(void *addr, size_t len, int prot, int flags, off64_t off)
{
	pthread_mutex_lock(&lock);
	struct bo *b = bo_get((uint32_t)(off >> 12));
	int fd = b ? b->fd : -1;
	pthread_mutex_unlock(&lock);
	if (fd < 0) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	return real.mmap64(addr, len, prot, flags, fd, 0);
}
