#include "dix-config.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>

#include "glamor_priv.h"

#define glog(...) __android_log_print(ANDROID_LOG_ERROR, "lorie-glamor", __VA_ARGS__)

static EGLDisplay lorieEglDisplay = EGL_NO_DISPLAY;
static EGLContext lorieEglContext = EGL_NO_CONTEXT;
static EGLSurface lorieEglSurface = EGL_NO_SURFACE;

struct lorieGlFunctions lorieGl;
static PFNEGLWAITSYNCKHRPROC lorieEglWaitSync;
static PFNEGLCLIENTWAITSYNCKHRPROC lorieEglClientWaitSync;
static EGLSyncKHR lorieRootSync = EGL_NO_SYNC_KHR;

int epoxy_gl_version(void) {
    int major = 0, minor = 0;
    const char *v = (const char *) glGetString(GL_VERSION);
    if (v && sscanf(v, "OpenGL ES %d.%d", &major, &minor) == 2)
        return major * 10 + minor;
    return 0;
}

int epoxy_has_gl_extension(const char *extension) {
    static const struct { const char *name; int coreSince; } core[] = {
        {"GL_OES_vertex_array_object", 30}, {"GL_OES_texture_border_clamp", 32}, {"GL_EXT_map_buffer_range", 30},
        {"GL_EXT_texture_rg", 30}, {"GL_EXT_unpack_subimage", 30}, {"GL_NV_pack_subimage", 30},
    };
    const char *all = (const char *) glGetString(GL_EXTENSIONS);
    size_t len = strlen(extension);
    for (size_t i = 0; i < sizeof(core) / sizeof(core[0]); i++)
        if (!strcmp(extension, core[i].name) && epoxy_gl_version() >= core[i].coreSince)
            return 1;
    for (const char *p = all; p && (p = strstr(p, extension)); p += len)
        if ((p == all || p[-1] == ' ') && (p[len] == ' ' || !p[len]))
            return 1;
    return 0;
}

int epoxy_is_desktop_gl(void) {
    return 0;
}

int epoxy_has_egl_extension(EGLDisplay dpy, const char *extension) {
    const char *all = eglQueryString(dpy, EGL_EXTENSIONS);
    size_t len = strlen(extension);
    for (const char *p = all; p && (p = strstr(p, extension)); p += len)
        if ((p == all || p[-1] == ' ') && (p[len] == ' ' || !p[len]))
            return 1;
    return 0;
}

static void *lorieGlLookup(const char *name) {
    static void *gles3;
    static int opened;
    void *fn = (void *) eglGetProcAddress(name);
    if (!fn && !opened) {
        opened = 1;
        gles3 = dlopen("libGLESv3.so", RTLD_NOW);
    }
    if (!fn && gles3)
        fn = dlsym(gles3, name);
    if (!fn)
        fn = dlsym(RTLD_DEFAULT, name);
    return fn;
}

// Some drivers do not list EGL_ANDROID_native_fence_sync to applications while still supporting it, so it is tried instead.
static Bool lorieNativeFenceWorks(EGLDisplay display) {
    EGLSyncKHR sync = lorieGl.eglCreateSync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    int fd;

    if (sync == EGL_NO_SYNC_KHR)
        return FALSE;
    glFlush();
    fd = lorieGl.eglDupNativeFenceFd(display, sync);
    lorieGl.eglDestroySync(display, sync);
    if (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID)
        return FALSE;
    close(fd);
    return TRUE;
}

