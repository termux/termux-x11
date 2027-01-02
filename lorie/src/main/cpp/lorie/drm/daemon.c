/*
 * `termux-x11 --drm`: the hardware half of the emulated KMS device. It offers itself to Termux:X11 instead of an
 * X server, shows the frames of clients running with liblorie-drm-shim.so preloaded and turns the activity input
 * into evdev events, standing in for the display controller, the input devices and the DRM master arbitration.
 *
 * Differences from the kernel:
 * - one client at a time is the master; only its buffers, flips and input count, and they are dropped with it;
 * - scanout is the Lorie renderer drawing to a Surface: a flip is done once the renderer is about to read the
 *   buffer, or after 250 ms, and without a Surface after a refresh period;
 * - no fences are passed from the client, rendering must be finished or implicitly synchronized;
 * - no hardware cursor, clipboard or second screen.
 * The activity may come and go: without one the mode is its last reported size, 1280x720 if there was none.
 *
 * Concessions: at most 64 buffers; a buffer narrower than the mode by up to 7 pixels is shown, as compositors
 * round the width down to 8.
 */

#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
#include <dix-config.h>
#include <limits.h>
#include <android/choreographer.h>
#include <android/looper.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/un.h>
#include <X11/extensions/XI2.h>
#include "lorie.h"
#include "transport.h"
#include "ICmdEntryInterface.h"
#include "protocol.h"

enum { MAX_SLOTS = 64, MAX_TOUCHES = 10 };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t clientLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t drawnCond = PTHREAD_COND_INITIALIZER;
static const char *broadcast;

static struct lorie_shared_server_state *shared;
static struct lorie_renderer_state *renderer;
static int sharedFd = -1, activityFd = -1, clientFd = -1;
static uint32_t clientSerial, modeW = 1280, modeH = 720, modeRefresh = 60000;

static struct {
    uint32_t id, w, h;
    LorieBuffer *buffer;
} slots[MAX_SLOTS];
static struct {
    bool active;
    uint64_t rendererId;
} pendingFlip;

__attribute__((format(printf, 1, 2))) static void drmLog(const char *format, ...) {
    va_list a, b;
    va_start(a, format);
    va_copy(b, a);
    __android_log_vprint(ANDROID_LOG_INFO, "LorieDrm", format, a);
    vfprintf(stderr, format, b);
    fputc('\n', stderr);
    va_end(b);
    va_end(a);
}

static bool readAll(int fd, void *buffer, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t n = read(fd, (char*) buffer + done, size - done);
        if (n <= 0)
            return false;
        done += n;
    }
    return true;
}

static void writeEvent(const lorieEvent *e) {
    if (activityFd != -1)
        send(activityFd, e, sizeof(*e), MSG_NOSIGNAL);
}

/* The last size reported by the activity, the mode of clients started while there is none */
static void modeCache(bool save) {
    char path[PATH_MAX];
    uint32_t w, h, refresh;
    snprintf(path, sizeof(path), "%s/.cache/termux-x11-drm-mode", getenv("HOME") ?: "");
    FILE *f = fopen(path, save ? "we" : "re");
    if (!f)
        return;
    if (save)
        fprintf(f, "%u %u %u\n", modeW, modeH, modeRefresh);
    else if (fscanf(f, "%u %u %u", &w, &h, &refresh) == 3 && w && h && refresh)
        modeW = w, modeH = h, modeRefresh = refresh;
    fclose(f);
}

/* Must be called with clientLock held */
static void clientSend(const struct drmd_msg *m) {
    if (clientFd != -1)
        send(clientFd, m, sizeof(*m), MSG_NOSIGNAL | MSG_DONTWAIT);
}

static void sendDone(uint32_t serial, uint64_t seq, int status) {
    struct drmd_msg m = { .type = DRMD_DONE, .w = (uint32_t) status, .seq = seq };
    pthread_mutex_lock(&clientLock);
    if (serial == clientSerial)
        clientSend(&m);
    pthread_mutex_unlock(&clientLock);
}

static void rendererShownChanged(void) {
    writeEvent(&(lorieEvent) { .type = EVENT_SHOWN_CHANGED });
}

