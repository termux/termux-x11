#pragma clang diagnostic ignored "-Wunknown-pragmas"
#pragma ide diagnostic ignored "bugprone-reserved-identifier"
#pragma ide diagnostic ignored "ConstantParameter"
#pragma ide diagnostic ignored "OCUnusedGlobalDeclarationInspection"
#pragma ide diagnostic ignored "OCUnusedMacroInspection"
#pragma ide diagnostic ignored "readability-redundant-declaration"
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/wait.h>
#include <math.h>
#include <pixman.h>
#include <stdbool.h>
#include <linux/memfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/log.h>
#include <android/sharedmem.h>
#include "list.h"
#include "buffer.h"
#include "drm_fourcc.h"

// libEGL exports this only since API 26, weak so the library still loads below that.
__attribute__((weak)) EGLClientBuffer eglGetNativeClientBufferANDROID(const struct AHardwareBuffer* buffer);

struct LorieBuffer {
    int16_t refcount;
    LorieBuffer_Desc desc;

    int8_t locked;
    bool importedFd;
    void* lockedData;

    // file descriptor of shared memory fragment for shared memory backed buffer
    int fd;
    size_t size;
    off_t offset;

    GLuint id;
    EGLImage image;
    struct xorg_list link;
};

__attribute__((unused))
static int memfd_create(const char *name, unsigned int flags) {
#ifndef __NR_memfd_create
#if defined __i386__
#define __NR_memfd_create 356
#elif defined __x86_64__
    #define __NR_memfd_create 319
#elif defined __arm__
#define __NR_memfd_create 385
#elif defined __aarch64__
#define __NR_memfd_create 279
#endif
#endif

#ifdef __NR_memfd_create
    return syscall(__NR_memfd_create, name, flags); // NOLINT(cppcoreguidelines-narrowing-conversions)
#else
    errno = ENOSYS;
	return -1;
#endif
}

static inline size_t alignToPage(size_t size) {
    size_t page_size = sysconf(_SC_PAGE_SIZE);
    return (size + page_size - 1) & ~(page_size - 1);
}

#pragma clang diagnostic push
#pragma ide diagnostic ignored "UnreachableCallsOfFunction"
int LorieBuffer_createRegion(char const* name, size_t size) {
    int fd = -1;
    if (__builtin_available(android 26, *))
        fd = ASharedMemory_create(name, size);
    if (fd >= 0)
        return fd;

    fd = memfd_create(name, MFD_CLOEXEC|MFD_ALLOW_SEALING);
    if (fd >= 0) {
        ftruncate (fd, (off_t) size);
        return fd;
    }

    fd = open("/dev/ashmem", O_RDWR);
    if (fd < 0)
        return fd;

    char name_buffer[ASHMEM_NAME_LEN] = {0};
    strncpy(name_buffer, name, sizeof(name_buffer));
    name_buffer[sizeof(name_buffer)-1] = 0;

    int ret = ioctl(fd, ASHMEM_SET_NAME, name_buffer);
    if (ret < 0) goto error;

    ret = ioctl(fd, ASHMEM_SET_SIZE, size);
    if (ret < 0) goto error;

    return fd;
    error:
    close(fd);
    return ret;
}
#pragma clang diagnostic pop

static LorieBuffer* allocate(int32_t width, int32_t stride, int32_t height, int8_t format, int8_t type, AHardwareBuffer *buf, int fd, size_t size, off_t offset, bool takeFd) {
    AHardwareBuffer_Desc desc = {0};
    static uint64_t id = 0;
    bool acceptable = (format == AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM || format == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM) && width > 0 && height > 0;
    LorieBuffer b = { .desc = { .width = width, .stride = stride, .height = height, .format = format, .type = type, .buffer = buf, .id = id++ }, .fd = takeFd ? fd : dup(fd), .size = size, .offset = offset };

    if (type != LORIEBUFFER_AHARDWAREBUFFER && !acceptable)
        return NULL;

    __sync_fetch_and_add(&b.refcount, 1);

    switch (type) {
        case LORIEBUFFER_REGULAR:
            b.desc.data = calloc(1, stride * height * sizeof(uint32_t));
            if (!b.desc.data)
                return NULL;
            break;
        case LORIEBUFFER_FD:
            if (b.fd < 0)
                return NULL;

            b.desc.data = mmap(NULL, b.size, PROT_READ|PROT_WRITE, MAP_SHARED, b.fd, b.offset);
            if (b.desc.data == NULL || b.desc.data == MAP_FAILED) {
                close(b.fd);
                return NULL;
            }
            break;
        case LORIEBUFFER_AHARDWAREBUFFER: {
            if (!b.desc.buffer)
                return NULL;

            if (__builtin_available(android 26, *))
                AHardwareBuffer_describe(b.desc.buffer, &desc);
            b.desc.width = (int32_t) desc.width;
            b.desc.height = (int32_t) desc.height;
            b.desc.stride = (int32_t) desc.stride;
            b.desc.format = desc.format;
            break;
        }
        default: return NULL;
    }

    LorieBuffer* buffer = calloc(1, sizeof(*buffer));
    if (!buffer) {
        switch (type) {
            case LORIEBUFFER_REGULAR:
                free(b.desc.data);
                break;
            case LORIEBUFFER_FD:
                munmap(b.desc.data, b.size);
                close(b.fd);
                break;
            case LORIEBUFFER_AHARDWAREBUFFER:
                if (__builtin_available(android 26, *))
                    AHardwareBuffer_release(b.desc.buffer);
                break;
            default: break;
        }

        return NULL;
    }

    *buffer = b;
    xorg_list_init(&buffer->link);
    return buffer;
}

