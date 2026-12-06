/*
 * Binder for executables that are not Android applications (Termux programs, adb shell).
 *
 * The process hosts one local binder and hands it to the app by replaying a broadcast recorded by
 * `CmdEntryPoint --client-info` (ACTION_START, or CHANGE_PREFERENCE for termux-x11-preference); the app then calls
 * that binder (Surface, file descriptors, the preference answer).
 * Three interchangeable transports implement this, the caller tries them in order:
 *  - ndk: libbinder_ndk, API 29+. A Surface is read with ANativeWindow_readFromParcel on 34+,
 *    below that from the platform Parcel behind the AParcel with the libgui code of the libbinder transport.
 *  - libbinder: the platform C++ libbinder/libgui used through mangled symbols and mirror classes.
 *    Not reachable under a native bridge.
 *  - art: an ART VM started on the APK the way app_process does, using android.os.Binder through JNI.
 *    API 24-30 ship a dummy libsigchain, so libart is relinked to the AOSP sigchain code below.
 *    Refuses to run under a native bridge (the translated libnativehelper aborts).
 * A failed load leaves nothing behind so the next transport can be tried; a loaded one stays for the process lifetime.
 */

#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <csignal>
#include <iterator>
#include <dlfcn.h>
#include <elf.h>
#include <jni.h>
#include <link.h>
#include <ucontext.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <android/api-level.h>
#include <android/log.h>
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/native_window_jni.h>
#include "transport.h"

/*
 * Same as libutils utf16_to_utf8, which libbinder and libbinder_ndk use: a surrogate pair becomes 4 bytes,
 * a lone surrogate is encoded as its own 3-byte sequence and U+0000 as a zero byte.
 */
