#pragma clang diagnostic ignored "-Wunknown-pragmas"
#pragma clang diagnostic ignored "-Wstrict-prototypes"
#pragma ide diagnostic ignored "cppcoreguidelines-narrowing-conversions"
#pragma ide diagnostic ignored "cert-err34-c"
#pragma ide diagnostic ignored "ConstantConditionsOC"
#pragma ide diagnostic ignored "ConstantFunctionResult"
#pragma ide diagnostic ignored "bugprone-integer-division"
#pragma clang diagnostic ignored "-Wmissing-noreturn"
#pragma clang diagnostic ignored "-Wformat-nonliteral"

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <sys/eventfd.h>
#include <sys/errno.h>
#include <libxcvt/libxcvt.h>
#include <X11/X.h>
#include <X11/Xmd.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <present.h>
#include <sys/mman.h>
#include <dri3.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include "fb.h"
#include "inputstr.h"
#include "mipointer.h"
#include "micmap.h"
#include "miline.h"
#include "shmint.h"
#include "present_priv.h"
#include "misyncshm.h"
#include "glxserver.h"
#include "glxutil.h"
#include "glxconfigs.h"
#include "inpututils.h"
#include "exa_priv.h"
#include <poll.h>
#include "glamor.h"
#include "drm_fourcc.h"
#include "opaque.h"

#include "lorie.h"

#define DRM_FORMAT_MOD_LINEAR 0

extern void android_shmem_sysv_shm_force(uint8_t enable);

#define unused __attribute__((unused))
#define log(prio, ...) __android_log_print(ANDROID_LOG_ ## prio, "LorieNative", __VA_ARGS__)

extern DeviceIntPtr lorieMouse, lorieKeyboard;

#define CREATE_PIXMAP_USAGE_LORIEBUFFER_BACKED 5

struct vblank {
    struct xorg_list link;
    uint64_t id, msc;
};

static struct present_screen_info loriePresentInfo;
static dri3_screen_info_rec lorieDri3Info;
static ExaDriverRec lorieExa;
static void loriePrepareAccessReg(PixmapPtr pPix, int index, RegionPtr reg);
static void lorieRenderInit(ScreenPtr pScreen);
static LorieBuffer *lorieGlamorRootBuffer;
#define lorieRootBuffer() (pvfb->glamor ? lorieGlamorRootBuffer : LORIE_BUFFER_FROM_PIXMAP(pScreenPtr->devPrivate))
static DevPrivateKeyRec lorieGlamorBufferKey;
static DestroyPixmapProcPtr lorieGlamorSavedDestroyPixmap;
static CreatePixmapProcPtr lorieGlamorSavedCreatePixmap;
static Bool lorieGlamorDestroyPixmap(PixmapPtr pixmap);
static PixmapPtr lorieGlamorCreatePixmap(ScreenPtr screen, int width, int height, int depth, unsigned usage);
static Bool lorieAccelInit(ScreenPtr screen);

typedef struct {
    DamagePtr damage;
    OsTimerPtr fpsTimer;

    SetWindowPixmapProcPtr SetWindowPixmap;
    CloseScreenProcPtr CloseScreen;

    int eventFd, stateFd;

    struct lorie_shared_server_state* shared;
    struct lorie_renderer_state* state;
    struct {
        Bool legacyDrawing;
        uint32_t width, height;
        char name[1024];
        uint32_t framerate;
    } root;

    Bool dri3;
    Bool glamor;

    uint64_t vblank_interval;
    struct xorg_list vblank_queue;
    uint64_t current_msc;

    Bool requestLockHeld;
} lorieScreenInfo;

ScreenPtr pScreenPtr;
static lorieScreenInfo lorieScreen = {
        .stateFd = -1,
        .root.width = 1280,
        .root.height = 1024,
        .root.framerate = 30,
        .root.name = "screen",
        .dri3 = TRUE,
        .vblank_queue = { &lorieScreen.vblank_queue, &lorieScreen.vblank_queue },
}, *pvfb = &lorieScreen;
static char *xstartup = NULL;
static char **xstartupArgv = NULL;
static char *documentTag = NULL;

typedef struct {
    LorieBuffer *buffer;
    bool flipped, wasLocked, imported;
    void *locked;
    void *mem;
    RegionRec swapped;
} LoriePixmapPriv;

#define LORIE_PIXMAP_PRIV_FROM_PIXMAP(pixmap) (pixmap ? ((LoriePixmapPriv*) exaGetPixmapDriverPrivate(pixmap)) : NULL)
#define LORIE_BUFFER_FROM_PIXMAP(pixmap) (pixmap ? ((LoriePixmapPriv*) exaGetPixmapDriverPrivate(pixmap))->buffer : NULL)
#define LORIE_GLAMOR_PRIV_FROM_PIXMAP(pixmap) ((LoriePixmapPriv*) dixLookupPrivate(&(pixmap)->devPrivates, &lorieGlamorBufferKey))

static LorieBuffer *lorieEnsureGpuSampleable(PixmapPtr pixmap, int8_t type) {
    LoriePixmapPriv *priv = LORIE_PIXMAP_PRIV_FROM_PIXMAP(pixmap);
    const LorieBuffer_Desc *desc;
    if (!priv || !priv->buffer || priv->mem)
        return NULL;

    desc = LorieBuffer_description(priv->buffer);
    if (desc->type == LORIEBUFFER_REGULAR) {
        LorieBuffer_convert(priv->buffer, type, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM);
        if (desc->type != LORIEBUFFER_REGULAR) {
            // LorieBuffer_convert does not report status but it does not let the type change in the case of error.
            pScreenPtr->ModifyPixmapHeader(pixmap, 0, 0, 0, 0, desc->stride * 4, NULL);
            LorieBuffer_lock(priv->buffer, &priv->locked);
        }
    }

    return desc->type == type ? priv->buffer : NULL;
}

static Bool lorieServerDebugEnabled = FALSE;

void OsVendorInit(void) {
    if (lorieScreen.stateFd != -1) // already initialized
        return;

    lorieServerDebugEnabled = getenv("TERMUX_X11_DEBUG") != NULL;

    if (-1 == (lorieScreen.stateFd = LorieBuffer_createRegion("xserver", sizeof(*lorieScreen.shared)))) {
        dprintf(2, "FATAL: Failed to allocate server state.\n");
        _exit(1);
    }

    if (!(lorieScreen.shared = mmap(NULL, sizeof(*lorieScreen.shared), PROT_READ|PROT_WRITE, MAP_SHARED, lorieScreen.stateFd, 0))) {
        dprintf(2, "FATAL: Failed to map server state.\n");
        _exit(1);
    }

    if (lorieStartRenderer(lorieScreen.shared, &lorieScreen.state))
        lorieScreen.root.legacyDrawing = TRUE;
    lorieListenForKnocks(documentTag ? DOCUMENT_PORT_BASE + atoi(display) : PORT, documentTag);
}

void lorieActivityConnected(void) {
    pvfb->state->drawRequested = pvfb->state->cursor.updated = true;
    lorieSendSharedServerState(pvfb->stateFd);
}

static Bool TrueNoop() { return TRUE; }
static Bool FalseNoop() { return FALSE; }
static void VoidNoop() {}

void ddxGiveUp(unused enum ExitCode error) {
    log(ERROR, "Server stopped (%d)", error);
    CloseWellKnownConnections();
    UnlockServer();
    exit(error);
}

static void* ddxReadyThread(unused void* cookie) {
    if ((xstartup || xstartupArgv) && serverGeneration == 1) {
        pid_t pid = fork();

        if (!pid) {
            char DISPLAY[16] = "";
            sprintf(DISPLAY, ":%s", display);
            setenv("DISPLAY", DISPLAY, 1);

#define INHERIT_VAR(v) char *v = getenv("XSTARTUP_" #v); if (v && strlen(v)) setenv(#v, v, 1); unsetenv("XSTARTUP_" #v);
            INHERIT_VAR(CLASSPATH)
            INHERIT_VAR(LD_LIBRARY_PATH)
            INHERIT_VAR(LD_PRELOAD)
#undef INHERIT_VAR

            if (xstartupArgv) {
                execvp(xstartupArgv[0], xstartupArgv);
                dprintf(2, "Failed to start command `%s`: %s\n", xstartupArgv[0], strerror(errno));
                abort();
            }

            execlp(xstartup, xstartup, NULL);
            execlp("sh", "sh", "-c", xstartup, NULL);
            dprintf(2, "Failed to start command `sh -c \"%s\"`: %s\n", xstartup, strerror(errno));
            abort();
        } else {
            int status;
            do {
                pid_t w = waitpid(pid, &status, 0);
                if (w == -1) {
                    perror("waitpid");
                    GiveUp(SIGKILL);
                }

                if (WIFEXITED(status)) {
                    printf("%d exited, status=%d\n", w, WEXITSTATUS(status));
                } else if (WIFSIGNALED(status)) {
                    printf("%d killed by signal %d\n", w, WTERMSIG(status));
                } else if (WIFSTOPPED(status)) {
                    printf("%d stopped by signal %d\n", w, WSTOPSIG(status));
                } else if (WIFCONTINUED(status)) {
                    printf("%d continued\n", w);
                }
            } while (!WIFEXITED(status) && !WIFSIGNALED(status));
            GiveUp(SIGINT);
        }
    }

    return NULL;
}

