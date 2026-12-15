#pragma clang diagnostic ignored "-Wunknown-pragmas"
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#pragma ide diagnostic ignored "bugprone-reserved-identifier"
#pragma ide diagnostic ignored "OCUnusedMacroInspection"
#pragma ide diagnostic ignored "EndlessLoop"
#define __USE_GNU
#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif
#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/ioctl.h>
#include <libgen.h>
#include <cerrno>
extern "C" {
#include <globals.h>
#define class lorie_reserved_class
#define public lorie_reserved_public
#include <xkbsrv.h>
#include <inpututils.h>
#include <randrstr.h>
#include <mi.h>
#undef class
#undef public
}
#include <dlfcn.h>
#include <linux/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include "lorie.h"

#define log(prio, ...) __android_log_print(ANDROID_LOG_ ## prio, "LorieNative", __VA_ARGS__)

static int argc = 0;
static char** argv = nullptr;
__LIBC_HIDDEN__ volatile int conn_fd = -1;
extern DeviceIntPtr lorieMouse, lorieTouch, lorieKeyboard, loriePen, lorieEraser;
extern ScreenPtr pScreenPtr;
extern "C" int ucs2keysym(long ucs);
extern "C" void lorieKeysymKeyboardEvent(KeySym keysym, int down);

char *xtrans_unix_path_x11 = nullptr;
char *xtrans_unix_dir_x11 = nullptr;

static Renderer renderer;

extern "C" void lorieGetLatencyStats(int64_t* frames, int64_t* frameNanos, int64_t* cursorNanos, int* overlay) {
    *frames = renderer.renderedFrames;
    *frameNanos = renderer.lastFrameNanos;
    *cursorNanos = renderer.lastCursorNanos;
    *overlay = renderer.cursorControl != nullptr;
}

extern "C" void lorieSetCursorScale(float scale) {
    if (scale < 0.25f) scale = 0.25f;
    if (scale > 6.f) scale = 6.f;
    renderer.cursorScaleTarget = scale;
}
static JavaVM* vm = nullptr;
static JNIEnv* serverEnv = nullptr;
static jobject thiz = nullptr;
static jmethodID sendBroadcast = nullptr;
static jmethodID sendBroadcastDelayed = nullptr;
static jmethodID setDocumentTag = nullptr;
static const lorieServerHost* host = nullptr;

static const lorieServerHost javaHost = {
    .sendBroadcast = []() { serverEnv->CallVoidMethod(thiz, sendBroadcast); },
    .sendBroadcastDelayed = []() { serverEnv->CallVoidMethod(thiz, sendBroadcastDelayed); },
    .setDocumentTag = [](const char* tag) { serverEnv->CallVoidMethod(thiz, setDocumentTag, tag ? serverEnv->NewStringUTF(tag) : nullptr); },
};

static jboolean start(JNIEnv *env, jobject self, jobjectArray args) {
    thiz = env->NewGlobalRef(self);
    if (!thiz)
        FatalError("Failed to create a global reference for the CmdEntryPoint instance");
    sendBroadcast = env->GetMethodID(env->GetObjectClass(self), "sendBroadcast", "()V");
    sendBroadcastDelayed = env->GetMethodID(env->GetObjectClass(self), "sendBroadcastDelayed", "()V");
    setDocumentTag = env->GetMethodID(env->GetObjectClass(self), "setDocumentTag", "(Ljava/lang/String;)V");

    int count = env->GetArrayLength(args) + 1;
    auto** copies = (char**) calloc(count + 1, sizeof(char*));
    copies[0] = (char*) "Xlorie";
    for (int i = 1; i < count; i++) {
        auto js = (jstring) env->GetObjectArrayElement(args, i - 1);
        const char *pjc = env->GetStringUTFChars(js, JNI_FALSE);
        copies[i] = strdup(pjc);
        env->ReleaseStringUTFChars(js, pjc);
    }

    JavaVM* javaVm;
    env->GetJavaVM(&javaVm);
    return lorieStartServer(count, copies, javaVm, &javaHost);
}