static char *utf16ToUtf8(const char16_t *text, size_t length) {
    auto *out = (char*) malloc(length * 3 + 1), *p = out;
    for (size_t i = 0; out && i < length; i++) {
        uint32_t c = text[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < length && text[i + 1] >= 0xdc00 && text[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (text[++i] - 0xdc00);
        if (c < 0x80)
            *p++ = (char) c;
        else if (c < 0x800)
            *p++ = (char) (0xc0 | c >> 6), *p++ = (char) (0x80 | (c & 0x3f));
        else if (c < 0x10000)
            *p++ = (char) (0xe0 | c >> 12), *p++ = (char) (0x80 | (c >> 6 & 0x3f)), *p++ = (char) (0x80 | (c & 0x3f));
        else
            *p++ = (char) (0xf0 | c >> 18), *p++ = (char) (0x80 | (c >> 12 & 0x3f)), *p++ = (char) (0x80 | (c >> 6 & 0x3f)), *p++ = (char) (0x80 | (c & 0x3f));
    }
    if (out)
        *p = 0;
    return out;
}

/*
 * Decodes like ART's NewStringUTF, through which the app_process path hands strings to Java: modified UTF-8 is
 * accepted too, so encoded surrogates pass through as they are and a 4-byte sequence becomes a surrogate pair.
 * Malformed bytes become U+FFFD. Returns the number of UTF-16 units or -1 if out is too small.
 */
static ssize_t utf8ToUtf16(const char *text, char16_t *out, size_t size) {
    size_t length = 0;
    for (auto *p = (const uint8_t*) text; *p;) {
        uint32_t c = *p++;
        int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        bool stray = (c >= 0x80 && !extra) || c >= 0xf8;
        c &= extra ? 0x3f >> extra : 0x7f;
        for (; extra && (*p & 0xc0) == 0x80; extra--)
            c = c << 6 | (*p++ & 0x3f);
        if (stray || extra || c > 0x10ffff)
            c = 0xfffd;
        if (length + (c >= 0x10000 ? 2 : 1) > size)
            return -1;
        if (c >= 0x10000) {
            out[length++] = (char16_t) (0xd800 + ((c - 0x10000) >> 10));
            out[length++] = (char16_t) (0xdc00 + (c & 0x3ff));
        } else
            out[length++] = (char16_t) c;
    }
    return (ssize_t) length;
}

const char *const lorieTransportNames[LORIE_TRANSPORT_COUNT] = { "ndk", "libbinder", "art", "app_process" };

struct lorieParcel {
    lorieTransport transport;
    void *parcel;
    JNIEnv *env;
};

static lorieTransport loading = LORIE_TRANSPORT_COUNT, loaded = LORIE_TRANSPORT_COUNT;

/* Reports why something failed to stderr and logcat if TERMUX_X11_DEBUG is set; returns false */
__attribute__((format(printf, 1, 2))) static bool failed(const char *format, ...) {
    if (!getenv("TERMUX_X11_DEBUG"))
        return false;
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    const char *name = loading < LORIE_TRANSPORT_COUNT ? lorieTransportNames[loading] : "transport";
    fprintf(stderr, "%s: %s\n", name, message);
    __android_log_print(ANDROID_LOG_WARN, "LorieTransport", "%s: %s", name, message);
    return false;
}

static void *openLibrary(const char *name) {
    void *library = dlopen(name, RTLD_NOW);
    if (!library)
        failed("%s", dlerror());
    return library;
}

/* Lets the gralloc HAL find its vendor dependencies in executables that have no sphal namespace (8.x) */
static void addVendorLibraryPaths(void) {
#ifdef __LP64__
#define LIB "lib64"
#else
#define LIB "lib"
#endif
    auto getNamespace = (void *(*)(const char*)) dlsym(RTLD_DEFAULT, "android_get_exported_namespace");
    auto getPath = (void (*)(char*, size_t)) dlsym(RTLD_DEFAULT, "android_get_LD_LIBRARY_PATH");
    auto setPath = (void (*)(const char*)) dlsym(RTLD_DEFAULT, "android_update_LD_LIBRARY_PATH");
    if (!getNamespace || !getPath || !setPath || getNamespace("sphal"))
        return;
    char path[4096] = "";
    getPath(path, sizeof(path));
    static const char vendor[] = ":/odm/" LIB ":/vendor/" LIB ":/system/" LIB "/vndk-sp";
    if (strstr(path, vendor + 1))
        return;
    strlcat(path, vendor + !*path, sizeof(path));
    setPath(path);
    setenv("LD_LIBRARY_PATH", path, 1);
#undef LIB
}

static const char *descriptor;
static lorieTransactHandler handler;

struct Transaction {
    enum : int64_t { selfBinder = -1 };
    char descriptor[128];
    unsigned code, flags, count;
    int64_t words[1024 + 8192];
};

/*
 * The text replacing the placeholder (a document tag or a preference request) the way Parcel.writeString puts it:
 * UTF-16 length, UTF-16 units with a terminator, padded to whole words
 */
static struct {
    uint32_t words[8192];
    unsigned count;
} tag;

static bool encodeTag(const char *text) {
    static char16_t units[2 * (std::size(tag.words) - 1)];
    memset(units, 0, sizeof(units));
    ssize_t length = utf8ToUtf16(text ? text : "", units, std::size(units) - 2);
    if (length < 0)
        return failed("the text for the placeholder is too long");
    tag.count = 0;
    tag.words[tag.count++] = (uint32_t) length;
    for (ssize_t i = 0; i <= length; i += 2)
        tag.words[tag.count++] = units[i] | (uint32_t) units[i + 1] << 16;
    return true;
}

/*
 * Reads one transaction of the `<descriptor> <code> <flags> <token>... .` recording format, see BroadcastRecorder.java:
 * a hex word, B for our binder, <TAG> for the tag and L<hex> for the length of the bundle holding it.
 */
static bool readTransaction(FILE *recording, Transaction *t) {
    char token[16];
    if (fscanf(recording, "%127s %u %u", t->descriptor, &t->code, &t->flags) != 3)
        return false;
    for (t->count = 0; fscanf(recording, "%15s", token) == 1 && strcmp(token, ".");) {
        bool isTag = !strcmp(token, "<TAG>");
        if (t->count + (isTag ? tag.count : 1) > std::size(t->words))
            return failed("%s transaction %u is too long", t->descriptor, t->code);
        if (isTag)
            for (unsigned i = 0; i < tag.count; i++)
                t->words[t->count++] = tag.words[i];
        else if (token[0] == 'L')
            t->words[t->count++] = (int64_t) (strtoul(token + 1, nullptr, 16) + tag.count * 4);
        else
            t->words[t->count++] = !strcmp(token, "B") ? Transaction::selfBinder : (int64_t) strtoul(token, nullptr, 16);
    }
    return true;
}

namespace legacy {
class Parcel;
static bool surfaceReader;
static bool loadSurfaceReader(void);
static ANativeWindow *readPlatformSurface(const Parcel *parcel);
}

namespace ndk {
#define BINDER_FUNCTIONS(F) \
    F(AIBinder_Class_define) F(AIBinder_new) F(AIBinder_associateClass) F(AIBinder_prepareTransaction) F(AIBinder_transact) \
    F(AParcel_writeStrongBinder) F(AParcel_readStrongBinder) F(AParcel_writeInt32) F(AParcel_readInt32) F(AParcel_readString) \
    F(AParcel_writeParcelFileDescriptor) F(AParcel_readStatusHeader) F(AParcel_writeStatusHeader) F(AParcel_delete) \
    F(AStatus_newOk) F(AStatus_isOk) F(AStatus_getExceptionCode) F(AStatus_delete)

static struct {
#define F(name) decltype(&name) name;
    BINDER_FUNCTIONS(F)
#undef F
    AIBinder *(*AServiceManager_checkService)(const char *instance);
    void (*ABinderProcess_startThreadPool)(void);
    binder_status_t (*ANativeWindow_readFromParcel)(const AParcel *parcel, ANativeWindow **window);
    const legacy::Parcel *(*AParcel_viewPlatformParcel)(const AParcel *parcel);
    AIBinder_Class *selfClass;
    AIBinder *self;
} binder;

static binder_status_t onTransact(__unused AIBinder *self, transaction_code_t code, const AParcel *in, AParcel *out) {
    lorieParcel data = { LORIE_TRANSPORT_NDK, (void*) in }, reply = { LORIE_TRANSPORT_NDK, out };
    return handler(code, &data, &reply) ? STATUS_OK : STATUS_UNKNOWN_TRANSACTION;
}

static AIBinder_Class *defineClass(const char *name) {
    return binder.AIBinder_Class_define(name, +[](void *args) -> void* { return args; }, +[](__unused void *data) {}, onTransact);
}

static bool load(void) {
    void *library = openLibrary("libbinder_ndk.so");
    if (!library)
        return false;
#define F(name) if (!(*(void**) &binder.name = dlsym(library, #name))) return failed("%s", dlerror());
    BINDER_FUNCTIONS(F)
    F(AServiceManager_checkService)
    F(ABinderProcess_startThreadPool)
#undef F
    void *nativeWindow = dlopen("libnativewindow.so", RTLD_NOW);
    if (nativeWindow)
        *(void**) &binder.ANativeWindow_readFromParcel = dlsym(nativeWindow, "ANativeWindow_readFromParcel");
    if (!binder.ANativeWindow_readFromParcel) {
        *(void**) &binder.AParcel_viewPlatformParcel = dlsym(library, "_Z26AParcel_viewPlatformParcelPK7AParcel");
        legacy::surfaceReader = legacy::loadSurfaceReader();
    }

    if (!(binder.selfClass = defineClass(descriptor)) || !(binder.self = binder.AIBinder_new(binder.selfClass, nullptr)))
        return failed("cannot create a binder of %s", descriptor);
    binder.ABinderProcess_startThreadPool();
    return true;
}

static bool sendBroadcast(FILE *recording) {
    static Transaction t;
    AIBinder *target = binder.AServiceManager_checkService("activity");
    bool replayed = false;
    if (!target)
        return failed("the activity service was not found");

    while (readTransaction(recording, &t)) {
        AParcel *in, *out;
        AStatus *status = nullptr;
        if (!target)
            return failed("no binder to send %s transaction %u to", t.descriptor, t.code);
        if (!binder.AIBinder_associateClass(target, defineClass(t.descriptor)) || binder.AIBinder_prepareTransaction(target, &in) != STATUS_OK)
            return failed("cannot prepare %s transaction %u", t.descriptor, t.code);
        for (unsigned i = 0; i < t.count; i++)
            if (t.words[i] < 0)
                binder.AParcel_writeStrongBinder(in, binder.self);
            else
                binder.AParcel_writeInt32(in, (int32_t) t.words[i]);
        if (binder_status_t error = binder.AIBinder_transact(target, t.code, &in, &out, t.flags))
            return failed("%s transaction %u failed with %d", t.descriptor, t.code, error);
        int32_t exception = 0;
        if (!(t.flags & FLAG_ONEWAY)) {
            if (binder_status_t error = binder.AParcel_readStatusHeader(out, &status))
                exception = error;
            else if (!binder.AStatus_isOk(status))
                exception = binder.AStatus_getExceptionCode(status);
        }
        if (status)
            binder.AStatus_delete(status);
        target = nullptr;
        if (!exception)
            binder.AParcel_readStrongBinder(out, &target);
        binder.AParcel_delete(out);
        if (exception)
            return failed("%s transaction %u answered with exception %d", t.descriptor, t.code, exception);
        replayed = true;
    }
    return replayed || failed("the recording has no transactions");
}

static int32_t readInt32(const lorieParcel *parcel) {
    int32_t value = 0;
    binder.AParcel_readInt32((const AParcel*) parcel->parcel, &value);
    return value;
}

static char *readString(const lorieParcel *parcel) {
    char *string = nullptr;
    binder.AParcel_readString((const AParcel*) parcel->parcel, &string, +[](void *data, int32_t length, char **buffer) -> bool {
        if (length < 0)
            return true;
        *buffer = *(char**) data = (char*) calloc(1, length);
        return *buffer != nullptr;
    });
    return string;
}

static ANativeWindow *readSurface(const lorieParcel *parcel) {
    auto *in = (const AParcel*) parcel->parcel;
    ANativeWindow *window = nullptr;
    if (!readInt32(parcel))
        return nullptr;
    if (binder.ANativeWindow_readFromParcel) {
        binder_status_t error = binder.ANativeWindow_readFromParcel(in, &window);
        return !error ? window : (failed("ANativeWindow_readFromParcel failed with %d", error), nullptr);
    }
    /* AParcel is { const AIBinder *binder; android::Parcel *parcel; ... } where the platform accessor is missing */
    auto *platform = binder.AParcel_viewPlatformParcel ? binder.AParcel_viewPlatformParcel(in) : ((const legacy::Parcel* const*) in)[1];
    return legacy::surfaceReader ? legacy::readPlatformSurface(platform) : (failed("cannot read the Surface"), nullptr);
}

static void writeNoException(lorieParcel *parcel) {
    AStatus *ok = binder.AStatus_newOk();
    binder.AParcel_writeStatusHeader((AParcel*) parcel->parcel, ok);
    binder.AStatus_delete(ok);
}
}

/* libbinder before libbinder_ndk, reached through mirrored declarations of the AOSP 7.0-9 classes. */
namespace legacy {
typedef int32_t status_t;

class RefBase {};
class Parcel;
class String16;

class IBinder : public virtual RefBase {
public:
    virtual void queryLocalInterface() = 0;
    virtual void getInterfaceDescriptor() = 0;
    virtual void isBinderAlive() = 0;
    virtual void pingBinder() = 0;
    virtual void dump() = 0;
    virtual status_t transact(uint32_t code, const Parcel &data, Parcel *reply, uint32_t flags) = 0;
};

class ProcessState : public virtual RefBase {};
class IGraphicBufferProducer : public virtual RefBase {};
class Surface : public RefBase {};

template <typename T> class sp {
public:
    T *ptr = nullptr;
    sp() = default;
    sp(T *object);
    sp(const sp &other) : sp(other.ptr) {}
    sp &operator=(const sp &other) {
        sp copy(other);
        T *old = ptr;
        ptr = copy.ptr;
        copy.ptr = old;
        return *this;
    }
    ~sp();
};

static struct {
    void (*incStrong)(const RefBase *self, const void *id);
    void (*decStrong)(const RefBase *self, const void *id);
    void (*String16_new)(String16 *self, const char *string);
    void (*String16_delete)(String16 *self);
    void (*Parcel_new)(Parcel *self);
    void (*Parcel_delete)(Parcel *self);
    status_t (*writeInterfaceToken)(Parcel *self, const String16 &descriptor);
    status_t (*writeString16)(Parcel *self, const String16 &string);
    status_t (*writeInt32)(Parcel *self, int32_t value);
    status_t (*writeStrongBinder)(Parcel *self, const sp<IBinder> &binder);
    status_t (*writeNoException)(Parcel *self);
    status_t (*writeDupFileDescriptor)(Parcel *self, int fd);
    bool (*enforceInterface)(const Parcel *self, const String16 &descriptor, void *threadState);
    int32_t (*readInt32)(const Parcel *self);
    int32_t (*readExceptionCode)(const Parcel *self);
    sp<IBinder> (*readStrongBinder)(const Parcel *self);
    const char16_t *(*readString16Inplace)(const Parcel *self, size_t *length);
    sp<ProcessState> (*ProcessState_self)(void);
    sp<IBinder> (*getContextObject)(ProcessState *self, const sp<IBinder> &caller);
    void (*startThreadPool)(ProcessState *self);
    void (*BBinder_new)(void *self);
    void *BBinder_onTransact;
} lib;

template <typename T> sp<T>::sp(T *object) : ptr(object) {
    if (ptr)
        lib.incStrong(ptr, this);
}

template <typename T> sp<T>::~sp() {
    if (ptr)
        lib.decStrong(ptr, this);
}

class String16 {
public:
    explicit String16(const char *string) { lib.String16_new(this, string); }
    ~String16() { lib.String16_delete(this); }
private:
    const char16_t *string;
};

class Parcel {
public:
    Parcel() { lib.Parcel_new(this); }
    ~Parcel() { lib.Parcel_delete(this); }
private:
    alignas(16) char opaque[1024];
};

static sp<IBinder> self;

static bool loadProcessState(void *binder, void *utils) {
#define F(library, field, symbol) if (!(*(void**) &lib.field = dlsym(library, symbol))) return failed("%s", dlerror());
    F(utils, incStrong, "_ZNK7android7RefBase9incStrongEPKv")
    F(utils, decStrong, "_ZNK7android7RefBase9decStrongEPKv")
    F(binder, ProcessState_self, "_ZN7android12ProcessState4selfEv")
    F(binder, startThreadPool, "_ZN7android12ProcessState15startThreadPoolEv")
#undef F
    return true;
}

static struct {
    void (*String16_new)(void *self);
    status_t (*readFromParcel)(void *self, const Parcel *parcel, bool nameAlreadyRead);
    sp<Surface> (*toSurface)(const void *self, bool controlledByApp);
    void (*Surface_new)(void *self, const sp<IGraphicBufferProducer> &producer, bool controlledByApp);
    void (*Surface_newWithHandle)(void *self, const sp<IGraphicBufferProducer> &producer, bool controlledByApp, const sp<IBinder> &handle);
    void **vtable;
} gui;

/* Loads libgui's android.view.Surface parcelling, the one ANativeWindow_readFromParcel uses since Android 14 */
static bool loadSurfaceReader(void) {
    void *binder = openLibrary("libbinder.so"), *utils = openLibrary("libutils.so"), *library = openLibrary("libgui.so");
    if (!binder || !utils || !library || !loadProcessState(binder, utils))
        return false;
#define F(library, field, symbol) if (!(*(void**) &gui.field = dlsym(library, symbol))) return failed("%s", dlerror());
    F(utils, String16_new, "_ZN7android8String16C1Ev")
    F(library, readFromParcel, "_ZN7android4view7Surface14readFromParcelEPKNS_6ParcelEb")
    F(library, vtable, "_ZTVN7android4view7SurfaceE")
#undef F
    *(void**) &gui.toSurface = dlsym(library, "_ZNK7android4view7Surface9toSurfaceEb");
    *(void**) &gui.Surface_new = dlsym(library, "_ZN7android7SurfaceC1ERKNS_2spINS_22IGraphicBufferProducerEEEb");
    *(void**) &gui.Surface_newWithHandle = dlsym(library, "_ZN7android7SurfaceC1ERKNS_2spINS_22IGraphicBufferProducerEEEbRKNS1_INS_7IBinderEEE");
    return gui.toSurface || gui.Surface_new || gui.Surface_newWithHandle || failed("libgui has no way to create an android::Surface");
}

static bool isProducer(void *object) {
    Dl_info info;
    return object && dladdr(*(void**) object, &info) && info.dli_sname && strstr(info.dli_sname, "GraphicBufferProducer");
}

static ANativeWindow *nativeWindow(Surface *surface) {
    for (int i = 0; surface && i < 8; i++)
        if (*(const int*) ((void**) surface + i) == ('_' << 24 | 'w' << 16 | 'n' << 8 | 'd'))
            return (ANativeWindow*) ((void**) surface + i);
    return nullptr;
}

/*
 * Wraps the producer of a libgui view::Surface { vptr, name, graphicBufferProducer, ... } into an android::Surface:
 * by view::Surface::toSurface where it exists, by the android::Surface constructor before.
 */
static sp<Surface> toSurface(void **view) {
    if (gui.toSurface)
        return gui.toSurface(view, false);
    if (!isProducer(view[2]))
        return failed("the view::Surface holds no IGraphicBufferProducer"), sp<Surface>();
    auto &producer = *(const sp<IGraphicBufferProducer>*) (view + 2);
    void *object = calloc(1, 32768);
    if (object && gui.Surface_new)
        gui.Surface_new(object, producer, false);
    else if (object)
        gui.Surface_newWithHandle(object, producer, false, sp<IBinder>());
    return sp<Surface>((Surface*) object);
}

static ANativeWindow *readPlatformSurface(const Parcel *parcel) {
    void *view[32] = { gui.vtable + 2 };
    sp<Surface> surface;
    gui.String16_new(view + 1);
    if (status_t error = gui.readFromParcel(view, parcel, false))
        failed("view::Surface::readFromParcel failed with %d", error);
    else if (!(surface = toSurface(view)).ptr)
        failed("cannot create an android::Surface");
    ((void (*)(void*)) gui.vtable[2])(view);
    ANativeWindow *window = nativeWindow(surface.ptr);
    if (window)
        ANativeWindow_acquire(window);
    else if (surface.ptr)
        failed("no ANativeWindow found in android::Surface");
    return window;
}

static status_t onTransact(__unused IBinder *binder, uint32_t code, const Parcel &data, Parcel *reply, __unused uint32_t flags) {
    if (!lib.enforceInterface(&data, String16(descriptor), nullptr))
        return -1; // PERMISSION_DENIED
    lorieParcel in = { LORIE_TRANSPORT_LIBBINDER, (void*) &data }, out = { LORIE_TRANSPORT_LIBBINDER, reply };
    return handler(code, &in, &out) ? 0 : -74; // UNKNOWN_TRANSACTION
}

/* A BBinder whose vtable is a copy with onTransact replaced */
static IBinder *createBinder(void) {
    static void *vtable[3 + 64];
    void *object = calloc(1, 512);
    if (!object)
        return nullptr;
    lib.BBinder_new(object);
    void **original = *(void***) object;
    memcpy(vtable, original - 3, sizeof(vtable));
    for (size_t i = 3; i < sizeof(vtable) / sizeof(vtable[0]); i++)
        if (vtable[i] == lib.BBinder_onTransact) {
            vtable[i] = (void*) onTransact;
            *(void***) object = vtable + 3;
            return (IBinder*) object;
        }
    return nullptr;
}

static bool load(void) {
    void *binder = openLibrary("libbinder.so"), *utils = openLibrary("libutils.so");
    if (!binder || !utils || !loadProcessState(binder, utils))
        return false;
#define F(library, field, symbol) if (!(*(void**) &lib.field = dlsym(library, symbol))) return failed("%s", dlerror());
    F(utils, String16_new, "_ZN7android8String16C1EPKc")
    F(utils, String16_delete, "_ZN7android8String16D1Ev")
    F(binder, Parcel_new, "_ZN7android6ParcelC1Ev")
    F(binder, Parcel_delete, "_ZN7android6ParcelD1Ev")
    F(binder, writeInterfaceToken, "_ZN7android6Parcel19writeInterfaceTokenERKNS_8String16E")
    F(binder, writeString16, "_ZN7android6Parcel13writeString16ERKNS_8String16E")
    F(binder, writeInt32, "_ZN7android6Parcel10writeInt32Ei")
    F(binder, writeStrongBinder, "_ZN7android6Parcel17writeStrongBinderERKNS_2spINS_7IBinderEEE")
    F(binder, writeNoException, "_ZN7android6Parcel16writeNoExceptionEv")
    F(binder, writeDupFileDescriptor, "_ZN7android6Parcel22writeDupFileDescriptorEi")
    F(binder, enforceInterface, "_ZNK7android6Parcel16enforceInterfaceERKNS_8String16EPNS_14IPCThreadStateE")
    F(binder, readInt32, "_ZNK7android6Parcel9readInt32Ev")
    F(binder, readExceptionCode, "_ZNK7android6Parcel17readExceptionCodeEv")
    F(binder, readStrongBinder, "_ZNK7android6Parcel16readStrongBinderEv")
    F(binder, readString16Inplace, sizeof(size_t) == 8 ? "_ZNK7android6Parcel19readString16InplaceEPm" : "_ZNK7android6Parcel19readString16InplaceEPj")
    F(binder, getContextObject, "_ZN7android12ProcessState16getContextObjectERKNS_2spINS_7IBinderEEE")
    F(binder, BBinder_new, "_ZN7android7BBinderC1Ev")
    F(binder, BBinder_onTransact, "_ZN7android7BBinder10onTransactEjRKNS_6ParcelEPS1_j")
#undef F

    IBinder *binderObject = createBinder();
    if (!binderObject)
        return failed("BBinder::onTransact was not found in the BBinder vtable");
    self = sp<IBinder>(binderObject);
    surfaceReader = loadSurfaceReader();
    lib.startThreadPool(lib.ProcessState_self().ptr);
    return true;
}

static sp<IBinder> getService(const char *name) {
    Parcel data, reply;
    lib.writeInterfaceToken(&data, String16("android.os.IServiceManager"));
    lib.writeString16(&data, String16(name));
    sp<IBinder> context = lib.getContextObject(lib.ProcessState_self().ptr, sp<IBinder>());
    if (!context.ptr)
        return failed("there is no context manager"), sp<IBinder>();
    if (status_t error = context.ptr->transact(1 /* GET_SERVICE_TRANSACTION */, data, &reply, 0))
        return failed("servicemanager getService failed with %d", error), sp<IBinder>();
    if (int32_t exception = android_get_device_api_level() >= 30 ? lib.readExceptionCode(&reply) : 0)
        return failed("servicemanager getService answered with exception %d", exception), sp<IBinder>();
    return lib.readStrongBinder(&reply);
}

static bool sendBroadcast(FILE *recording) {
    static Transaction t;
    sp<IBinder> target = getService("activity");
    bool replayed = false;
    if (!target.ptr)
        return failed("the activity service was not found");

    while (readTransaction(recording, &t)) {
        Parcel data, reply;
        if (!target.ptr)
            return failed("no binder to send %s transaction %u to", t.descriptor, t.code);
        lib.writeInterfaceToken(&data, String16(t.descriptor));
        for (unsigned i = 0; i < t.count; i++)
            if (t.words[i] < 0)
                lib.writeStrongBinder(&data, self);
            else
                lib.writeInt32(&data, (int32_t) t.words[i]);
        if (status_t error = target.ptr->transact(t.code, data, &reply, t.flags))
            return failed("%s transaction %u failed with %d", t.descriptor, t.code, error);
        if (int32_t exception = !(t.flags & FLAG_ONEWAY) ? lib.readExceptionCode(&reply) : 0)
            return failed("%s transaction %u answered with exception %d", t.descriptor, t.code, exception);
        target = lib.readStrongBinder(&reply);
        replayed = true;
    }
    return replayed || failed("the recording has no transactions");
}

static char *readString(const lorieParcel *parcel) {
    size_t length = 0;
    const char16_t *text = lib.readString16Inplace((const Parcel*) parcel->parcel, &length);
    return text ? utf16ToUtf8(text, length) : nullptr;
}

static ANativeWindow *readSurface(const lorieParcel *parcel) {
    auto *data = (const Parcel*) parcel->parcel;
    if (!lib.readInt32(data))
        return nullptr;
    return surfaceReader ? readPlatformSurface(data) : (failed("cannot read the Surface"), nullptr);
}

static void writeFileDescriptor(lorieParcel *parcel, int fd) {
    auto *reply = (Parcel*) parcel->parcel;
    lib.writeInt32(reply, fd != -1);
    if (fd != -1) {
        lib.writeInt32(reply, 0);
        lib.writeDupFileDescriptor(reply, fd);
    }
}
}

/* A Java VM started in this process, for when neither libbinder_ndk nor libbinder can be used directly. */
namespace art {
/*
 * Copyright (C) 2014 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* AOSP's libsigchain (art/sigchainlib/sigchain.cc) of Android 7 and 8-10 without the libc interposition */
namespace sigchain7 {
typedef bool (*SpecialSignalHandlerFn)(int, siginfo_t*, void*);

static struct {
    struct sigaction action;
    bool claimed;
    SpecialSignalHandlerFn special;
} chains[_NSIG];

static void InitializeSignalChain(void) {}

static void ClaimSignalChain(int signal, struct sigaction *oldAction) {
    chains[signal].action = *oldAction;
    chains[signal].claimed = true;
}

static void UnclaimSignalChain(int signal) {
    chains[signal].claimed = false;
    sigaction(signal, &chains[signal].action, nullptr);
}

static void InvokeUserSignalHandler(int signal, siginfo_t *info, void *context) {
    if (signal <= 0 || signal >= _NSIG || !chains[signal].claimed)
        abort();

    if (SpecialSignalHandlerFn managed = chains[signal].special) {
        sigset_t mask, oldMask;
        sigfillset(&mask);
        sigprocmask(SIG_BLOCK, &mask, &oldMask);
        bool handled = managed(signal, info, context);
        sigprocmask(SIG_SETMASK, &oldMask, nullptr);
        if (handled)
            return;
    }

    const struct sigaction &action = chains[signal].action;
    if ((action.sa_flags & SA_SIGINFO) && action.sa_sigaction) {
        sigset_t oldMask;
        sigprocmask(SIG_BLOCK, &action.sa_mask, &oldMask);
        action.sa_sigaction(signal, info, context);
        sigprocmask(SIG_SETMASK, &oldMask, nullptr);
    } else if (!(action.sa_flags & SA_SIGINFO) && action.sa_handler != SIG_DFL) {
        if (action.sa_handler != SIG_IGN)
            action.sa_handler(signal);
    } else {
        ::signal(signal, SIG_DFL);
        raise(signal);
    }
}

static void EnsureFrontOfChain(int signal, struct sigaction *expectedAction) {
    struct sigaction current;
    sigaction(signal, nullptr, &current);
    if (current.sa_sigaction != expectedAction->sa_sigaction) {
        ClaimSignalChain(signal, &current);
        sigaction(signal, expectedAction, nullptr);
    }
}

static void SetSpecialSignalHandlerFn(int signal, SpecialSignalHandlerFn fn) {
    chains[signal].special = fn;
    if (!chains[signal].claimed) {
        struct sigaction action = {}, oldAction;
        action.sa_sigaction = InvokeUserSignalHandler;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        if (sigaction(signal, &action, &oldAction) != -1)
            ClaimSignalChain(signal, &oldAction);
    }
}
}

namespace sigchain8 {
struct SigchainAction {
    bool (*sc_sigaction)(int, siginfo_t*, void*);
    sigset_t sc_mask;
    uint64_t sc_flags;
};

enum { SIGCHAIN_ALLOW_NORETURN = 1 };

static pthread_key_t handlingSignal;

static struct {
    bool claimed;
    struct sigaction action;
    SigchainAction special[2];
} chains[_NSIG];

static void handler(int signal, siginfo_t *info, void *context) {
    if (!pthread_getspecific(handlingSignal)) {
        for (const auto &special : chains[signal].special) {
            if (!special.sc_sigaction)
                break;

            sigset_t previousMask;
            sigprocmask(SIG_SETMASK, &special.sc_mask, &previousMask);
            void *wasHandling = pthread_getspecific(handlingSignal);
            if (!(special.sc_flags & SIGCHAIN_ALLOW_NORETURN))
                pthread_setspecific(handlingSignal, (void*) 1);
            bool handled = special.sc_sigaction(signal, info, context);
            pthread_setspecific(handlingSignal, wasHandling);
            if (handled)
                return;
            sigprocmask(SIG_SETMASK, &previousMask, nullptr);
        }
    }

    const struct sigaction &action = chains[signal].action;
    sigset_t mask = ((ucontext_t*) context)->uc_sigmask;
    for (int i = 1; i < _NSIG; i++)
        if (sigismember(&action.sa_mask, i) == 1)
            sigaddset(&mask, i);
    if (!(action.sa_flags & SA_NODEFER))
        sigaddset(&mask, signal);
    sigprocmask(SIG_SETMASK, &mask, nullptr);

    if (action.sa_flags & SA_SIGINFO)
        action.sa_sigaction(signal, info, context);
    else if (action.sa_handler == SIG_DFL)
        abort();
    else if (action.sa_handler != SIG_IGN)
        action.sa_handler(signal);
}

static void registerHandler(int signal) {
    struct sigaction action = {};
    action.sa_sigaction = handler;
    action.sa_flags = SA_RESTART | SA_SIGINFO | SA_ONSTACK;
    sigfillset(&action.sa_mask);
    sigaction(signal, &action, &chains[signal].action);
}

static void AddSpecialSignalHandlerFn(int signal, SigchainAction *sa) {
    for (auto &slot : chains[signal].special)
        if (!slot.sc_sigaction) {
            slot = *sa;
            break;
        }
    if (!chains[signal].claimed) {
        registerHandler(signal);
        chains[signal].claimed = true;
    }
}

static void RemoveSpecialSignalHandlerFn(int signal, bool (*fn)(int, siginfo_t*, void*)) {
    auto &special = chains[signal].special;
    for (size_t i = 0; i < 2; i++)
        if (special[i].sc_sigaction == fn) {
            for (size_t j = i; j < 1; j++)
                special[j] = special[j + 1];
            special[1].sc_sigaction = nullptr;
            return;
        }
}

static void EnsureFrontOfChain(int signal) {
    struct sigaction current;
    sigaction(signal, nullptr, &current);
    if (current.sa_sigaction != handler)
        registerHandler(signal);
}
}

struct Redirect {
    const char *name;
    void *to, *from;
};

static const ElfW(Dyn) *dynamicSection(const dl_phdr_info *info) {
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC)
            return (const ElfW(Dyn)*) (info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    return nullptr;
}

static unsigned int elfHash(const char *name) {
    unsigned int hi, hash = 0;
    while (*name) {
        hash = (hash << 4) + (unsigned char) *name++;
        hi = hash & 0xf0000000;
        hash ^= hi;
        hash ^= hi >> 24;
    }
    return hash;
}

static unsigned int gnuHash(const char *name) {
    unsigned int h = 5381;
    while (*name)
        h = h * 33 + (unsigned char) *name++;
    return h;
}

/* Wine's find_symbol (loader/preloader.c) */
static void *findSymbol(const dl_phdr_info *info, const char *var, int type) {
    const ElfW(Dyn) *dyn = dynamicSection(info);
    const ElfW(Sym) *symtab = nullptr;
    const Elf32_Word *hashtab = nullptr;
    const Elf32_Word *gnuHashtab = nullptr;
    const char *strings = nullptr;
    Elf32_Word idx;

    if (!dyn)
        return nullptr;

    while (dyn->d_tag) {
        if (dyn->d_tag == DT_STRTAB)
            strings = (const char*) (dyn->d_un.d_ptr + info->dlpi_addr);
        if (dyn->d_tag == DT_SYMTAB)
            symtab = (const ElfW(Sym)*) (dyn->d_un.d_ptr + info->dlpi_addr);
        if (dyn->d_tag == DT_HASH)
            hashtab = (const Elf32_Word*) (dyn->d_un.d_ptr + info->dlpi_addr);
        if (dyn->d_tag == DT_GNU_HASH)
            gnuHashtab = (const Elf32_Word*) (dyn->d_un.d_ptr + info->dlpi_addr);
        dyn++;
    }

    if (!symtab || !strings)
        return nullptr;

    if (gnuHashtab) {
        const unsigned int hash = gnuHash(var);
        const Elf32_Word nbuckets = gnuHashtab[0];
        const Elf32_Word symbias = gnuHashtab[1];
        const Elf32_Word nwords = gnuHashtab[2];
        const ElfW(Addr) *bitmask = (const ElfW(Addr)*) (gnuHashtab + 4);
        const Elf32_Word *buckets = (const Elf32_Word*) (bitmask + nwords);
        const Elf32_Word *chains = buckets + nbuckets - symbias;

        if (!(idx = buckets[hash % nbuckets]))
            return nullptr;
        do {
            if ((chains[idx] & ~1u) == (hash & ~1u) &&
                ELF32_ST_BIND(symtab[idx].st_info) == STB_GLOBAL &&
                ELF32_ST_TYPE(symtab[idx].st_info) == type &&
                !strcmp(strings + symtab[idx].st_name, var))
                goto found;
        } while (!(chains[idx++] & 1u));
    } else if (hashtab) {
        const unsigned int hash = elfHash(var);
        const Elf32_Word nbuckets = hashtab[0];
        const Elf32_Word *buckets = hashtab + 2;
        const Elf32_Word *chains = buckets + nbuckets;

        for (idx = buckets[hash % nbuckets]; idx; idx = chains[idx]) {
            if (ELF32_ST_BIND(symtab[idx].st_info) == STB_GLOBAL &&
                ELF32_ST_TYPE(symtab[idx].st_info) == type &&
                !strcmp(strings + symtab[idx].st_name, var))
                goto found;
        }
    }
    return nullptr;

found:
    return (void*) (symtab[idx].st_value + info->dlpi_addr);
}

struct Libraries {
    dl_phdr_info art, sigchains[4];
    size_t sigchainCount;
};

static int findLibraries(dl_phdr_info *info, __unused size_t size, void *data) {
    auto *libraries = (Libraries*) data;
    const char *slash = info->dlpi_name ? strrchr(info->dlpi_name, '/') : nullptr;
    if (slash && !libraries->art.dlpi_name && !strcmp(slash + 1, "libart.so"))
        libraries->art = *info;
    else if (slash && !strcmp(slash + 1, "libsigchain.so") && libraries->sigchainCount < std::size(libraries->sigchains))
        libraries->sigchains[libraries->sigchainCount++] = *info;
    return 0;
}

static int patchTable(const dl_phdr_info *info, const void *table, size_t size, size_t entrySize, const ElfW(Sym) *symtab, const char *strings,
                      ElfW(Addr) relroStart, ElfW(Addr) relroEnd, Redirect *redirects, size_t count) {
    long page = sysconf(_SC_PAGESIZE);
    int patched = 0;
    for (size_t offset = 0; table && offset < size; offset += entrySize) {
        auto *rel = (const ElfW(Rel)*) ((const char*) table + offset);
#ifdef __LP64__
        const char *name = strings + symtab[ELF64_R_SYM(rel->r_info)].st_name;
#else
        const char *name = strings + symtab[ELF32_R_SYM(rel->r_info)].st_name;
#endif
        auto *slot = (ElfW(Addr)*) (info->dlpi_addr + rel->r_offset);
        for (size_t i = 0; i < count; i++) {
            Redirect &r = redirects[i];
            if (!r.from || strcmp(name, r.name) || *slot != (ElfW(Addr)) r.from)
                continue;
            bool relro = (ElfW(Addr)) slot >= relroStart && (ElfW(Addr)) slot < relroEnd;
            void *pageStart = (void*) ((ElfW(Addr)) slot & ~(page - 1));
            if (relro && mprotect(pageStart, page, PROT_READ | PROT_WRITE))
                continue;
            *slot = (ElfW(Addr)) r.to;
            if (relro)
                mprotect(pageStart, page, PROT_READ);
            patched++;
        }
    }
    return patched;
}

static int relink(const dl_phdr_info *info, Redirect *redirects, size_t count) {
    const ElfW(Dyn) *dyn = dynamicSection(info);
    ElfW(Addr) relroStart = 0, relroEnd = 0;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_GNU_RELRO) {
            relroStart = info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
            relroEnd = relroStart + info->dlpi_phdr[i].p_memsz;
        }
    if (!dyn)
        return 0;

    const ElfW(Sym) *symtab = nullptr;
    const char *strings = nullptr;
    const void *rel = nullptr, *rela = nullptr, *jmprel = nullptr;
    size_t relSize = 0, relaSize = 0, jmprelSize = 0;
    bool jmprelIsRela = false;
    for (; dyn->d_tag != DT_NULL; dyn++) {
        auto pointer = (const void*) (info->dlpi_addr + dyn->d_un.d_ptr);
        switch (dyn->d_tag) {
            case DT_STRTAB: strings = (const char*) pointer; break;
            case DT_SYMTAB: symtab = (const ElfW(Sym)*) pointer; break;
            case DT_REL: rel = pointer; break;
            case DT_RELSZ: relSize = dyn->d_un.d_val; break;
            case DT_RELA: rela = pointer; break;
            case DT_RELASZ: relaSize = dyn->d_un.d_val; break;
            case DT_JMPREL: jmprel = pointer; break;
            case DT_PLTRELSZ: jmprelSize = dyn->d_un.d_val; break;
            case DT_PLTREL: jmprelIsRela = dyn->d_un.d_val == DT_RELA; break;
        }
    }
    if (!symtab || !strings)
        return 0;

    return patchTable(info, rel, relSize, sizeof(ElfW(Rel)), symtab, strings, relroStart, relroEnd, redirects, count)
            + patchTable(info, rela, relaSize, sizeof(ElfW(Rela)), symtab, strings, relroStart, relroEnd, redirects, count)
            + patchTable(info, jmprel, jmprelSize, jmprelIsRela ? sizeof(ElfW(Rela)) : sizeof(ElfW(Rel)), symtab, strings, relroStart, relroEnd, redirects, count);
}

/*
 * Points libart's imports from a dummy libsigchain, which expects the executable to provide the real one, at the implementations
 * above. Only import slots holding a dummy's own functions are rewritten, so every loaded libsigchain can be tried.
 */
static bool redirectSigchain(void) {
    Libraries libraries = {};
    dl_iterate_phdr(findLibraries, &libraries);
    if (!libraries.art.dlpi_name)
        return true;

    static Redirect redirects7[] = {
        { "InitializeSignalChain", (void*) sigchain7::InitializeSignalChain },
        { "ClaimSignalChain", (void*) sigchain7::ClaimSignalChain },
        { "UnclaimSignalChain", (void*) sigchain7::UnclaimSignalChain },
        { "InvokeUserSignalHandler", (void*) sigchain7::InvokeUserSignalHandler },
        { "EnsureFrontOfChain", (void*) sigchain7::EnsureFrontOfChain },
        { "SetSpecialSignalHandlerFn", (void*) sigchain7::SetSpecialSignalHandlerFn },
    }, redirects8[] = {
        { "AddSpecialSignalHandlerFn", (void*) sigchain8::AddSpecialSignalHandlerFn },
        { "RemoveSpecialSignalHandlerFn", (void*) sigchain8::RemoveSpecialSignalHandlerFn },
        { "EnsureFrontOfChain", (void*) sigchain8::EnsureFrontOfChain },
    };
    bool dummy = false, keyCreated = false;
    int patched = 0;
    for (size_t i = 0; i < libraries.sigchainCount; i++) {
        const dl_phdr_info *sigchain = &libraries.sigchains[i];
        if (findSymbol(sigchain, "sigaction", STT_FUNC))
            continue;
        dummy = true;
        bool nougat = !findSymbol(sigchain, "AddSpecialSignalHandlerFn", STT_FUNC);
        Redirect *redirects = nougat ? redirects7 : redirects8;
        size_t count = nougat ? std::size(redirects7) : std::size(redirects8);
        for (size_t j = 0; j < count; j++)
            redirects[j].from = findSymbol(sigchain, redirects[j].name, STT_FUNC);
        if (!nougat && !keyCreated && !(keyCreated = !pthread_key_create(&sigchain8::handlingSignal, nullptr)))
            return failed("pthread_key_create failed");
        patched += relink(&libraries.art, redirects, count);
    }
    return !dummy || patched > 0 || failed("libart imports nothing from the dummy libsigchain");
}

static JavaVM *vm;
static jclass binderClass;
static jobject self;
static jmethodID transactMethod, getServiceMethod, readSurfaceMethod, writeFileDescriptorMethod;
static jmethodID readInt, readStringMethod, writeInt, writeNoExceptionMethod;

/* Reports the pending Java exception, if any, with its stack trace */
static bool javaFailed(JNIEnv *env, const char *what) {
    if (env->ExceptionCheck() && getenv("TERMUX_X11_DEBUG"))
        env->ExceptionDescribe();
    env->ExceptionClear();
    return failed("%s", what);
}

static jboolean JNICALL transactNative(JNIEnv *env, __unused jclass type, jint code, jobject data, jobject reply) {
    lorieParcel in = { LORIE_TRANSPORT_ART, data, env }, out = { LORIE_TRANSPORT_ART, reply, env };
    return handler((uint32_t) code, &in, &out);
}

/* The APK holding this library, given as "<apk>!/lib/..." or "<apk>" depending on how it was loaded */
static bool apkPath(char *path, size_t size) {
    Dl_info info;
    if (!dladdr((void*) apkPath, &info) || !info.dli_fname)
        return false;
    const char *separator = strstr(info.dli_fname, "!/");
    size_t length = separator ? (size_t) (separator - info.dli_fname) : strlen(info.dli_fname);
    if (length < 4 || length >= size || strncmp(info.dli_fname + length - 4, ".apk", 4))
        return false;
    memcpy(path, info.dli_fname, length);
    path[length] = 0;
    return true;
}

static bool createVm(JNIEnv **env) {
    char apk[PATH_MAX], classPath[PATH_MAX + 32];
    if (!apkPath(apk, sizeof(apk)))
        return failed("libXlorie was not loaded from an APK");
    snprintf(classPath, sizeof(classPath), "-Djava.class.path=%s", apk);

    void *nativeHelper = openLibrary("libnativehelper.so");
    if (!nativeHelper)
        return false;
    auto create = (void *(*)(void)) dlsym(nativeHelper, "JniInvocationCreate");
    auto init = (bool (*)(void*, const char*)) dlsym(nativeHelper, "JniInvocationInit");
    auto construct = (void (*)(void*)) dlsym(nativeHelper, "_ZN13JniInvocationC1Ev");
    auto initLegacy = (bool (*)(void*, const char*)) dlsym(nativeHelper, "_ZN13JniInvocation4InitEPKc");
    auto createJavaVM = (jint (*)(JavaVM**, JNIEnv**, void*)) dlsym(nativeHelper, "JNI_CreateJavaVM");
    alignas(16) static char invocation[256];
    if (create && init) {
        if (!init(create(), nullptr))
            return failed("JniInvocationInit failed");
    } else if (construct && initLegacy) {
        construct(invocation);
        if (!initLegacy(invocation, nullptr))
            return failed("JniInvocation::Init failed");
    } else
        return failed("libnativehelper has no JniInvocation");

    if (!createJavaVM)
        return failed("libnativehelper has no JNI_CreateJavaVM");
    if (!redirectSigchain())
        return false;
    JavaVMOption options[] = { { .optionString = classPath } };
    JavaVMInitArgs args = { .version = JNI_VERSION_1_6, .nOptions = 1, .options = options, .ignoreUnrecognized = JNI_TRUE };
    jint error = createJavaVM(&vm, env, &args);
    return error == JNI_OK || failed("JNI_CreateJavaVM failed with %d", error);
}

static bool startThreadPool(void) {
    void *binder = openLibrary("libbinder.so"), *utils = openLibrary("libutils.so");
    if (!binder || !utils || !legacy::loadProcessState(binder, utils))
        return false;
    legacy::lib.startThreadPool(legacy::lib.ProcessState_self().ptr);
    return true;
}

static bool registerNatives(JNIEnv *env) {
    void *runtime = openLibrary("libandroid_runtime.so");
    auto startReg = runtime ? (int (*)(JNIEnv*)) dlsym(runtime, "_ZN7android14AndroidRuntime8startRegEP7_JNIEnv") : nullptr;
    auto runtimeVm = runtime ? (JavaVM**) dlsym(runtime, "_ZN7android14AndroidRuntime7mJavaVME") : nullptr;
    if (!runtime)
        return false;
    if (!startReg || !runtimeVm)
        return failed("%s", dlerror());
    *runtimeVm = vm;
    if (startReg(env) < 0)
        return javaFailed(env, "AndroidRuntime::startReg failed");

    static const JNINativeMethod methods[] = {
        { "transactNative", "(ILandroid/os/Parcel;Landroid/os/Parcel;)Z", (void*) transactNative },
    };
    jclass type = env->FindClass("com/termux/x11/LorieBinder"), parcel = env->FindClass("android/os/Parcel");
    jmethodID constructor;
    if (!type || !parcel || env->RegisterNatives(type, methods, std::size(methods))
            || !(constructor = env->GetMethodID(type, "<init>", "(Ljava/lang/String;)V"))
            || !(transactMethod = env->GetStaticMethodID(type, "transact", "(Landroid/os/IBinder;Ljava/lang/String;II[JLandroid/os/IBinder;)Landroid/os/IBinder;"))
            || !(getServiceMethod = env->GetStaticMethodID(type, "getService", "(Ljava/lang/String;)Landroid/os/IBinder;"))
            || !(readSurfaceMethod = env->GetStaticMethodID(type, "readSurface", "(Landroid/os/Parcel;)Landroid/view/Surface;"))
            || !(writeFileDescriptorMethod = env->GetStaticMethodID(type, "writeFileDescriptor", "(Landroid/os/Parcel;I)V"))
            || !(readInt = env->GetMethodID(parcel, "readInt", "()I"))
            || !(readStringMethod = env->GetMethodID(parcel, "readString", "()Ljava/lang/String;"))
            || !(writeInt = env->GetMethodID(parcel, "writeInt", "(I)V"))
            || !(writeNoExceptionMethod = env->GetMethodID(parcel, "writeNoException", "()V")))
        return javaFailed(env, "LorieBinder or android.os.Parcel lacks something");
    jobject object = env->NewObject(type, constructor, env->NewStringUTF(descriptor));
    if (!object)
        return javaFailed(env, "cannot create the LorieBinder");
    if (!startThreadPool())
        return false;
    binderClass = (jclass) env->NewGlobalRef(type);
    self = env->NewGlobalRef(object);
    return true;
}

/* Whether this process runs through a native bridge (its ISA is mapped to another one), where libnativehelper aborts */
static bool translated(void) {
#if defined(__aarch64__)
    const char *property = "ro.dalvik.vm.isa.arm64";
#elif defined(__arm__)
    const char *property = "ro.dalvik.vm.isa.arm";
#elif defined(__x86_64__)
    const char *property = "ro.dalvik.vm.isa.x86_64";
#else
    const char *property = "ro.dalvik.vm.isa.x86";
#endif
    char value[PROP_VALUE_MAX] = "";
    return __system_property_get(property, value) > 0;
}

static bool load(void) {
    JNIEnv *env;
    if (translated())
        return failed("ART cannot be started through a native bridge");
    if (!createVm(&env))
        return false;
    bool registered = registerNatives(env);
    env->ExceptionClear();
    vm->DetachCurrentThread();
    return registered;
}

static bool sendBroadcast(FILE *recording) {
    static Transaction t;
    JNIEnv *env;
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK)
        return failed("cannot attach to the Java VM");
    env->PushLocalFrame(16);

    bool replayed = false, ok = true;
    jobject target = env->CallStaticObjectMethod(binderClass, getServiceMethod, env->NewStringUTF("activity"));
    if (!target)
        ok = javaFailed(env, "the activity service was not found");
    while (ok && readTransaction(recording, &t)) {
        if (!target) {
            ok = failed("no binder to send %s transaction %u to", t.descriptor, t.code);
            break;
        }
        jlongArray words = env->NewLongArray((jsize) t.count);
        jstring name = env->NewStringUTF(t.descriptor);
        if (!words || !name) {
            ok = javaFailed(env, "out of Java memory");
            break;
        }
        env->SetLongArrayRegion(words, 0, (jsize) t.count, (const jlong*) t.words);
        jobject next = env->CallStaticObjectMethod(binderClass, transactMethod, target, name, (jint) t.code, (jint) t.flags, words, self);
        env->DeleteLocalRef(words);
        env->DeleteLocalRef(name);
        env->DeleteLocalRef(target);
        target = next;
        if (env->ExceptionCheck())
            ok = javaFailed(env, "the transaction threw");
        replayed = true;
    }
    if (ok && !replayed)
        ok = failed("the recording has no transactions");

    env->PopLocalFrame(nullptr);
    vm->DetachCurrentThread();
    return ok;
}

static char *readString(const lorieParcel *parcel) {
    JNIEnv *env = parcel->env;
    auto string = (jstring) env->CallObjectMethod((jobject) parcel->parcel, readStringMethod);
    const jchar *chars = string ? env->GetStringChars(string, nullptr) : nullptr;
    char *copy = chars ? utf16ToUtf8((const char16_t*) chars, env->GetStringLength(string)) : nullptr;
    if (chars)
        env->ReleaseStringChars(string, chars);
    return copy;
}

static ANativeWindow *readSurface(const lorieParcel *parcel) {
    JNIEnv *env = parcel->env;
    jobject surface = env->CallStaticObjectMethod(binderClass, readSurfaceMethod, (jobject) parcel->parcel);
    if (env->ExceptionCheck())
        javaFailed(env, "cannot read the Surface");
    ANativeWindow *window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    if (surface)
        env->DeleteLocalRef(surface);
    return window;
}
}

