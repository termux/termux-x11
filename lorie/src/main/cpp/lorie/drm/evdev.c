/*
 * Emulates the input subsystem's evdev interface: a keyboard, a relative pointer, a 10-slot touchscreen and an
 * absolute tablet, fed by the activity input forwarded by the daemon.
 *
 * Differences from the kernel:
 * - a device is a pipe: events that do not fit are lost without SYN_DROPPED, writing (LEDs) is not possible;
 * - only the ioctls libinput and compositors need; GRAB and REVOKE succeed and do nothing;
 * - the clock chosen with SCLOCKID applies to every open file of the device;
 * - no force feedback, no uinput, no autorepeat of its own: repeats are what Android sends.
 *
 * Concessions: the device set is fixed and never hotplugged, absolute axes span 0..DRMD_ABS_MAX instead of pixels.
 */

#include "shim.h"
#include <linux/input.h>
#include <sys/ioctl.h>
#include <time.h>
#include "protocol.h"

enum { MAX_SLOTS = 10, MT_FIRST = ABS_MT_TOUCH_MAJOR, MT_COUNT = ABS_MT_TOOL_Y - ABS_MT_TOUCH_MAJOR + 1, PENDING = 64 };
#define NR(req) _IOC_NR(req)

static const char *const names[DRMD_INPUT_COUNT] = {"lorie keyboard", "lorie pointer", "lorie touchscreen", "lorie tablet"};

static struct device {
	uint8_t keys[KEY_CNT / 8];
	int32_t abs[ABS_CNT], slot, mt[MAX_SLOTS][MT_COUNT];
	struct input_event pending[PENDING];
	int n;
	clockid_t clock;
} devices[DRMD_INPUT_COUNT];
static pthread_mutex_t input_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t input_once = PTHREAD_ONCE_INIT;

static void input_init(void)
{
	for (int d = 0; d < DRMD_INPUT_COUNT; d++)
		for (int s = 0; s < MAX_SLOTS; s++) devices[d].mt[s][ABS_MT_TRACKING_ID - MT_FIRST] = -1;
}

/* Events of a device are kept until its SYN_REPORT, so readers never see half a frame */
void evdev_input(uint32_t index, uint16_t type, uint16_t code, int32_t value)
{
	if (index >= DRMD_INPUT_COUNT) return;
	pthread_once(&input_once, input_init);
	pthread_mutex_lock(&input_lock);
	struct device *d = &devices[index];
	struct timespec now;
	clock_gettime(d->clock, &now);
	struct timeval t = {now.tv_sec, now.tv_nsec / 1000};
	if (type == EV_KEY && code < KEY_CNT) {
		if (value)
			d->keys[code / 8] |= 1 << (code % 8);
		else
			d->keys[code / 8] &= ~(1 << (code % 8));
	} else if (type == EV_ABS && code < ABS_CNT) {
		d->abs[code] = value;
		if (code == ABS_MT_SLOT)
			d->slot = value;
		else if (code >= MT_FIRST && code < MT_FIRST + MT_COUNT && d->slot >= 0 && d->slot < MAX_SLOTS)
			d->mt[d->slot][code - MT_FIRST] = value;
	}
	d->pending[d->n++] = (struct input_event){.time = t, .type = type, .code = code, .value = value};
	if (type == EV_SYN || d->n == PENDING) {
		shim_input_write(index, d->pending, d->n * sizeof(d->pending[0]));
		d->n = 0;
	}
	pthread_mutex_unlock(&input_lock);
}

static void set_bit(void *buf, size_t len, unsigned bit)
{
	if (bit / 8 < len) ((uint8_t *)buf)[bit / 8] |= 1 << (bit % 8);
}

static void set_bits(void *buf, size_t len, const unsigned *bits, size_t n)
{
	for (size_t i = 0; i < n; i++) set_bit(buf, len, bits[i]);
}

#define SET_BITS(...)                                                                    \
	do {                                                                                 \
		static const unsigned b[] = {__VA_ARGS__};                                       \
		set_bits(buf, len, b, sizeof(b) / sizeof(b[0]));                                 \
	} while (0)

static int fill_bits(int index, unsigned type, void *buf, size_t len)
{
	memset(buf, 0, len);
	switch (type) {
	case 0:
		SET_BITS(EV_SYN, EV_KEY);
		if (index == DRMD_INPUT_KEYBOARD) SET_BITS(EV_REP);
		if (index == DRMD_INPUT_POINTER || index == DRMD_INPUT_TABLET) SET_BITS(EV_REL);
		if (index == DRMD_INPUT_TOUCHSCREEN || index == DRMD_INPUT_TABLET) SET_BITS(EV_ABS);
		break;
	case EV_KEY:
		if (index == DRMD_INPUT_KEYBOARD)
			for (unsigned k = KEY_ESC; k <= KEY_MICMUTE; k++) set_bit(buf, len, k);
		else if (index == DRMD_INPUT_POINTER)
			for (unsigned k = BTN_LEFT; k <= BTN_TASK; k++) set_bit(buf, len, k);
		else if (index == DRMD_INPUT_TABLET)
			SET_BITS(BTN_LEFT, BTN_RIGHT, BTN_MIDDLE);
		else
			SET_BITS(BTN_TOUCH);
		break;
	case EV_ABS:
		if (index == DRMD_INPUT_TOUCHSCREEN) SET_BITS(ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TRACKING_ID);
		if (index == DRMD_INPUT_TABLET) SET_BITS(ABS_X, ABS_Y);
		break;
	case EV_REL:
		if (index == DRMD_INPUT_POINTER) SET_BITS(REL_X, REL_Y);
		if (index == DRMD_INPUT_POINTER || index == DRMD_INPUT_TABLET) SET_BITS(REL_WHEEL, REL_HWHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES);
		break;
	}
	return len;
}

