#ifdef LOADER_IMPL
#include <android/api-level.h>
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static const char packageNotInstalled[] =
        "Termux:X11 application is not found.\n"
        "You should choose latest release here: \n https://github.com/termux/termux-x11/releases/tag/nightly\n"
        "After this you should download \"termux-x11-default-release.apk\" and install it.\n";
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

/* Path of the installed APK from `pm path`, run with a clean linker environment and pipes as stdio */
static char *packagePath(void) {
    static char output[16384];
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC))
        return NULL;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(out[1], 2);
        unsetenv("LD_LIBRARY_PATH");
        unsetenv("LD_PRELOAD");
        setenv("PATH", "/system/bin:/system/xbin", 1);
        execl("/system/bin/sh", "sh", "-c", "/system/bin/pm path " APPLICATION_ID, NULL);
        _exit(127);
    }
    close(in[0]);
    close(in[1]);
    close(out[1]);
    size_t length = 0;
    for (ssize_t n; length < sizeof(output) - 1 && (n = read(out[0], output + length, sizeof(output) - 1 - length)) > 0;)
        length += n;
    output[length] = 0;
    close(out[0]);
    if (pid > 0)
        waitpid(pid, NULL, 0);

    for (char *save, *line = strtok_r(output, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        if (!strncmp(line, "package:", 8))
            return line + 8;
    return NULL;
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
        fputs(packageNotInstalled, stderr);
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
        execvp(args[0], (char**) args);
        _exit(127);
    }
    close(out[1]);
    readAll(out[0], output, sizeof(output));
    close(out[0]);
    if (pid > 0)
        waitpid(pid, NULL, 0);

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

/* Saves the variable as XSTARTUP_<name>, CmdEntryPoint restores it for the X session */
static void backup(const char *name) {
    const char *value = getenv(name);
    char saved[32];
    snprintf(saved, sizeof(saved), "XSTARTUP_%s", name);
    if (value)
        setenv(saved, value, 1);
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
    backup("LD_LIBRARY_PATH");
    backup("LD_PRELOAD");
    backup("CLASSPATH");
    const char **args = (const char**) calloc(prefixCount + argc, sizeof(char*));
    memcpy(args, prefix, sizeof(prefix));
    memcpy(args + prefixCount, argv + 1, (argc - 1) * sizeof(char*));
    unsetenv("LD_LIBRARY_PATH");
    unsetenv("LD_PRELOAD");
    setenv("CLASSPATH", apk, 1);
    execv(args[0], (char**) args);
    perror("Failed to start app_process");
    return 1;
}