bool lorieTransportLoad(lorieTransport transport, const char *interfaceDescriptor, lorieTransactHandler transactHandler) {
    if (loaded != LORIE_TRANSPORT_COUNT)
        return loaded == transport || failed("%s is already loaded", lorieTransportNames[loaded]);
    loading = transport;
    descriptor = interfaceDescriptor;
    handler = transactHandler;
    addVendorLibraryPaths();
    bool ok = transport == LORIE_TRANSPORT_NDK ? ndk::load() : transport == LORIE_TRANSPORT_LIBBINDER ? legacy::load() : transport == LORIE_TRANSPORT_ART && art::load();
    if (ok)
        loaded = transport;
    return ok;
}

bool lorieTransportSendBroadcast(const char *broadcast, const char *documentTag) {
    bool (*send)(FILE*) = loaded == LORIE_TRANSPORT_NDK ? ndk::sendBroadcast : loaded == LORIE_TRANSPORT_LIBBINDER ? legacy::sendBroadcast
            : loaded == LORIE_TRANSPORT_ART ? art::sendBroadcast : nullptr;
    bool sent = false;
    if (!send)
        return failed("no transport is loaded");
    if (!encodeTag(documentTag))
        return false;
    for (const char *alternative = broadcast; send && !sent && alternative;) {
        const char *end = strstr(alternative, "|\n");
        while (end && end != alternative && end[-1] != '\n')
            end = strstr(end + 1, "|\n");
        size_t length = end ? (size_t) (end - alternative) : strlen(alternative);
        FILE *recording = length ? fmemopen((void*) alternative, length, "r") : nullptr;
        if (recording) {
            sent = send(recording);
            fclose(recording);
        }
        alternative = end ? end + 2 : nullptr;
    }
    return sent;
}