/* Called by the renderer holding its state lock, right before it reads the flipped buffer */
static void rendererSyncForGpu(uint64_t id) {
    pthread_mutex_lock(&lock);
    if (pendingFlip.active && pendingFlip.rendererId == id) {
        pendingFlip.active = false;
        pthread_cond_broadcast(&drawnCond);
    }
    pthread_mutex_unlock(&lock);
}

static bool rendererContentSize(uint64_t id, int32_t *width, int32_t *height) {
    bool found = false;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_SLOTS && !found; i++)
        if (slots[i].buffer && LorieBuffer_description(slots[i].buffer)->id == id) {
            *width = slots[i].w;
            *height = slots[i].h;
            found = true;
        }
    pthread_mutex_unlock(&lock);
    return found;
}

static void activityConnected(int fd);

static bool drmTransact(uint32_t code, const lorieParcel *in, lorieParcel *out) {
    switch (code) {
        case ICmdEntryInterface_getXConnection: {
            int fds[2];
            lorieParcelWriteNoException(out);
            if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds)) {
                lorieParcelWriteFileDescriptor(out, -1);
                return true;
            }
            pthread_mutex_lock(&lock);
            if (activityFd != -1)
                shutdown(activityFd, SHUT_RDWR);
            activityFd = -1;
            pthread_mutex_unlock(&lock);
            lorieParcelWriteFileDescriptor(out, fds[0]);
            close(fds[0]);
            activityConnected(fds[1]);
            return true;
        }
        case ICmdEntryInterface_getLogcatOutput:
            lorieParcelWriteNoException(out);
            lorieParcelWriteFileDescriptor(out, -1);
            return true;
        case ICmdEntryInterface_reportFatalError: {
            char *message = lorieParcelReadString(in);
            lorieParcelWriteNoException(out);
            drmLog("Termux:X11 reported a fatal error: %s", message ?: "");
            free(message);
            return true;
        }
        case ICmdEntryInterface_windowChanged: {
            ANativeWindow *w = lorieParcelReadSurface(in);
            lorieParcelWriteNoException(out);
            lorieWindowChanged(w);
            lorieViewChanged();
            return true;
        }
        case ICmdEntryInterface_cursorWindowChanged: {
            ANativeWindow *w = lorieParcelReadSurface(in);
            lorieParcelWriteNoException(out);
            lorieCursorWindowChanged(w);
            return true;
        }
        case ICmdEntryInterface_isProbing:
            lorieParcelWriteNoException(out);
            lorieParcelWriteInt32(out, 0);
            return true;
        default:
            return false;
    }
}

/* ---- input: lorie events to evdev events of the four devices the shim exposes ---- */

static struct {
    uint8_t keys[KEY_CNT / 8];
    uint8_t buttons[DRMD_INPUT_COUNT];
    int pointer;
    float restX, restY;
    int wheelRest, hwheelRest;
    int32_t touchIds[MAX_TOUCHES];
    uint16_t trackingId;
    bool touching;
} input = { .pointer = DRMD_INPUT_POINTER, .touchIds = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 } };

/* Must be called with clientLock held */
static void emit(int device, int type, int code, int value) {
    clientSend(&(struct drmd_msg) { .type = DRMD_INPUT, .id = device, .w = type, .h = code, .stride = (uint32_t) value });
}

static int clamp(float v, uint32_t size) {
    return v < 0 ? 0 : v >= (float) size ? (int) size - 1 : (int) v;
}

static int absolute(float v, uint32_t size) {
    return size > 1 ? (int) ((int64_t) clamp(v, size) * DRMD_ABS_MAX / (size - 1)) : 0;
}

static void handleKey(uint16_t keycode, bool down) {
    unsigned code = keycode - 8;
    if (keycode < 8 || code >= KEY_CNT)
        return;
    bool was = input.keys[code / 8] & (1 << (code % 8));
    if (!down && !was)
        return;
    input.keys[code / 8] = (input.keys[code / 8] & ~(1 << (code % 8))) | (down << (code % 8));
    emit(DRMD_INPUT_KEYBOARD, EV_KEY, code, down ? 1 + was : 0);
    emit(DRMD_INPUT_KEYBOARD, EV_SYN, SYN_REPORT, 0);
}