Bool drawSquares(unused ClientPtr client, unused void *closure) {
    static const CARD32 colors[] = {0xFF0000, 0x00FF00, 0x0000FF};
    DrawablePtr root = &pScreenPtr->root->drawable;
    GCPtr gc = GetScratchGC(root->depth, pScreenPtr);
    int l = min(root->width, root->height) / 4;

    if (!gc)
        return FALSE;

    for (int i = 0; i < 3; i++) {
        ChangeGCVal foreground = { .val = colors[i] };
        xRectangle rect = { (root->width - l) / 2 + (i - 1) * (l / 3), (root->height - l) / 2 + (i - 1) * (l / 3), l, l };

        ChangeGC(NullClient, gc, GCForeground, &foreground);
        ValidateGC(root, gc);
        gc->ops->PolyFillRect(root, gc, 1, &rect);
    }

    FreeScratchGC(gc);
    return FALSE;
}

void ddxReady(void) {
    CursorVisible = TRUE;
    pScreenPtr->DisplayCursor(lorieMouse, pScreenPtr, rootCursor);
    if (NoListenAll)
        return;
    if (!xstartupArgv) {
        if (xstartup && !strlen(xstartup)) // allow overriding $TERMUX_X11_XSTARTUP with empty xstartup arg
            return;
        if (!xstartup || !strlen(xstartup))
            xstartup = getenv("TERMUX_X11_XSTARTUP");
        if (!xstartup || !strlen(xstartup))
            return;
    }

    pthread_t t;
    pthread_create(&t, NULL, ddxReadyThread, NULL);
}

void OsVendorFatalError(const char *f, va_list args) {
    __android_log_vprint(ANDROID_LOG_ERROR, "LorieNative", f, args);
}

#if defined(DDXBEFORERESET)
void ddxBeforeReset(void) {}
#endif

#if INPUTTHREAD
/** This function is called in Xserver/os/inputthread.c when starting
    the input thread. */
void ddxInputThreadInit(void) {}
#endif

void ddxUseMsg(void) {
    ErrorF("-xstartup \"command\"\n");
    ErrorF("-- command args...     start `command` after server startup\n");
    ErrorF("-legacy-drawing        use legacy drawing, without using AHardwareBuffers\n");
    ErrorF("-force-bgra            force flipping colours (RGBA->BGRA)\n");
    ErrorF("-disable-dri3          disabling DRI3 support (to let lavapipe work)\n");
    ErrorF("-force-sysvshm         force using SysV shm syscalls\n");
    ErrorF("-check-drawing         run server only able to draw some test image (for testing if rendering root window works or not),\n");
    ErrorF("-glamor, -no-glamor    enable or disable glamor (GPU 2D acceleration), disabled by default\n");
    ErrorF("-tag tag               open this display in a separate Android window identified by tag\n");
}

int ddxProcessArgument(unused int argc, unused char *argv[], unused int i) {
    if (strcmp(argv[i], "-xstartup") == 0) {  /* -xstartup "command" */
        CHECK_FOR_REQUIRED_ARGUMENTS(1);
        if (xstartupArgv) {
            UseMsg();
            FatalError("-xstartup and -- are mutually exclusive\n");
        }
        xstartup = argv[++i];
        return 2;
    }

    if (strcmp(argv[i], "--") == 0) {  /* -- command args...: everything after goes verbatim into xstartupArgv */
        CHECK_FOR_REQUIRED_ARGUMENTS(1);
        if (xstartup) {
            UseMsg();
            FatalError("-xstartup and -- are mutually exclusive\n");
        }
        int n = argc - i - 1;
        xstartupArgv = calloc(n + 1, sizeof(char*)); /* argv passed to us isn't guaranteed NULL-terminated past argc */
        memcpy(xstartupArgv, &argv[i + 1], n * sizeof(char*));
        return argc - i;
    }

    if (strcmp(argv[i], "-legacy-drawing") == 0) {
        pvfb->root.legacyDrawing = TRUE;
        return 1;
    }

    if (strcmp(argv[i], "-force-bgra") == 0)
        return 1;

    if (strcmp(argv[i], "-disable-dri3") == 0) {
        pvfb->dri3 = FALSE;
        return 1;
    }

    if (strcmp(argv[i], "-force-sysvshm") == 0) {
        android_shmem_sysv_shm_force(1);
        return 1;
    }

    if (strcmp(argv[i], "-check-drawing") == 0) {
        NoListenAll = TRUE;
        QueueWorkProc(drawSquares, NULL, NULL);
        return 1;
    }

    if (strcmp(argv[i], "-disable-gpu-present") == 0) {
        log(WARN, "-disable-gpu-present is deprecated and should not be used, it does nothing");
        return 1;
    }

    if (strcmp(argv[i], "-glamor") == 0 || strcmp(argv[i], "-no-glamor") == 0) {
        pvfb->glamor = strcmp(argv[i], "-glamor") == 0;
        return 1;
    }

    if (strcmp(argv[i], "-tag") == 0) {  /* -tag tag */
        CHECK_FOR_REQUIRED_ARGUMENTS(1);
        documentTag = argv[++i];
        return 2;
    }

    return 0;
}

static RRModePtr lorieCvt(int width, int height, int framerate) {
    struct libxcvt_mode_info *info;
    char name[128];
    xRRModeInfo modeinfo = {0};
    RRModePtr mode;

    info = libxcvt_gen_mode_info(width, height, framerate, 0, 0);

    snprintf(name, sizeof name, "%dx%d", info->hdisplay, info->vdisplay);
    modeinfo.nameLength = strlen(name);
    modeinfo.width      = info->hdisplay;
    modeinfo.height     = info->vdisplay;
    modeinfo.dotClock   = info->dot_clock * 1000.0;
    modeinfo.hSyncStart = info->hsync_start;
    modeinfo.hSyncEnd   = info->hsync_end;
    modeinfo.hTotal     = info->htotal;
    modeinfo.vSyncStart = info->vsync_start;
    modeinfo.vSyncEnd   = info->vsync_end;
    modeinfo.vTotal     = info->vtotal;
    modeinfo.modeFlags  = info->mode_flags;

    mode = RRModeGet(&modeinfo, name);
    free(info);
    return mode;
}

static Bool lorieCursorFromMouse(DeviceIntPtr pDev) {
    return !pDev || GetMaster(pDev, MASTER_POINTER) == inputInfo.pointer;
}

void lorieSetCursorVisible(Bool visible) {
    pvfb->state->cursor.visible = visible;
    pvfb->state->cursor.moved = TRUE;
    lorieWakeRenderer();
}

static void lorieMoveCursor(DeviceIntPtr pDev, unused ScreenPtr pScr, int x, int y) {
    if (!lorieCursorFromMouse(pDev))
        return;

    pvfb->shared->cursor.x = x;
    pvfb->shared->cursor.y = y;
    pvfb->state->cursor.moved = TRUE;
    // No need to explicitly lock the mutex, it will cause waiting for rendering to be finished.
    // We are simply signaling the renderer in the case if it sleeps.
    lorieWakeRenderer();
}

static void lorieConvertCursor(CursorPtr pCurs, uint32_t *data) {
    CursorBitsPtr bits = pCurs->bits;
    if (bits->argb) {
        for (int i = 0; i < bits->width * bits->height; i++) {
            /* Convert bgra to rgba */
            CARD32 p = bits->argb[i];
            data[i] = (p & 0xFF000000) | ((p & 0x00FF0000) >> 16) | (p & 0x0000FF00) | ((p & 0x000000FF) << 16);
        }
    } else {
        uint32_t d, fg, bg, *p;
        int x, y, stride, i, bit;

        p = data;
        fg = ((pCurs->foreBlue & 0xff00) << 8) | (pCurs->foreGreen & 0xff00) | (pCurs->foreRed >> 8);
        bg = ((pCurs->backBlue & 0xff00) << 8) | (pCurs->backGreen & 0xff00) | (pCurs->backRed >> 8);
        stride = BitmapBytePad(bits->width);
        for (y = 0; y < bits->height; y++)
            for (x = 0; x < bits->width; x++) {
                i = y * stride + x / 8;
                bit = 1 << (x & 7);
                d = (bits->source[i] & bit) ? fg : bg;
                d = (bits->mask[i] & bit) ? d | 0xff000000 : 0x00000000;
                *p++ = d;
            }
    }
}

static void lorieSetCursor(DeviceIntPtr pDev, unused ScreenPtr pScr, CursorPtr pCurs, int x0, int y0) {
    CursorBitsPtr bits = pCurs ? pCurs->bits : NULL;
    if (!lorieCursorFromMouse(pDev))
        return;

    if (pCurs && (pCurs->bits->width >= 512 || pCurs->bits->height >= 512))
        // We do not have enough memory allocated for such a big cursor, let's display default "X" cursor
        pCurs = rootCursor;

    pthread_mutex_lock(&pvfb->state->cursor.lock);
    if (pCurs && bits) {
        pvfb->shared->cursor.xhot = bits->xhot;
        pvfb->shared->cursor.yhot = bits->yhot;
        pvfb->shared->cursor.width = bits->width;
        pvfb->shared->cursor.height = bits->height;
        lorieConvertCursor(pCurs, pvfb->state->cursor.bits);
    } else {
        pvfb->shared->cursor.xhot = pvfb->shared->cursor.yhot = 0;
        pvfb->shared->cursor.width = pvfb->shared->cursor.height = 0;
    }
    pvfb->state->cursor.updated = true;
    pthread_mutex_unlock(&pvfb->state->cursor.lock);

    lorieMoveCursor(NULL, NULL, x0, y0);
}

