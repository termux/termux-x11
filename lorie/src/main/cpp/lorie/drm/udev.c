/*
 * Emulates the kernel's device model and uevents at the level of libudev, whose symbols it replaces: netlink and
 * the udev database are not available to apps, so there is nothing for the real library to read.
 *
 * Differences from the real thing:
 * - a static list of devices: the platform parent, card0 (no render node) and the four input devices;
 * - enumeration matches only subsystem and sysname, other matches and monitor filters are ignored;
 * - the only event is "change" on card0, delivered through an eventfd, several may merge into one;
 * - no hwdb, devlinks or writable sysattrs.
 *
 * Concessions: only the functions and properties that compositors, libinput and seat code ask for.
 */

#include "shim.h"
#include <fnmatch.h>
#include <stdarg.h>
#include <sys/eventfd.h>

struct kv {
	const char *k, *v;
};

struct desc {
	const char *syspath, *sysname, *subsystem, *devtype, *devnode;
	dev_t devnum;
	int parent;
	struct kv props[10], attrs[3];
};

static const struct desc descs[] = {
	{"/sys/devices/platform/lorie", "lorie", "platform", NULL, NULL, 0, -1,
	 {{"DRIVER", "lorie"}, {"OF_NAME", "lorie"}, {"OF_FULLNAME", "/lorie"}, {"OF_COMPATIBLE_0", "termux,lorie"}, {"OF_COMPATIBLE_N", "1"}}},
	{"/sys/devices/platform/lorie/drm/card0", "card0", "drm", "drm_minor", "/dev/dri/card0", makedev(226, 0), 0,
	 {{"DEVNAME", "/dev/dri/card0"}, {"DEVTYPE", "drm_minor"}, {"MAJOR", "226"}, {"MINOR", "0"}, {"TAGS", ":seat:master-of-seat:"}}},
	{"/sys/devices/virtual/input/input0", "input0", "input", NULL, NULL, 0, -1,
	 {{"NAME", "\"lorie keyboard\""}, {"PRODUCT", "6/1209/1000/1"}, {"ID_INPUT", "1"}, {"ID_INPUT_KEY", "1"}, {"ID_INPUT_KEYBOARD", "1"}},
	 {{"name", "lorie keyboard"}}},
	{"/sys/devices/virtual/input/input0/event0", "event0", "input", NULL, "/dev/input/event0", makedev(13, 64), 2,
	 {{"DEVNAME", "/dev/input/event0"}, {"MAJOR", "13"}, {"MINOR", "64"}, {"ID_INPUT", "1"}, {"ID_INPUT_KEY", "1"}, {"ID_INPUT_KEYBOARD", "1"}, {"TAGS", ":seat:"}}},
	{"/sys/devices/virtual/input/input1", "input1", "input", NULL, NULL, 0, -1,
	 {{"NAME", "\"lorie pointer\""}, {"PRODUCT", "6/1209/1001/1"}, {"ID_INPUT", "1"}, {"ID_INPUT_MOUSE", "1"}}, {{"name", "lorie pointer"}}},
	{"/sys/devices/virtual/input/input1/event1", "event1", "input", NULL, "/dev/input/event1", makedev(13, 65), 4,
	 {{"DEVNAME", "/dev/input/event1"}, {"MAJOR", "13"}, {"MINOR", "65"}, {"ID_INPUT", "1"}, {"ID_INPUT_MOUSE", "1"}, {"TAGS", ":seat:"}}},
	{"/sys/devices/virtual/input/input2", "input2", "input", NULL, NULL, 0, -1,
	 {{"NAME", "\"lorie touchscreen\""}, {"PRODUCT", "6/1209/1002/1"}, {"ID_INPUT", "1"}, {"ID_INPUT_TOUCHSCREEN", "1"}},
	 {{"name", "lorie touchscreen"}}},
	{"/sys/devices/virtual/input/input2/event2", "event2", "input", NULL, "/dev/input/event2", makedev(13, 66), 6,
	 {{"DEVNAME", "/dev/input/event2"}, {"MAJOR", "13"}, {"MINOR", "66"}, {"ID_INPUT", "1"}, {"ID_INPUT_TOUCHSCREEN", "1"}, {"TAGS", ":seat:"}}},
	{"/sys/devices/virtual/input/input3", "input3", "input", NULL, NULL, 0, -1,
	 {{"NAME", "\"lorie tablet\""}, {"PRODUCT", "6/1209/1003/1"}, {"ID_INPUT", "1"}, {"ID_INPUT_MOUSE", "1"}}, {{"name", "lorie tablet"}}},
	{"/sys/devices/virtual/input/input3/event3", "event3", "input", NULL, "/dev/input/event3", makedev(13, 67), 8,
	 {{"DEVNAME", "/dev/input/event3"}, {"MAJOR", "13"}, {"MINOR", "67"}, {"ID_INPUT", "1"}, {"ID_INPUT_MOUSE", "1"}, {"TAGS", ":seat:"}}},
};
enum { NDESC = sizeof(descs) / sizeof(descs[0]) };