#define S(k) ((k) | 0x8000)
static const uint16_t asciiKeys[] = {
    KEY_SPACE, S(KEY_1), S(KEY_APOSTROPHE), S(KEY_3), S(KEY_4), S(KEY_5), S(KEY_7), KEY_APOSTROPHE,
    S(KEY_9), S(KEY_0), S(KEY_8), S(KEY_EQUAL), KEY_COMMA, KEY_MINUS, KEY_DOT, KEY_SLASH,
    KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9,
    S(KEY_SEMICOLON), KEY_SEMICOLON, S(KEY_COMMA), KEY_EQUAL, S(KEY_DOT), S(KEY_SLASH), S(KEY_2),
    S(KEY_A), S(KEY_B), S(KEY_C), S(KEY_D), S(KEY_E), S(KEY_F), S(KEY_G), S(KEY_H), S(KEY_I),
    S(KEY_J), S(KEY_K), S(KEY_L), S(KEY_M), S(KEY_N), S(KEY_O), S(KEY_P), S(KEY_Q), S(KEY_R),
    S(KEY_S), S(KEY_T), S(KEY_U), S(KEY_V), S(KEY_W), S(KEY_X), S(KEY_Y), S(KEY_Z),
    KEY_LEFTBRACE, KEY_BACKSLASH, KEY_RIGHTBRACE, S(KEY_6), S(KEY_MINUS), KEY_GRAVE,
    KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
    KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
    S(KEY_LEFTBRACE), S(KEY_BACKSLASH), S(KEY_RIGHTBRACE), S(KEY_GRAVE),
};

static void handleUnicode(uint32_t c) {
    uint16_t k = c == '\n' ? KEY_ENTER : c == '\t' ? KEY_TAB : c >= ' ' && c <= '~' ? asciiKeys[c - ' '] : 0;
    bool shift = (k & 0x8000) && !(input.keys[KEY_LEFTSHIFT / 8] & (1 << (KEY_LEFTSHIFT % 8)));
    if (!k)
        return;
    if (shift)
        handleKey(KEY_LEFTSHIFT + 8, true);
    handleKey((k & 0x7fff) + 8, true);
    handleKey((k & 0x7fff) + 8, false);
    if (shift)
        handleKey(KEY_LEFTSHIFT + 8, false);
}
#undef S

static void handleMouse(float x, float y, int detail, bool down, bool relative) {
    static const int buttons[] = { BTN_LEFT, BTN_MIDDLE, BTN_RIGHT };
    uint32_t w = modeW ?: 1, h = modeH ?: 1;
    if (detail == 0 && relative) {
        input.pointer = DRMD_INPUT_POINTER;
        input.restX += x;
        input.restY += y;
        int dx = (int) input.restX, dy = (int) input.restY;
        input.restX -= (float) dx;
        input.restY -= (float) dy;
        if (!dx && !dy)
            return;
        if (dx)
            emit(DRMD_INPUT_POINTER, EV_REL, REL_X, dx);
        if (dy)
            emit(DRMD_INPUT_POINTER, EV_REL, REL_Y, dy);
        emit(DRMD_INPUT_POINTER, EV_SYN, SYN_REPORT, 0);
    } else if (detail == 0) {
        input.pointer = DRMD_INPUT_TABLET;
        emit(DRMD_INPUT_TABLET, EV_ABS, ABS_X, absolute(x, w));
        emit(DRMD_INPUT_TABLET, EV_ABS, ABS_Y, absolute(y, h));
        emit(DRMD_INPUT_TABLET, EV_SYN, SYN_REPORT, 0);
    } else if (detail >= 1 && detail <= 3) {
        uint8_t bit = 1 << (detail - 1);
        int device = input.pointer;
        if (!down)
            for (int i = 0; i < DRMD_INPUT_COUNT; i++)
                if (input.buttons[i] & bit)
                    device = i;
        if (!down == !(input.buttons[device] & bit))
            return;
        input.buttons[device] ^= bit;
        emit(device, EV_KEY, buttons[detail - 1], down);
        emit(device, EV_SYN, SYN_REPORT, 0);
    } else if (detail == 4) {
        int wheel = (int) -y, hwheel = (int) x;
        input.wheelRest += wheel;
        input.hwheelRest += hwheel;
        if (wheel) {
            emit(input.pointer, EV_REL, REL_WHEEL_HI_RES, wheel);
            if (input.wheelRest / 120)
                emit(input.pointer, EV_REL, REL_WHEEL, input.wheelRest / 120);
        }
        if (hwheel) {
            emit(input.pointer, EV_REL, REL_HWHEEL_HI_RES, hwheel);
            if (input.hwheelRest / 120)
                emit(input.pointer, EV_REL, REL_HWHEEL, input.hwheelRest / 120);
        }
        input.wheelRest %= 120;
        input.hwheelRest %= 120;
        if (wheel || hwheel)
            emit(input.pointer, EV_SYN, SYN_REPORT, 0);
    }
}