static miPointerSpriteFuncRec loriePointerSpriteFuncs = {
    .RealizeCursor = TrueNoop,
    .UnrealizeCursor = TrueNoop,
    .SetCursor = lorieSetCursor,
    .MoveCursor = lorieMoveCursor,
    .DeviceCursorInitialize = TrueNoop,
    .DeviceCursorCleanup = VoidNoop
};

static miPointerScreenFuncRec loriePointerCursorFuncs = {
    .CursorOffScreen = FalseNoop,
    .CrossScreen = VoidNoop,
    .WarpCursor = miPointerWarpCursor
};

static void loriePerformVblanks(void);
static void lorieCollectDamage(void);

static void lorieRequestLockTake(void) {
    if (pvfb->requestLockHeld)
        return;
    pthread_mutex_lock(&pvfb->state->lock);
    pvfb->requestLockHeld = TRUE;
}

static void lorieRequestLockRelease(void) {
    if (!pvfb->requestLockHeld)
        return;
    pvfb->requestLockHeld = FALSE;
    // The renderer uploads only the rows marked damaged, so every row written so far must be marked before it gets the lock.
    if (pvfb->root.legacyDrawing)
        lorieCollectDamage();
    pthread_mutex_unlock(&pvfb->state->lock);

    if (!pvfb->state->rendererWaiting)
        return;

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_nsec += 100000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    for (uint32_t v; (v = __atomic_load_n(&pvfb->state->rendererWaiting, __ATOMIC_ACQUIRE)); )
        if (syscall(SYS_futex, &pvfb->state->rendererWaiting, FUTEX_WAIT_BITSET, v, &deadline, NULL, FUTEX_BITSET_MATCH_ANY) == -1 && errno == ETIMEDOUT)
            break;

    pvfb->state->rendererWaiting = FALSE;
}

void ddxRequestDone(void) {
    if (!pvfb || !pvfb->state)
        return;

    lorieRequestLockRelease();
}

static void lorieBlockHandler(__unused void *data, __unused void *timeout) {
    ddxRequestDone();
}

// Called by the renderer holding state->lock, right before the GPU reads the root window.
// Unlocking and locking the buffer is what brings the CPU writes over to the GPU on some devices.
void lorieSyncRootForGpu(uint64_t id) {
    PixmapPtr root = pScreenPtr && pScreenPtr->root && !pvfb->glamor ? pScreenPtr->GetWindowPixmap(pScreenPtr->root) : NULL;
    LoriePixmapPriv* priv = LORIE_PIXMAP_PRIV_FROM_PIXMAP(root);
    const LorieBuffer_Desc* desc = priv && priv->buffer ? LorieBuffer_description(priv->buffer) : NULL;

    if (pvfb->glamor) {
        lorieGlamorWaitRootSync();
        return;
    }

    if (!desc || desc->id != id || desc->type != LORIEBUFFER_AHARDWAREBUFFER || !priv->locked)
        return;

    LorieBuffer_unlock(priv->buffer);
    if (LorieBuffer_lock(priv->buffer, &priv->locked))
        FatalError("Failed to lock the root window buffer\n");
}

static void lorieMarkDamagedRows(RegionPtr region) {
    BoxPtr box = RegionRects(region);
    int y1 = -1, y2 = -1;

    for (int n = RegionNumRects(region); n--; box++) {
        if (box->y1 == y1 && box->y2 == y2)
            continue;

        y1 = box->y1;
        y2 = box->y2;
        for (int y = y1, bits; y < y2; y += bits) {
            bits = min(64 - y % 64, y2 - y);
            __atomic_fetch_or(&pvfb->state->damagedRows[y / 64], (bits == 64 ? ~0ULL : (1ULL << bits) - 1) << (y % 64), __ATOMIC_RELEASE);
        }
    }
}

static void lorieCollectDamage(void) {
    PixmapPtr root = pScreenPtr && pScreenPtr->root ? pScreenPtr->GetWindowPixmap(pScreenPtr->root) : NULL;
    LoriePixmapPriv* priv = root && !pvfb->glamor ? exaGetPixmapDriverPrivate(root) : NULL;

    if ((!pvfb->glamor && (!priv || !priv->buffer)) || !RegionNotEmpty(DamageRegion(pvfb->damage)))
        return;

    if (pvfb->glamor) {
        RegionPtr damage = DamageRegion(pvfb->damage);
        lorieGlamorResolve(glamor_get_pixmap_texture(pScreenPtr->devPrivate), LorieBuffer_getGLTextureId(lorieGlamorRootBuffer),
                           pvfb->root.width, pvfb->root.height, RegionRects(damage), RegionNumRects(damage), 2);
        lorieGlamorPublishRootSync();
    } else if (LorieBuffer_description(priv->buffer)->type == LORIEBUFFER_FD)
        lorieMarkDamagedRows(DamageRegion(pvfb->damage));
    DamageEmpty(pvfb->damage);
    pvfb->state->drawRequested = TRUE;
}

static Bool lorieRedraw(__unused ClientPtr pClient, __unused void *closure) {
    LoriePixmapPriv* priv;
    LorieBuffer *buffer;
    PixmapPtr root = pScreenPtr && pScreenPtr->root ? pScreenPtr->GetWindowPixmap(pScreenPtr->root) : NULL;

    lorieRequestLockRelease();
    pvfb->current_msc++;
    loriePerformVblanks();

    pvfb->state->waitForNextFrame = false;

    if (!lorieConnectionAlive(conn_fd) || !pvfb->state->surfaceAvailable)
        return TRUE;

    priv = !root ? NULL : pvfb->glamor ? LORIE_GLAMOR_PRIV_FROM_PIXMAP(root) : exaGetPixmapDriverPrivate(root);
    buffer = priv && priv->buffer ? priv->buffer : pvfb->glamor ? lorieGlamorRootBuffer : NULL;

    if (!priv && !pvfb->glamor)
        // Impossible situation, but let's skip this step
        return TRUE;

    lorieCollectDamage();

    if (pvfb->state->drawRequested || pvfb->state->cursor.moved || pvfb->state->cursor.updated) {
        pvfb->state->rootWindowTextureID = LorieBuffer_description(buffer)->id;

        // Sending signal about pending root window changes to renderer thread.
        // We do not explicitly lock the pvfb->state->lock here because we do not want to wait
        // for all drawing operations to be finished.
        // Renderer thread will check the `drawRequested` flag right before going to sleep.
        lorieWakeRenderer();
    }

    return TRUE;
}

static CARD32 lorieFramecounter(unused OsTimerPtr timer, unused CARD32 time, unused void *arg) {
    if (pvfb->state->renderedFrames)
        log(INFO, "%d frames in 5.0 seconds = %.1f FPS",
            pvfb->state->renderedFrames, ((float) pvfb->state->renderedFrames) / 5);
    pvfb->state->renderedFrames = 0;
    if (pvfb->glamor && lorieServerDebugEnabled)
        lorieGlamorDumpStats();
    return 5000;
}

static CARD32 lorieHeartbeat(unused OsTimerPtr timer, unused CARD32 time, unused void *arg) {
    lorieSendHeartbeat();
    return 1000;
}

static PixmapPtr lorieCreateRootPixmap(ScreenPtr pScreen, int width, int height) {
    PixmapPtr pixmap;

    if (!pvfb->glamor)
        return pScreen->CreatePixmap(pScreen, width, height, pScreen->rootDepth, CREATE_PIXMAP_USAGE_LORIEBUFFER_BACKED);

    pixmap = pScreen->CreatePixmap(pScreen, width, height, pScreen->rootDepth, 0);
    lorieGlamorRootBuffer = LorieBuffer_allocate(width, height, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM, LORIEBUFFER_AHARDWAREBUFFER);
    if (!pixmap || !lorieGlamorRootBuffer)
        return NULL;
    LorieBuffer_attachToGL(lorieGlamorRootBuffer);
    LorieBuffer_setRgbaContent(lorieGlamorRootBuffer);
    return pixmap;
}

static Bool lorieCreateScreenResources(ScreenPtr pScreen) {
    pScreen->devPrivate = lorieCreateRootPixmap(pScreen, pScreen->width, pScreen->height);
    if (!pScreen->devPrivate)
        FatalError("Couldn't create the root pixmap\n");

    pvfb->damage = DamageCreate(NULL, NULL, DamageReportNone, TRUE, pScreen, NULL);
    if (!pvfb->damage)
        FatalError("Couldn't setup damage\n");

    DamageRegister(&(*pScreen->GetScreenPixmap)(pScreen)->drawable, pvfb->damage);
    pvfb->fpsTimer = TimerSet(NULL, 0, 5000, lorieFramecounter, pScreen);
    lorieSendHeartbeat();
    TimerSet(NULL, 0, 1000, lorieHeartbeat, NULL);
    RegisterBlockAndWakeupHandlers(lorieBlockHandler, (ServerWakeupHandlerProcPtr) NoopDDA, NULL);

    lorieRegisterBuffer(lorieRootBuffer());

    return TRUE;
}

static Bool lorieCloseScreen(ScreenPtr pScreen) {
    pScreenPtr = NULL;
    if (pvfb->glamor) {
        lorieUnregisterBuffer(lorieGlamorRootBuffer);
        LorieBuffer_release(lorieGlamorRootBuffer);
        lorieGlamorRootBuffer = NULL;
    } else {
        pScreen->DestroyPixmap(pScreen->devPrivate);
        pScreen->devPrivate = NULL;
    }
    pScreen->CloseScreen = pvfb->CloseScreen;
    return pScreen->CloseScreen(pScreen);
}