struct udev_list_entry {
	struct udev_list_entry *next;
	char *name, *value;
};

struct list {
	struct udev_list_entry *head, **tail;
};

static void list_add(struct list *l, const char *name, const char *value)
{
	struct udev_list_entry *e = calloc(1, sizeof(*e));
	e->name = strdup(name);
	e->value = value ? strdup(value) : NULL;
	if (!l->tail) l->tail = &l->head;
	*l->tail = e;
	l->tail = &e->next;
}

static void list_free(struct list *l)
{
	for (struct udev_list_entry *e = l->head, *n; e; e = n) {
		n = e->next;
		free(e->name);
		free(e->value);
		free(e);
	}
	l->head = NULL, l->tail = NULL;
}

struct udev {
	int refs;
	void *userdata;
};

struct udev_device {
	int refs;
	struct udev *udev;
	const struct desc *d;
	struct udev_device *parent;
	struct list props, attrs;
	const char *action;
};

struct udev_enumerate {
	int refs;
	struct udev *udev;
	const char *subsystems[8], *sysnames[8];
	int nsub, nname;
	struct list devices;
};

struct udev_monitor {
	int refs;
	struct udev *udev;
	int fd;
	struct udev_monitor *next;
};

static struct udev_monitor *monitors;
static pthread_mutex_t monitors_lock = PTHREAD_MUTEX_INITIALIZER;

struct udev *udev_new(void) { struct udev *u = calloc(1, sizeof(*u)); u->refs = 1; return u; }
struct udev *udev_ref(struct udev *u) { if (u) u->refs++; return u; }
struct udev *udev_unref(struct udev *u)
{
	if (u && !--u->refs) free(u);
	return NULL;
}
void udev_set_log_fn(struct udev *u, void (*fn)(struct udev *, int, const char *, int, const char *, const char *, va_list)) {}
void udev_set_log_priority(struct udev *u, int p) {}
int udev_get_log_priority(struct udev *u) { return 0; }
void *udev_get_userdata(struct udev *u) { return u->userdata; }
void udev_set_userdata(struct udev *u, void *d) { u->userdata = d; }

struct udev_list_entry *udev_list_entry_get_next(struct udev_list_entry *e) { return e ? e->next : NULL; }
const char *udev_list_entry_get_name(struct udev_list_entry *e) { return e ? e->name : NULL; }
const char *udev_list_entry_get_value(struct udev_list_entry *e) { return e ? e->value : NULL; }
struct udev_list_entry *udev_list_entry_get_by_name(struct udev_list_entry *e, const char *name)
{
	for (; e; e = e->next)
		if (!strcmp(e->name, name)) return e;
	return NULL;
}

static struct udev_device *dev_new(struct udev *u, const struct desc *d)
{
	if (!d) return NULL;
	struct udev_device *dev = calloc(1, sizeof(*dev));
	dev->refs = 1, dev->udev = u, dev->d = d;
	return dev;
}