static void handleTouch(int type, int id, int x, int y) {
    int slot = -1, free = -1;
    for (int i = 0; i < MAX_TOUCHES; i++) {
        if (input.touchIds[i] == id)
            slot = i;
        if (input.touchIds[i] == -1 && free == -1)
            free = i;
    }

    if (type == XI_TouchEnd) {
        if (slot == -1)
            return;
        input.touchIds[slot] = -1;
        emit(DRMD_INPUT_TOUCHSCREEN, EV_ABS, ABS_MT_SLOT, slot);
        emit(DRMD_INPUT_TOUCHSCREEN, EV_ABS, ABS_MT_TRACKING_ID, -1);
    } else {
        if (slot == -1 && (slot = free) == -1)
            return;
        x = absolute((float) x, modeW ?: 1);
        y = absolute((float) y, modeH ?: 1);
        emit(DRMD_INPUT_TOUCHSCREEN, EV_ABS, ABS_MT_SLOT, slot);
        if (input.touchIds[slot] == -1) {
            input.touchIds[slot] = id;
            emit(DRMD_INPUT_TOUCHSCREEN, EV_ABS, ABS_MT_TRACKING_ID, input.trackingId++);
        }
        emit(DRMD_INPUT_TOUCHSCREEN, EV_ABS, ABS_MT_POSITION_X, x);
        emit(DRMD_INPUT_TOUCHSCREEN, EV_ABS, ABS_MT_POSITION_Y, y);
        bool primary = true;
        for (int i = 0; i < slot; i++)
            primary &= input.touchIds[i] == -1;
        if (primary) {
            emit(DRMD_INPUT_TOUCHSCREEN, EV_ABS, ABS_X, x);
            emit(DRMD_INPUT_TOUCHSCREEN, EV_ABS, ABS_Y, y);
        }
    }

    bool touching = false;
    for (int i = 0; i < MAX_TOUCHES; i++)
        touching |= input.touchIds[i] != -1;
    if (touching != input.touching)
        emit(DRMD_INPUT_TOUCHSCREEN, EV_KEY, BTN_TOUCH, input.touching = touching);
    emit(DRMD_INPUT_TOUCHSCREEN, EV_SYN, SYN_REPORT, 0);
}

static void releaseInput(void) {
    pthread_mutex_lock(&clientLock);
    for (unsigned code = 0; code < KEY_CNT; code++)
        if (input.keys[code / 8] & (1 << (code % 8)))
            handleKey(code + 8, false);
    for (int detail = 1; detail <= 3; detail++)
        handleMouse(0, 0, detail, false, false);
    for (int i = 0; i < MAX_TOUCHES; i++)
        if (input.touchIds[i] != -1)
            handleTouch(XI_TouchEnd, input.touchIds[i], 0, 0);
    pthread_mutex_unlock(&clientLock);
}

/* ---- the activity connection ---- */

