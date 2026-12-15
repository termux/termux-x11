#ifdef LOADER_IMPL
#include <android/api-level.h>
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <limits.h>
#include <link.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__aarch64__)
#define ABI "arm64-v8a"
#elif defined(__arm__)
#define ABI "armeabi-v7a"
#elif defined(__x86_64__)
#define ABI "x86_64"
#elif defined(__i386__)
#define ABI "x86"
#endif

#define LOG_TAG "Termux:X11 loader"
#define LIBRARY "lib/" ABI "/libXlorie.so"

static int startAppProcess(int argc, char **argv, const char *apk);
static int readChild(pid_t pid, int fd, char *buffer, size_t size);

static const char packageNotInstalled[] =
        "Termux:X11 application is not found.\n"
        "You should choose latest release here: \n https://github.com/termux/termux-x11/releases/tag/nightly\n"
        "After this you should download \"termux-x11-default-release.apk\" and install it.\n";
static const char lookupTimedOut[] =
        "Termux:X11 application lookup did not finish in 10 seconds.\n"
        "The system package manager did not respond, please try again.\n";
static const char signatureMismatch[] =
        "Signature verification of target application " APPLICATION_ID " failed.\n"
        "Please, reinstall both termux-x11 package and Termux:X11 application from the same source\n";
static const char headless[] =
        "Headless system detected. Termux:X11 requires standard Android to work,\n"
        "and depends on APKs and system properties.\n"
        "If you are using termux-docker, the 'vncserver' command\n"
        "from 'pkg install tigervnc' is recommended instead.\n";
static const char tooOld[] =
        "Termux:X11 requires at least Android 7 or newer.\n"
        "Please upgrade your Android device.\n"
        "If you cannot upgrade, the 'vncserver' command\n"
        "from 'pkg install tigervnc' is recommended instead.\n";

static const char printPackagePathVariable[] = "TERMUX_X11_LOADER_PRINT_PACKAGE_PATH";
static bool timedOut;

/* Stands in for AndroidRuntime::callMain of app_process: prints "package:<APK path>" from PackageManager, like `pm path` */
static int printPackagePath(void*, const void*, jclass, const void*) {
    /*
     * Effectively
     *   System.out.println("package:" + (ActivityThread.getPackageManager().getApplicationInfo(APPLICATION_ID, 0, Process.myUid() / 100000)).sourceDir);
     * with the flags being long since Android 13 and int before
     */
    auto getJNIEnv = (JNIEnv *(*)(void)) dlsym(RTLD_DEFAULT, "_ZN7android14AndroidRuntime9getJNIEnvEv");
    JNIEnv *env = getJNIEnv ? getJNIEnv() : NULL;
    if (!env)
        return 1;
    jclass activityThread = env->FindClass("android/app/ActivityThread");
    jclass packageManagerClass = activityThread ? env->FindClass("android/content/pm/IPackageManager") : NULL;
    jclass applicationInfo = packageManagerClass ? env->FindClass("android/content/pm/ApplicationInfo") : NULL;
    jmethodID getPackageManager = applicationInfo
            ? env->GetStaticMethodID(activityThread, "getPackageManager", "()Landroid/content/pm/IPackageManager;") : NULL;
    jfieldID sourceDir = getPackageManager ? env->GetFieldID(applicationInfo, "sourceDir", "Ljava/lang/String;") : NULL;
    jobject packageManager = sourceDir ? env->CallStaticObjectMethod(activityThread, getPackageManager) : NULL;
    jmethodID getApplicationInfo = packageManager
            ? env->GetMethodID(packageManagerClass, "getApplicationInfo", "(Ljava/lang/String;JI)Landroid/content/pm/ApplicationInfo;") : NULL;
    bool longFlags = getApplicationInfo;
    if (packageManager && !longFlags) {
        env->ExceptionClear();
        getApplicationInfo = env->GetMethodID(packageManagerClass, "getApplicationInfo", "(Ljava/lang/String;II)Landroid/content/pm/ApplicationInfo;");
    }
    jstring name = getApplicationInfo ? env->NewStringUTF(APPLICATION_ID) : NULL;
    jint user = (jint) (getuid() / 100000);
    jobject info = !name ? NULL : longFlags
            ? env->CallObjectMethod(packageManager, getApplicationInfo, name, (jlong) 0, user)
            : env->CallObjectMethod(packageManager, getApplicationInfo, name, (jint) 0, user);
    auto path = (jstring) (info ? env->GetObjectField(info, sourceDir) : NULL);
    const char *chars = path ? env->GetStringUTFChars(path, NULL) : NULL;
    env->ExceptionClear();
    if (!chars)
        return 1;
    printf("package:%s\n", chars);
    fflush(stdout);
    return 0;
}

