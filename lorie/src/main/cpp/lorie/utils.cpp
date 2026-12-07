#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <poll.h>
#include <unistd.h>
#include <android/hardware_buffer.h>
#include "utils.h"

char *utf16ToUtf8(const char16_t *text, size_t length) {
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

ssize_t utf8ToUtf16(const char *text, char16_t *out, size_t size) {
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

const ElfW(Dyn) *dynamicSection(const dl_phdr_info *info) {
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC)
            return (const ElfW(Dyn)*) (info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    return nullptr;
}

/* Wine's find_symbol (loader/preloader.c) */
void *findSymbol(const dl_phdr_info *info, const char *var, int type) {
    auto elfHash = [](const char *name) {
        unsigned int hi, hash = 0;
        while (*name) {
            hash = (hash << 4) + (unsigned char) *name++;
            hi = hash & 0xf0000000;
            hash ^= hi;
            hash ^= hi >> 24;
        }
        return hash;
    };
    auto gnuHash = [](const char *name) {
        unsigned int h = 5381;
        while (*name)
            h = h * 33 + (unsigned char) *name++;
        return h;
    };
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

static struct {
    void **vtable;
    int (*connect)(void *self, int api);
    int (*disconnect)(void *self, int api, int mode);
    int (*setBuffersFormat)(void *self, int format);
    int (*setUsage32)(void *self, uint32_t usage);
    int (*setUsage64)(void *self, uint64_t usage);
    int (*setSwapInterval)(void *self, int interval);
    int (*dequeueBuffer)(void *self, void **buffer, int *fence);
    int (*queueBuffer)(void *self, void *buffer, int fence);
    int (*cancelBuffer)(void *self, void *buffer, int fence);
} gui;

/* Symbols the libgui of the process lacks: needed by every user, needed by SurfaceQueue, optional */
static char missingForAll[256], missingForQueue[512], missingOptional[256];

/* Resolves the android::Surface methods in the libgui the process already has, noting the missing ones; returns whether disconnectWindow can work */
static bool loadGui() {
    static int loaded = -1;
    if (loaded != -1)
        return loaded;

    bool present = forEachLibrary("libgui.so", [](const dl_phdr_info *library) {
#define F(missing, field, type, ...) \
        for (const char *name : (const char*[]) { __VA_ARGS__ }) \
            if (!*(void**) &gui.field) \
                *(void**) &gui.field = findSymbol(library, name, type); \
        if (!gui.field) \
            strlcat(missing, " ", sizeof(missing)), strlcat(missing, (const char*[]) { __VA_ARGS__ }[0], sizeof(missing));
        F(missingForAll, vtable, STT_OBJECT, "_ZTVN7android7SurfaceE")
        F(missingForAll, disconnect, STT_FUNC, "_ZN7android7Surface10disconnectEiNS_22IGraphicBufferProducer14DisconnectModeE", "_ZN7android7Surface10disconnectEi")
        F(missingForQueue, connect, STT_FUNC, "_ZN7android7Surface7connectEi")
        F(missingForQueue, setBuffersFormat, STT_FUNC, "_ZN7android7Surface16setBuffersFormatEi")
        F(missingForQueue, dequeueBuffer, STT_FUNC, "_ZN7android7Surface13dequeueBufferEPP19ANativeWindowBufferPi")
        F(missingForQueue, queueBuffer, STT_FUNC, "_ZN7android7Surface11queueBufferEP19ANativeWindowBufferi")
        F(missingForQueue, cancelBuffer, STT_FUNC, "_ZN7android7Surface12cancelBufferEP19ANativeWindowBufferi")
        F(missingOptional, setUsage32, STT_FUNC, "_ZN7android7Surface8setUsageEj")
        F(missingOptional, setUsage64, STT_FUNC, sizeof(long) == 8 ? "_ZN7android7Surface8setUsageEm" : "_ZN7android7Surface8setUsageEy")
        F(missingOptional, setSwapInterval, STT_FUNC, "_ZN7android7Surface15setSwapIntervalEi")
#undef F
        if (!gui.setUsage32 && !gui.setUsage64)
            strlcat(missingForQueue, " android::Surface::setUsage", sizeof(missingForQueue));
        return true;
    });
    if (!present)
        fprintf(stderr, "libgui.so is not loaded in this process\n");
    else if (*missingForAll)
        fprintf(stderr, "libgui.so has no%s\n", missingForAll);
    return loaded = present && !*missingForAll;
}

/* Returns the android::Surface the window is a part of if it comes from the loaded libgui */
static void* guiSurface(ANativeWindow* window) {
    if (!loadGui())
        return nullptr;
    for (int i = 1; i <= 8; i++)
        if (((void**) window)[-i] == gui.vtable + 2)
            return (void**) window - i;
    fprintf(stderr, "window %p is not an android::Surface of the loaded libgui.so\n", window);
    return nullptr;
}

void disconnectWindow(ANativeWindow* window, int api) {
    if (void* surface = guiSurface(window))
        gui.disconnect(surface, api, 0 /* DisconnectMode::Api */);
}

bool SurfaceQueue::create(ANativeWindow *nativeWindow) {
    void* guiWindow = guiSurface(nativeWindow);
    if (!guiWindow)
        return fprintf(stderr, "SurfaceQueue: cannot use window %p\n", nativeWindow), false;
    if (*missingForQueue)
        return fprintf(stderr, "SurfaceQueue: libgui.so has no%s\n", missingForQueue), false;
    if (!gui.setSwapInterval)
        fprintf(stderr, "SurfaceQueue: libgui.so has no android::Surface::setSwapInterval, dequeueBuffer may wait for the compositor\n");
    surface = guiWindow;

    const uint64_t usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    int status;
    gui.disconnect(surface, 1 /* NATIVE_WINDOW_API_EGL */, 0 /* DisconnectMode::Api */);
    if ((status = gui.connect(surface, 1 /* NATIVE_WINDOW_API_EGL */))) {
        fprintf(stderr, "SurfaceQueue: android::Surface::connect failed: %s\n", strerror(-status));
        surface = nullptr;
        return false;
    }
    if ((status = gui.setBuffersFormat(surface, WINDOW_FORMAT_RGBA_8888)))
        fprintf(stderr, "SurfaceQueue: android::Surface::setBuffersFormat failed: %s\n", strerror(-status));
    if ((status = gui.setUsage64 ? gui.setUsage64(surface, usage) : gui.setUsage32(surface, (uint32_t) usage)))
        fprintf(stderr, "SurfaceQueue: android::Surface::setUsage failed: %s\n", strerror(-status));
    if (gui.setSwapInterval && (status = gui.setSwapInterval(surface, 0)))
        fprintf(stderr, "SurfaceQueue: android::Surface::setSwapInterval failed: %s\n", strerror(-status));
    window = nativeWindow;
    ANativeWindow_acquire(window);
    return true;
}

void SurfaceQueue::close() {
    if (!surface)
        return;

    int status = gui.disconnect(surface, 1 /* NATIVE_WINDOW_API_EGL */, 0 /* DisconnectMode::Api */);
    if (status)
        fprintf(stderr, "SurfaceQueue: android::Surface::disconnect failed: %s\n", strerror(-status));
    ANativeWindow_release(window);
    window = nullptr;
    surface = nullptr;
}

void *SurfaceQueue::dequeue() {
    void *buffer = nullptr;
    int fence = -1;
    int status = gui.dequeueBuffer(surface, &buffer, &fence);
    if (status)
        return fprintf(stderr, "SurfaceQueue: android::Surface::dequeueBuffer failed: %s\n", strerror(-status)), nullptr;
    if (fence != -1) {
        struct pollfd p = { .fd = fence, .events = POLLIN };
        if (poll(&p, 1, 1000) != 1)
            fprintf(stderr, "SurfaceQueue: the fence of the dequeued buffer did not signal within a second\n");
        ::close(fence);
    }
    return buffer;
}

bool SurfaceQueue::queue(void *buffer) {
    int status = gui.queueBuffer(surface, buffer, -1);
    if (status)
        fprintf(stderr, "SurfaceQueue: android::Surface::queueBuffer failed: %s\n", strerror(-status));
    return !status;
}

bool SurfaceQueue::cancel(void *buffer) {
    int status = gui.cancelBuffer(surface, buffer, -1);
    if (status)
        fprintf(stderr, "SurfaceQueue: android::Surface::cancelBuffer failed: %s\n", strerror(-status));
    return !status;
}