void lorieSetWindowPixmap(WindowPtr pWindow, PixmapPtr newPixmap) {
    bool isRoot = pWindow == pScreenPtr->root;
    PixmapPtr oldPixmap = isRoot ? pScreenPtr->GetWindowPixmap(pWindow) : NULL;
    LoriePixmapPriv *old, *new;
    if (isRoot) {
        lorieRequestLockTake(); // the renderer locks the root window buffer too
        old = LORIE_PIXMAP_PRIV_FROM_PIXMAP(oldPixmap);
        new = LORIE_PIXMAP_PRIV_FROM_PIXMAP(newPixmap);
        if (old && old->buffer && old->locked) {
            LorieBuffer_unlock(old->buffer);
            old->locked = NULL;
            old->wasLocked = false;
        }
        if (new && new->buffer && !new->locked) {
            LorieBuffer_lock(new->buffer, &new->locked);
            new->wasLocked = false;
        }
    }

    pScreenPtr->SetWindowPixmap = pvfb->SetWindowPixmap;
    (*pScreenPtr->SetWindowPixmap) (pWindow, newPixmap);
    pvfb->SetWindowPixmap = pScreenPtr->SetWindowPixmap;
    pScreenPtr->SetWindowPixmap = lorieSetWindowPixmap;
}

static int lorieSetPixmapVisitWindow(WindowPtr window, void *data) {
    ScreenPtr screen = window->drawable.pScreen;

    if (screen->GetWindowPixmap(window) == data) {
        screen->SetWindowPixmap(window, screen->GetScreenPixmap(screen));
        return WT_WALKCHILDREN;
    }

    return WT_DONTWALKCHILDREN;
}

static Bool lorieRRScreenSetSize(ScreenPtr pScreen, CARD16 width, CARD16 height, unused CARD32 mmWidth, unused CARD32 mmHeight) {
    PixmapPtr oldPixmap, newPixmap;
    LorieBuffer *oldBuffer;
    BoxRec box = { 0, 0, width, height };

    // Drain all pending vblanks.
    loriePerformVblanks();

    // Restore root window pixmap.
    present_restore_screen_pixmap(pScreenPtr);

    SetRootClip(pScreen, ROOT_CLIP_NONE);

    pScreen->root->drawable.width = pvfb->root.width = pScreen->width = width;
    pScreen->root->drawable.height = pvfb->root.height = pScreen->height = height;
    pScreen->mmWidth = ((double) (width)) * 25.4 / monitorResolution;
    pScreen->mmHeight = ((double) (height)) * 25.4 / monitorResolution;

    oldPixmap = pScreen->GetScreenPixmap(pScreen);
    oldBuffer = lorieGlamorRootBuffer;
    newPixmap = lorieCreateRootPixmap(pScreen, width, height);
    pScreen->SetScreenPixmap(newPixmap);
    if (pvfb->damage) {
        DamageUnregister(pvfb->damage);
        DamageDestroy(pvfb->damage);
    }

    pvfb->damage = DamageCreate(NULL, NULL, DamageReportNone, TRUE, pScreen, NULL);
    if (!pvfb->damage)
        FatalError("Couldn't setup damage\n");

    DamageRegister(&newPixmap->drawable, pvfb->damage);

    if (oldPixmap) {
        GCPtr gc = GetScratchGC(newPixmap->drawable.depth, pScreen);
        if (gc) {
            ValidateGC(&newPixmap->drawable, gc);
            gc->ops->CopyArea(&oldPixmap->drawable, &newPixmap->drawable, gc, 0, 0, min(oldPixmap->drawable.width, newPixmap->drawable.width), min(oldPixmap->drawable.height, newPixmap->drawable.height), 0, 0);
            FreeScratchGC(gc);
        }
        TraverseTree(pScreen->root, lorieSetPixmapVisitWindow, oldPixmap);
        pScreen->DestroyPixmap(oldPixmap);
    }

    if (pvfb->glamor && oldBuffer) {
        lorieUnregisterBuffer(oldBuffer);
        LorieBuffer_release(oldBuffer);
    }
    lorieRegisterBuffer(lorieRootBuffer());

    pScreen->ResizeWindow(pScreen->root, 0, 0, width, height, NULL);
    RegionReset(&pScreen->root->winSize, &box);

    SetRootClip(pScreen, ROOT_CLIP_FULL);

    RRScreenSizeNotify(pScreen);
    update_desktop_dimensions();
    pvfb->state->cursor.moved = TRUE;

    return TRUE;
}

static Bool lorieRRCrtcSet(unused ScreenPtr pScreen, RRCrtcPtr crtc, RRModePtr mode, int x, int y,
               Rotation rotation, int numOutput, RROutputPtr *outputs) {
    return (crtc && mode) ? RRCrtcNotify(crtc, mode, x, y, rotation, NULL, numOutput, outputs) : FALSE;
}

static Bool lorieRRGetInfo(unused ScreenPtr pScreen, Rotation *rotations) {
    *rotations = RR_Rotate_0;
    return TRUE;
}

static Bool lorieRandRInit(ScreenPtr pScreen) {
    rrScrPrivPtr pScrPriv;
    RROutputPtr output;
    RRCrtcPtr crtc;
    RRModePtr mode;

    if (!RRScreenInit(pScreen))
       return FALSE;

    pScrPriv = rrGetScrPriv(pScreen);
    pScrPriv->rrGetInfo = lorieRRGetInfo;
    pScrPriv->rrCrtcSet = lorieRRCrtcSet;
    pScrPriv->rrScreenSetSize = lorieRRScreenSetSize;

    RRScreenSetSizeRange(pScreen, 1, 1, 32767, 32767);

    if (FALSE
        || !(mode = lorieCvt(pScreen->width, pScreen->height, pvfb->root.framerate))
        || !(crtc = RRCrtcCreate(pScreen, NULL))
        || !RRCrtcGammaSetSize(crtc, 256)
        || !(output = RROutputCreate(pScreen, pvfb->root.name, sizeof(pvfb->root.name), NULL))
        || (output->nameLength = strlen(output->name), FalseNoop())
        || !RROutputSetClones(output, NULL, 0)
        || !RROutputSetModes(output, &mode, 1, 0)
        || !RROutputSetCrtcs(output, &crtc, 1)
        || !RROutputSetConnection(output, RR_Connected)
        || !RRCrtcNotify(crtc, mode, 0, 0, RR_Rotate_0, NULL, 1, &output))
        return FALSE;
    return TRUE;
}

void lorieWakeServer(void) {
    // Wake the server if it sleeps.
    eventfd_write(pvfb->eventFd, 1);
}

static void lorieWorkingQueueCallback(int fd, int __unused ready, void __unused *data) {
    // Nothing to do here. It is needed to interrupt ospoll_wait.
    eventfd_t dummy;
    eventfd_read(fd, &dummy);
}

void lorieChoreographerFrameCallback(__unused long t, AChoreographer* d) {
    AChoreographer_postFrameCallback(d, (AChoreographer_frameCallback) lorieChoreographerFrameCallback, d);
    if (pScreenPtr) {
        QueueWorkProc(lorieRedraw, NULL, NULL);
        lorieWakeServer();
    }
}

static Bool lorieScreenInit(ScreenPtr pScreen, unused int argc, unused char **argv) {
    static int eventFd = -1;
    Bool glamor = pvfb->glamor;
    pScreenPtr = pScreen;

    if (eventFd == -1)
        eventFd = eventfd(0, EFD_CLOEXEC);

    pvfb->eventFd = eventFd;
    SetNotifyFd(eventFd, lorieWorkingQueueCallback, X_NOTIFY_READ, NULL);

    miSetZeroLineBias(pScreen, 0);
    pScreen->blackPixel = 0;
    pScreen->whitePixel = 1;

    pvfb->vblank_interval = 1000000 / pvfb->root.framerate;

    if (FALSE
          || !miSetVisualTypesAndMasks(24, ((1 << TrueColor) | (1 << DirectColor)), 8, TrueColor, 0xFF0000, 0x00FF00, 0x0000FF)
          || !miSetPixmapDepths()
          || !fbScreenInit(pScreen, NULL, pvfb->root.width, pvfb->root.height, monitorResolution, monitorResolution, 0, 32)
          || !(pScreen->CreateScreenResources = lorieCreateScreenResources) // Simply replace unneeded function
          || !(!pvfb->dri3 || dri3_screen_init(pScreen, &lorieDri3Info))
          || !fbPictureInit(pScreen, 0, 0)
          || !lorieAccelInit(pScreen)
          || !lorieRandRInit(pScreen)
          || !miPointerInitialize(pScreen, &loriePointerSpriteFuncs, &loriePointerCursorFuncs, TRUE)
          || !fbCreateDefColormap(pScreen)
          || !present_screen_init(pScreen, &loriePresentInfo))
        return FALSE;

    log(INFO, "glamor is %sabled", glamor ? "en" : "dis");

    pvfb->CloseScreen = pScreen->CloseScreen;
    pvfb->SetWindowPixmap = pScreenPtr->SetWindowPixmap;
    pScreen->CloseScreen = lorieCloseScreen;
    if (!glamor) {
        pScreen->SetWindowPixmap = lorieSetWindowPixmap;
        lorieRenderInit(pScreen);
    }

    ShmRegisterFbFuncs(pScreen);
    miSyncShmScreenInit(pScreen);

    return TRUE;
}                               /* end lorieScreenInit */

