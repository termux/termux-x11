#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <android/api-level.h>
#include <android/log.h>
#include <android/looper.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/wait.h>
#include "transport.h"
#include "lorie.h"
#include "ICmdEntryInterface.h"
#include "IRemoteCmdImterface.h"
#include LOADER

/* Runs `CmdEntryPoint --client-info` in app_process; returns its output: the APK path line and the recordings */
static bool askClientInfo(const char *apk, char *output, size_t size) {
    int out[2];
    if (pipe2(out, O_CLOEXEC))
        return false;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out[1], 1);
        unsetenv("LD_LIBRARY_PATH");
        unsetenv("LD_PRELOAD");
        setenv("CLASSPATH", apk, 1);
        execl("/system/bin/app_process", "app_process", "-Xnoimage-dex2oat", "/", ENTRY_POINT, "--client-info", NULL);
        _exit(127);
    }
    close(out[1]);
    int status = readChild(pid, out[0], output, size);
    close(out[0]);
    bool recorded = pid > 0 && status != -1 && WIFEXITED(status) && !WEXITSTATUS(status) && strchr(output, '\n');
    if (!recorded)
        fputs(status == -1 ? appNotResponding : "Failed to record the broadcasts through app_process\n", stderr);
    return recorded;
}

static int findBuildId(struct dl_phdr_info *info, size_t size, void *data) {
    char *out = data;
    bool ours = false;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        ElfW(Addr) start = info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
        ours |= info->dlpi_phdr[i].p_type == PT_LOAD && (ElfW(Addr)) findBuildId - start < info->dlpi_phdr[i].p_memsz;
    }
    for (int i = 0; ours && i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type != PT_NOTE)
            continue;
        const uint8_t *p = (const uint8_t*) (info->dlpi_addr + info->dlpi_phdr[i].p_vaddr), *end = p + info->dlpi_phdr[i].p_memsz;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr) *note = (const ElfW(Nhdr)*) p;
            const uint8_t *name = p + sizeof(*note), *desc = name + ((note->n_namesz + 3) & ~3u);
            if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4 && !memcmp(name, "GNU", 4) && note->n_descsz < 64) {
                for (unsigned j = 0; j < note->n_descsz; j++)
                    sprintf(out + j * 2, "%02x", desc[j]);
                return 1;
            }
            p = desc + ((note->n_descsz + 3) & ~3u);
        }
    }
    return ours;
}

typedef struct {
    lorieTransport transport;
    /* ACTION_START without a tag and with the tag placeholder, CHANGE_PREFERENCE with the request placeholder */
    const char *untagged, *tagged, *preference;
} clientInfo;

/* Splits `--client-info` output: the APK path line, then the recordings separated by "-" lines */
static bool splitRecordings(char *output, clientInfo *info) {
    const char **recordings[] = { &info->untagged, &info->tagged, &info->preference };
    char *next = strchr(output, '\n');
    info->preference = NULL;
    for (size_t i = 0; next && i < sizeof(recordings) / sizeof(recordings[0]); i++) {
        *recordings[i] = next + 1;
        if ((next = strstr(next, "\n-\n")))
            next[1] = 0, next += 2;
    }
    return info->preference && !next;
}

/* Reads the cache body: the name of the transport, then the `--client-info` output */
static bool parseCache(char *body, clientInfo *info) {
    char *end = strchr(body, '\n');
    if (!end)
        return false;
    *end = 0;
    for (info->transport = 0; info->transport < LORIE_TRANSPORT_APP_PROCESS && strcmp(body, lorieTransportNames[info->transport]); info->transport++);
    return info->transport < LORIE_TRANSPORT_APP_PROCESS && splitRecordings(end + 1, info);
}

static void cachePath(char *path, size_t size) {
    const char *home = getenv("HOME");
    snprintf(path, size, "%s/.cache", home ? home : ".");
    mkdir(path, 0700);
    strlcat(path, "/termux-x11-client-info", size);
}

/*
 * The recordings and the transport that reached Termux:X11 with them, cached in one file until the system
 * (ro.build.fingerprint, changes with every OTA), libXlorie (GNU build-id) or the rest of the APK (mtime, size) changes.
 * Fresh recordings are cached only if probe finds a transport for them; without probe they are only recorded.
 */