__LIBC_HIDDEN__ LorieBuffer* LorieBuffer_allocate(int32_t width, int32_t height, int8_t format, int8_t type) {
    int fd = -1;
    size_t size = 0;
    AHardwareBuffer *ahardwarebuffer = NULL;

    if (type == LORIEBUFFER_FD) {
        size = alignToPage(width * height * sizeof(uint32_t));
        fd = LorieBuffer_createRegion("LorieBuffer", size);
        if (fd < 0)
            return NULL;
    } else if (type == LORIEBUFFER_AHARDWAREBUFFER) {
        AHardwareBuffer_Desc desc = { .width = width, .height = height, .format = format, .layers = 1,
                .usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER };
        int err = -1;
        if (__builtin_available(android 26, *))
            err = AHardwareBuffer_allocate(&desc, &ahardwarebuffer);
        if (err != 0)
            dprintf(2, "FATAL: failed to allocate AHardwareBuffer (width %d height %d format %d): error %d\n", width, height, format, err);
    }

    return allocate(width, width, height, format, type, ahardwarebuffer, fd, size, 0, true);
}

__LIBC_HIDDEN__ LorieBuffer* LorieBuffer_wrapFileDescriptor(int32_t width, int32_t stride, int32_t height, int8_t format, int fd, off_t offset) {
    LorieBuffer *buffer = allocate(width, stride, height, format, LORIEBUFFER_FD, NULL, fd, stride * height * sizeof(uint32_t), offset, false);
    if (buffer)
        buffer->importedFd = true;
    return buffer;
}

__LIBC_HIDDEN__ void LorieBuffer_waitFence(LorieBuffer* buffer) {
    if (!buffer || !buffer->importedFd ||
        buffer->desc.type != LORIEBUFFER_FD || buffer->fd < 0)
        return;

    struct pollfd pfd = { .fd = buffer->fd, .events = POLLIN };
    int ret;
    do {
        ret = poll(&pfd, 1, 250);
    } while (ret < 0 && errno == EINTR);
}

__LIBC_HIDDEN__ LorieBuffer* LorieBuffer_wrapAHardwareBuffer(AHardwareBuffer* buffer) {
    return allocate(0, 0, 0, 0, LORIEBUFFER_AHARDWAREBUFFER, buffer, -1, 0, 0, false);
}

__LIBC_HIDDEN__ void LorieBuffer_convert(LorieBuffer* buffer, int8_t type, int8_t format) {
    void *data;
    if (!buffer || buffer->desc.type != LORIEBUFFER_REGULAR
        || (type != LORIEBUFFER_FD && type != LORIEBUFFER_AHARDWAREBUFFER)
        || (format != AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM && format != AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM))
        return;

    if (type == LORIEBUFFER_FD) {
        size_t size = alignToPage(buffer->desc.stride * buffer->desc.height * sizeof(uint32_t));
        int fd = LorieBuffer_createRegion("LorieBuffer", size);
        if (fd < 0)
            return;

        data = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
        if (!data || data == MAP_FAILED) {
            close(fd);
            return;
        }

        pixman_blt(buffer->desc.data, data, buffer->desc.stride, buffer->desc.stride, 32, 32, 0, 0, 0, 0, buffer->desc.width, buffer->desc.height);

        buffer->desc.type = type;
        buffer->desc.format = format;
        buffer->fd = fd;
        buffer->size = size;
        buffer->offset = 0;
        free(buffer->desc.data);
        buffer->desc.data = data;

        buffer->lockedData = NULL;
        buffer->locked = 0;
    } else {
        AHardwareBuffer *b = NULL;
        AHardwareBuffer_Desc desc = { .width = buffer->desc.width, .height = buffer->desc.height, .format = format, .layers = 1,
                .usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER };
        int err = -1;
        if (__builtin_available(android 26, *))
            err = AHardwareBuffer_allocate(&desc, &b);
        if (err != 0)
            return;

        if (__builtin_available(android 26, *))
            AHardwareBuffer_describe(b, &desc);

        if (__builtin_available(android 26, *)) {
            if (AHardwareBuffer_lock(b, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &data) == 0) {
                pixman_blt(buffer->desc.data, data, buffer->desc.stride, (int) desc.stride, 32, 32, 0, 0, 0, 0, buffer->desc.width, buffer->desc.height);
                AHardwareBuffer_unlock(b, NULL);
            }
        }

        buffer->desc.type = type;
        buffer->desc.format = format;
        buffer->desc.stride = (int32_t) desc.stride;
        buffer->desc.buffer = b;
        free(buffer->desc.data);
        buffer->desc.data = NULL;
        buffer->lockedData = NULL;
        buffer->locked = 0;
    }
}