struct udev_device *udev_device_ref(struct udev_device *d) { if (d) d->refs++; return d; }
struct udev_device *udev_device_unref(struct udev_device *d)
{
	if (!d || --d->refs) return NULL;
	if (d->parent) udev_device_unref(d->parent);
	list_free(&d->props);
	list_free(&d->attrs);
	free(d);
	return NULL;
}

static const struct desc *find(int (*match)(const struct desc *, const void *), const void *arg)
{
	for (int i = 0; i < NDESC; i++)
		if (match(&descs[i], arg)) return &descs[i];
	return NULL;
}

static int by_syspath(const struct desc *d, const void *a) { return !strcmp(d->syspath, a); }
static int by_devnum(const struct desc *d, const void *a) { return d->devnode && d->devnum == *(const dev_t *)a; }

struct udev_device *udev_device_new_from_syspath(struct udev *u, const char *p) { return dev_new(u, p ? find(by_syspath, p) : NULL); }
struct udev_device *udev_device_new_from_devnum(struct udev *u, char type, dev_t n) { return type == 'c' ? dev_new(u, find(by_devnum, &n)) : NULL; }
struct udev_device *udev_device_new_from_subsystem_sysname(struct udev *u, const char *s, const char *n)
{
	for (int i = 0; s && n && i < NDESC; i++)
		if (!strcmp(descs[i].subsystem, s) && !strcmp(descs[i].sysname, n)) return dev_new(u, &descs[i]);
	return NULL;
}
struct udev_device *udev_device_new_from_device_id(struct udev *u, const char *id)
{
	unsigned ma, mi;
	if (id && sscanf(id, "c%u:%u", &ma, &mi) == 2) return udev_device_new_from_devnum(u, 'c', makedev(ma, mi));
	return NULL;
}
struct udev_device *udev_device_new_from_environment(struct udev *u) { return NULL; }
struct udev_device *udev_device_new_from_uevent(struct udev *u, char *b, size_t l) { return NULL; }

struct udev *udev_device_get_udev(struct udev_device *d) { return d->udev; }
const char *udev_device_get_syspath(struct udev_device *d) { return d->d->syspath; }
const char *udev_device_get_sysname(struct udev_device *d) { return d->d->sysname; }
const char *udev_device_get_sysnum(struct udev_device *d)
{
	const char *s = d->d->sysname + strlen(d->d->sysname);
	while (s > d->d->sysname && s[-1] >= '0' && s[-1] <= '9') s--;
	return *s ? s : NULL;
}
const char *udev_device_get_devpath(struct udev_device *d) { return d->d->syspath + 4; }
const char *udev_device_get_devnode(struct udev_device *d) { return d->d->devnode; }
dev_t udev_device_get_devnum(struct udev_device *d) { return d->d->devnum; }
const char *udev_device_get_devtype(struct udev_device *d) { return d->d->devtype; }
const char *udev_device_get_subsystem(struct udev_device *d) { return d->d->subsystem; }
const char *udev_device_get_driver(struct udev_device *d) { return d->d->parent < 0 && !strcmp(d->d->subsystem, "platform") ? "lorie" : NULL; }
const char *udev_device_get_action(struct udev_device *d) { return d->action; }
unsigned long long udev_device_get_seqnum(struct udev_device *d) { return 0; }
unsigned long long udev_device_get_usec_since_initialized(struct udev_device *d) { return 1000000; }
int udev_device_get_is_initialized(struct udev_device *d) { return 1; }

struct udev_device *udev_device_get_parent(struct udev_device *d)
{
	if (!d->parent && d->d->parent >= 0) d->parent = dev_new(d->udev, &descs[d->d->parent]);
	return d->parent;
}

struct udev_device *udev_device_get_parent_with_subsystem_devtype(struct udev_device *d, const char *s, const char *t)
{
	for (struct udev_device *p = udev_device_get_parent(d); p; p = udev_device_get_parent(p))
		if (!strcmp(p->d->subsystem, s) && (!t || (p->d->devtype && !strcmp(p->d->devtype, t)))) return p;
	return NULL;
}