bool lorieStartServer(int serverArgc, char** serverArgv, JavaVM* javaVm, const lorieServerHost* serverHost) {
    pthread_t t;

    argc = serverArgc;
    argv = serverArgv;
    vm = javaVm;
    host = serverHost;
    auto detectTracer = []() -> Bool {
        FILE *fp;
        char line[256];
        int pid = 0;

        fp = fopen("/proc/self/status", "r");
        if (!fp)
            return TRUE;

        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "TracerPid:", 10) == 0) {
                pid = (int) strtol(line + 10, nullptr, 10);
                break;
            }
        }

        if (pid != 0)
            log(INFO, "Tracer detected");

        fclose(fp);
        return pid != 0;
    };

    {
        cpu_set_t mask;
        long num_cpus = sysconf(_SC_NPROCESSORS_ONLN);

        for (int i = num_cpus/2; i < num_cpus; i++)
            CPU_SET(i, &mask);

        if (sched_setaffinity(0, sizeof(cpu_set_t), &mask) == -1)
            log(ERROR, "Failed to set process affinity: %s", strerror(errno));
    }

    if (getenv("TERMUX_X11_DEBUG") && !fork()) {
        // Printing logs of local logcat.
        char pid[32] = {0};
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        sprintf(pid, "%d", getppid());
        execlp("logcat", "logcat", "--pid", pid, nullptr);
    }

    // No matter what tracer is attached.
    // In the case of gdb or lldb LD_PRELOAD is already set.
    // In the case of proot or proot-distro libtermux-exec in LD_PRELOAD will break linking.
    if (access("/data/data/com.termux/files/usr/lib/libtermux-exec.so", F_OK) == 0 && !detectTracer()
            && !getenv("XSTARTUP_LD_PRELOAD"))
        setenv("LD_PRELOAD", "/data/data/com.termux/files/usr/lib/libtermux-exec.so", 1);

    // adb sets TMPDIR to /data/local/tmp which is pretty useless.
    if (!strcmp("/data/local/tmp", getenv("TMPDIR") ?: ""))
        unsetenv("TMPDIR");

    if (!getenv("TMPDIR")) {
        if (access("/tmp", F_OK) == 0)
            setenv("TMPDIR", "/tmp", 1);
        else if (access("/data/data/com.termux/files/usr/tmp", F_OK) == 0)
            setenv("TMPDIR", "/data/data/com.termux/files/usr/tmp", 1);
    }

    if (!getenv("TMPDIR")) {
        char* error = (char*) "$TMPDIR is not set. Normally it is pointing to /tmp of a container.";
        log(ERROR, "%s", error);
        dprintf(2, "%s\n", error);
        return false;
    }

    {
        char* tmp = getenv("TMPDIR");
        char cwd[1024] = {0};

        if (!getcwd(cwd, sizeof(cwd)) || access(cwd, F_OK) != 0)
            chdir(tmp);
        asprintf(&xtrans_unix_path_x11, "%s/.X11-unix/X", tmp);
        asprintf(&xtrans_unix_dir_x11, "%s/.X11-unix/", tmp);
    }

    log(VERBOSE, "Using TMPDIR=\"%s\"", getenv("TMPDIR"));

    {
        const char *root_dir = dirname(getenv("TMPDIR"));
        const char* pathes[] = {
                "/etc/X11/fonts", "/usr/share/fonts/X11", "/share/fonts", nullptr
        };
        for (int i=0; pathes[i]; i++) {
            char current_path[1024] = {0};
            snprintf(current_path, sizeof(current_path), "%s%s", root_dir, pathes[i]);
            if (access(current_path, F_OK) == 0) {
                char default_font_path[4096] = {0};
                snprintf(default_font_path, sizeof(default_font_path),
                         "%s/misc,%s/TTF,%s/OTF,%s/Type1,%s/100dpi,%s/75dpi",
                         current_path, current_path, current_path, current_path, current_path, current_path);
                defaultFontPath = strdup(default_font_path);
                break;
            }
        }
    }

    if (!getenv("XKB_CONFIG_ROOT")) {
        // chroot case
        const char *root_dir = dirname(getenv("TMPDIR"));
        char current_path[1024] = {0};
        snprintf(current_path, sizeof(current_path), "%s/usr/share/X11/xkb", root_dir);
        if (access(current_path, F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", current_path, 1);
    }

    if (!getenv("XKB_CONFIG_ROOT")) {
        // proot case
        if (access("/usr/share/xkeyboard-config-2", F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", "/usr/share/xkeyboard-config-2", 1);
        else if (access("/usr/share/X11/xkb", F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", "/usr/share/X11/xkb", 1);
        // Termux case
        else if (access("/data/data/com.termux/files/usr/share/xkeyboard-config-2", F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", "/data/data/com.termux/files/usr/share/xkeyboard-config-2", 1);
        else if (access("/data/data/com.termux/files/usr/share/X11/xkb", F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", "/data/data/com.termux/files/usr/share/X11/xkb", 1);
    }

    if (!getenv("XKB_CONFIG_ROOT")) {
        char* error = (char*) "$XKB_CONFIG_ROOT is not set. Normally it is pointing to /usr/share/X11/xkb of a container.";
        log(ERROR, "%s", error);
        dprintf(2, "%s\n", error);
        return false;
    }

    XkbBaseDirectory = getenv("XKB_CONFIG_ROOT");
    if (access(XkbBaseDirectory, F_OK) != 0) {
        log(ERROR, "%s is unaccessible: %s\n", XkbBaseDirectory, strerror(errno));
        printf("%s is unaccessible: %s\n", XkbBaseDirectory, strerror(errno));
        return false;
    }

    AChoreographer *choreographer = AChoreographer_getInstance();
    // Trigger it first time
    AChoreographer_postFrameCallback(choreographer, (AChoreographer_frameCallback) lorieChoreographerFrameCallback, choreographer);

    pthread_create(&t, nullptr, +[](void* cookie) -> void* {
        if (cookie && ((JavaVM*) cookie)->AttachCurrentThread(&serverEnv, nullptr) != JNI_OK)
            FatalError("Failed to attach the X server thread to the JVM");
        exit(dix_main(argc, (char**) argv, (char*[]) { nullptr }));
    }, vm);
    return true;
}

static Bool handleTouchEvent(__unused ClientPtr pClient, void *closure) {
    ValuatorMask mask;
    auto *e = (lorieEvent*) closure;
    double x = max(min((float) e->touch.x, pScreenPtr->width), 0);
    double y = max(min((float) e->touch.y, pScreenPtr->height), 0);
    valuator_mask_zero(&mask);
    DDXTouchPointInfoPtr touch = TouchFindByDDXID(lorieTouch, e->touch.id, FALSE);

    // Avoid duplicating events
    if (touch && touch->active) {
        double oldx = 0, oldy = 0;
        if (e->touch.type == XI_TouchUpdate &&
            valuator_mask_fetch_double(touch->valuators, 0, &oldx) &&
            valuator_mask_fetch_double(touch->valuators, 1, &oldy) &&
            oldx == x && oldy == y)
            goto end;
    }

    // Sometimes activity part does not send XI_TouchBegin and sends only XI_TouchUpdate.
    if (e->touch.type == XI_TouchUpdate && (!touch || !touch->active))
        e->touch.type = XI_TouchBegin;

    if (e->touch.type == XI_TouchEnd && (!touch || !touch->active))
        goto end;

    valuator_mask_set_double(&mask, 0, x * 0xFFFF / (float) pScreenPtr->width);
    valuator_mask_set_double(&mask, 1, y * 0xFFFF / (float) pScreenPtr->height);
    QueueTouchEvents(lorieTouch, e->touch.type, e->touch.id, 0, &mask);
    lorieSetCursorVisible(FALSE);

    end:
    free(e);
    return TRUE;
}

void handleLorieEvents(int fd, __unused int ready, __unused void *ignored) {
    ValuatorMask mask;
    lorieEvent e = {0};
    valuator_mask_zero(&mask);

    if (ready & X_NOTIFY_ERROR) {
        InputThreadUnregisterDev(fd);
        close(fd);
        conn_fd = -1;
        lorieEnableClipboardSync(FALSE);
        QueueWorkProc(+[](__unused ClientPtr pClient, __unused void *closure) -> Bool {
            lorieReleaseAllKeys();
            return TRUE;
        }, nullptr, nullptr);
        lorieWakeServer();
        renderer.setWindow(nullptr, nullptr);
        return;
    }

    again:
    if (read(fd, &e, sizeof(e)) == sizeof(e)) {
        switch(e.type) {
            case EVENT_SCREEN_SIZE: {
                auto *copy = (lorieEvent*) calloc(1, sizeof(lorieEvent) + e.screenSize.name_size + 1);
                memcpy(copy, &e, sizeof(e));
                copy->screenSize.name = copy->screenSize.name_size ? (char*) (copy + 1) : nullptr;
                if (copy->screenSize.name_size)
                    read(fd, copy->screenSize.name, copy->screenSize.name_size);
                QueueWorkProc(+[](__unused ClientPtr pClient, void *closure) -> Bool {
                    // This must be done only on X server thread.
                    auto* e = (lorieEvent*) closure;
                    __android_log_print(ANDROID_LOG_ERROR, "tx11-request", "window changed: %d %d %s", e->screenSize.width, e->screenSize.height, e->screenSize.name);
                    lorieConfigureNotify(e->screenSize.width, e->screenSize.height, e->screenSize.framerate, e->screenSize.name_size, e->screenSize.name);
                    free(e);
                    return TRUE;
                }, nullptr, copy);
                lorieWakeServer();
                break;
            }
            case EVENT_TOUCH: {
                auto *copy = (lorieEvent*) calloc(1, sizeof(lorieEvent));
                memcpy(copy, &e, sizeof(e));
                QueueWorkProc(handleTouchEvent, nullptr, copy);
                lorieWakeServer();
                break;
            }
            case EVENT_STYLUS: {
                static int buttons_prev = 0;
                uint32_t released, pressed, diff;
                DeviceIntPtr device = e.stylus.mouse ? lorieMouse : (e.stylus.eraser ? lorieEraser : loriePen);
                if (!device) {
                    __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "got stylus event but device is not requested\n");
                    break;
                }
                __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "got stylus event %f %f %d %d %d %d %s\n", e.stylus.x, e.stylus.y, e.stylus.pressure, e.stylus.tilt_x, e.stylus.tilt_y, e.stylus.orientation,
                                    device == lorieMouse ? "lorieMouse" : (device == loriePen ? "loriePen" : "lorieEraser"));

                valuator_mask_set_double(&mask, 0, max(min(e.stylus.x, pScreenPtr->width), 0));
                valuator_mask_set_double(&mask, 1, max(min(e.stylus.y, pScreenPtr->height), 0));
                if (device != lorieMouse) {
                    valuator_mask_set_double(&mask, 2, e.stylus.pressure);
                    valuator_mask_set_double(&mask, 3, e.stylus.tilt_x);
                    valuator_mask_set_double(&mask, 4, e.stylus.tilt_y);
                    valuator_mask_set_double(&mask, 5, e.stylus.orientation);
                }
                QueuePointerEvents(device, MotionNotify, 0, POINTER_ABSOLUTE | POINTER_DESKTOP | (device == lorieMouse ? POINTER_NORAW : 0), &mask);

                diff = buttons_prev ^ e.stylus.buttons;
                released = diff & ~e.stylus.buttons;
                pressed = diff & e.stylus.buttons;

                for (int i=0; i<3; i++) {
                    if (released & 0x1) {
                        QueuePointerEvents(device, ButtonRelease, i + 1, POINTER_RELATIVE, nullptr);
                        __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "sending %d press", i+1);
                    }
                    if (pressed & 0x1) {
                        QueuePointerEvents(device, ButtonPress, i + 1, POINTER_RELATIVE, nullptr);
                        __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "sending %d release", i+1);
                    }
                    released >>= 1;
                    pressed >>= 1;
                }
                buttons_prev = e.stylus.buttons;

                break;
            }
            case EVENT_STYLUS_ENABLE: {
                lorieSetStylusEnabled(e.stylusEnable.enable);
                break;
            }
            case EVENT_MOUSE: {
                int flags;
                lorieSetCursorVisible(TRUE);
                switch(e.mouse.detail) {
                    case 0: // BUTTON_UNDEFINED
                        flags = (e.mouse.relative) ? POINTER_RELATIVE : POINTER_ABSOLUTE | POINTER_SCREEN | POINTER_NORAW;
                        if (!e.mouse.relative) {
                            e.mouse.x = max(0, min(e.mouse.x, pScreenPtr->width));
                            e.mouse.y = max(0, min(e.mouse.y, pScreenPtr->height));
                        }
                        valuator_mask_set_double(&mask, 0, (double) e.mouse.x);
                        valuator_mask_set_double(&mask, 1, (double) e.mouse.y);
                        QueuePointerEvents(lorieMouse, MotionNotify, 0, flags, &mask);
                        break;
                    case 1: // BUTTON_LEFT
                    case 2: // BUTTON_MIDDLE
                    case 3: // BUTTON_RIGHT
                        QueuePointerEvents(lorieMouse, e.mouse.down ? ButtonPress : ButtonRelease, e.mouse.detail, POINTER_RELATIVE, nullptr);
                        break;
                    case 4: // BUTTON_SCROLL
                        if (e.mouse.x != 0.0f) {
                            valuator_mask_zero(&mask);
                            valuator_mask_set_double(&mask, 2, (double) e.mouse.x / 120);
                            QueuePointerEvents(lorieMouse, MotionNotify, 0, POINTER_RELATIVE, &mask);
                        }
                        if (e.mouse.y != 0.0f) {
                            valuator_mask_zero(&mask);
                            valuator_mask_set_double(&mask, 3, (double) e.mouse.y / 120);
                            QueuePointerEvents(lorieMouse, MotionNotify, 0, POINTER_RELATIVE, &mask);
                        }
                        break;
                }
                break;
            }
            case EVENT_KEY:
            case EVENT_UNICODE: {
                // UTF-32 code points span at most 21 bits (max 0x10FFFF), so shifting left by 1 is safe even on a 32-bit uintptr_t.
                uintptr_t payload = e.type == EVENT_KEY ? 1u | ((uintptr_t) e.key.state << 1) | ((uintptr_t) e.key.key << 2) : ((uintptr_t) e.unicode.code << 1);
                QueueWorkProc(+[](__unused ClientPtr pClient, void *closure) -> Bool {
                    // This must be done only on X server thread (touches XKB state directly).
                    uintptr_t payload = (uintptr_t) closure;
                    if (payload & 1) {
                        uintptr_t keycode = payload >> 2;
                        if (keycode > 255) {
                            for (size_t i = 0; i < lorieExtendedKeysCount; i++)
                                if (lorieExtendedKeys[i].code == keycode - 8)
                                    lorieKeysymKeyboardEvent(lorieExtendedKeys[i].keysym, payload >> 1 & 1);
                            return TRUE;
                        }
                        QueueKeyboardEvents(lorieKeyboard, (payload >> 1 & 1) ? KeyPress : KeyRelease, keycode);
                        mieqProcessInputEvents();
                    } else {
                        int ks = ucs2keysym((long) (payload >> 1));
                        __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "Trying to input keysym %d\n", ks);
                        lorieKeysymKeyboardEvent(ks, TRUE);
                        lorieKeysymKeyboardEvent(ks, FALSE);
                    }
                    return TRUE;
                }, nullptr, (void*) payload);
                lorieWakeServer();
                break;
            }
            case EVENT_CLIPBOARD_ENABLE:
                lorieEnableClipboardSync(e.clipboardEnable.enable);
                break;
            case EVENT_CLIPBOARD_ANNOUNCE:
                QueueWorkProc(+[](__unused ClientPtr pClient, __unused void *closure) -> Bool {
                    // This must be done only on X server thread.
                    lorieHandleClipboardAnnounce();
                    return TRUE;
                }, nullptr, nullptr);
                lorieWakeServer();
                break;
            case EVENT_CLIPBOARD_SEND: {
                char *data = (char*) calloc(1, e.clipboardSend.count + 1);
                read(conn_fd, data, e.clipboardSend.count);
                data[e.clipboardSend.count] = 0;
                QueueWorkProc(+[](__unused ClientPtr pClient, void *closure) -> Bool {
                    // This must be done only on X server thread.
                    lorieHandleClipboardData((const char*) closure);
                    return TRUE;
                }, nullptr, data);
                lorieWakeServer();
                break;
            }
            case EVENT_VIEW_CHANGED: {
                renderer.applyView();
                break;
            }
            case EVENT_SYNC: {
                auto serial = (uintptr_t) e.sync.serial;
                QueueWorkProc(+[](__unused ClientPtr pClient, void *closure) -> Bool {
                    // This must be done only on X server thread. Forces mieq to drain everything
                    // enqueued before this marker, so the reply is a reliable "the server has
                    // applied every event sent so far" barrier.
                    mieqProcessInputEvents();
                    lorieSendSyncReply((uint32_t) (uintptr_t) closure);
                    return TRUE;
                }, nullptr, (void*) serial);
                lorieWakeServer();
                break;
            }
            case EVENT_LOCK_KEYS_STATE: {
                auto *copy = (lorieEvent*) calloc(1, sizeof(lorieEvent));
                memcpy(copy, &e, sizeof(e));
                QueueWorkProc(+[](__unused ClientPtr pClient, void *closure) -> Bool {
                    // This must be done only on X server thread (touches XKB state directly).
                    auto *e = (lorieEvent*) closure;
                    lorieSyncLockKeysState(e->lockKeysState.state);
                    free(e);
                    return TRUE;
                }, nullptr, copy);
                lorieWakeServer();
                break;
            }
        }

        int n;
        if (ioctl(fd, FIONREAD, &n) >= 0 && n > sizeof(e))
            goto again;
    }
}

void lorieSendClipboardData(const char* data) {
    if (data && conn_fd != -1) {
        size_t len = strlen(data);
        lorieEvent e = { .clipboardSend = { .t = EVENT_CLIPBOARD_SEND, .count = (uint32_t) len } };
        write(conn_fd, &e, sizeof(e));
        write(conn_fd, data, len);
    }
}

void lorieSendSyncReply(uint32_t serial) {
    if (conn_fd != -1) {
        lorieEvent e = { .sync = { .t = EVENT_SYNC_REPLY, .serial = serial } };
        write(conn_fd, &e, sizeof(e));
    }
}

void lorieSendHeartbeat(void) {
    if (conn_fd != -1) {
        lorieEvent e = { .type = EVENT_HEARTBEAT };
        write(conn_fd, &e, sizeof(e));
    }
}

void lorieRequestClipboard(void) {
    if (conn_fd != -1) {
        lorieEvent e = { .type = EVENT_CLIPBOARD_REQUEST };
        write(conn_fd, &e, sizeof(e));
    }
}

bool lorieConnectionAlive(int fd) {
    if (fd == -1)
        return false;

    // Check if socket is closed or has errors.
    struct pollfd p = { .fd = fd, .events = POLLIN | POLLHUP | POLLERR | POLLRDHUP };
    return !(poll(&p, 1, 0) == 1 && (p.revents & (POLLERR | POLLNVAL | POLLRDHUP | POLLHUP)));
}

void lorieSendSharedServerState(int memfd) {
    if (conn_fd != -1) {
        lorieEvent e = { .type = EVENT_SHARED_SERVER_STATE };
        write(conn_fd, &e, sizeof(e));
        ancil_send_fd(conn_fd, memfd);
    }
}

bool lorieStartRenderer(struct lorie_shared_server_state* shared, struct lorie_renderer_state** state) {
    *state = &renderer;
    return renderer.init(vm, shared);
}

void lorieWakeRenderer(void) {
    pthread_cond_signal(&renderer.stateCond);
}

void lorieRegisterBuffer(LorieBuffer* buffer) {
    if (buffer)
        renderer.addBuffer(buffer);
}

void lorieUnregisterBuffer(LorieBuffer* buffer) {
    if (buffer)
        renderer.removeBuffer(LorieBuffer_description(buffer)->id);
}

void lorieSendShownChanged(void) {
    QueueWorkProc(+[](__unused ClientPtr pClient, __unused void *closure) -> Bool {
        if (conn_fd != -1) {
            lorieEvent e = { .type = EVENT_SHOWN_CHANGED };
            write(conn_fd, &e, sizeof(e));
        }
        return TRUE;
    }, nullptr, nullptr);
    lorieWakeServer();
}

static void windowChanged(JNIEnv *env, __unused jobject cls, jobject surface) {
    ANativeWindow* window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    renderer.setWindow(window, window ? env->NewGlobalRef(surface) : nullptr);
}

static void cursorWindowChanged(JNIEnv *env, __unused jobject cls, jobject surface) {
    ANativeWindow* window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    renderer.setCursorWindow(window, window ? env->NewGlobalRef(surface) : nullptr);
}

void lorieWindowChanged(ANativeWindow* window) {
    renderer.setWindow(window, nullptr);
}

void lorieCursorWindowChanged(ANativeWindow* window) {
    renderer.setCursorWindow(window, nullptr);
}

bool lorieActivityIsConnected(void) {
    return conn_fd != -1;
}

extern "C" void DDXNotifyFocusChanged(void) {
    if (conn_fd != -1) {
        lorieEvent e = { .type = EVENT_WINDOW_FOCUS_CHANGED };
        write(conn_fd, &e, sizeof(e));
    }
}

int lorieCreateXConnection(void) {
    int client[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, client);
    QueueWorkProc(+[](__unused ClientPtr pClient, void *closure) -> Bool {
        InputThreadRegisterDev((int) (int64_t) closure, handleLorieEvents, nullptr);
        conn_fd = (int) (int64_t) closure;
        lorieActivityConnected();
        return TRUE;
    }, nullptr, (void*) (int64_t) client[1]);
    lorieWakeServer();
    return client[0];
}

static jobject adoptFd(JNIEnv *env, int fd) {
    jclass ParcelFileDescriptorClass = env->FindClass("android/os/ParcelFileDescriptor");
    jmethodID adopt = env->GetStaticMethodID(ParcelFileDescriptorClass, "adoptFd", "(I)Landroid/os/ParcelFileDescriptor;");
    return env->CallStaticObjectMethod(ParcelFileDescriptorClass, adopt, fd);
}

static jobject getXConnection(JNIEnv *env, __unused jobject cls) {
    return adoptFd(env, lorieCreateXConnection());
}

int lorieCreateLogcatOutput(void) {
    const char *debug = getenv("TERMUX_X11_DEBUG");
    if (debug && !strcmp(debug, "1")) {
        pthread_t t;
        int p[2];
        pipe(p);
        fchmod(p[1], 0777);
        pthread_create(&t, nullptr, +[](void *arg) -> void* {
            char buffer[4096];
            size_t len;
            while((len = read((int) (int64_t) arg, buffer, 4096)) >=0)
                write(2, buffer, len);
            close((int) (int64_t) arg);
            return nullptr;
        }, (void*) (uint64_t) p[0]);
        return p[1];
    }
    return -1;
}

static jobject getLogcatOutput(JNIEnv *env, __unused jobject cls) {
    int fd = lorieCreateLogcatOutput();
    return fd != -1 ? adoptFd(env, fd) : nullptr;
}

void lorieReportFatalError(const char *message) {
    if (conn_fd != -1)
        return;

    QueueWorkProc(+[](__unused ClientPtr pClient, void *closure) -> Bool {
        // Runs the same teardown as any other FatalError, on the server's own thread.
        FatalError("%s", (char *) closure);
    }, nullptr, strdup(message));
    lorieWakeServer();
}

static void reportFatalError(JNIEnv *env, __unused jobject cls, jstring message) {
    const char *chars = env->GetStringUTFChars(message, nullptr);
    lorieReportFatalError(chars);
    env->ReleaseStringUTFChars(message, chars);
}

// Called from OsVendorInit() once the display number and "-tag" argument (if any) are resolved,
// so the port to knock on and the tag to report back to Java are already known.
void lorieListenForKnocks(int port, const char *tag) {
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = { .s_addr = INADDR_ANY } };
    int fd, reuse = 1;

    host->setDocumentTag(tag);

    // Even in the case if it will fail for some reason everything will work fine
    // But connection will be delayed a bit

    if ((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        log(ERROR, "Failed to create the knock-listening socket: %s", strerror(errno));
        host->sendBroadcastDelayed();
        return;
    }

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));

    if (bind(fd, (struct sockaddr *) &address, sizeof(address)) < 0) {
        log(ERROR, "Failed to bind the knock-listening socket to port %d: %s", port, strerror(errno));
        close(fd);
        host->sendBroadcastDelayed();
        return;
    }

    if (listen(fd, 5) < 0) {
        log(ERROR, "Failed to listen on the knock-listening socket: %s", strerror(errno));
        close(fd);
        host->sendBroadcastDelayed();
        return;
    }

    SetNotifyFd(fd, +[](int fd, int ready, __unused void *data) {
        struct sockaddr_in address;
        socklen_t addrlen = sizeof(address);
        uint8_t buffer[512] = {0};
        int client, count;

        if (ready & X_NOTIFY_ERROR) {
            RemoveNotifyFd(fd);
            close(fd);
            return;
        }

        if ((client = accept(fd, (struct sockaddr *) &address, &addrlen)) < 0) {
            log(ERROR, "Failed to accept a connection on the knock-listening socket: %s", strerror(errno));
            return;
        }

        if (poll((struct pollfd[]) {{ .fd = client, .events = POLLIN }}, 1, 200) > 0 &&
            (count = recv(client, buffer, sizeof(buffer), MSG_DONTWAIT)) > 0 &&
            !memcmp(buffer, MAGIC, min(count, sizeof(MAGIC)))) {
            log(DEBUG, "New client connection!\n");
            host->sendBroadcast();
        }
        close(client);
    }, X_NOTIFY_READ, NULL);

    host->sendBroadcastDelayed();
}

void registerCmdEntryPointNatives(JNIEnv *env) {
    static JNINativeMethod methods[] = {
            {"start", "([Ljava/lang/String;)Z", (void *) &start},
            {"getXConnection", "()Landroid/os/ParcelFileDescriptor;", (void *) &getXConnection},
            {"windowChanged", "(Landroid/view/Surface;)V", (void *) &windowChanged},
            {"cursorWindowChanged", "(Landroid/view/Surface;)V", (void *) &cursorWindowChanged},
            {"isCursorOverlayEnabled", "()Z", (void *) +[]() -> jboolean { return lorieCursorOverlayEnabled(); }},
            {"setCursorOverlayEnabled", "(Z)V", (void *) +[](JNIEnv*, jclass, jboolean enabled) { lorieSetCursorOverlayEnabled(enabled); }},
            {"setCursorScale", "(F)V", (void *) +[](JNIEnv*, jclass, jfloat scale) { lorieSetCursorScale(scale); }},
            {"getLogcatOutput", "()Landroid/os/ParcelFileDescriptor;", (void *) &getLogcatOutput},
            {"reportFatalError", "(Ljava/lang/String;)V", (void *) &reportFatalError},
            {"connected", "()Z", (void *) +[]() -> jboolean { return conn_fd != -1; }}, // @CriticalNative
    };
    jclass cls = env->FindClass("com/termux/x11/CmdEntryPoint");
    env->RegisterNatives(cls, methods, sizeof(methods)/sizeof(methods[0]));
}

void abort(void) {
    _exit(134);
}

void exit(int code) {
    _exit(code);
}