static Bool lorieGlLoad(EGLDisplay display) {
    lorieGl.bindVertexArray = lorieGlLookup("glBindVertexArray");
    lorieGl.deleteVertexArrays = lorieGlLookup("glDeleteVertexArrays");
    lorieGl.genVertexArrays = lorieGlLookup("glGenVertexArrays");
    lorieGl.drawArraysInstanced = lorieGlLookup("glDrawArraysInstanced");
    lorieGl.mapBufferRange = lorieGlLookup("glMapBufferRange");
    lorieGl.unmapBuffer = lorieGlLookup("glUnmapBuffer");
    lorieGl.uniform4ui = lorieGlLookup("glUniform4ui");
    lorieGl.vertexAttribDivisor = lorieGlLookup("glVertexAttribDivisor");
    lorieGl.debugMessageCallback = lorieGlLookup("glDebugMessageCallback");
    lorieGl.debugMessageControl = lorieGlLookup("glDebugMessageControl");
    lorieGl.objectLabel = lorieGlLookup("glObjectLabel");
    if (!lorieGl.bindVertexArray || !lorieGl.deleteVertexArrays || !lorieGl.genVertexArrays ||
        !lorieGl.drawArraysInstanced || !lorieGl.mapBufferRange || !lorieGl.unmapBuffer ||
        !lorieGl.uniform4ui || !lorieGl.vertexAttribDivisor) {
        glog("GLES 3 entry points are missing");
        return FALSE;
    }

    lorieGl.eglCreateSync = (PFNEGLCREATESYNCKHRPROC) lorieGlLookup("eglCreateSyncKHR");
    lorieGl.eglDestroySync = (PFNEGLDESTROYSYNCKHRPROC) lorieGlLookup("eglDestroySyncKHR");
    lorieGl.eglDupNativeFenceFd = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC) lorieGlLookup("eglDupNativeFenceFDANDROID");
    if (!lorieGl.eglCreateSync || !lorieGl.eglDestroySync || !lorieGl.eglDupNativeFenceFd) {
        glog("EGL fence sync entry points are missing");
        return FALSE;
    }

    lorieEglWaitSync = (PFNEGLWAITSYNCKHRPROC) lorieGlLookup("eglWaitSyncKHR");
    lorieEglClientWaitSync = (PFNEGLCLIENTWAITSYNCKHRPROC) lorieGlLookup("eglClientWaitSyncKHR");
    if (!lorieEglClientWaitSync) {
        glog("EGL fence sync entry points are missing");
        return FALSE;
    }

    if (!lorieNativeFenceWorks(display)) {
        glog("exporting native fences does not work");
        return FALSE;
    }

    return TRUE;
}

static void lorieGlamorMakeCurrent(struct glamor_context *ctx) {
    eglMakeCurrent(ctx->display, ctx->drawable, ctx->drawable, ctx->ctx);
}

Bool lorieGlamorEglInit(void) {
    static const EGLint configAttribs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                           EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    static const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    static const EGLint pbufferAttribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLConfig config;
    EGLint major, minor, count;

    if (lorieEglContext != EGL_NO_CONTEXT)
        return eglMakeCurrent(lorieEglDisplay, lorieEglSurface, lorieEglSurface, lorieEglContext);

    lorieEglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (lorieEglDisplay == EGL_NO_DISPLAY || !eglInitialize(lorieEglDisplay, &major, &minor))
        return FALSE;
    eglBindAPI(EGL_OPENGL_ES_API);
    if (!eglChooseConfig(lorieEglDisplay, configAttribs, &config, 1, &count) || !count)
        return FALSE;
    lorieEglContext = eglCreateContext(lorieEglDisplay, config, EGL_NO_CONTEXT, contextAttribs);
    lorieEglSurface = eglCreatePbufferSurface(lorieEglDisplay, config, pbufferAttribs);
    if (lorieEglContext == EGL_NO_CONTEXT || lorieEglSurface == EGL_NO_SURFACE)
        return FALSE;
    return eglMakeCurrent(lorieEglDisplay, lorieEglSurface, lorieEglSurface, lorieEglContext);
}

void lorieGlamorPublishRootSync(void) {
    EGLSyncKHR sync = lorieGl.eglCreateSync(lorieEglDisplay, EGL_SYNC_FENCE_KHR, NULL);

    if (sync == EGL_NO_SYNC_KHR) {
        glFinish();
        return;
    }
    glFlush();
    sync = __atomic_exchange_n(&lorieRootSync, sync, __ATOMIC_ACQ_REL);
    if (sync != EGL_NO_SYNC_KHR)
        lorieGl.eglDestroySync(lorieEglDisplay, sync);
}