void lorieConfigureNotify(int width, int height, int framerate, size_t name_size, char* name) {
    ScreenPtr pScreen = pScreenPtr;
    RROutputPtr output = RRFirstOutput(pScreen);
    framerate = framerate ? framerate : 30;

    if (output && name) {
        // We should save this name in pvfb to make sure the name will be restored in the case if the server is being reset.
        memset(pvfb->root.name, 0, 1024);
        memset(output->name, 0, 1024);
        strncpy(pvfb->root.name, name, name_size < 1024 ? name_size : 1024);
        strncpy(output->name, name, name_size < 1024 ? name_size : 1024);
        output->name[1023] = '\0';
        output->nameLength = strlen(output->name);
    }

    if (output && width && height && (pScreen->width != width || pScreen->height != height || pvfb->root.framerate != framerate)) {
        CARD32 mmWidth, mmHeight;
        RRModePtr mode = lorieCvt(width, height, framerate);
        mmWidth = ((double) (mode->mode.width)) * 25.4 / monitorResolution;
        mmHeight = ((double) (mode->mode.width)) * 25.4 / monitorResolution;
        RROutputSetModes(output, &mode, 1, 0);
        RRCrtcNotify(RRFirstEnabledCrtc(pScreen), mode, 0, 0, RR_Rotate_0, NULL, 1, &output);
        RRScreenSizeSet(pScreen, mode->mode.width, mode->mode.height, mmWidth, mmHeight);

        log(VERBOSE, "New reported framerate is %d", framerate);
        pvfb->root.framerate = framerate;
        pvfb->vblank_interval = 1000000 / pvfb->root.framerate;
    }
}

void InitOutput(ScreenInfo * screen_info, int argc, char **argv) {
    int depths[] = { 1, 4, 8, 15, 16, 24, 32 };
    int bpp[] =    { 1, 8, 8, 16, 16, 32, 32 };
    int i;

    if (monitorResolution == 0)
        monitorResolution = 96;

    for(i = 0; i < ARRAY_SIZE(depths); i++) {
        screen_info->formats[i].depth = depths[i];
        screen_info->formats[i].bitsPerPixel = bpp[i];
        screen_info->formats[i].scanlinePad = BITMAP_SCANLINE_PAD;
    }

    screen_info->imageByteOrder = IMAGE_BYTE_ORDER;
    screen_info->bitmapScanlineUnit = BITMAP_SCANLINE_UNIT;
    screen_info->bitmapScanlinePad = BITMAP_SCANLINE_PAD;
    screen_info->bitmapBitOrder = BITMAP_BIT_ORDER;
    screen_info->numPixmapFormats = ARRAY_SIZE(depths);

    xorgGlxCreateVendor();
    lorieInitClipboard();

    if (-1 == AddScreen(lorieScreenInit, argc, argv)) {
        FatalError("Couldn't add screen\n");
    }
}

// This Present implementation mostly copies the one from `present/present_fake.c`
// The only difference is performing vblanks right before redrawing root window (in lorieRedraw) instead of using timers.
static RRCrtcPtr loriePresentGetCrtc(WindowPtr w) {
    return RRFirstEnabledCrtc(w->drawable.pScreen);
}

static int loriePresentGetUstMsc(__unused RRCrtcPtr crtc, uint64_t *ust, uint64_t *msc) {
    *ust = GetTimeInMicros();
    *msc = pvfb->current_msc;
    return Success;
}

static Bool loriePresentQueueVblank(__unused RRCrtcPtr crtc, uint64_t event_id, uint64_t msc) {
#pragma clang diagnostic push
#pragma ide diagnostic ignored "MemoryLeak" // it is not leaked, it is destroyed in lorieRedraw
    struct vblank* vblank = calloc (1, sizeof (*vblank));
    if (!vblank)
        return BadAlloc;

    *vblank = (struct vblank) { .id = event_id, .msc = msc };
    xorg_list_add(&vblank->link, &pvfb->vblank_queue);

    return Success;
#pragma clang diagnostic pop
}

static void loriePresentAbortVblank(__unused RRCrtcPtr crtc, uint64_t id, __unused uint64_t msc) {
    struct vblank *vblank, *tmp;

    xorg_list_for_each_entry_safe(vblank, tmp, &pvfb->vblank_queue, link) {
        if (vblank->id == id) {
            xorg_list_del(&vblank->link);
            free (vblank);
            break;
        }
    }
}

static void loriePerformVblanks(void) {
    struct vblank *vblank, *tmp;
    xorg_list_for_each_entry_safe(vblank, tmp, &pvfb->vblank_queue, link) {
        if (vblank->msc <= pvfb->current_msc) {
            present_event_notify(vblank->id, GetTimeInMicros(), pvfb->current_msc);
            xorg_list_del(&vblank->link);
            free (vblank);
        }
    }
}

Bool loriePresentFlip(__unused RRCrtcPtr crtc, __unused uint64_t event_id, __unused uint64_t target_msc, PixmapPtr pixmap, __unused Bool sync_flip) {
    LoriePixmapPriv* priv = pvfb->glamor ? LORIE_GLAMOR_PRIV_FROM_PIXMAP(pixmap) : (LoriePixmapPriv*) exaGetPixmapDriverPrivate(pixmap);
    if (!priv || !priv->buffer || priv->mem || pvfb->root.width != pixmap->drawable.width || pvfb->root.height != pixmap->drawable.height)
        return FALSE;

    const LorieBuffer_Desc *desc = LorieBuffer_description(priv->buffer);
    char *forceFlip = getenv("TERMUX_X11_FORCE_FLIP");
    if (desc->type == LORIEBUFFER_FD && priv->imported && !(forceFlip && strcmp(forceFlip, "1") == 0))
        return FALSE; // For some reason it does not work fine with turnip.

    // Regular buffers can not be shared to activity, we must explicitly convert LorieBuffer to FD or AHardwareBuffer
    if (!pvfb->glamor)
        lorieEnsureGpuSampleable(pixmap, pvfb->root.legacyDrawing ? LORIEBUFFER_FD : LORIEBUFFER_AHARDWAREBUFFER);

    if (desc->type != LORIEBUFFER_FD && desc->type != LORIEBUFFER_AHARDWAREBUFFER)
        return FALSE;

    lorieRegisterBuffer(priv->buffer);
    return TRUE;
}

void loriePresentAfterFlip(__unused RRCrtcPtr crtc, uint64_t event_id, uint64_t ust, uint64_t target_msc, __unused PixmapPtr pixmap) {
    // X server was patched to call this function right after finishing all present_flip shenanigans
    // Since we do not invoke DRM API or anything similar we do not need to implement this as callback
    // For some reason calling present_event_notify in BlockHandler or as QueueWorkProc/eventfd callback
    // adds some delay which may be easily avoided this way.
    static BoxRec box = { 0, 0, 1, 1 }; // lorieRedraw only checks if it is empty or not.
    RegionReset(DamageRegion(pvfb->damage), &box);
    pvfb->current_msc = min(pvfb->current_msc + 1, target_msc);
    present_event_notify(event_id, ust, pvfb->current_msc);
}

void loriePresentUnflip(__unused ScreenPtr screen, uint64_t event_id) {
    present_event_notify(event_id, 0, 0);
}

static struct present_screen_info loriePresentInfo = {
        .get_crtc = loriePresentGetCrtc,
        .get_ust_msc = loriePresentGetUstMsc,
        .queue_vblank = loriePresentQueueVblank,
        .abort_vblank = loriePresentAbortVblank,
        // check_flip is called only in present_check_flip_window during window reconfiguration.
        // The function should tell if pixmap can be used for flipping window.
        // Since there are no other drivers involved here we assume it always fits.
        .check_flip = TrueNoop,
        .flip = loriePresentFlip,
        .after_flip = loriePresentAfterFlip,
        .unflip = loriePresentUnflip,
};

void exaDDXDriverInit(__unused ScreenPtr pScreen) {}

void *lorieCreatePixmap(__unused ScreenPtr pScreen, int width, int height, __unused int depth, int usage_hint, __unused int bpp, int *new_fb_pitch) {
    LoriePixmapPriv *priv;
    size_t size = sizeof(LoriePixmapPriv);
    *new_fb_pitch = 0;

    priv = calloc(1, size);
    if (!priv)
        return NULL;

    RegionNull(&priv->swapped);
    if (width == 0 || height == 0)
        return priv;

    uint8_t type = usage_hint != CREATE_PIXMAP_USAGE_LORIEBUFFER_BACKED ? LORIEBUFFER_REGULAR : pvfb->root.legacyDrawing ? LORIEBUFFER_FD : LORIEBUFFER_AHARDWAREBUFFER;
    priv->buffer = LorieBuffer_allocate(width, height, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM, type);
    *new_fb_pitch = LorieBuffer_description(priv->buffer)->stride * 4;

    LorieBuffer_lock(priv->buffer, &priv->locked);
    if (!priv->buffer) {
        free(priv);
        return NULL;
    }

    return priv;
}

void lorieExaDestroyPixmap(__unused ScreenPtr pScreen, void *driverPriv) {
    LoriePixmapPriv *priv = driverPriv;
    if (priv->buffer) {
        if (priv->locked)
            LorieBuffer_unlock(priv->buffer);
        lorieUnregisterBuffer(priv->buffer);
        LorieBuffer_release(priv->buffer);
    }
    RegionUninit(&priv->swapped);
    free(priv);
}