static bool clientInfoGet(const char *apk, bool refresh, lorieTransport (*probe)(const char *untagged), clientInfo *info) {
    static char output[1 << 16], recordings[sizeof(output)];
    char key[512], fingerprint[PROP_VALUE_MAX] = "", buildId[128] = "", path[PATH_MAX];
    struct stat st = {0};
    stat(apk, &st);
    __system_property_get("ro.build.fingerprint", fingerprint);
    dl_iterate_phdr(findBuildId, buildId);
    snprintf(key, sizeof(key), "%s %s %lld %lld\n", fingerprint, buildId, (long long) st.st_mtime, (long long) st.st_size);
    size_t keyLength = strlen(key);
    cachePath(path, sizeof(path));

    int fd = refresh ? -1 : open(path, O_RDONLY | O_CLOEXEC);
    if (fd != -1) {
        readAll(fd, output, sizeof(output));
        close(fd);
        if (!strncmp(output, key, keyLength) && parseCache(output + keyLength, info))
            return true;
    }

    if (!askClientInfo(apk, output, sizeof(output)))
        return false;
    if (!splitRecordings(strcpy(recordings, output), info)) {
        fputs("Failed to record the broadcasts through app_process\n", stderr);
        return false;
    }
    if (!probe)
        return true;
    if ((info->transport = probe(info->untagged)) == LORIE_TRANSPORT_APP_PROCESS)
        return false;
    if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) != -1) {
        dprintf(fd, "%s%s\n%s", key, lorieTransportNames[info->transport], output);
        close(fd);
    }
    return true;
}

static pthread_mutex_t probeLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t probeCond = PTHREAD_COND_INITIALIZER;
static const uint32_t probeColor = 0xff3366cc;
static struct {
    bool windowChanged, drawn;
    ANativeWindow *window;
    uint32_t pixel;
} probeState;

static bool probeTransact(uint32_t code, const lorieParcel *in, lorieParcel *out) {
    if (code != ICmdEntryInterface_isProbing && code != ICmdEntryInterface_windowChanged && code != ICmdEntryInterface_probeDrawn)
        return false;
    ANativeWindow *window = code == ICmdEntryInterface_windowChanged ? lorieParcelReadSurface(in) : NULL;
    uint32_t pixel = code == ICmdEntryInterface_probeDrawn ? (uint32_t) lorieParcelReadInt32(in) : 0;
    lorieParcelWriteNoException(out);
    if (code == ICmdEntryInterface_isProbing)
        lorieParcelWriteInt32(out, 1);

    pthread_mutex_lock(&probeLock);
    if (code == ICmdEntryInterface_windowChanged && !probeState.windowChanged) {
        probeState.windowChanged = true;
        probeState.window = window;
        window = NULL;
    } else if (code == ICmdEntryInterface_probeDrawn && !probeState.drawn) {
        probeState.drawn = true;
        probeState.pixel = pixel;
    }
    pthread_cond_broadcast(&probeCond);
    pthread_mutex_unlock(&probeLock);
    if (window)
        ANativeWindow_release(window);
    return true;
}

static bool probeDraw(ANativeWindow *window) {
    ANativeWindow_Buffer buffer;
    if (ANativeWindow_lock(window, &buffer, NULL))
        return false;
    for (int y = 0; y < buffer.height; y++)
        for (int x = 0; x < buffer.width; x++)
            ((uint32_t*) buffer.bits)[y * buffer.stride + x] = probeColor;
    return !ANativeWindow_unlockAndPost(window);
}

static void waitProbe(int seconds, bool (*done)(void)) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += seconds;
    while (!done() && pthread_cond_timedwait(&probeCond, &probeLock, &deadline) == 0);
}

static bool probeWindowChanged(void) {
    return probeState.windowChanged;
}

static bool probeDrawn(void) {
    return probeState.drawn;
}