static void *activityThread(void *arg) {
    int fd = (int) (intptr_t) arg;
    struct timespec lastHeartbeat;
    clock_gettime(CLOCK_MONOTONIC, &lastHeartbeat);

    pthread_mutex_lock(&lock);
    activityFd = fd;
    shared->shown.reported = 0;
    writeEvent(&(lorieEvent) { .type = EVENT_SHARED_SERVER_STATE });
    ancil_send_fd(fd, sharedFd);
    pthread_mutex_unlock(&lock);

    for (;;) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        struct timespec now;
        if (poll(&p, 1, 1000) < 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL)))
            break;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - lastHeartbeat.tv_sec) * 1000 + (now.tv_nsec - lastHeartbeat.tv_nsec) / 1000000 >= 1000) {
            lastHeartbeat = now;
            pthread_mutex_lock(&lock);
            writeEvent(&(lorieEvent) { .type = EVENT_HEARTBEAT });
            pthread_mutex_unlock(&lock);
        }
        if (!(p.revents & POLLIN))
            continue;

        lorieEvent e;
        if (!readAll(fd, &e, sizeof(e)))
            break;
        switch (e.type) {
            case EVENT_SCREEN_SIZE: {
                char name[256] = "";
                size_t size = e.screenSize.name_size, skip = size < sizeof(name) ? 0 : size - sizeof(name) + 1;
                if (size && !readAll(fd, name, size - skip))
                    goto end;
                for (char c; skip && read(fd, &c, 1) == 1; skip--);
                pthread_mutex_lock(&lock);
                bool changed = e.screenSize.width && e.screenSize.height &&
                               (modeW != e.screenSize.width || modeH != e.screenSize.height);
                drmLog("screen size %ux%u@%u %s", e.screenSize.width, e.screenSize.height, e.screenSize.framerate, name);
                if (changed) {
                    modeW = e.screenSize.width;
                    modeH = e.screenSize.height;
                    modeRefresh = (e.screenSize.framerate ?: 60) * 1000;
                    modeCache(true);
                    pthread_mutex_lock(&clientLock);
                    clientSend(&(struct drmd_msg) { .type = DRMD_MODE, .w = modeW, .h = modeH, .stride = modeRefresh });
                    pthread_mutex_unlock(&clientLock);
                }
                pthread_mutex_unlock(&lock);
                break;
            }
            case EVENT_VIEW_CHANGED:
                lorieViewChanged();
                break;
            case EVENT_SYNC:
                pthread_mutex_lock(&lock);
                writeEvent(&(lorieEvent) { .sync = { .t = EVENT_SYNC_REPLY, .serial = e.sync.serial } });
                pthread_mutex_unlock(&lock);
                break;
            case EVENT_CLIPBOARD_SEND:
                for (char c; e.clipboardSend.count && read(fd, &c, 1) == 1; e.clipboardSend.count--);
                break;
            case EVENT_KEY:
                pthread_mutex_lock(&clientLock);
                handleKey(e.key.key, e.key.state);
                pthread_mutex_unlock(&clientLock);
                break;
            case EVENT_UNICODE:
                pthread_mutex_lock(&clientLock);
                handleUnicode(e.unicode.code);
                pthread_mutex_unlock(&clientLock);
                break;
            case EVENT_MOUSE:
                pthread_mutex_lock(&clientLock);
                handleMouse(e.mouse.x, e.mouse.y, e.mouse.detail, e.mouse.down, e.mouse.relative);
                pthread_mutex_unlock(&clientLock);
                break;
            case EVENT_TOUCH:
                pthread_mutex_lock(&clientLock);
                handleTouch(e.touch.type, e.touch.id, e.touch.x, e.touch.y);
                pthread_mutex_unlock(&clientLock);
                break;
            default:
                break;
        }
    }

    end:
    releaseInput();
    pthread_mutex_lock(&lock);
    bool current = activityFd == fd;
    if (current)
        activityFd = -1;
    pthread_mutex_unlock(&lock);
    if (current) {
        /* The surfaces of a dead activity */
        lorieWindowChanged(NULL);
        lorieCursorWindowChanged(NULL);
    }
    close(fd);
    drmLog("activity disconnected");
    return NULL;
}

static void activityConnected(int fd) {
    pthread_t t;
    drmLog("activity connected");
    if (pthread_create(&t, NULL, activityThread, (void*) (intptr_t) fd))
        close(fd);
    else
        pthread_detach(t);
}

static void *knockThread(void *arg) {
    int fd = (int) (intptr_t) arg;
    for (;;) {
        uint8_t buffer[512] = {0};
        int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC), count;
        if (client < 0)
            continue;
        if (poll(&(struct pollfd) { .fd = client, .events = POLLIN }, 1, 200) > 0 &&
            (count = recv(client, buffer, sizeof(buffer), MSG_DONTWAIT)) > 0 &&
            !memcmp(buffer, MAGIC, count < (int) sizeof(MAGIC) ? count : sizeof(MAGIC)))
            lorieTransportSendBroadcast(broadcast, NULL);
        close(client);
    }
    return NULL;
}