Bool lorieModifyPixmapHeader(PixmapPtr pPix, __unused int w, __unused int h, __unused int depth, __unused int bitsPerbppPixel, __unused int devKind, __unused void *data) {
    LoriePixmapPriv *priv = exaGetPixmapDriverPrivate(pPix);
    if (priv && data)
        priv->mem = data;
    return FALSE;
}

static bool lorieHasRgbaContent(PixmapPtr pPix) {
    LoriePixmapPriv *priv = exaGetPixmapDriverPrivate(pPix);
    return priv && priv->buffer && LorieBuffer_description(priv->buffer)->rgbaContent;
}

typedef uint8_t lorieVec16 __attribute__((vector_size(16), aligned(4)));

static void lorieSwapRedBlue(uint32_t *dst, int dstStride, const uint32_t *src, int srcStride, int w, int h) {
#define LORIE_SWAP_RB(v) __builtin_shufflevector(v, v, 2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15)
    for (; h > 0; h--, dst += dstStride, src += srcStride) {
        int x = 0;
        for (; x + 16 <= w; x += 16) {
            lorieVec16 v[4];
            for (int i = 0; i < 4; i++)
                v[i] = *(const lorieVec16*) (src + x + i * 4);
            for (int i = 0; i < 4; i++)
                *(lorieVec16*) (dst + x + i * 4) = LORIE_SWAP_RB(v[i]);
        }
        for (; x + 4 <= w; x += 4) {
            lorieVec16 v = *(const lorieVec16*) (src + x);
            *(lorieVec16*) (dst + x) = LORIE_SWAP_RB(v);
        }
        for (; x < w; x++)
            dst[x] = (src[x] & 0xff00ff00) | ((src[x] >> 16) & 0xff) | ((src[x] & 0xff) << 16);
    }
#undef LORIE_SWAP_RB
}

static Bool lorieMapPixmap(PixmapPtr pPix, int index) {
    LoriePixmapPriv *priv = exaGetPixmapDriverPrivate(pPix);
    if (index == EXA_PREPARE_DEST && pScreenPtr->GetScreenPixmap(pScreenPtr) == pPix)
        lorieRequestLockTake();

    if (!priv->locked && !priv->mem) {
        int err = LorieBuffer_lock(priv->buffer, &priv->locked);
        if (err) {
            dprintf(2, "Failed to lock buffer, err %d\n", err);
            return FALSE;
        }
        priv->wasLocked = FALSE;
    } else
        priv->wasLocked = TRUE;

    return TRUE;
}

static void lorieUnmapPixmap(PixmapPtr pPix) {
    LoriePixmapPriv *priv = exaGetPixmapDriverPrivate(pPix);

    if (!priv->wasLocked) {
        LorieBuffer_unlock(priv->buffer);
        priv->locked = NULL;
        priv->wasLocked = FALSE;
    }
}

static void lorieSwapRegionRedBlue(PixmapPtr pPix, RegionPtr reg) {
    LoriePixmapPriv *priv = exaGetPixmapDriverPrivate(pPix);
    uint32_t *data = priv->locked ?: priv->mem;
    int stride = pPix->devKind / 4, n = RegionNumRects(reg);
    BoxPtr box = RegionRects(reg);
    if (!data)
        return;

    for (; n > 0; n--, box++) {
        uint32_t *p = data + box->y1 * stride + box->x1;
        lorieSwapRedBlue(p, stride, p, stride, box->x2 - box->x1, box->y2 - box->y1);
    }
}

Bool loriePrepareAccess(PixmapPtr pPix, int index) {
    LoriePixmapPriv *priv = exaGetPixmapDriverPrivate(pPix);
    if (!lorieMapPixmap(pPix, index))
        return FALSE;

    pPix->devPrivate.ptr = priv->locked ?: priv->mem;
    return TRUE;
}

static int lorieInRender;
static CompositeProcPtr lorieSavedComposite;
static GlyphsProcPtr lorieSavedGlyphs;
static TrapezoidsProcPtr lorieSavedTrapezoids;
static TrianglesProcPtr lorieSavedTriangles;

static const int lorieSwappedType[] = { [PIXMAN_TYPE_ARGB] = PIXMAN_TYPE_ABGR, [PIXMAN_TYPE_ABGR] = PIXMAN_TYPE_ARGB,
                                        [PIXMAN_TYPE_BGRA] = PIXMAN_TYPE_RGBA, [PIXMAN_TYPE_RGBA] = PIXMAN_TYPE_BGRA };

static Bool lorieIsSwappable(PicturePtr p) {
    return p && p->pDrawable && PICT_FORMAT_BPP(p->format) == 32
           && PICT_FORMAT_TYPE(p->format) < ARRAY_SIZE(lorieSwappedType) && lorieSwappedType[PICT_FORMAT_TYPE(p->format)];
}

static void lorieSwapSolid(PicturePtr p) {
    PictSolidFill *s = &p->pSourcePict->solidFill;
    CARD16 red = s->fullcolor.red;
    s->color = (s->color & 0xff00ff00) | ((s->color >> 16) & 0xff) | ((s->color & 0xff) << 16);
    s->fullcolor.red = s->fullcolor.blue;
    s->fullcolor.blue = red;
}

static Bool lorieIsSolid(PicturePtr *pics, int i) {
    for (int j = 0; j < i; j++)
        if (pics[j] == pics[i])
            return FALSE;
    return pics[i] && !pics[i]->pDrawable && pics[i]->pSourcePict->type == SourcePictTypeSolidFill;
}

enum { LORIE_RENDER_NONE, LORIE_RENDER_SWAP_SOLIDS, LORIE_RENDER_SWAP_FORMATS };

static int lorieRenderBegin(PicturePtr *pics, CARD32 *formats, int n, Bool foreign) {
    int rgba = 0, other = foreign, gradients = 0;
    for (int i = 0; i < n; i++) {
        PicturePtr p = pics[i];
        if (lorieIsSwappable(p))
            lorieHasRgbaContent(exaGetDrawablePixmap(p->pDrawable)) ? rgba++ : other++;
        else if (p && p->pDrawable && PICT_FORMAT_TYPE(p->format) != PICT_TYPE_A)
            other++;
        else if (p && !p->pDrawable && p->pSourcePict->type != SourcePictTypeSolidFill)
            gradients++;
    }

    if (lorieInRender || !rgba || other)
        return LORIE_RENDER_NONE;

    lorieInRender++;
    if (!gradients) {
        for (int i = 0; i < n; i++)
            if (lorieIsSolid(pics, i))
                lorieSwapSolid(pics[i]);
        return LORIE_RENDER_SWAP_SOLIDS;
    }

    for (int i = 0; i < n; i++) {
        CARD32 f = formats[i] = pics[i] ? pics[i]->format : 0;
        if (lorieIsSwappable(pics[i]))
            pics[i]->format = PICT_FORMAT(32, lorieSwappedType[PICT_FORMAT_TYPE(f)], PICT_FORMAT_A(f), PICT_FORMAT_R(f), PICT_FORMAT_G(f), PICT_FORMAT_B(f));
    }
    return LORIE_RENDER_SWAP_FORMATS;
}

static void lorieRenderEnd(PicturePtr *pics, CARD32 *formats, int n, int mode) {
    for (int i = n - 1; i >= 0; i--) {
        if (mode == LORIE_RENDER_SWAP_SOLIDS && lorieIsSolid(pics, i))
            lorieSwapSolid(pics[i]);
        else if (mode == LORIE_RENDER_SWAP_FORMATS && pics[i])
            pics[i]->format = formats[i];
    }
    lorieInRender--;
}

#define LORIE_RENDER(call, foreign, ...) do { \
    PicturePtr pics[] = { __VA_ARGS__ }; \
    CARD32 formats[ARRAY_SIZE(pics)]; \
    int mode = lorieRenderBegin(pics, formats, ARRAY_SIZE(pics), foreign); \
    call; \
    if (mode != LORIE_RENDER_NONE) \
        lorieRenderEnd(pics, formats, ARRAY_SIZE(pics), mode); \
} while (0)

static void lorieComposite(CARD8 op, PicturePtr pSrc, PicturePtr pMask, PicturePtr pDst, INT16 xSrc, INT16 ySrc,
                           INT16 xMask, INT16 yMask, INT16 xDst, INT16 yDst, CARD16 width, CARD16 height) {
    LORIE_RENDER(lorieSavedComposite(op, pSrc, pMask, pDst, xSrc, ySrc, xMask, yMask, xDst, yDst, width, height), FALSE, pSrc, pMask, pDst);
}

static void lorieGlyphs(CARD8 op, PicturePtr pSrc, PicturePtr pDst, PictFormatPtr maskFormat, INT16 xSrc, INT16 ySrc,
                        int nlist, GlyphListPtr list, GlyphPtr *glyphs) {
    Bool colorGlyphs = maskFormat && PICT_FORMAT_BPP(maskFormat->format) == 32;
    for (int i = 0; i < nlist; i++)
        colorGlyphs |= PICT_FORMAT_BPP(list[i].format->format) == 32;
    LORIE_RENDER(lorieSavedGlyphs(op, pSrc, pDst, maskFormat, xSrc, ySrc, nlist, list, glyphs), colorGlyphs, pSrc, pDst);
}

static void lorieTrapezoids(CARD8 op, PicturePtr pSrc, PicturePtr pDst, PictFormatPtr maskFormat, INT16 xSrc, INT16 ySrc,
                            int ntrap, xTrapezoid *traps) {
    LORIE_RENDER(lorieSavedTrapezoids(op, pSrc, pDst, maskFormat, xSrc, ySrc, ntrap, traps), FALSE, pSrc, pDst);
}