/* Checks the transport end to end: Termux:X11 answers the broadcast with an ImageReader surface and reports what was drawn on it */
static const char *probeConnection(void) {
    pthread_mutex_lock(&probeLock);
    waitProbe(5, probeWindowChanged);
    ANativeWindow *window = probeState.window;
    bool answered = probeState.windowChanged;
    pthread_mutex_unlock(&probeLock);
    if (!answered)
        return "broadcast sent, Termux:X11 did not answer (not running, stopped or not installed)";
    if (!window)
        return "the surface cannot be read";
    if (!probeDraw(window))
        return "cannot draw on the surface";

    pthread_mutex_lock(&probeLock);
    waitProbe(5, probeDrawn);
    bool drawn = probeState.drawn, same = probeState.pixel == probeColor;
    pthread_mutex_unlock(&probeLock);
    return !drawn ? "Termux:X11 did not receive the frame" : !same ? "Termux:X11 received a frame of another color" : NULL;
}

/* Where the probe reports each transport: stdout for --probe, nowhere when it only picks the transport */
static FILE *report;

/* Runs the check in a child process so a crash, a hang (killed after 10 s) or a transport that cannot be unloaded does not affect the others */
static bool probeTransport(lorieTransport transport, const char *recording) {
    const char *name = lorieTransportNames[transport];
    if (report)
        fflush(report);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(10);
        const char *failure = !lorieTransportLoad(transport, ICmdEntryInterface_DESCRIPTOR, probeTransact) ? "cannot be loaded"
                : !lorieTransportSendBroadcast(recording, NULL) ? "loaded, sending the broadcast failed" : probeConnection();
        if (report) {
            fprintf(report, "%s: %s\n", name, failure ? failure : "ok");
            fflush(report);
        }
        _exit(failure ? 1 : 0);
    }

    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) < 0)
        return false;
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM && report)
        fprintf(report, "%s: did not finish in 10 seconds\n", name);
    else if (WIFSIGNALED(status) && report)
        fprintf(report, "%s: crashed with signal %d\n", name, WTERMSIG(status));
    return WIFEXITED(status) && !WEXITSTATUS(status);
}

/* Returns the first transport that reached Termux:X11, app_process if none did */
static lorieTransport probeTransports(const char *recording) {
    if (report)
        fprintf(report, "%s: ok\n", lorieTransportNames[LORIE_TRANSPORT_APP_PROCESS]);

    lorieTransport best = LORIE_TRANSPORT_APP_PROCESS;
    for (lorieTransport transport = 0; transport < LORIE_TRANSPORT_APP_PROCESS; transport++) {
        if (transport == LORIE_TRANSPORT_NDK && android_get_device_api_level() < 29)
            continue;
        if (probeTransport(transport, recording) && best == LORIE_TRANSPORT_APP_PROCESS)
            best = transport;
    }
    if (best == LORIE_TRANSPORT_APP_PROCESS)
        fputs("No transport reached Termux:X11 (not running, stopped or not installed), nothing was cached\n", stderr);
    else if (report)
        fprintf(report, "best: %s\n", lorieTransportNames[best]);
    return best;
}

static int probe(const char *apk) {
    clientInfo info;
    report = stdout;
    return clientInfoGet(apk, true, probeTransports, &info) ? 0 : 1;
}

static pthread_mutex_t preferenceLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t preferenceCond = PTHREAD_COND_INITIALIZER;
static struct {
    bool done;
    int code;
    char *output;
} preferenceReply;

static bool preferenceTransact(uint32_t code, const lorieParcel *in, lorieParcel *out) {
    if (code != IRemoteCmdImterface_exit)
        return false;
    int status = lorieParcelReadInt32(in);
    char *output = lorieParcelReadString(in);
    lorieParcelWriteNoException(out);
    pthread_mutex_lock(&preferenceLock);
    if (!preferenceReply.done) {
        preferenceReply.done = true;
        preferenceReply.code = status;
        preferenceReply.output = output;
        output = NULL;
    }
    pthread_cond_broadcast(&preferenceCond);
    pthread_mutex_unlock(&preferenceLock);
    free(output);
    return true;
}

/*
 * termux-x11-preference: sends the arguments, a "--" line and, without arguments, the input to LoriePreferences$Receiver
 * in the placeholder of the recorded CHANGE_PREFERENCE broadcast and prints what it answers. Falls back to the
 * am broadcast / app_process way when no transport works.
 */