int32_t lorieParcelReadInt32(const lorieParcel *parcel) {
    switch (parcel->transport) {
        case LORIE_TRANSPORT_NDK: return ndk::readInt32(parcel);
        case LORIE_TRANSPORT_LIBBINDER: return legacy::lib.readInt32((const legacy::Parcel*) parcel->parcel);
        case LORIE_TRANSPORT_ART: return parcel->env->CallIntMethod((jobject) parcel->parcel, art::readInt);
        default: return 0;
    }
}

char *lorieParcelReadString(const lorieParcel *parcel) {
    switch (parcel->transport) {
        case LORIE_TRANSPORT_NDK: return ndk::readString(parcel);
        case LORIE_TRANSPORT_LIBBINDER: return legacy::readString(parcel);
        case LORIE_TRANSPORT_ART: return art::readString(parcel);
        default: return nullptr;
    }
}

ANativeWindow *lorieParcelReadSurface(const lorieParcel *parcel) {
    switch (parcel->transport) {
        case LORIE_TRANSPORT_NDK: return ndk::readSurface(parcel);
        case LORIE_TRANSPORT_LIBBINDER: return legacy::readSurface(parcel);
        case LORIE_TRANSPORT_ART: return art::readSurface(parcel);
        default: return nullptr;
    }
}