void lorieGlamorWaitRootSync(void) {
    EGLSyncKHR sync = __atomic_exchange_n(&lorieRootSync, EGL_NO_SYNC_KHR, __ATOMIC_ACQ_REL);

    if (sync == EGL_NO_SYNC_KHR)
        return;
    if (!lorieEglWaitSync || lorieEglWaitSync(lorieEglDisplay, sync, 0) != EGL_TRUE)
        lorieEglClientWaitSync(lorieEglDisplay, sync, 0, EGL_FOREVER_KHR);
    lorieGl.eglDestroySync(lorieEglDisplay, sync);
}

static void lorieGlamorBlit(unsigned int sourceTexture, unsigned int destinationTexture, int width, int height, const void *rects, int count, int deltaX, int deltaY, int flags) {
    const BoxRec *boxes = rects;
    static const char *vertexSource = "#version 300 es\n"
        "void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
    static const char *fragmentSource = "#version 300 es\n"
        "precision highp float;\nuniform highp sampler2D source;\nuniform int flags;\nuniform ivec2 delta;\nout vec4 color;\n"
        "void main() { vec4 c = texelFetch(source, ivec2(gl_FragCoord.xy) + delta, 0); if ((flags & 1) != 0) c = c.bgra; if ((flags & 2) != 0) c.a = 1.0; color = c; }\n";
    static GLuint program, framebuffer, vao;
    GLint savedProgram, savedFramebuffer, savedVao, savedTexture, savedActive, savedViewport[4], savedScissorBox[4];
    GLboolean savedScissor = glIsEnabled(GL_SCISSOR_TEST), savedBlend = glIsEnabled(GL_BLEND);

    if (!sourceTexture || !destinationTexture || count <= 0)
        return;

    if (!program) {
        GLuint vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
        program = glCreateProgram();
        glShaderSource(vs, 1, &vertexSource, NULL);
        glCompileShader(vs);
        glShaderSource(fs, 1, &fragmentSource, NULL);
        glCompileShader(fs);
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        glDeleteShader(vs);
        glDeleteShader(fs);
        glGenFramebuffers(1, &framebuffer);
        lorieGl.genVertexArrays(1, &vao);
    }

    glGetIntegerv(GL_CURRENT_PROGRAM, &savedProgram);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFramebuffer);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActive);
    glGetIntegerv(GL_VIEWPORT, savedViewport);
    glGetIntegerv(GL_SCISSOR_BOX, savedScissorBox);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTexture);

    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, destinationTexture, 0);
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "flags"), flags);
    glUniform2i(glGetUniformLocation(program, "delta"), deltaX, deltaY);
    lorieGl.bindVertexArray(vao);
    glBindTexture(GL_TEXTURE_2D, sourceTexture);
    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    glEnable(GL_SCISSOR_TEST);
    for (int i = 0; i < count; i++) {
        glScissor(boxes[i].x1, boxes[i].y1, boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindTexture(GL_TEXTURE_2D, savedTexture);
    glActiveTexture(savedActive);
    glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
    lorieGl.bindVertexArray(savedVao);
    glUseProgram(savedProgram);
    glBindFramebuffer(GL_FRAMEBUFFER, savedFramebuffer);
    glScissor(savedScissorBox[0], savedScissorBox[1], savedScissorBox[2], savedScissorBox[3]);
    if (!savedScissor)
        glDisable(GL_SCISSOR_TEST);
    if (savedBlend)
        glEnable(GL_BLEND);
}

void lorieGlamorResolve(unsigned int sourceTexture, unsigned int destinationTexture, int width, int height, const void *rects, int count, int flags) {
    lorieGlamorBlit(sourceTexture, destinationTexture, width, height, rects, count, 0, 0, flags);
}

static void lorieGlamorCopyFull(unsigned int source, unsigned int destination, int width, int height, int flags) {
    BoxRec box = { 0, 0, width, height };
    lorieGlamorBlit(source, destination, width, height, &box, 1, 0, 0, flags);
}

glamor_pixmap_fbo *lorieGlamorFboForReadback(glamor_pixmap_fbo *fbo) {
    if (!fbo->shadow)
        return fbo;
    if (!fbo->shadow_valid) {
        lorieGlamorCopyFull(fbo->tex, fbo->shadow->tex, fbo->width, fbo->height, 0);
        fbo->shadow_valid = TRUE;
    }
    return fbo->shadow;
}

static GLuint stagingTexture, stagingFramebuffer;
static int stagingWidth, stagingHeight;
static glamor_pixmap_fbo *stagingOwner;
static Bool stagingValid;

static struct { unsigned upload, uploadRgba, download, downloadRgba, blit; unsigned long uploadPixels, downloadPixels; } stats;

void lorieGlamorDumpStats(void) {
    if (stats.upload || stats.download || stats.blit)
        glog("transfers/5s: upload %u (rgba %u, %lu px), download %u (rgba %u, %lu px), blits %u",
             stats.upload, stats.uploadRgba, stats.uploadPixels, stats.download, stats.downloadRgba, stats.downloadPixels, stats.blit);
    memset(&stats, 0, sizeof(stats));
}

static void lorieGlamorEnsureStaging(int width, int height, GLenum format, GLenum type) {
    if (width <= stagingWidth && height <= stagingHeight)
        return;
    stagingValid = FALSE;
    if (!stagingTexture) {
        glGenTextures(1, &stagingTexture);
        glGenFramebuffers(1, &stagingFramebuffer);
    }
    stagingWidth = width > stagingWidth ? width : stagingWidth;
    stagingHeight = height > stagingHeight ? height : stagingHeight;
    glBindTexture(GL_TEXTURE_2D, stagingTexture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, format, stagingWidth, stagingHeight, 0, format, type, NULL);
    glBindFramebuffer(GL_FRAMEBUFFER, stagingFramebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stagingTexture, 0);
}

void lorieGlamorTexSubImage(glamor_pixmap_fbo *fbo, int x, int y, int w, int h, GLenum format, GLenum type, const void *pixels) {
    GLint savedTexture, savedFramebuffer;
    BoxRec box = { x, y, x + w, y + h };

    stats.upload++;
    stats.uploadPixels += (unsigned long) w * h;
    if (!fbo->rgba) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, format, type, pixels);
        return;
    }
    stats.uploadRgba++;
    stats.blit++;

    glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTexture);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFramebuffer);
    lorieGlamorEnsureStaging(w, h, format, type);
    stagingValid = FALSE;
    glBindTexture(GL_TEXTURE_2D, stagingTexture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, type, pixels);
    glBindTexture(GL_TEXTURE_2D, savedTexture);
    glBindFramebuffer(GL_FRAMEBUFFER, savedFramebuffer);
    lorieGlamorBlit(stagingTexture, fbo->tex, fbo->width, fbo->height, &box, 1, -x, -y, 0);
}