static int preferences(int argc, char **argv, const char *apk) {
    static char request[16384];
    if (argc < 2 && isatty(0)) {
        fputs(preferenceUsage, stderr);
        return 1;
    }

    clientInfo info;
    if (!clientInfoGet(apk, false, probeTransports, &info) || !lorieTransportLoad(info.transport, IRemoteCmdImterface_DESCRIPTOR, preferenceTransact))
        return startAppProcess(argc, argv, apk);

    for (int i = 1; i < argc; i++) {
        strlcat(request, argv[i], sizeof(request));
        strlcat(request, "\n", sizeof(request));
    }
    size_t length = strlcat(request, "--\n", sizeof(request));
    if (argc < 2 && length < sizeof(request))
        readAll(0, request + length, sizeof(request) - length);

    if (!lorieTransportSendBroadcast(info.preference, request)) {
        char path[PATH_MAX];
        int input[2];
        cachePath(path, sizeof(path));
        unlink(path);
        fprintf(stderr, "Failed to send the request through %s, falling back to the old way\n", lorieTransportNames[info.transport]);
        if (argc < 2 && !pipe(input)) {
            write(input[1], request + length, strlen(request + length));
            close(input[1]);
            dup2(input[0], 0);
            close(input[0]);
        }
        return startAppProcess(argc, argv, apk);
    }

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;
    pthread_mutex_lock(&preferenceLock);
    while (!preferenceReply.done && pthread_cond_timedwait(&preferenceCond, &preferenceLock, &deadline) == 0);
    pthread_mutex_unlock(&preferenceLock);
    if (!preferenceReply.done) {
        fputs("Failed to obtain response from app.\n", stderr);
        return 1;
    }
    puts(preferenceReply.output ? preferenceReply.output : "");
    return preferenceReply.code;
}

/* Waits until the child exits or is killed, reporting its state changes; returns -1 if waitpid fails */
int lorieWaitChild(pid_t pid) {
    int status;
    do {
        pid_t w = waitpid(pid, &status, 0);
        if (w == -1) {
            perror("waitpid");
            return -1;
        }

        if (WIFEXITED(status))
            printf("%d exited, status=%d\n", w, WEXITSTATUS(status));
        else if (WIFSIGNALED(status))
            printf("%d killed by signal %d\n", w, WTERMSIG(status));
        else if (WIFSTOPPED(status))
            printf("%d stopped by signal %d\n", w, WSTOPSIG(status));
        else if (WIFCONTINUED(status))
            printf("%d continued\n", w);
    } while (!WIFEXITED(status) && !WIFSIGNALED(status));
    return 0;
}

/* ICmdEntryInterface of the X server, what CmdEntryPoint implements in app_process */
static bool serverTransact(uint32_t code, const lorieParcel *in, lorieParcel *out) {
    switch (code) {
        case ICmdEntryInterface_getXConnection:
        case ICmdEntryInterface_getLogcatOutput: {
            int fd = code == ICmdEntryInterface_getXConnection ? lorieCreateXConnection() : lorieCreateLogcatOutput();
            lorieParcelWriteNoException(out);
            lorieParcelWriteFileDescriptor(out, fd);
            if (fd != -1)
                close(fd);
            return true;
        }
        case ICmdEntryInterface_reportFatalError: {
            char *message = lorieParcelReadString(in);
            lorieParcelWriteNoException(out);
            lorieReportFatalError(message ? message : "");
            free(message);
            return true;
        }
        case ICmdEntryInterface_windowChanged:
        case ICmdEntryInterface_cursorWindowChanged: {
            ANativeWindow *window = lorieParcelReadSurface(in);
            lorieParcelWriteNoException(out);
            (code == ICmdEntryInterface_windowChanged ? lorieWindowChanged : lorieCursorWindowChanged)(window);
            return true;
        }
        case ICmdEntryInterface_isProbing:
            lorieParcelWriteNoException(out);
            lorieParcelWriteInt32(out, 0);
            return true;
        case ICmdEntryInterface_probeDrawn:
            lorieParcelWriteNoException(out);
            return true;
        default:
            return false;
    }
}

static pthread_mutex_t broadcastLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t broadcastCond = PTHREAD_COND_INITIALIZER;
static struct {
    clientInfo info;
    char *tag;
    bool started, knocked;
} server;