void lorieParcelWriteNoException(lorieParcel *parcel) {
    switch (parcel->transport) {
        case LORIE_TRANSPORT_NDK: ndk::writeNoException(parcel); break;
        case LORIE_TRANSPORT_LIBBINDER: legacy::lib.writeNoException((legacy::Parcel*) parcel->parcel); break;
        case LORIE_TRANSPORT_ART: parcel->env->CallVoidMethod((jobject) parcel->parcel, art::writeNoExceptionMethod); break;
        default: break;
    }
}

void lorieParcelWriteInt32(lorieParcel *parcel, int32_t value) {
    switch (parcel->transport) {
        case LORIE_TRANSPORT_NDK: ndk::binder.AParcel_writeInt32((AParcel*) parcel->parcel, value); break;
        case LORIE_TRANSPORT_LIBBINDER: legacy::lib.writeInt32((legacy::Parcel*) parcel->parcel, value); break;
        case LORIE_TRANSPORT_ART: parcel->env->CallVoidMethod((jobject) parcel->parcel, art::writeInt, value); break;
        default: break;
    }
}

void lorieParcelWriteFileDescriptor(lorieParcel *parcel, int fd) {
    switch (parcel->transport) {
        case LORIE_TRANSPORT_NDK: ndk::binder.AParcel_writeParcelFileDescriptor((AParcel*) parcel->parcel, fd); break;
        case LORIE_TRANSPORT_LIBBINDER: legacy::writeFileDescriptor(parcel, fd); break;
        case LORIE_TRANSPORT_ART: parcel->env->CallStaticVoidMethod(art::binderClass, art::writeFileDescriptorMethod, (jobject) parcel->parcel, fd); break;
        default: break;
    }
}