static void listenForKnocks(void) {
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr = { .s_addr = INADDR_ANY } };
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), reuse = 1;
    pthread_t t;
    if (fd < 0)
        return;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
    if (bind(fd, (struct sockaddr*) &address, sizeof(address)) || listen(fd, 5) || pthread_create(&t, NULL, knockThread, (void*) (intptr_t) fd)) {
        drmLog("cannot listen for knocks on port %d: %s", PORT, strerror(errno));
        close(fd);
    }
}

/* ---- the shim connection ---- */

static int slotFind(uint32_t id) {
    for (int i = 0; i < MAX_SLOTS; i++)
        if (slots[i].buffer && slots[i].id == id)
            return i;
    return -1;
}

/* Must be called with lock held */
static void slotRelease(int i) {
    lorieUnregisterBuffer(slots[i].buffer);
    LorieBuffer_release(slots[i].buffer);
    memset(&slots[i], 0, sizeof(slots[i]));
}

static void waitFence(int fence) {
    if (fence == -1)
        return;
    poll(&(struct pollfd) { .fd = fence, .events = POLLIN }, 1, 100);
    close(fence);
}

static int recvFence(int fd, struct drmd_msg *m, int *fence) {
    union {
        struct cmsghdr h;
        char b[CMSG_SPACE(sizeof(int))];
    } u;
    struct iovec io = { m, sizeof(*m) };
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof(u.b) };
    ssize_t r = recvmsg(fd, &mh, MSG_CMSG_CLOEXEC);
    struct cmsghdr *c = r > 0 ? CMSG_FIRSTHDR(&mh) : NULL;
    *fence = -1;
    if (c && c->cmsg_type == SCM_RIGHTS)
        memcpy(fence, CMSG_DATA(c), sizeof(int));
    return r == sizeof(*m) ? 0 : -1;
}

/* The master connection is the one in clientFd */
static bool masterAcquire(int fd) {
    pthread_mutex_lock(&clientLock);
    if (clientFd == -1) {
        clientFd = fd;
        clientSerial++;
    }
    bool master = clientFd == fd;
    pthread_mutex_unlock(&clientLock);
    return master;
}

static bool isMaster(int fd) {
    pthread_mutex_lock(&clientLock);
    bool master = clientFd == fd;
    pthread_mutex_unlock(&clientLock);
    return master;
}

static void masterRelease(int fd) {
    if (!isMaster(fd))
        return;
    releaseInput();
    pthread_mutex_lock(&clientLock);
    clientFd = -1;
    clientSerial++;
    pthread_mutex_unlock(&clientLock);
    pthread_mutex_lock(&lock);
    pendingFlip.active = false;
    for (int i = 0; i < MAX_SLOTS; i++)
        if (slots[i].buffer)
            slotRelease(i);
    pthread_mutex_unlock(&lock);
}

/* What a plane smaller than the mode leaves on screen; must be called with lock held */
static LorieBuffer *blackBuffer(void) {
    static LorieBuffer *black;
    if (black && (LorieBuffer_description(black)->width != (int32_t) modeW || LorieBuffer_description(black)->height != (int32_t) modeH)) {
        lorieUnregisterBuffer(black);
        LorieBuffer_release(black);
        black = NULL;
    }
    if (!black && modeW && modeH) {
        void *data;
        black = LorieBuffer_allocate((int32_t) modeW, (int32_t) modeH, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM, LORIEBUFFER_AHARDWAREBUFFER);
        if (black && !LorieBuffer_lock(black, &data)) {
            memset(data, 0, (size_t) LorieBuffer_description(black)->stride * 4 * modeH);
            LorieBuffer_unlock(black);
        }
        if (black)
            lorieRegisterBuffer(black);
    }
    return black;
}