__LIBC_HIDDEN__ void __LorieBuffer_free(LorieBuffer* buffer) {
    if (!buffer)
        return;

    xorg_list_del(&buffer->link);

    if (buffer->locked)
        LorieBuffer_unlock(buffer);

    switch (buffer->desc.type) {
        case LORIEBUFFER_REGULAR:
            free(buffer->desc.data);
            break;
        case LORIEBUFFER_FD:
            munmap(buffer->desc.data, buffer->size);
            close(buffer->fd);
            break;
        case LORIEBUFFER_AHARDWAREBUFFER:
            if (__builtin_available(android 26, *))
                AHardwareBuffer_release(buffer->desc.buffer);
            break;
        default: break;
    }

    free(buffer);
}

__LIBC_HIDDEN__ const LorieBuffer_Desc* LorieBuffer_description(LorieBuffer* buffer) {
    static const LorieBuffer_Desc none = {0};
    return buffer ? &buffer->desc : &none;
}

__LIBC_HIDDEN__ int LorieBuffer_lock(LorieBuffer* buffer, void** out) {
    int ret = 0;
    if (!buffer)
        return ENODEV;

    if (buffer->locked) {
        dprintf(2, "tried to lock already locked buffer\n");
        if (out)
            *out = buffer->lockedData;
        return EEXIST;
    }

    if (buffer->desc.type == LORIEBUFFER_REGULAR || buffer->desc.type == LORIEBUFFER_FD)
        buffer->lockedData = buffer->desc.data;
    else if (buffer->desc.type == LORIEBUFFER_AHARDWAREBUFFER) {
        if (__builtin_available(android 26, *))
            ret = AHardwareBuffer_lock(buffer->desc.buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &buffer->lockedData);
    }

    if (out)
        *out = buffer->lockedData;

    buffer->locked = 1;

    return ret;
}

__LIBC_HIDDEN__ bool LorieBuffer_isLocked(LorieBuffer* buffer) {
    return buffer && buffer->locked;
}

__LIBC_HIDDEN__ int LorieBuffer_unlock(LorieBuffer* buffer) {
    int ret = 0;
    if (!buffer)
        return ENODEV;

    if (!buffer->locked) {
        dprintf(2, "tried to unlock non-locked buffer\n");
        return ENOENT;
    }

    if (buffer->desc.type == LORIEBUFFER_AHARDWAREBUFFER) {
        if (__builtin_available(android 26, *))
            ret = AHardwareBuffer_unlock(buffer->desc.buffer, NULL);
    }

    buffer->lockedData = NULL;
    buffer->locked = false;

    return ret;
}

__LIBC_HIDDEN__ void LorieBuffer_sendHandleToUnixSocket(LorieBuffer* _Nonnull buffer, int socketFd) {
    if (socketFd < 0 || !buffer)
        return;

    write(socketFd, buffer, sizeof(*buffer));
    if (buffer->desc.type == LORIEBUFFER_FD)
        ancil_send_fd(socketFd, buffer->fd);
    else if (buffer->desc.type == LORIEBUFFER_AHARDWAREBUFFER) {
        if (__builtin_available(android 26, *))
            AHardwareBuffer_sendHandleToUnixSocket(buffer->desc.buffer, socketFd);
    }
}

__LIBC_HIDDEN__ void LorieBuffer_recvHandleFromUnixSocket(int socketFd, LorieBuffer** outBuffer) {
    LorieBuffer buffer = {0}, *ret = NULL;
    // We should read buffer from socket despite outbuffer is NULL, otherwise we will get protocol error
    if (socketFd < 0)
        return;

    // Reset process-specific data;
    buffer.refcount = 0;
    buffer.fd = -1;
    __sync_fetch_and_add(&buffer.refcount, 1); // refcount is the first object in the struct

    read(socketFd, &buffer, sizeof(buffer));
    buffer.image = NULL; // Only for process-local use
    buffer.locked = false;
    buffer.lockedData = NULL;
    if (buffer.desc.type == LORIEBUFFER_FD) {
        size_t size = buffer.desc.stride * buffer.desc.height * sizeof(uint32_t);
        buffer.fd = ancil_recv_fd(socketFd);
        if (buffer.fd == -1) {
            if (outBuffer)
                *outBuffer = NULL;
            return;
        }

        buffer.desc.data = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_SHARED, buffer.fd, 0);
        if (buffer.desc.data == NULL || buffer.desc.data == MAP_FAILED) {
            close(buffer.fd);
            if (outBuffer)
                *outBuffer = NULL;
            return;
        }
    } else if (buffer.desc.type == LORIEBUFFER_AHARDWAREBUFFER) {
        if (__builtin_available(android 26, *))
            AHardwareBuffer_recvHandleFromUnixSocket(socketFd, &buffer.desc.buffer);
    }