void lorieGlamorReadPixels(glamor_pixmap_fbo *fbo, int x, int y, int w, int h, GLenum format, GLenum type, void *pixels) {
    GLint savedFramebuffer, savedTexture;
    BoxRec box = { 0, 0, fbo->width, fbo->height };

    stats.download++;
    stats.downloadPixels += (unsigned long) w * h;
    if (!fbo->rgba) {
        glReadPixels(x, y, w, h, format, type, pixels);
        return;
    }
    stats.downloadRgba++;

    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFramebuffer);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTexture);
    lorieGlamorEnsureStaging(fbo->width, fbo->height, format, type);
    glBindTexture(GL_TEXTURE_2D, savedTexture);
    if (stagingOwner != fbo || !stagingValid) {
        stats.blit++;
        lorieGlamorBlit(fbo->tex, stagingTexture, stagingWidth, stagingHeight, &box, 1, 0, 0, 0);
        stagingOwner = fbo;
        stagingValid = TRUE;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, stagingFramebuffer);
    glReadPixels(x, y, w, h, format, type, pixels);
    glBindFramebuffer(GL_FRAMEBUFFER, savedFramebuffer);
}

void lorieGlamorMarkRgba(void *pixmapPtr) {
    PixmapPtr pixmap = pixmapPtr;
    glamor_pixmap_private *priv = glamor_get_pixmap_private(pixmap);

    if (priv && priv->fbo) {
        priv->fbo->rgba = TRUE;
        stagingValid = FALSE;
    }
}