static void serveClient(int fd) {
    struct drmd_msg m;
    int fence;
    while (!recvFence(fd, &m, &fence)) {
        switch (m.type) {
            case DRMD_HELLO:
                pthread_mutex_lock(&lock);
                m = (struct drmd_msg) { .type = DRMD_MODE, .w = modeW, .h = modeH, .stride = modeRefresh };
                pthread_mutex_unlock(&lock);
                m.id = masterAcquire(fd);
                send(fd, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT);
                drmLog("client got mode %ux%u%s", m.w, m.h, m.id ? " and the master" : "");
                break;
            case DRMD_MASTER: {
                bool granted = m.id ? masterAcquire(fd) : (masterRelease(fd), true);
                m = (struct drmd_msg) { .type = DRMD_MASTER, .id = granted ? 0 : EBUSY };
                send(fd, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT);
                break;
            }
            case DRMD_ADD: {
                AHardwareBuffer *buffer = NULL;
                if (AHardwareBuffer_recvHandleFromUnixSocket(fd, &buffer) || !buffer) {
                    drmLog("cannot receive buffer %u", m.id);
                    break;
                }
                if (!isMaster(fd)) {
                    AHardwareBuffer_release(buffer);
                    break;
                }
                LorieBuffer *wrapped = LorieBuffer_wrapAHardwareBuffer(buffer);
                if (!wrapped) {
                    AHardwareBuffer_release(buffer);
                    break;
                }
                if (m.format == DRM_FMT_XBGR8888 || m.format == DRM_FMT_ABGR8888)
                    LorieBuffer_setRgbaContent(wrapped);
                pthread_mutex_lock(&lock);
                int i = slotFind(m.id);
                if (i != -1)
                    slotRelease(i);
                for (i = 0; i < MAX_SLOTS && slots[i].buffer; i++);
                if (i < MAX_SLOTS) {
                    slots[i].id = m.id;
                    slots[i].w = m.w;
                    slots[i].h = m.h;
                    slots[i].buffer = wrapped;
                    lorieRegisterBuffer(wrapped);
                } else
                    LorieBuffer_release(wrapped);
                pthread_mutex_unlock(&lock);
                break;
            }
            case DRMD_DEL:
                if (!isMaster(fd))
                    break;
                pthread_mutex_lock(&lock);
                if (slotFind(m.id) != -1)
                    slotRelease(slotFind(m.id));
                pthread_mutex_unlock(&lock);
                break;
            case DRMD_FLIP: {
                if (!isMaster(fd)) {
                    if (fence != -1)
                        close(fence);
                    m = (struct drmd_msg) { .type = DRMD_DONE, .w = (uint32_t) -EACCES, .seq = m.seq };
                    send(fd, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT);
                    break;
                }
                waitFence(fence);
                pthread_mutex_lock(&lock);
                int i = slotFind(m.id);
                uint32_t serial = clientSerial, refresh = modeRefresh ?: 60000;
                bool shown = i != -1 && slots[i].h == modeH && (slots[i].w == modeW || slots[i].w == modeW - modeW % 8);
                LorieBuffer *source = i == -1 ? NULL : shown ? slots[i].buffer : blackBuffer();
                if (source) /* also drawn when a surface appears later */
                    renderer->rootWindowTextureID = LorieBuffer_description(source)->id;
                if (!source || !renderer->surfaceAvailable) {
                    pthread_mutex_unlock(&lock);
                    usleep(1000000000u / refresh);
                    sendDone(serial, m.seq, i == -1 ? -ENOENT : 0);
                    break;
                }
                pendingFlip.active = true;
                pendingFlip.rendererId = LorieBuffer_description(source)->id;
                renderer->drawRequested = TRUE;
                lorieWakeRenderer();

                struct timespec deadline;
                clock_gettime(CLOCK_REALTIME, &deadline);
                deadline.tv_nsec += 250000000;
                deadline.tv_sec += deadline.tv_nsec / 1000000000;
                deadline.tv_nsec %= 1000000000;
                while (pendingFlip.active && !pthread_cond_timedwait(&drawnCond, &lock, &deadline));
                pendingFlip.active = false;
                pthread_mutex_unlock(&lock);
                sendDone(serial, m.seq, 0);
                break;
            }
            default:
                if (fence != -1)
                    close(fence);
                break;
        }
    }
}

#if defined(__aarch64__)
#define ABI "arm64-v8a"
#elif defined(__arm__)
#define ABI "armeabi-v7a"
#elif defined(__x86_64__)
#define ABI "x86_64"
#else
#define ABI "x86"
#endif

static void *commandThread(void *pid) {
    exit(lorieWaitChild((pid_t) (intptr_t) pid) < 0);
}