static int out_str(void *buf, size_t len, const char *s)
{
	size_t n = strlen(s) + 1;
	if (n > len) n = len;
	memcpy(buf, s, n);
	return n;
}

int evdev_ioctl(int index, unsigned long req, void *arg)
{
	size_t len = _IOC_SIZE(req);
	unsigned nr = _IOC_NR(req);
	if (_IOC_TYPE(req) != 'E' || index < 0 || index >= DRMD_INPUT_COUNT) {
		errno = ENOTTY;
		return -1;
	}
	pthread_once(&input_once, input_init);
	struct device *d = &devices[index];
	if (_IOC_DIR(req) == _IOC_READ && nr >= NR(EVIOCGBIT(0, 0)) && nr < NR(EVIOCGBIT(EV_CNT, 0)))
		return fill_bits(index, nr - NR(EVIOCGBIT(0, 0)), arg, len);
	switch (nr) {
	case NR(EVIOCGVERSION):
		*(int *)arg = EV_VERSION;
		return 0;
	case NR(EVIOCGID): {
		struct input_id *id = arg;
		*id = (struct input_id){BUS_VIRTUAL, 0x1209, (uint16_t)(0x1000 + index), 1};
		return 0;
	}
	case NR(EVIOCGREP):
		if (_IOC_DIR(req) == _IOC_READ) ((unsigned *)arg)[0] = 600, ((unsigned *)arg)[1] = 25;
		return 0;
	case NR(EVIOCGNAME(0)):
		return out_str(arg, len, names[index]);
	case NR(EVIOCGPHYS(0)):
		return out_str(arg, len, "lorie");
	case NR(EVIOCGUNIQ(0)):
		errno = ENOENT;
		return -1;
	case NR(EVIOCGPROP(0)):
		memset(arg, 0, len);
		if (index == DRMD_INPUT_TOUCHSCREEN) set_bit(arg, len, INPUT_PROP_DIRECT);
		return len;
	case NR(EVIOCGMTSLOTS(0)): {
		uint32_t code = *(uint32_t *)arg;
		int32_t *v = (int32_t *)arg + 1;
		pthread_mutex_lock(&input_lock);
		for (size_t i = 0; i < len / sizeof(int32_t) - 1; i++)
			v[i] = i >= MAX_SLOTS || code < MT_FIRST || code >= MT_FIRST + MT_COUNT ? (code == ABS_MT_TRACKING_ID ? -1 : 0) : d->mt[i][code - MT_FIRST];
		pthread_mutex_unlock(&input_lock);
		return 0;
	}
	case NR(EVIOCGKEY(0)):
		memset(arg, 0, len);
		pthread_mutex_lock(&input_lock);
		memcpy(arg, d->keys, len < sizeof(d->keys) ? len : sizeof(d->keys));
		pthread_mutex_unlock(&input_lock);
		return len;
	case NR(EVIOCGLED(0)):
	case NR(EVIOCGSND(0)):
	case NR(EVIOCGSW(0)):
		memset(arg, 0, len);
		return len;
	case NR(EVIOCGRAB):
	case NR(EVIOCREVOKE):
		return 0;
	case NR(EVIOCSCLOCKID): {
		int clock = *(int *)arg;
		if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME) break;
		pthread_mutex_lock(&input_lock);
		d->clock = clock;
		pthread_mutex_unlock(&input_lock);
		return 0;
	}
	}
	if (nr >= NR(EVIOCGABS(0)) && nr < NR(EVIOCGABS(ABS_CNT))) {
		unsigned code = nr - NR(EVIOCGABS(0));
		struct input_absinfo *a = arg;
		memset(a, 0, len);
		pthread_mutex_lock(&input_lock);
		a->value = d->abs[code];
		pthread_mutex_unlock(&input_lock);
		switch (code) {
		case ABS_X:
		case ABS_MT_POSITION_X:
		case ABS_Y:
		case ABS_MT_POSITION_Y: a->maximum = DRMD_ABS_MAX; break;
		case ABS_MT_SLOT: a->maximum = MAX_SLOTS - 1; break;
		case ABS_MT_TRACKING_ID: a->maximum = 65535; break;
		}
		return 0;
	}
	errno = EINVAL;
	return -1;
}
