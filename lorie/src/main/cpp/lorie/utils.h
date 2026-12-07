#pragma once
#include <link.h>
#include <string.h>
#include <sys/types.h>
#include <android/native_window.h>

/*
 * Same as libutils utf16_to_utf8, which libbinder and libbinder_ndk use: a surrogate pair becomes 4 bytes,
 * a lone surrogate is encoded as its own 3-byte sequence and U+0000 as a zero byte.
 */
char *utf16ToUtf8(const char16_t *text, size_t length);

/*
 * Decodes like ART's NewStringUTF, through which the app_process path hands strings to Java: modified UTF-8 is
 * accepted too, so encoded surrogates pass through as they are and a 4-byte sequence becomes a surrogate pair.
 * Malformed bytes become U+FFFD. Returns the number of UTF-16 units or -1 if out is too small.
 */
ssize_t utf8ToUtf16(const char *text, char16_t *out, size_t size);

const ElfW(Dyn) *dynamicSection(const dl_phdr_info *info);
void *findSymbol(const dl_phdr_info *info, const char *name, int type);

/* Calls fn for every loaded library with the given file name until it returns true; returns whether it did */
template <typename Fn> bool forEachLibrary(const char *name, Fn &&fn) {
    struct Context {
        const char *name;
        Fn &fn;
    } context = { name, fn };
    return dl_iterate_phdr([](dl_phdr_info *info, size_t, void *data) {
        auto *context = (Context*) data;
        const char *slash = info->dlpi_name ? strrchr(info->dlpi_name, '/') : nullptr;
        return slash && !strcmp(slash + 1, context->name) && context->fn(info) ? 1 : 0;
    }, &context) != 0;
}

/* Disconnects the producer connected to the window with the given NATIVE_WINDOW_API_*, also one that died while connected */
void disconnectWindow(ANativeWindow* window, int api);

/* Draws into the buffers of a Surface's own queue through libgui's android::Surface methods; failures are reported to stderr */
class SurfaceQueue {
public:
    bool create(ANativeWindow* window);
    void close();
    explicit operator bool() const { return surface != nullptr; }

    /* Returns an ANativeWindowBuffer ready to be drawn into */
    void* dequeue();
    bool queue(void* buffer);
    bool cancel(void* buffer);

private:
    ANativeWindow* window = nullptr;
    void* surface = nullptr;
};