const char *udev_device_get_property_value(struct udev_device *d, const char *k)
{
	if (!k) return NULL;
	if (!strcmp(k, "SUBSYSTEM")) return d->d->subsystem;
	if (!strcmp(k, "DEVPATH")) return udev_device_get_devpath(d);
	if (!strcmp(k, "HOTPLUG")) return d->action ? "1" : NULL;
	for (int i = 0; i < 10 && d->d->props[i].k; i++)
		if (!strcmp(d->d->props[i].k, k)) return d->d->props[i].v;
	return NULL;
}

const char *udev_device_get_sysattr_value(struct udev_device *d, const char *k)
{
	for (int i = 0; k && i < 3 && d->d->attrs[i].k; i++)
		if (!strcmp(d->d->attrs[i].k, k)) return d->d->attrs[i].v;
	return NULL;
}

int udev_device_set_sysattr_value(struct udev_device *d, const char *k, const char *v) { return -EACCES; }

struct udev_list_entry *udev_device_get_properties_list_entry(struct udev_device *d)
{
	if (!d->props.head) {
		list_add(&d->props, "DEVPATH", udev_device_get_devpath(d));
		list_add(&d->props, "SUBSYSTEM", d->d->subsystem);
		for (int i = 0; i < 10 && d->d->props[i].k; i++) list_add(&d->props, d->d->props[i].k, d->d->props[i].v);
		if (d->action) list_add(&d->props, "HOTPLUG", "1");
	}
	return d->props.head;
}

struct udev_list_entry *udev_device_get_sysattr_list_entry(struct udev_device *d)
{
	if (!d->attrs.head)
		for (int i = 0; i < 3 && d->d->attrs[i].k; i++) list_add(&d->attrs, d->d->attrs[i].k, NULL);
	return d->attrs.head;
}

struct udev_list_entry *udev_device_get_devlinks_list_entry(struct udev_device *d) { return NULL; }
struct udev_list_entry *udev_device_get_tags_list_entry(struct udev_device *d) { return NULL; }
struct udev_list_entry *udev_device_get_current_tags_list_entry(struct udev_device *d) { return NULL; }
int udev_device_has_tag(struct udev_device *d, const char *t)
{
	const char *tags = udev_device_get_property_value(d, "TAGS");
	char b[64];
	snprintf(b, sizeof(b), ":%s:", t);
	return tags && strstr(tags, b);
}
int udev_device_has_current_tag(struct udev_device *d, const char *t) { return udev_device_has_tag(d, t); }

struct udev_enumerate *udev_enumerate_new(struct udev *u)
{
	struct udev_enumerate *e = calloc(1, sizeof(*e));
	e->refs = 1, e->udev = u;
	return e;
}
struct udev_enumerate *udev_enumerate_ref(struct udev_enumerate *e) { if (e) e->refs++; return e; }
struct udev_enumerate *udev_enumerate_unref(struct udev_enumerate *e)
{
	if (e && !--e->refs) {
		list_free(&e->devices);
		free(e);
	}
	return NULL;
}
struct udev *udev_enumerate_get_udev(struct udev_enumerate *e) { return e->udev; }
int udev_enumerate_add_match_subsystem(struct udev_enumerate *e, const char *s)
{
	if (e->nsub < 8) e->subsystems[e->nsub++] = s;
	return 0;
}
int udev_enumerate_add_match_sysname(struct udev_enumerate *e, const char *s)
{
	if (e->nname < 8) e->sysnames[e->nname++] = s;
	return 0;
}
int udev_enumerate_add_nomatch_subsystem(struct udev_enumerate *e, const char *s) { return 0; }
int udev_enumerate_add_match_sysattr(struct udev_enumerate *e, const char *a, const char *v) { return 0; }
int udev_enumerate_add_nomatch_sysattr(struct udev_enumerate *e, const char *a, const char *v) { return 0; }
int udev_enumerate_add_match_property(struct udev_enumerate *e, const char *p, const char *v) { return 0; }
int udev_enumerate_add_match_tag(struct udev_enumerate *e, const char *t) { return 0; }
int udev_enumerate_add_match_parent(struct udev_enumerate *e, struct udev_device *p) { return 0; }
int udev_enumerate_add_match_is_initialized(struct udev_enumerate *e) { return 0; }
int udev_enumerate_add_syspath(struct udev_enumerate *e, const char *p) { list_add(&e->devices, p, NULL); return 0; }
int udev_enumerate_scan_subsystems(struct udev_enumerate *e) { return 0; }