#pragma clang diagnostic push
#pragma ide diagnostic ignored "MemoryLeak"
    if (outBuffer)
        ret = calloc(1, sizeof(buffer));
#pragma clang diagnostic pop
    if (!ret) {
        if (buffer.fd >= 0)
            close(buffer.fd);
        if (buffer.desc.buffer) {
            if (__builtin_available(android 26, *))
                AHardwareBuffer_release(buffer.desc.buffer);
        }
        if (outBuffer)
            outBuffer = NULL;
        return;
    }

    *ret = buffer;
    xorg_list_init(&ret->link);
    *outBuffer = ret;
}

enum { FD_IMPORT_NONE, FD_IMPORT_EGL, FD_IMPORT_SWAP };
static int fdImport = FD_IMPORT_NONE;

static bool isDmabuf(int fd) {
    char path[32], target[64] = {0};
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    return readlink(path, target, sizeof(target) - 1) > 0 && strstr(target, "dmabuf");
}

// The flattened AHardwareBuffer as it travels over a unix socket
typedef struct {
    char data[4096];
    ssize_t size;
    int fds[16], count;
} WireBuffer;

static bool flattenBuffer(AHardwareBuffer* buffer, WireBuffer* wire) {
    int sockets[2];
    char control[CMSG_SPACE(sizeof(wire->fds))] = {0};
    struct iovec iov = { .iov_base = wire->data, .iov_len = sizeof(wire->data) };
    struct msghdr message = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };

    if (!__builtin_available(android 26, *))
        return false;

    wire->size = -1;
    wire->count = 0;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets))
        return false;

    if (!AHardwareBuffer_sendHandleToUnixSocket(buffer, sockets[0]))
        wire->size = recvmsg(sockets[1], &message, MSG_DONTWAIT);

    struct cmsghdr* header = wire->size > 0 ? CMSG_FIRSTHDR(&message) : NULL;
    if (header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS) {
        wire->count = (int) ((header->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        memcpy(wire->fds, CMSG_DATA(header), wire->count * sizeof(int));
    }

    close(sockets[0]);
    close(sockets[1]);
    return wire->count > 0;
}

static void closeWire(WireBuffer* wire) {
    for (int i = 0; i < wire->count; i++)
        close(wire->fds[i]);
    wire->count = 0;
}

static int dmabufOfBuffer(AHardwareBuffer* buffer) {
    WireBuffer wire;
    int fd = -1;
    if (!flattenBuffer(buffer, &wire))
        return -1;

    for (int i = 0; i < wire.count && fd < 0; i++)
        if (isDmabuf(wire.fds[i]))
            fd = dup(wire.fds[i]);

    closeWire(&wire);
    return fd;
}

static EGLImage importDmabuf(int fd, int stride, int height, off_t offset, uint32_t fourcc) {
    const EGLint attributes[] = {
            EGL_WIDTH, stride, EGL_HEIGHT, height, EGL_LINUX_DRM_FOURCC_EXT, (EGLint) fourcc,
            EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint) offset,
            EGL_DMA_BUF_PLANE0_PITCH_EXT, stride * 4, EGL_NONE };
    EGLImage image = eglCreateImageKHR(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attributes);
    if (!image)
        eglGetError();
    return image;
}

// Rows of the AHardwareBuffer as big as the dma-buf, or 0 if there is none. Qualcomm's gralloc takes a handle
// only if its dma-buf has exactly the size of the layout, and Turnip pads the height to a multiple of 4.
static int wrappedRows(int fd, int stride, int height) {
    off_t size = lseek(fd, 0, SEEK_END), pitch = (off_t) stride * 4, page = getpagesize();
    off_t rows = pitch > 0 && size > 0 ? size / pitch : 0;
    return rows >= height && rows < height + 64 && (rows * pitch + page - 1) / page * page == size ? (int) rows : 0;
}