glamor_pixmap_fbo *lorieGlamorFboForWrite(glamor_pixmap_fbo *fbo) {
    if (fbo == stagingOwner)
        stagingValid = FALSE;
    if (!fbo->shadow)
        return fbo;
    if (!fbo->shadow_valid) {
        lorieGlamorCopyFull(fbo->tex, fbo->shadow->tex, fbo->width, fbo->height, 0);
        fbo->shadow_valid = TRUE;
    }
    fbo->shadow_dirty = TRUE;
    return fbo->shadow;
}

void lorieGlamorFboForRead(glamor_pixmap_fbo *fbo) {
    if (!fbo->shadow || !fbo->shadow_dirty)
        return;
    lorieGlamorCopyFull(fbo->shadow->tex, fbo->tex, fbo->width, fbo->height, 1);
    fbo->shadow_dirty = FALSE;
    fbo->shadow_valid = FALSE;
}

void lorieGlamorAttachShadow(void *pixmapPtr) {
    PixmapPtr pixmap = pixmapPtr;
    glamor_pixmap_private *priv = glamor_get_pixmap_private(pixmap);

    if (priv && priv->fbo)
        priv->fbo->shadow = glamor_create_fbo(glamor_get_screen_private(pixmap->drawable.pScreen), pixmap,
                                              pixmap->drawable.width, pixmap->drawable.height, 0);
}

int lorieGlamorExportFence(void) {
    int fd = -1;
    EGLSyncKHR sync = lorieGl.eglCreateSync(lorieEglDisplay, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);

    if (sync != EGL_NO_SYNC_KHR) {
        glFlush();
        fd = lorieGl.eglDupNativeFenceFd(lorieEglDisplay, sync);
        lorieGl.eglDestroySync(lorieEglDisplay, sync);
    }
    if (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID)
        glFinish();
    return fd;
}

void lorieGlamorSwapRedBlue(unsigned int texture) {
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
    glBindTexture(GL_TEXTURE_2D, 0);
}

Bool lorieGlamorInit(ScreenPtr screen) {
    if (!lorieGlamorEglInit()) {
        glog("EGL init failed: 0x%x", eglGetError());
        return FALSE;
    }
    if (!lorieGlLoad(lorieEglDisplay))
        return FALSE;
    if (!glamor_init(screen, GLAMOR_USE_EGL_SCREEN | GLAMOR_NO_DRI3)) {
        glog("glamor_init failed");
        return FALSE;
    }
    return TRUE;
}

void glTextureBarrierNV(void) {}
void glClearTexImage(GLuint texture, GLint level, GLenum format, GLenum type, const void *data) {}
void glLogicOp(GLenum op) {}
void *glMapBuffer(GLenum target, GLenum access) { return NULL; }
void glBindFragDataLocationIndexed(GLuint program, GLuint colorNumber, GLuint index, const char *name) {}
void glBufferStorage(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags) {}

void glamor_egl_screen_init(ScreenPtr screen, struct glamor_context *glamor_ctx) {
    glamor_ctx->display = lorieEglDisplay;
    glamor_ctx->ctx = lorieEglContext;
    glamor_ctx->drawable = lorieEglSurface;
    glamor_ctx->make_current = lorieGlamorMakeCurrent;
}

Bool glamor_glx_screen_init(struct glamor_context *glamor_ctx) {
    return FALSE;
}

int glamor_egl_fd_name_from_pixmap(ScreenPtr screen, PixmapPtr pixmap, CARD16 *stride, CARD32 *size) {
    return -1;
}

int glamor_egl_fds_from_pixmap(ScreenPtr screen, PixmapPtr pixmap, int *fds, uint32_t *offsets, uint32_t *strides,
                               uint64_t *modifier) {
    return 0;
}

int glamor_egl_fd_from_pixmap(ScreenPtr screen, PixmapPtr pixmap, CARD16 *stride, CARD32 *size) {
    return -1;
}