/*
 * In app_process started by queryPackagePath with the loader preloaded, points the GOT slot of AndroidRuntime::callMain
 * in the RELRO of the executable at printPackagePath, so it prints the package path instead of running a Java main
 */
__attribute__((constructor)) static void preloadedIntoAppProcess(void) {
    if (!getenv(printPackagePathVariable))
        return;
    unsetenv(printPackagePathVariable);
    unsetenv("LD_PRELOAD");
    void *callMain = dlsym(RTLD_DEFAULT, "_ZN7android14AndroidRuntime8callMainERKNS_7String8EP7_jclassRKNS_6VectorIS1_EE");
    auto phdr = (const ElfW(Phdr)*) getauxval(AT_PHDR);
    size_t count = getauxval(AT_PHNUM);
    uintptr_t bias = 0, page = sysconf(_SC_PAGESIZE);
    for (size_t i = 0; i < count; i++)
        if (phdr[i].p_type == PT_PHDR)
            bias = (uintptr_t) phdr - phdr[i].p_vaddr;
    for (size_t i = 0; callMain && i < count; i++) {
        if (phdr[i].p_type != PT_GNU_RELRO)
            continue;
        uintptr_t start = (bias + phdr[i].p_vaddr) & ~(page - 1), end = (bias + phdr[i].p_vaddr + phdr[i].p_memsz + page - 1) & ~(page - 1);
        if (mprotect((void*) start, end - start, PROT_READ | PROT_WRITE))
            return;
        for (auto slot = (void**) start; slot < (void**) end; slot++)
            if (*slot == callMain)
                *slot = (void*) printPackagePath;
        mprotect((void*) start, end - start, PROT_READ);
    }
}

/*
 * Runs `pm path`, or app_process with the loader preloaded to ask PackageManager, with a clean linker environment and
 * only stdout read; denied tells pm or its script could not be executed or was killed by a signal, as by 32-bit proot
 */
static char *queryPackagePath(bool preload, bool *denied) {
    static char output[16384];
    Dl_info self;
    int out[2];
    if (!dladdr((void*) queryPackagePath, &self) || !self.dli_fname || pipe2(out, O_CLOEXEC))
        return NULL;
    pid_t pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        dup2(null, 0);
        dup2(out[1], 1);
        dup2(null, 2);
        unsetenv("LD_LIBRARY_PATH");
        unsetenv("LD_PRELOAD");
        setenv("PATH", "/system/bin:/system/xbin", 1);
        if (!preload)
            execl("/system/bin/sh", "sh", "-c", "/system/bin/pm path " APPLICATION_ID, NULL);
        else {
            const char *args[] = { "app_process", "/", "java.lang.Object", NULL };
            setenv("LD_PRELOAD", self.dli_fname, 1);
            setenv(printPackagePathVariable, "1", 1);
            syscall(__NR_execve, sizeof(void*) == 8 ? "/system/bin/app_process64" : "/system/bin/app_process32", args, environ);
            syscall(__NR_execve, "/system/bin/app_process", args, environ);
        }
        _exit(126);
    }
    close(out[1]);
    int status = readChild(pid, out[0], output, sizeof(output));
    close(out[0]);
    timedOut = status == -1;
    *denied = !timedOut && (!WIFEXITED(status) || WEXITSTATUS(status) == 126);

    for (char *save, *line = strtok_r(output, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        if (!strncmp(line, "package:", 8))
            return line + 8;
    return NULL;
}

/*
 * Path of the installed APK from `pm path`; where it cannot be executed, as under proot on devices that deny reading /system/bin/sh,
 * from PackageManager in app_process with the loader preloaded. app_process is executed directly: termux-exec drops LD_PRELOAD for system executables.
 * The answer is kept as the ~/.cache/termux-x11.apk symlink and asked again once it no longer leads to an APK under /data/app or /mnt/expand.
 */
static char *packagePath(void) {
    static const char name[] = "termux-x11.apk";
    static char cached[PATH_MAX];
    const char *home = getenv("HOME");
    char cache[PATH_MAX];
    snprintf(cache, sizeof(cache), "%s/.cache", home ? home : "");
    int directory = home && (!mkdir(cache, 0700) || errno == EEXIST) ? open(cache, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    snprintf(cache + strlen(cache), sizeof(cache) - strlen(cache), "/%s", name);
    if (directory != -1)
        flock(directory, LOCK_EX);

    char *path = NULL;
    bool denied = false;
    if (directory != -1 && realpath(cache, cached) && (!strncmp(cached, "/data/app/", 10) || !strncmp(cached, "/mnt/expand/", 12)))
        path = cached;
    else if ((path = queryPackagePath(false, &denied)) || (denied && (path = queryPackagePath(true, &denied)))) {
        unlinkat(directory, name, 0);
        symlinkat(path, directory, name);
    }
    if (directory != -1)
        close(directory);
    return path;
}

static bool readAt(int fd, void *buffer, size_t size, off_t offset) {
    return pread(fd, buffer, size, offset) == (ssize_t) size;
}

static uint16_t u16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return u16(p) | (uint32_t) u16(p + 2) << 16; }
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t) u32(p + 4) << 32; }