// An AHardwareBuffer of the given layout whose handle has its dma-buf replaced with fd
static AHardwareBuffer* wrapDmabuf(int fd, int stride, int height) {
    AHardwareBuffer_Desc desc = { .width = stride, .height = height, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
            .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE };
    AHardwareBuffer *shell = NULL, *wrapped = NULL;
    WireBuffer wire;
    off_t size = (off_t) stride * height * 4;
    int sockets[2], i = 0;

    if (!__builtin_available(android 26, *))
        return NULL;

    if (AHardwareBuffer_allocate(&desc, &shell))
        return NULL;

    AHardwareBuffer_describe(shell, &desc);
    bool flattened = (int) desc.stride == stride && flattenBuffer(shell, &wire);
    // The received buffer keeps the id of the shell, so this copy of it has to be gone first
    AHardwareBuffer_release(shell);
    if (!flattened)
        return NULL;

    while (i < wire.count && !(isDmabuf(wire.fds[i]) && lseek(wire.fds[i], 0, SEEK_END) >= size))
        i++;

    if (i < wire.count && !socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets)) {
        close(wire.fds[i]);
        wire.fds[i] = dup(fd);

        char control[CMSG_SPACE(sizeof(wire.fds))] = {0};
        struct iovec iov = { .iov_base = wire.data, .iov_len = wire.size };
        struct msghdr message = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = CMSG_SPACE(wire.count * sizeof(int)) };
        struct cmsghdr* header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(wire.count * sizeof(int));
        memcpy(CMSG_DATA(header), wire.fds, wire.count * sizeof(int));
        if (sendmsg(sockets[0], &message, 0) != wire.size || AHardwareBuffer_recvHandleFromUnixSocket(sockets[1], &wrapped))
            wrapped = NULL;
        close(sockets[0]);
        close(sockets[1]);
    }

    closeWire(&wire);
    return wrapped;
}