int udev_enumerate_scan_devices(struct udev_enumerate *e)
{
	for (int i = 0; i < NDESC; i++) {
		int ok = !e->nsub, okn = !e->nname;
		for (int k = 0; k < e->nsub; k++) ok |= !strcmp(e->subsystems[k], descs[i].subsystem);
		for (int k = 0; k < e->nname; k++) okn |= !fnmatch(e->sysnames[k], descs[i].sysname, 0);
		if (ok && okn) list_add(&e->devices, descs[i].syspath, NULL);
	}
	return 0;
}

struct udev_list_entry *udev_enumerate_get_list_entry(struct udev_enumerate *e) { return e->devices.head; }

struct udev_monitor *udev_monitor_new_from_netlink(struct udev *u, const char *name)
{
	struct udev_monitor *m = calloc(1, sizeof(*m));
	m->refs = 1, m->udev = u, m->fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	pthread_mutex_lock(&monitors_lock);
	m->next = monitors, monitors = m;
	pthread_mutex_unlock(&monitors_lock);
	return m;
}
struct udev_monitor *udev_monitor_ref(struct udev_monitor *m) { if (m) m->refs++; return m; }
struct udev_monitor *udev_monitor_unref(struct udev_monitor *m)
{
	if (m && !--m->refs) {
		pthread_mutex_lock(&monitors_lock);
		for (struct udev_monitor **p = &monitors; *p; p = &(*p)->next)
			if (*p == m) { *p = m->next; break; }
		pthread_mutex_unlock(&monitors_lock);
		close(m->fd);
		free(m);
	}
	return NULL;
}
struct udev *udev_monitor_get_udev(struct udev_monitor *m) { return m->udev; }
int udev_monitor_enable_receiving(struct udev_monitor *m) { return 0; }
int udev_monitor_set_receive_buffer_size(struct udev_monitor *m, int s) { return 0; }
int udev_monitor_get_fd(struct udev_monitor *m) { return m->fd; }
int udev_monitor_filter_update(struct udev_monitor *m) { return 0; }
int udev_monitor_filter_remove(struct udev_monitor *m) { return 0; }
int udev_monitor_filter_add_match_subsystem_devtype(struct udev_monitor *m, const char *s, const char *t) { return 0; }
int udev_monitor_filter_add_match_tag(struct udev_monitor *m, const char *t) { return 0; }
struct udev_device *udev_monitor_receive_device(struct udev_monitor *m)
{
	uint64_t n;
	if (read(m->fd, &n, sizeof(n)) != sizeof(n)) {
		errno = EAGAIN;
		return NULL;
	}
	struct udev_device *d = udev_device_new_from_subsystem_sysname(m->udev, "drm", "card0");
	if (d) d->action = "change";
	return d;
}

void udev_hotplug(void)
{
	pthread_mutex_lock(&monitors_lock);
	for (struct udev_monitor *m = monitors; m; m = m->next)
		eventfd_write(m->fd, 1);
	pthread_mutex_unlock(&monitors_lock);
}

struct udev_hwdb *udev_hwdb_new(struct udev *u) { return NULL; }
struct udev_hwdb *udev_hwdb_ref(struct udev_hwdb *h) { return h; }
struct udev_hwdb *udev_hwdb_unref(struct udev_hwdb *h) { return NULL; }
struct udev_list_entry *udev_hwdb_get_properties_list_entry(struct udev_hwdb *h, const char *m, unsigned f) { return NULL; }