/* Same schedule as CmdEntryPoint: every second until the activity is connected, 250 ms after a knock on the port */
static void *broadcastThread(__unused void *unused) {
    bool failedOnce = false;
    pthread_mutex_lock(&broadcastLock);
    for (bool knocked = false;; knocked = server.knocked) {
        server.knocked = false;
        pthread_mutex_unlock(&broadcastLock);
        if (knocked)
            usleep(250000);
        if (knocked || !lorieActivityIsConnected()) {
            if (!lorieTransportSendBroadcast(server.tag ? server.info.tagged : server.info.untagged, server.tag) && !failedOnce) {
                fprintf(stderr, "Failed to send the broadcast through %s\n", lorieTransportNames[server.info.transport]);
                failedOnce = true;
            }
        }

        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 1;
        pthread_mutex_lock(&broadcastLock);
        if (!server.knocked)
            pthread_cond_timedwait(&broadcastCond, &broadcastLock, &deadline);
    }
    return NULL;
}

static void serverSendBroadcast(void) {
    pthread_mutex_lock(&broadcastLock);
    server.knocked = true;
    pthread_cond_signal(&broadcastCond);
    pthread_mutex_unlock(&broadcastLock);
}

static void serverSendBroadcastDelayed(void) {
    pthread_t thread;
    if (!server.started)
        server.started = !pthread_create(&thread, NULL, broadcastThread, NULL);
}

static void serverSetDocumentTag(const char *tag) {
    server.tag = tag ? strdup(tag) : NULL;
}

/*
 * Runs the X server through app_process, or in this process if TERMUX_X11_TRANSPORT names a binder transport to talk to the activity;
 * a named transport that fails is an error, not a fallback.
 */
static int startServer(int argc, char **argv, const char *apk) {
    static const lorieServerHost host = { serverSendBroadcast, serverSendBroadcastDelayed, serverSetDocumentTag };
    const char *name = getenv("TERMUX_X11_TRANSPORT");
    lorieTransport transport = 0;
    while (name && transport < LORIE_TRANSPORT_COUNT && strcmp(name, lorieTransportNames[transport]))
        transport++;
    if (transport == LORIE_TRANSPORT_COUNT)
        return fprintf(stderr, "TERMUX_X11_TRANSPORT must be ndk, libbinder, art or app_process\n"), 1;
    __android_log_print(ANDROID_LOG_INFO, "LorieNative", "Starting the X server through %s", name ? name : "app_process");
    if (!name || transport == LORIE_TRANSPORT_APP_PROCESS)
        return startAppProcess(argc, argv, apk);

    if (!clientInfoGet(apk, false, NULL, &server.info))
        return 1;
    server.info.transport = transport;
    if (!lorieTransportLoad(transport, ICmdEntryInterface_DESCRIPTOR, serverTransact))
        return fprintf(stderr, "The %s transport cannot be loaded, TERMUX_X11_DEBUG=1 shows why\n", name), 1;

    backupEnvironment();
    ALooper_prepare(0);
    if (!lorieStartServer(argc, argv, NULL, &host))
        return 1;
    for (;;)
        ALooper_pollOnce(-1, NULL, NULL, NULL);
}

__attribute__((visibility("default"))) int lorieMain(int argc, char **argv, const char *apk) {
    const char *entryPoint = getenv("TERMUX_X11_LOADER_OVERRIDE_CMDENTRYPOINT_CLASS");
    if (!entryPoint && argc == 2 && !strcmp(argv[1], "--probe"))
        return probe(apk);
    if (!entryPoint && argc >= 2 && !strcmp(argv[1], "--drm") && (argc == 2 || !strcmp(argv[2], "--"))) {
        int lorieDrmMain(lorieTransport transport, const char *recording, const char *apk, char **command);
        clientInfo info;
        return clientInfoGet(apk, false, probeTransports, &info) ? lorieDrmMain(info.transport, info.untagged, apk, argc > 3 ? argv + 3 : NULL) : 1;
    }
    if (entryPoint && !strcmp(entryPoint, "com.termux.x11.LoriePreferences$Receiver"))
        return preferences(argc, argv, apk);
    return entryPoint ? startAppProcess(argc, argv, apk) : startServer(argc, argv, apk);
}