/* Takes a uint32 length-prefixed field from the start of [*p, end) */
static bool field(const uint8_t **p, const uint8_t *end, const uint8_t **value, uint32_t *size) {
    if (end - *p < 4 || end - *p - 4 < u32(*p))
        return false;
    *size = u32(*p);
    *value = *p + 4;
    *p += 4 + *size;
    return true;
}

/* Finds the ZIP end of central directory record and returns where the central directory is */
static bool centralDirectory(int fd, off_t *offset, uint32_t *size) {
    static uint8_t tail[0xffff + 22];
    off_t fileSize = lseek(fd, 0, SEEK_END);
    size_t length = fileSize < (off_t) sizeof(tail) ? (size_t) fileSize : sizeof(tail);
    if (length < 22 || !readAt(fd, tail, length, fileSize - length))
        return false;
    for (size_t i = length - 21; i-- > 0;) {
        if (u32(tail + i) == 0x06054b50 && u16(tail + i + 20) == length - i - 22) {
            *size = u32(tail + i + 12);
            *offset = u32(tail + i + 16);
            return *offset + *size <= fileSize - (off_t) (length - i);
        }
    }
    return false;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
static constexpr uint8_t keystore[] = {
#embed KEYSTORE
};
#pragma clang diagnostic pop

struct CertificateRange { size_t offset, size; };

/* Location of the certificate of the first entry of the JKS keystore the Termux:X11 APK is signed with */
static constexpr CertificateRange certificateRange = [] {
    size_t position = 0;
    auto read = [&](size_t size) {
        uint64_t value = 0;
        while (size--)
            value = value << 8 | keystore[position++];
        return value;
    };
    uint64_t magic = read(4);
    [[maybe_unused]] uint64_t version = read(4), entryCount = read(4);
    uint64_t entryTag = read(4);
    uint64_t aliasLength = read(2);
    position += aliasLength;
    [[maybe_unused]] uint64_t creationDate = read(8);
    if (entryTag == 1) {
        uint64_t privateKeyLength = read(4);
        position += privateKeyLength;
        [[maybe_unused]] uint64_t certificateChainLength = read(4);
    }
    uint64_t certificateTypeLength = read(2);
    position += certificateTypeLength;
    size_t certificateLength = read(4);
    return magic == 0xfeedfeed ? CertificateRange { position, certificateLength } : CertificateRange {};
}();
static_assert(certificateRange.size, "KEYSTORE is not a JKS keystore");

struct Certificate { uint8_t data[certificateRange.size]; };

/* DER certificate of the key the Termux:X11 APK is signed with; only these bytes of the keystore end up in the binary */
static constexpr Certificate expectedCertificate = [] {
    Certificate certificate {};
    for (size_t i = 0; i < sizeof(certificate.data); i++)
        certificate.data[i] = keystore[certificateRange.offset + i];
    return certificate;
}();

/*
 * Checks that the APK is signed by the expected key: reads the APK Signing Block that sits right before the
 * ZIP central directory, takes the v3 (or v2) signature scheme entry and compares the first certificate of
 * its only signer with the embedded one. Same certificate `apksigner verify --print-certs` prints and
 * PackageManager reports as the package signature. The signature itself is not verified here, Android
 * verified the whole APK against this certificate when it was installed.
 */
static bool verify(int fd) {
    off_t cdOffset;
    uint32_t cdSize;
    uint8_t footer[24];
    if (!centralDirectory(fd, &cdOffset, &cdSize))
        return false;
    if (cdOffset < 32 || !readAt(fd, footer, sizeof(footer), cdOffset - 24) || memcmp(footer + 8, "APK Sig Block 42", 16))
        return false;
    uint64_t blockSize = u64(footer);
    if (blockSize < 24 || blockSize > (16 << 20) || blockSize + 8 > (uint64_t) cdOffset)
        return false;
    uint8_t *block = (uint8_t*) malloc(blockSize - 24);
    bool found = false;
    if (block && readAt(fd, block, blockSize - 24, cdOffset - blockSize)) {
        const uint8_t *signers = NULL, *end = block + blockSize - 24;
        uint32_t signersSize = 0;
        for (const uint8_t *p = block; end - p >= 12;) {
            uint64_t pairSize = u64(p);
            if (pairSize < 4 || pairSize > (uint64_t) (end - p - 8))
                break;
            uint32_t id = u32(p + 8);
            if (id == 0xf05368c0 || (id == 0x7109871a && !signers)) {
                signers = p + 12;
                signersSize = pairSize - 4;
            }
            p += 8 + pairSize;
        }

        const uint8_t *p = signers, *list, *signer, *signedData, *digests, *certificates, *certificate;
        uint32_t listSize, signerSize, signedDataSize, digestsSize, certificatesSize, certificateSize;
        if (signers && field(&p, signers + signersSize, &list, &listSize) && p == signers + signersSize
                && (p = list, field(&p, list + listSize, &signer, &signerSize)) && p == list + listSize
                && (p = signer, field(&p, signer + signerSize, &signedData, &signedDataSize))
                && (p = signedData, field(&p, signedData + signedDataSize, &digests, &digestsSize))
                && field(&p, signedData + signedDataSize, &certificates, &certificatesSize)
                && (p = certificates, field(&p, certificates + certificatesSize, &certificate, &certificateSize)))
            found = certificateSize == sizeof(expectedCertificate.data)
                    && !memcmp(certificate, expectedCertificate.data, certificateSize);
    }
    free(block);
    return found;
}

/* Finds and verifies the installed APK, then opens its libXlorie; false if the APK is missing or signed by another key */
static bool openLibrary(char **apk, void **library) {
    *library = NULL;
    if (!(*apk = packagePath())) {
        fputs(timedOut ? lookupTimedOut : packageNotInstalled, stderr);
        return false;
    }

    int fd = open(*apk, O_RDONLY | O_CLOEXEC);
    bool verified = fd != -1 && verify(fd);
    if (fd != -1)
        close(fd);
    if (!verified) {
        fputs(signatureMismatch, stderr);
        return false;
    }

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s!/" LIBRARY, *apk);
    *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "%s %s of " APPLICATION_ID " application (loader commit " COMMIT ")%s%s",
            *library ? "loaded" : "cannot load", path, *library ? "" : ": ", *library ? "" : dlerror());
    return true;
}