static void lorieTriangles(CARD8 op, PicturePtr pSrc, PicturePtr pDst, PictFormatPtr maskFormat, INT16 xSrc, INT16 ySrc,
                           int ntri, xTriangle *tris) {
    LORIE_RENDER(lorieSavedTriangles(op, pSrc, pDst, maskFormat, xSrc, ySrc, ntri, tris), FALSE, pSrc, pDst);
}

static void lorieRenderInit(ScreenPtr pScreen) {
    PictureScreenPtr ps = GetPictureScreen(pScreen);
    ExaGetScreenPriv(pScreen)->prepare_access_reg = loriePrepareAccessReg;
    lorieSavedComposite = ps->Composite, ps->Composite = lorieComposite;
    lorieSavedGlyphs = ps->Glyphs, ps->Glyphs = lorieGlyphs;
    lorieSavedTrapezoids = ps->Trapezoids, ps->Trapezoids = lorieTrapezoids;
    lorieSavedTriangles = ps->Triangles, ps->Triangles = lorieTriangles;
}

static void loriePrepareAccessReg(PixmapPtr pPix, int index, RegionPtr reg) {
    LoriePixmapPriv *priv = exaGetPixmapDriverPrivate(pPix);
    BoxRec bounds = { 0, 0, pPix->drawable.width, pPix->drawable.height };
    RegionRec todo;

    if (!ExaDoPrepareAccess(pPix, index) || lorieInRender || !lorieHasRgbaContent(pPix))
        return;

    RegionInit(&todo, &bounds, 1);
    if (reg)
        RegionIntersect(&todo, &todo, reg);
    RegionSubtract(&todo, &todo, &priv->swapped);
    lorieSwapRegionRedBlue(pPix, &todo);
    RegionUnion(&priv->swapped, &priv->swapped, &todo);
    RegionUninit(&todo);
}

void lorieFinishAccess(PixmapPtr pPix, __unused int index) {
    LoriePixmapPriv *priv = exaGetPixmapDriverPrivate(pPix);
    lorieSwapRegionRedBlue(pPix, &priv->swapped);
    RegionEmpty(&priv->swapped);
    lorieUnmapPixmap(pPix);
}

static struct {
    PixmapPtr src;
    uint32_t *srcData, *dstData;
    int srcStride, dstStride, ydir;
    bool swap;
} lorieCopy;

static Bool loriePrepareCopy(PixmapPtr pSrc, PixmapPtr pDst, __unused int xdir, int ydir, int alu, Pixel planemask) {
    LoriePixmapPriv *srcPriv = exaGetPixmapDriverPrivate(pSrc), *dstPriv = exaGetPixmapDriverPrivate(pDst);
    bool srcRgba = lorieHasRgbaContent(pSrc), dstRgba = lorieHasRgbaContent(pDst);
    if ((!srcRgba && !dstRgba) || alu != GXcopy || (planemask & FbFullMask(pDst->drawable.depth)) != FbFullMask(pDst->drawable.depth)
        || pSrc->drawable.bitsPerPixel != 32 || pDst->drawable.bitsPerPixel != 32)
        return FALSE;

    if (!lorieMapPixmap(pDst, EXA_PREPARE_DEST))
        return FALSE;
    if (pSrc != pDst && !lorieMapPixmap(pSrc, EXA_PREPARE_SRC)) {
        lorieUnmapPixmap(pDst);
        return FALSE;
    }

    lorieCopy.src = pSrc;
    lorieCopy.srcData = srcPriv->locked ?: srcPriv->mem;
    lorieCopy.dstData = dstPriv->locked ?: dstPriv->mem;
    lorieCopy.srcStride = pSrc->devKind / 4;
    lorieCopy.dstStride = pDst->devKind / 4;
    lorieCopy.ydir = ydir;
    lorieCopy.swap = srcRgba != dstRgba;
    return TRUE;
}

static void lorieCopyBox(__unused PixmapPtr pDst, int srcX, int srcY, int dstX, int dstY, int w, int h) {
    uint32_t *src = lorieCopy.srcData + srcY * lorieCopy.srcStride + srcX;
    uint32_t *dst = lorieCopy.dstData + dstY * lorieCopy.dstStride + dstX;
    if (!lorieCopy.srcData || !lorieCopy.dstData)
        return;

    if (lorieCopy.swap)
        lorieSwapRedBlue(dst, lorieCopy.dstStride, src, lorieCopy.srcStride, w, h);
    else if (lorieCopy.ydir < 0)
        for (int y = h - 1; y >= 0; y--)
            memmove(dst + y * lorieCopy.dstStride, src + y * lorieCopy.srcStride, w * 4);
    else
        for (int y = 0; y < h; y++)
            memmove(dst + y * lorieCopy.dstStride, src + y * lorieCopy.srcStride, w * 4);
}

static void lorieDoneCopy(PixmapPtr pDst) {
    if (lorieCopy.src != pDst)
        lorieUnmapPixmap(lorieCopy.src);
    lorieUnmapPixmap(pDst);
}

static ExaDriverRec lorieExa = {
        .exa_major = EXA_VERSION_MAJOR, .exa_minor = EXA_VERSION_MINOR, .maxX = 32767, .maxY = 32767,
        .flags = EXA_OFFSCREEN_PIXMAPS | EXA_HANDLES_PIXMAPS, .pixmapPitchAlign = 32,
        .PrepareSolid = FalseNoop, .PrepareComposite = FalseNoop,
        .PrepareCopy = loriePrepareCopy, .Copy = lorieCopyBox, .DoneCopy = lorieDoneCopy,
        .PixmapIsOffscreen = TrueNoop, .WaitMarker = VoidNoop,
        .PrepareAccess = loriePrepareAccess, .FinishAccess = lorieFinishAccess,
        .CreatePixmap2 = lorieCreatePixmap, .DestroyPixmap = lorieExaDestroyPixmap,
        .ModifyPixmapHeader = lorieModifyPixmapHeader,
};

int lorieCopyFenceExport(void) {
    return pvfb->glamor ? lorieGlamorExportFence() : -1;
}

Bool lorieCopyFenceSignaled(int fd) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    return poll(&pfd, 1, 0) != 0;
}

static PixmapPtr lorieGlamorCreatePixmap(ScreenPtr screen, int width, int height, int depth, unsigned usage) {
    PixmapPtr pixmap;
    LoriePixmapPriv *priv;

    if (usage != CREATE_PIXMAP_USAGE_BACKING_PIXMAP || width <= 0 || height <= 0 || (depth != 24 && depth != 32) || !getenv("TX11_RGBA_BACKING"))
        return lorieGlamorSavedCreatePixmap(screen, width, height, depth, usage);

    pixmap = lorieGlamorSavedCreatePixmap(screen, width, height, depth, GLAMOR_CREATE_PIXMAP_NO_TEXTURE);
    priv = pixmap ? calloc(1, sizeof(LoriePixmapPriv)) : NULL;
    if (priv)
        priv->buffer = LorieBuffer_allocate(width, height, depth == 32 ? AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM : AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM, LORIEBUFFER_AHARDWAREBUFFER);
    if (!priv || !priv->buffer) {
        free(priv);
        if (pixmap)
            screen->DestroyPixmap(pixmap);
        return lorieGlamorSavedCreatePixmap(screen, width, height, depth, usage);
    }

    LorieBuffer_setRgbaContent(priv->buffer);
    LorieBuffer_attachToGL(priv->buffer);
    glamor_set_pixmap_texture(pixmap, LorieBuffer_getGLTextureId(priv->buffer));
    lorieGlamorMarkRgba(pixmap);
    dixSetPrivate(&pixmap->devPrivates, &lorieGlamorBufferKey, priv);
    if (lorieServerDebugEnabled)
        log(INFO, "Created RGBA backing pixmap %dx%d depth %d", width, height, depth);
    return pixmap;
}

static Bool lorieGlamorDestroyPixmap(PixmapPtr pixmap) {
    ScreenPtr screen = pixmap->drawable.pScreen;
    LoriePixmapPriv *priv = pixmap->refcnt == 1 ? dixLookupPrivate(&pixmap->devPrivates, &lorieGlamorBufferKey) : NULL;
    Bool ret;

    screen->DestroyPixmap = lorieGlamorSavedDestroyPixmap;
    ret = screen->DestroyPixmap(pixmap);
    lorieGlamorSavedDestroyPixmap = screen->DestroyPixmap;
    screen->DestroyPixmap = lorieGlamorDestroyPixmap;

    if (priv)
        lorieExaDestroyPixmap(screen, priv);
    return ret;
}

static Bool lorieAccelInit(ScreenPtr screen) {
    if (!pvfb->glamor)
        return exaDriverInit(screen, &lorieExa);

    if (!lorieGlamorInit(screen) || !dixRegisterPrivateKey(&lorieGlamorBufferKey, PRIVATE_PIXMAP, 0))
        return FALSE;

    lorieGlamorSavedDestroyPixmap = screen->DestroyPixmap;
    screen->DestroyPixmap = lorieGlamorDestroyPixmap;
    lorieGlamorSavedCreatePixmap = screen->CreatePixmap;
    screen->CreatePixmap = lorieGlamorCreatePixmap;
    return TRUE;
}