/* Runs the command with the shim from the APK preloaded; the daemon exits with it */
static void startCommand(const char *apk, char **command) {
    pthread_t t;
    pid_t pid = fork();
    if (!pid) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        const char *old = getenv("LD_PRELOAD");
        char preload[PATH_MAX * 2];
        snprintf(preload, sizeof(preload), "%s!/lib/" ABI "/liblorie-drm-shim.so%s%s", apk, old && *old ? ":" : "", old ?: "");
        setenv("LD_PRELOAD", preload, 1);
        execvp(command[0], command);
        dprintf(2, "Failed to start command `%s`: %s\n", command[0], strerror(errno));
        abort();
    }
    if (pid < 0 || pthread_create(&t, NULL, commandThread, (void*) (intptr_t) pid)) {
        drmLog("cannot start the command: %s", strerror(errno));
        return;
    }
    pthread_detach(t);
}

static void *clientThread(void *arg) {
    int client = (int) (intptr_t) arg;
    drmLog("client connected");
    serveClient(client);
    masterRelease(client);
    close(client);
    drmLog("client disconnected");
    return NULL;
}

/* The socket name also keeps a second daemon from taking the activity over */
static int listenForClients(void) {
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    memcpy(address.sun_path, DRMD_SOCKET, sizeof(DRMD_SOCKET));
    if (bind(fd, (struct sockaddr*) &address, offsetof(struct sockaddr_un, sun_path) + sizeof(DRMD_SOCKET) - 1) || listen(fd, 8)) {
        drmLog("cannot listen on the shim socket: %s", strerror(errno));
        return -1;
    }
    return fd;
}

static void serve(int fd, const char *apk, char **command) {
    drmLog("waiting for KMS clients");
    if (command)
        startCommand(apk, command);
    for (int client; (client = accept4(fd, NULL, NULL, SOCK_CLOEXEC)) >= 0;) {
        pthread_t t;
        if (pthread_create(&t, NULL, clientThread, (void*) (intptr_t) client))
            close(client);
        else
            pthread_detach(t);
    }
}

static void *serveThread(void *arguments) {
    struct { int fd; const char *apk; char **command; } *a = arguments;
    serve(a->fd, a->apk, a->command);
    exit(1);
}

/* The renderer shows one frame per display frame, as the X server does from its own choreographer callback */
static void frameCallback(__unused long t, AChoreographer *choreographer) {
    AChoreographer_postFrameCallback(choreographer, (AChoreographer_frameCallback) frameCallback, choreographer);
    renderer->waitForNextFrame = false;
    if (renderer->drawRequested)
        lorieWakeRenderer();
}

int lorieDrmMain(lorieTransport transport, const char *recording, const char *apk, char **command);
int lorieDrmMain(lorieTransport transport, const char *recording, const char *apk, char **command) {
    ALooper_prepare(0);
    sharedFd = LorieBuffer_createRegion("lorie-drm-state", sizeof(*shared));
    shared = sharedFd < 0 ? MAP_FAILED : mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED, sharedFd, 0);
    if (shared == MAP_FAILED) {
        drmLog("cannot create the shared state: %s", strerror(errno));
        return 1;
    }

    int clients = listenForClients();
    if (clients < 0)
        return 1;
    broadcast = recording;
    modeCache(false);
    static const lorieRendererHost rendererHost = { rendererShownChanged, rendererSyncForGpu, rendererContentSize };
    lorieStartRenderer(shared, &renderer, &rendererHost);
    if (!lorieTransportLoad(transport, ICmdEntryInterface_DESCRIPTOR, drmTransact)) {
        drmLog("cannot load the %s transport", lorieTransportNames[transport]);
        return 1;
    }
    listenForKnocks();
    if (!lorieTransportSendBroadcast(broadcast, NULL))
        drmLog("cannot send the broadcast");
    static struct { int fd; const char *apk; char **command; } arguments;
    arguments.fd = clients;
    arguments.apk = apk;
    arguments.command = command;
    pthread_t t;
    if (pthread_create(&t, NULL, serveThread, &arguments))
        return 1;
    AChoreographer *choreographer = AChoreographer_getInstance();
    AChoreographer_postFrameCallback(choreographer, (AChoreographer_frameCallback) frameCallback, choreographer);
    for (;;)
        ALooper_pollOnce(-1, NULL, NULL, NULL);
}