/* Returns the client API table of the installed Termux:X11, NULL if it cannot be loaded or has no client API */
extern "C" __attribute__((visibility("default"))) const void *lorieLoadInterface(void) {
    char *apk;
    void *library;
    auto getInterface = (const void *(*)(void)) (openLibrary(&apk, &library) && library ? dlsym(library, "lorieGetInterface") : NULL);
    return getInterface ? getInterface() : NULL;
}

/*
 * Re-executes the loader with the command line app_process gives the X server, "termux-x11 com.termux.x11 <arguments>",
 * keeping argv[0] "termux-x11" for pidof; the restarted loader drops the inserted argument
 */
static void restartAsServer(int *argc, char ***argv) {
    static const char restarted[] = "TERMUX_X11_LOADER_RESTARTED";
    if (getenv(restarted)) {
        unsetenv(restarted);
        if (*argc > 1 && !strcmp((*argv)[1], APPLICATION_ID)) {
            (*argv)[1] = (*argv)[0];
            (*argv)++;
            (*argc)--;
        }
        return;
    }

    char path[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length <= 0)
        return;
    path[length] = 0;
    const char *name = strrchr(path, '/'), *executable = getenv("TERMUX_EXEC__PROC_SELF_EXE");
    if (!executable || !name || strncmp(name, "/linker", 7))
        executable = path;

    const char **args = (const char**) calloc(*argc + 2, sizeof(char*));
    if (!args)
        return;
    args[0] = "termux-x11";
    args[1] = APPLICATION_ID;
    memcpy(args + 2, *argv + 1, (*argc - 1) * sizeof(char*));
    setenv(restarted, "1", 1);
    execv(executable, (char**) args);
    unsetenv(restarted);
    free(args);
}