static LorieBuffer *lorieReceiveSocketBuffer(int fd, AHardwareBuffer_Desc *desc) {
    AHardwareBuffer *ahb = NULL;
    struct stat info;
    uint8_t request = 1;
    int r;

    if (fstat(fd, &info) != 0 || !S_ISSOCK(info.st_mode)) {
        log(ERROR, "DRI3: AHARDWAREBUFFER_SOCKET_FD: fd is not a socket");
        return NULL;
    }
    // Sending signal to other end of socket to send buffer.
    if (write(fd, &request, 1) != 1) {
        log(ERROR, "DRI3: AHARDWAREBUFFER_SOCKET_FD: failed to write to socket: %s", strerror(errno));
        return NULL;
    }
    if ((r = LorieBuffer_recvAHardwareBufferHandleFromUnixSocket(fd, &ahb)) != 0 || !ahb) {
        log(ERROR, "DRI3: AHARDWAREBUFFER_SOCKET_FD: failed to obtain AHardwareBuffer from socket: %d", r);
        return NULL;
    }
    LorieBuffer_describeAHardwareBuffer(ahb, desc);
    if (desc->format != AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM
        && desc->format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM
        && desc->format != AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM) {
        log(ERROR, "DRI3: AHARDWAREBUFFER_SOCKET_FD: wrong format of AHardwareBuffer. Must be one of: AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM (stands for 5).");
        LorieBuffer_releaseAHardwareBuffer(ahb);
        return NULL;
    }
    return LorieBuffer_wrapAHardwareBuffer(ahb);
}

static PixmapPtr loriePixmapFromFds(ScreenPtr screen, CARD8 num_fds, const int *fds, CARD16 width, CARD16 height,
                                    const CARD32 *strides, const CARD32 *offsets, CARD8 depth, CARD8 bpp, CARD64 modifier) {
#define fail(msg, ...) do { log(ERROR, msg, ##__VA_ARGS__); goto fail; } while(0)
#define check(cond, msg, ...) if ((cond)) fail(msg, ##__VA_ARGS__)
    const CARD64 AHARDWAREBUFFER_SOCKET_FD = 1255;
    const CARD64 AHARDWAREBUFFER_FLIPPED_SOCKET_FD = 1256;
    const CARD64 AHARDWAREBUFFER_SOCKET_FD_RGBA = 1257;
    const CARD64 RAW_MMAPPABLE_FD = 1274;
    const Bool glamor = pvfb->glamor;
    const Bool rawFd = modifier == DRM_FORMAT_MOD_INVALID || modifier == DRM_FORMAT_MOD_LINEAR || modifier == RAW_MMAPPABLE_FD;
    AHardwareBuffer_Desc desc = {0};
    PixmapPtr pixmap = NullPixmap;
    LoriePixmapPriv *priv = NULL;
    CARD32 stride = strides[0];

    check(num_fds > 1, "DRI3: More than 1 fd");
    check(!rawFd && modifier != AHARDWAREBUFFER_SOCKET_FD && modifier != AHARDWAREBUFFER_FLIPPED_SOCKET_FD &&
          modifier != AHARDWAREBUFFER_SOCKET_FD_RGBA, "DRI3: Modifier is not RAW_MMAPPABLE_FD or AHARDWAREBUFFER_SOCKET_FD");

    pixmap = glamor && !rawFd ? screen->CreatePixmap(screen, width, height, depth, GLAMOR_CREATE_PIXMAP_NO_TEXTURE)
                              : screen->CreatePixmap(screen, 0, 0, depth, 0);
    check(!pixmap, "DRI3: failed to create pixmap");

    priv = glamor ? calloc(1, sizeof(LoriePixmapPriv)) : exaGetPixmapDriverPrivate(pixmap);
    check(!priv, "DRI3: failed to obtain pixmap private");

    priv->imported = true;
    priv->flipped = modifier == AHARDWAREBUFFER_FLIPPED_SOCKET_FD;

    if (rawFd) {
        check(!(priv->buffer = LorieBuffer_wrapFileDescriptor(width, strides[0]/4, height, AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM, fds[0], offsets[0])), "DRI3: LorieBuffer_wrapFileDescriptor failed.");
    } else {
        check(!(priv->buffer = lorieReceiveSocketBuffer(fds[0], &desc)), "DRI3: failed to import AHardwareBuffer");
        stride = desc.stride * 4;
        if (modifier == AHARDWAREBUFFER_SOCKET_FD_RGBA) {
            check(desc.format == AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM, "DRI3: AHARDWAREBUFFER_SOCKET_FD_RGBA: AHardwareBuffer must be R8G8B8A8 or R8G8B8X8");
            LorieBuffer_setRgbaContent(priv->buffer);
        }
    }

    if (glamor && !rawFd) {
        LorieBuffer_attachToGL(priv->buffer);
        if (LorieBuffer_isRgba(priv->buffer))
            lorieGlamorSwapRedBlue(LorieBuffer_getGLTextureId(priv->buffer));
        glamor_set_pixmap_texture(pixmap, LorieBuffer_getGLTextureId(priv->buffer));
        if (LorieBuffer_isRgba(priv->buffer))
            lorieGlamorAttachShadow(pixmap);
        dixSetPrivate(&pixmap->devPrivates, &lorieGlamorBufferKey, priv);
    } else if (glamor) {
        priv->mem = LorieBuffer_description(priv->buffer)->data;
        screen->ModifyPixmapHeader(pixmap, width, height, depth, bpp, stride, priv->mem);
        dixSetPrivate(&pixmap->devPrivates, &lorieGlamorBufferKey, priv);
    } else
        screen->ModifyPixmapHeader(pixmap, width, height, 0, 0, stride, NULL);

    if (lorieServerDebugEnabled)
        log(INFO, "DRI3: imported %s, modifier %llu, %ux%u stride %u", rawFd ? "raw fd" : "AHardwareBuffer", (unsigned long long) modifier, width, height, stride);

    return pixmap;

    fail:
    if (pixmap)
        screen->DestroyPixmap(pixmap);
    if (glamor && priv) {
        if (priv->buffer)
            LorieBuffer_release(priv->buffer);
        free(priv);
    }

    return NULL;
}

static int lorieGetFormats(__unused ScreenPtr screen, CARD32 *num_formats, CARD32 **formats) {
    static CARD32 format = DRM_FORMAT_ARGB8888;
    *num_formats = 1;
    *formats = &format;
    return TRUE;
}

static int lorieGetModifiers(__unused ScreenPtr screen, uint32_t format, uint32_t *num_modifiers, uint64_t **modifiers) {
    static uint64_t modifier = DRM_FORMAT_MOD_LINEAR;

    if (format != DRM_FORMAT_ARGB8888 && format != DRM_FORMAT_XRGB8888) {
        *num_modifiers = 0;
        *modifiers = NULL;
        return TRUE;
    }

    *num_modifiers = 1;
    *modifiers = &modifier;
    return TRUE;
}

static dri3_screen_info_rec lorieDri3Info = {
        .version = 2,
        .fds_from_pixmap = FalseNoop,
        .pixmap_from_fds = loriePixmapFromFds,
        .get_formats = lorieGetFormats,
        .get_modifiers = lorieGetModifiers,
        .get_drawable_modifiers = FalseNoop
};

static GLboolean drawableSwapBuffers(unused ClientPtr client, unused __GLXdrawable * drawable) { return TRUE; }
static void drawableCopySubBuffer(unused __GLXdrawable * basePrivate, unused int x, unused int y, unused int w, unused int h) {}
static __GLXdrawable * createDrawable(unused ClientPtr client, __GLXscreen * screen, DrawablePtr pDraw,
                                      unused XID drawId, int type, XID glxDrawId, __GLXconfig * glxConfig) {
    __GLXdrawable *private = calloc(1, sizeof *private);
    if (private == NULL)
        return NULL;

    if (!__glXDrawableInit(private, screen, pDraw, type, glxDrawId, glxConfig)) {
        free(private);
        return NULL;
    }

    private->destroy = (void (*)(__GLXdrawable *)) free;
    private->swapBuffers = drawableSwapBuffers;
    private->copySubBuffer = drawableCopySubBuffer;

    return private;
}

static void glXDRIscreenDestroy(__GLXscreen *baseScreen) {
    free(baseScreen->GLXextensions);
    free(baseScreen->GLextensions);
    free(baseScreen->visuals);
    free(baseScreen);
}

static __GLXscreen *glXDRIscreenProbe(ScreenPtr pScreen) {
    __GLXscreen *screen;

    screen = calloc(1, sizeof *screen);
    if (screen == NULL)
        return NULL;

    screen->destroy = glXDRIscreenDestroy;
    screen->createDrawable = createDrawable;
    screen->pScreen = pScreen;
    screen->fbconfigs = lorieGlxConfigs();
    screen->glvnd = "mesa";

    __glXInitExtensionEnableBits(screen->glx_enable_bits);
    /* There is no real GLX support, but anyways swrast reports it. */
    __glXEnableExtension(screen->glx_enable_bits, "GLX_MESA_copy_sub_buffer");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_EXT_no_config_context");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_ARB_create_context");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_ARB_create_context_no_error");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_ARB_create_context_profile");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_EXT_create_context_es_profile");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_EXT_create_context_es2_profile");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_EXT_framebuffer_sRGB");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_ARB_fbconfig_float");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_EXT_fbconfig_packed_float");
    __glXEnableExtension(screen->glx_enable_bits, "GLX_EXT_texture_from_pixmap");
    __glXScreenInit(screen, pScreen);

    return screen;
}

__GLXprovider __glXDRISWRastProvider = {
        glXDRIscreenProbe,
        "DRISWRAST",
        NULL
};