// Imports fd through an AHardwareBuffer carrying it
static EGLImage importWrappedDmabuf(int fd, int stride, int height) {
    const EGLint attributes[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    AHardwareBuffer* wrapped = wrapDmabuf(fd, stride, height);
    EGLImage image = NULL;
    if (!wrapped || !eglGetNativeClientBufferANDROID)
        return NULL;

    image = eglCreateImageKHR(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, eglGetNativeClientBufferANDROID(wrapped), attributes);
    if (!image)
        eglGetError();
    if (__builtin_available(android 26, *))
        AHardwareBuffer_release(wrapped);
    return image;
}

static EGLImage importFd(LorieBuffer* buffer) {
    if (fdImport == FD_IMPORT_SWAP)
        return importWrappedDmabuf(buffer->fd, buffer->desc.stride, wrappedRows(buffer->fd, buffer->desc.stride, buffer->desc.height));

    uint32_t fourcc = buffer->desc.format == AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_XBGR8888;
    return importDmabuf(buffer->fd, buffer->desc.stride, buffer->desc.height, buffer->offset, fourcc);
}

#define PROBE_SIZE 256
#define PROBE_PIXEL(x, y) (0xFF000000u | ((uint32_t) (x) << 8) | (uint32_t) (y) | 0x00A50000u)

// Reads the image back through the GPU and compares it with the probe pattern, destroys the image
static bool imageShowsProbe(EGLImage image) {
    const int points[][2] = { {1, 0}, {0, 1}, {PROBE_SIZE - 1, PROBE_SIZE - 1} };
    GLuint texture = 0, fbo = 0;
    bool shows = false;
    if (!image)
        return false;

    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    if (glGetError() == GL_NO_ERROR && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        shows = true;
        for (int i = 0; i < 3 && shows; i++) {
            uint32_t pixel = 0;
            glReadPixels(points[i][0], points[i][1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &pixel);
            shows = (pixel & 0xFFFFFF) == (PROBE_PIXEL(points[i][0], points[i][1]) & 0xFFFFFF);
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &texture);
    eglDestroyImageKHR(eglGetCurrentDisplay(), image);
    while (glGetError() != GL_NO_ERROR);
    return shows;
}

static bool tryFdImport(int mode) {
    bool works = false;
    if (__builtin_available(android 26, *)) {
        AHardwareBuffer* probe = NULL;
        AHardwareBuffer_Desc desc = { .width = PROBE_SIZE, .height = PROBE_SIZE, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
                .usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE };
        uint32_t* pixels = NULL;
        int fd = -1;

        if (AHardwareBuffer_allocate(&desc, &probe))
            return false;

        AHardwareBuffer_describe(probe, &desc);
        if (!AHardwareBuffer_lock(probe, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, (void**) &pixels)) {
            for (int y = 0; y < PROBE_SIZE; y++)
                for (int x = 0; x < PROBE_SIZE; x++)
                    pixels[y * desc.stride + x] = PROBE_PIXEL(x, y);
            AHardwareBuffer_unlock(probe, NULL);
            fd = dmabufOfBuffer(probe);
        }

        if (fd >= 0) {
            works = imageShowsProbe(mode == FD_IMPORT_EGL
                    ? importDmabuf(fd, (int) desc.stride, PROBE_SIZE, 0, DRM_FORMAT_XBGR8888)
                    : importWrappedDmabuf(fd, (int) desc.stride, PROBE_SIZE));
            close(fd);
        }

        AHardwareBuffer_release(probe);
    }
    return works;
}

#define PROBE_EXIT 100

static char* const probeArgs[] = { [FD_IMPORT_EGL] = "--probe-egl-import", [FD_IMPORT_SWAP] = "--probe-ahb-import" };

// Some drivers crash on import, so it is tried in a process of its own: the host program with this library preloaded
__attribute__((constructor)) static void probeProcess(void) {
    const EGLint configAttributes[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
    const EGLint contextAttributes[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    const EGLint surfaceAttributes[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    EGLDisplay display;
    EGLSurface surface;
    EGLContext context;
    EGLConfig config;
    EGLint count = 0;
    sigset_t set;
    char cmdline[128] = {0};
    const char* arg;
    int file, mode;

    file = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (file < 0)
        return;

    read(file, cmdline, sizeof(cmdline) - 2);
    close(file);
    arg = cmdline + strlen(cmdline) + 1;
    mode = !strcmp(arg, probeArgs[FD_IMPORT_EGL]) ? FD_IMPORT_EGL : !strcmp(arg, probeArgs[FD_IMPORT_SWAP]) ? FD_IMPORT_SWAP : FD_IMPORT_NONE;
    if (mode == FD_IMPORT_NONE)
        return;

    signal(SIGALRM, SIG_DFL);
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    alarm(5);

    display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(display, NULL, NULL) || !eglChooseConfig(display, configAttributes, &config, 1, &count) || !count)
        _exit(1);

    context = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttributes);
    surface = eglCreatePbufferSurface(display, config, surfaceAttributes);
    if (!eglMakeCurrent(display, surface, surface, context))
        _exit(1);

    _exit(tryFdImport(mode) ? PROBE_EXIT : 1);
}

// 1 if the way works, 0 if it does not, -1 if it could not be told
static int probeInProcess(int mode, char** env) {
    char* argv[] = { sizeof(void*) == 8 ? "/system/bin/app_process64" : "/system/bin/app_process32", probeArgs[mode], NULL };
    int status = 0;
    pid_t pid = fork();

    if (!pid) {
        int null = open("/dev/null", O_WRONLY);
        dup2(null, STDOUT_FILENO);
        dup2(null, STDERR_FILENO);
        execve(argv[0], argv, env);
        _exit(127);
    }

    while (pid > 0 && waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            pid = -1;

    if (pid <= 0 || (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM) || (WIFEXITED(status) && WEXITSTATUS(status) == 127))
        return -1;

    return WIFEXITED(status) && WEXITSTATUS(status) == PROBE_EXIT;
}

static struct {
    pthread_mutex_t lock;
    pthread_cond_t done;
    bool running;
    char preload[PATH_MAX + 16];
    char cache[PATH_MAX];
    char key[PROP_VALUE_MAX + 64];
    char** env;
} probe = { .lock = PTHREAD_MUTEX_INITIALIZER, .done = PTHREAD_COND_INITIALIZER };

static void logFdImport(void) {
    __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "dma-buf import: %s", fdImport == FD_IMPORT_EGL ? "EGL" : fdImport == FD_IMPORT_SWAP ? "AHardwareBuffer" : "none, copying");
}

// The result stays valid until the system or the APK holding the library is updated
static void prepareCache(const char* library) {
    const char *home = getenv("HOME"), *end = strchr(library, '!');
    char fingerprint[PROP_VALUE_MAX] = {0}, path[PATH_MAX], directory[PATH_MAX];
    struct stat st;

    probe.cache[0] = 0;
    snprintf(path, sizeof(path), "%.*s", (int) (end ? end - library : (ptrdiff_t) strlen(library)), library);
    if (stat(path, &st) || !home || !*home)
        return;

    __system_property_get("ro.build.fingerprint", fingerprint);
    snprintf(probe.key, sizeof(probe.key), "%s %lld %lld ", fingerprint, (long long) st.st_mtime, (long long) st.st_size);
    snprintf(directory, sizeof(directory), "%s/.cache", home);

    mkdir(directory, 0700);
    snprintf(probe.cache, sizeof(probe.cache), "%s/termux-x11-fd-import", directory);
}

static bool readCache(void) {
    char data[sizeof(probe.key) + 1] = {0};
    size_t length = strlen(probe.key);
    struct stat st;
    int file = probe.cache[0] ? open(probe.cache, O_RDONLY | O_NOFOLLOW | O_CLOEXEC) : -1;
    bool valid;

    if (file < 0)
        return false;

    valid = !fstat(file, &st) && st.st_uid == getuid() && read(file, data, sizeof(data) - 1) == (ssize_t) length + 1
            && !strncmp(data, probe.key, length) && data[length] >= '0' + FD_IMPORT_NONE && data[length] <= '0' + FD_IMPORT_SWAP;
    close(file);
    if (valid)
        fdImport = data[length] - '0';

    return valid;
}

static void writeCache(void) {
    int file = probe.cache[0] ? open(probe.cache, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
    if (file < 0)
        return;

    dprintf(file, "%s%d", probe.key, fdImport);
    close(file);
}

static void* runProbes(__unused void* arg) {
    int egl = probeInProcess(FD_IMPORT_EGL, probe.env);
    int swap = egl == 1 ? 0 : probeInProcess(FD_IMPORT_SWAP, probe.env);

    pthread_mutex_lock(&probe.lock);
    fdImport = egl == 1 ? FD_IMPORT_EGL : swap == 1 ? FD_IMPORT_SWAP : FD_IMPORT_NONE;
    if (fdImport != FD_IMPORT_NONE || (egl >= 0 && swap >= 0))
        writeCache();
    logFdImport();
    free(probe.env);
    probe.env = NULL;
    probe.running = false;
    pthread_cond_broadcast(&probe.done);
    pthread_mutex_unlock(&probe.lock);
    return NULL;
}

// Takes the result from the cache or starts probing without waiting for it
__LIBC_HIDDEN__ void LorieBuffer_detectFdImport(void) {
    Dl_info info;
    pthread_t thread;
    int count = 0, i, n = 0;

    pthread_mutex_lock(&probe.lock);
    // AHardwareBuffer_sendHandleToUnixSocket, which both ways need, appeared in API 26
    if (probe.running || android_get_device_api_level() < 26 || !dladdr((void*) probeProcess, &info)) {
        pthread_mutex_unlock(&probe.lock);
        return;
    }

    fdImport = FD_IMPORT_NONE;
    prepareCache(info.dli_fname);
    if (readCache()) {
        logFdImport();
        pthread_mutex_unlock(&probe.lock);
        return;
    }

    while (environ[count])
        count++;

    if ((probe.env = calloc(count + 2, sizeof(*probe.env)))) {
        snprintf(probe.preload, sizeof(probe.preload), "LD_PRELOAD=%s", info.dli_fname);
        for (i = 0; i < count; i++)
            if (strncmp(environ[i], "LD_", 3) != 0)
                probe.env[n++] = environ[i];
        probe.env[n] = probe.preload;

        probe.running = !pthread_create(&thread, NULL, runProbes, NULL);
        if (probe.running)
            pthread_detach(thread);
        else
            free(probe.env);
    }
    pthread_mutex_unlock(&probe.lock);
}

__LIBC_HIDDEN__ bool LorieBuffer_canImport(LorieBuffer* buffer) {
    // Mali takes only pitches which are multiple of 64 bytes
    if (!buffer || buffer->desc.type != LORIEBUFFER_FD || buffer->desc.stride % 16 || !isDmabuf(buffer->fd))
        return false;

    pthread_mutex_lock(&probe.lock);
    while (probe.running)
        pthread_cond_wait(&probe.done, &probe.lock);
    pthread_mutex_unlock(&probe.lock);

    if (fdImport == FD_IMPORT_SWAP)
        return !buffer->offset && wrappedRows(buffer->fd, buffer->desc.stride, buffer->desc.height);

    return fdImport != FD_IMPORT_NONE;
}

__LIBC_HIDDEN__ int LorieBuffer_textureRows(LorieBuffer* buffer) {
    if (buffer->image && buffer->desc.type == LORIEBUFFER_FD && fdImport == FD_IMPORT_SWAP)
        return wrappedRows(buffer->fd, buffer->desc.stride, buffer->desc.height);
    return buffer->desc.height;
}

__LIBC_HIDDEN__ bool LorieBuffer_needsUpload(LorieBuffer* buffer) {
    return buffer && buffer->desc.type == LORIEBUFFER_FD && !buffer->image;
}

__LIBC_HIDDEN__ void LorieBuffer_attachToGL(LorieBuffer* buffer) {
    const EGLint imageAttributes[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    if (!eglGetCurrentDisplay() || !buffer)
        return;

    if (buffer->image == NULL && LorieBuffer_canImport(buffer))
        buffer->image = importFd(buffer);

    if (buffer->image == NULL && buffer->desc.buffer && eglGetNativeClientBufferANDROID)
        buffer->image = eglCreateImageKHR(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, eglGetNativeClientBufferANDROID(buffer->desc.buffer), imageAttributes);

    glGenTextures(1, &buffer->id);
    glBindTexture(GL_TEXTURE_2D, buffer->id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    if (buffer->image)
        glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, buffer->image);
    else if (buffer->desc.data && buffer->desc.width > 0 && buffer->desc.height > 0) {
        int format = buffer->desc.format == AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM ? GL_BGRA_EXT : GL_RGBA;
        // The renderer uploads the whole image the first time it draws the buffer, so we are not uploading pixels
        glTexImage2D(GL_TEXTURE_2D, 0, format, buffer->desc.stride, buffer->desc.height, 0, format, GL_UNSIGNED_BYTE, NULL);
    }
}

__LIBC_HIDDEN__ void LorieBuffer_detachFromGL(LorieBuffer* buffer) {
    if (!buffer)
        return;

    glDeleteTextures(1, &buffer->id);
    buffer->id = 0;

    if (buffer->image)
        eglDestroyImageKHR(eglGetCurrentDisplay(), buffer->image);
    buffer->image = NULL;
}

__LIBC_HIDDEN__ void LorieBuffer_bindTexture(LorieBuffer *buffer) {
    if (!buffer)
        return;

    glBindTexture(GL_TEXTURE_2D, buffer->id);
}

__LIBC_HIDDEN__ void LorieBuffer_uploadRows(LorieBuffer *buffer, int y1, int y2) {
    if (!LorieBuffer_needsUpload(buffer))
        return;

    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y1, buffer->desc.stride, y2 - y1, buffer->desc.format == AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, (uint32_t*) buffer->desc.data + (size_t) y1 * buffer->desc.stride);
}

__LIBC_HIDDEN__ unsigned int LorieBuffer_getGLTextureId(LorieBuffer *buffer) {
    return buffer ? buffer->id : 0;
}

__LIBC_HIDDEN__ bool LorieBuffer_isRgba(LorieBuffer *buffer) {
    const LorieBuffer_Desc *desc = LorieBuffer_description(buffer);
    // A wrapped dma-buf is sampled as RGBA whatever it holds
    if (buffer && buffer->image && desc->type == LORIEBUFFER_FD && fdImport == FD_IMPORT_SWAP)
        return desc->format == AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM;
    return desc->format != AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM && !desc->rgbaContent;
}

__LIBC_HIDDEN__ void LorieBuffer_setRgbaContent(LorieBuffer *buffer) {
    if (buffer)
        buffer->desc.rgbaContent = true;
}

__LIBC_HIDDEN__ void LorieBuffer_addToList(LorieBuffer* _Nullable buffer, struct xorg_list* _Nullable list) {
    if (buffer && list) {
        xorg_list_del(&buffer->link);
        xorg_list_add(&buffer->link, list);
    }
}

__LIBC_HIDDEN__ void LorieBuffer_removeFromList(LorieBuffer* _Nullable buffer) {
    if (buffer)
        xorg_list_del(&buffer->link);
}

__LIBC_HIDDEN__ LorieBuffer* _Nullable LorieBufferList_first(struct xorg_list* _Nullable list) {
    return xorg_list_is_empty(list) ? NULL : xorg_list_first_entry(list, LorieBuffer, link);
}

__LIBC_HIDDEN__ LorieBuffer* _Nullable LorieBufferList_findById(struct xorg_list* _Nullable list, uint64_t id) {
    LorieBuffer *buffer;
    xorg_list_for_each_entry(buffer, list, link)
        if (buffer->desc.id == id)
            return buffer;
    return NULL;
}

int LorieBuffer_recvAHardwareBufferHandleFromUnixSocket(int socketFd, AHardwareBuffer** outBuffer) {
    if (__builtin_available(android 26, *))
        return AHardwareBuffer_recvHandleFromUnixSocket(socketFd, outBuffer);
    return -ENOSYS;
}

void LorieBuffer_describeAHardwareBuffer(AHardwareBuffer* buffer, AHardwareBuffer_Desc* outDesc) {
    if (__builtin_available(android 26, *))
        AHardwareBuffer_describe(buffer, outDesc);
}

void LorieBuffer_releaseAHardwareBuffer(AHardwareBuffer* buffer) {
    if (__builtin_available(android 26, *))
        AHardwareBuffer_release(buffer);
}

__LIBC_HIDDEN__ int ancil_send_fd(int sock, int fd) {
    char nothing = '!';
    struct iovec nothing_ptr = { .iov_base = &nothing, .iov_len = 1 };

    struct {
        struct cmsghdr align;
        int fd[1];
    } ancillary_data_buffer;

    struct msghdr message_header = {
            .msg_name = NULL,
            .msg_namelen = 0,
            .msg_iov = &nothing_ptr,
            .msg_iovlen = 1,
            .msg_flags = 0,
            .msg_control = &ancillary_data_buffer,
            .msg_controllen = sizeof(struct cmsghdr) + sizeof(int)
    };

#pragma clang diagnostic push
#pragma ide diagnostic ignored "NullDereference"
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message_header);
    cmsg->cmsg_len = message_header.msg_controllen; // sizeof(int);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    ((int*) CMSG_DATA(cmsg))[0] = fd;
#pragma clang diagnostic pop

    return sendmsg(sock, &message_header, 0) >= 0 ? 0 : -1;
}

__LIBC_HIDDEN__ int ancil_recv_fd(int sock) {
    char nothing = '!';
    struct iovec nothing_ptr = { .iov_base = &nothing, .iov_len = 1 };

    struct {
        struct cmsghdr align;
        int fd[1];
    } ancillary_data_buffer;

    struct msghdr message_header = {
            .msg_name = NULL,
            .msg_namelen = 0,
            .msg_iov = &nothing_ptr,
            .msg_iovlen = 1,
            .msg_flags = 0,
            .msg_control = &ancillary_data_buffer,
            .msg_controllen = sizeof(struct cmsghdr) + sizeof(int)
    };

#pragma clang diagnostic push
#pragma ide diagnostic ignored "NullDereference"
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message_header);
    cmsg->cmsg_len = message_header.msg_controllen;
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    ((int*) CMSG_DATA(cmsg))[0] = -1;
#pragma clang diagnostic pop

    if (recvmsg(sock, &message_header, 0) < 0) return -1;

    return ((int*) CMSG_DATA(cmsg))[0];
}