/* Verifies the installed APK and runs lorieMain of its libXlorie, or app_process for APKs without it; started as termux-x11-preference it changes preferences */
int main(int argc, char **argv) {
    if (access("/system/bin/app_process", F_OK)) {
        fputs(headless, stderr);
        return 1;
    }
    if (android_get_device_api_level() < 24) {
        fputs(tooOld, stderr);
        return 1;
    }

    const char *name = strrchr(argv[0], '/');
    if (!strcmp(name ? name + 1 : argv[0], "termux-x11-preference"))
        setenv("TERMUX_X11_LOADER_OVERRIDE_CMDENTRYPOINT_CLASS", "com.termux.x11.LoriePreferences$Receiver", 1);
    else
        restartAsServer(&argc, &argv);

    struct sigaction usr1;
    if (!sigaction(SIGUSR1, NULL, &usr1) && usr1.sa_handler == SIG_IGN)
        setenv("TERMUX_X11_NOTIFY_PARENT", "1", 1);

    char *apk;
    void *library;
    if (!openLibrary(&apk, &library))
        return 1;

    auto lorieMain = (int (*)(int, char**, const char*)) (library ? dlsym(library, "lorieMain") : NULL);
    if (!lorieMain) {
        __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "falling back to app_process");
        return startAppProcess(argc, argv, apk);
    }
    return lorieMain(argc, argv, apk);
}
#endif

#define ENTRY_POINT "com.termux.x11.CmdEntryPoint"
#define PREFERENCE_RECEIVER "com.termux.x11.LoriePreferences$Receiver"

static const char preferenceUsage[] = "termux-x11-preference [list] {key:value} [{key2:value2}]...\n";

static size_t readAll(int fd, char *buffer, size_t size) {
    size_t length = 0;
    for (ssize_t n; length < size - 1 && (n = read(fd, buffer + length, size - 1 - length)) != 0;)
        if (n > 0)
            length += n;
        else if (errno != EINTR)
            break;
    buffer[length] = 0;
    return length;
}

static const char appNotResponding[] =
        "Termux:X11 application did not respond in 10 seconds.\n"
        "Starting it through app_process or am hung, please try again.\n";

/* Reads the output of the child until it ends or stays silent for 10 s, then kills and reaps the child; returns its wait status, -1 after the timeout */
static int readChild(pid_t pid, int fd, char *buffer, size_t size) {
    size_t length = 0;
    int ready = 1;
    struct pollfd readable = { fd, POLLIN, 0 };
    for (ssize_t n; length < size - 1 && (ready = poll(&readable, 1, 10000)) > 0 && (n = read(fd, buffer + length, size - 1 - length)) > 0;)
        length += n;
    buffer[length] = 0;
    int status = 0;
    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    return ready ? status : -1;
}

/* termux-x11-preference through `am broadcast`, for Android versions where am still reports the broadcast result */
static int amPreferences(int argc, char **argv) {
    static char input[16384], output[1 << 16];
    static const char *args[4096];
    const char *command[] = { "am", "broadcast", "-a", "com.termux.x11.CHANGE_PREFERENCE", "-p", APPLICATION_ID };
    const size_t base = sizeof(command) / sizeof(command[0]), max = sizeof(args) / sizeof(args[0]) - 4;
    size_t count = base;
    memcpy(args, command, sizeof(command));
    bool list = false;

    if (argc < 2) {
        if (isatty(0)) {
            fputs(preferenceUsage, stderr);
            return 1;
        }
        readAll(0, input, sizeof(input));
        for (char *save, *line = strtok_r(input, "\n", &save); line && count < max; line = strtok_r(NULL, "\n", &save)) {
            char *separator = line[0] == '"' ? strstr(line + 1, "\"=\"") : NULL;
            size_t length = strlen(line);
            if (!separator || line[length - 1] != '"')
                continue;
            *separator = line[length - 1] = 0;
            args[count++] = "-e";
            args[count++] = line + 1;
            args[count++] = separator + 3;
        }
        if (count == base) {
            fputs(preferenceUsage, stderr);
            return 1;
        }
    }
    for (int i = 1; i < argc && !list && count < max; i++) {
        char *separator = strchr(argv[i], ':');
        if ((list = !strcmp(argv[i], "list")) || separator) {
            args[count++] = "-e";
            args[count++] = list ? "list" : strndup(argv[i], separator - argv[i]);
            args[count++] = list ? "null" : separator + 1;
        } else {
            fprintf(stderr, "Unrecognised option %s\n%s", argv[i], preferenceUsage);
            return 1;
        }
    }

    int out[2];
    if (pipe2(out, O_CLOEXEC))
        return 1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out[1], 1);
        dup2(out[1], 2);
        unsetenv("LD_LIBRARY_PATH");
        unsetenv("LD_PRELOAD");
        execvp(args[0], (char**) args);
        _exit(127);
    }
    close(out[1]);
    int status = readChild(pid, out[0], output, sizeof(output));
    close(out[0]);
    if (status == -1) {
        fputs(appNotResponding, stderr);
        return 1;
    }

    char *result = strstr(output, "result="), *data = NULL;
    int code = result ? atoi(result + 7) : -1;
    if (code == 0) {
        puts("Something went wrong.");
        return 1;
    }
    if (code != 2 && code != 4) {
        printf("%s: Unexpected result %.*s\n%s", list ? "list" : "set", result ? (int) strspn(result + 7, "0123456789") : 0, result ? result + 7 : "", output);
        return 1;
    }
    for (char *p = output; (p = strstr(p, "data=\"")); p += 6)
        data = p + 6;
    data = data ?: output;
    size_t length = strlen(data);
    while (length && data[length - 1] == '\n')
        length--;
    if (length && data[length - 1] == '"')
        length--;
    printf("%.*s\n", (int) length, data);
    return 0;
}

/* Moves the variables the server must not get to XSTARTUP_<name>, CmdEntryPoint restores them for the X session */
static void backupEnvironment(void) {
    static const char *const names[] = { "LD_LIBRARY_PATH", "LD_PRELOAD", "CLASSPATH" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *value = getenv(names[i]);
        char saved[32];
        snprintf(saved, sizeof(saved), "XSTARTUP_%s", names[i]);
        if (value)
            setenv(saved, value, 1);
        unsetenv(names[i]);
    }
}

/* Starts CmdEntryPoint, or the preference receiver, the way APKs without lorieMain expect it */
static int startAppProcess(int argc, char **argv, const char *apk) {
    const char *entryPoint = getenv("TERMUX_X11_LOADER_OVERRIDE_CMDENTRYPOINT_CLASS");
    if (entryPoint && !strcmp(entryPoint, PREFERENCE_RECEIVER) && android_get_device_api_level() < 34)
        return amPreferences(argc, argv);
    char niceName[4096] = "--nice-name=termux-x11 com.termux.x11 ";
    for (int i = 1; i < argc; i++) {
        if (i > 1)
            strlcat(niceName, " ", sizeof(niceName));
        strlcat(niceName, argv[i], sizeof(niceName));
    }
    const char *prefix[] = { "/system/bin/app_process", "-Xnoimage-dex2oat", "/", niceName, ENTRY_POINT };
    size_t prefixCount = sizeof(prefix) / sizeof(prefix[0]);
    if (entryPoint) {
        prefix[3] = entryPoint;
        prefix[4] = NULL;
        prefixCount--;
    }
    const char **args = (const char**) calloc(prefixCount + argc, sizeof(char*));
    memcpy(args, prefix, sizeof(prefix));
    memcpy(args + prefixCount, argv + 1, (argc - 1) * sizeof(char*));
    backupEnvironment();
    setenv("CLASSPATH", apk, 1);
    execv(args[0], (char**) args);
    perror("Failed to start app_process");
    return 1;
}
