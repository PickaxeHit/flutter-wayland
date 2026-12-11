#include "wayland_flutter_egl.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <wayland-egl.h>

struct WfEgl {
    EGLDisplay display;
    EGLConfig config;
    EGLContext render, resource, present;
    EGLSurface render_surface, resource_surface;
    GLuint program, vertices;
    unsigned interval, samples;
    bool logged, logged_samples, impeller, packed_stencil, core_msaa;
    PFNGLFRAMEBUFFERTEXTURE2DMULTISAMPLEEXTPROC attach_msaa;
    PFNGLRENDERBUFFERSTORAGEMULTISAMPLEEXTPROC storage_msaa;
};

struct WfEglWindow {
    WfEgl *egl;
    EGLSurface surface;
    struct wl_egl_window *native;
    bool swap_initialized;
};

typedef struct {
    GLuint texture, framebuffer;
    GLuint resolve, color, depth, stencil;
    GLsizei width, height;
} GlStore;

WfEgl *wf_egl_create(struct wl_display *display, const WfHostConfig *config) {
    WfEgl *egl = g_new0(WfEgl, 1);
    egl->interval = config->swap_interval;
    egl->impeller = config->enable_impeller;
    egl->samples = config->enable_impeller ? config->msaa_samples : 0;
    egl->display = eglGetDisplay((EGLNativeDisplayType)display);
    if (egl->display == EGL_NO_DISPLAY || !eglInitialize(egl->display, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API)) goto fail;
    EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_STENCIL_SIZE, 8,
        EGL_SAMPLE_BUFFERS, 0, EGL_SAMPLES, 0, EGL_NONE};
    EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLint count;
    unsigned samples = config->enable_impeller ? config->msaa_samples : 0;
    for (;;) {
        attrs[G_N_ELEMENTS(attrs) - 4] = samples ? 1 : 0;
        attrs[G_N_ELEMENTS(attrs) - 2] = samples;
        if (eglChooseConfig(egl->display, attrs, &egl->config, 1, &count) && count) break;
        if (!samples) goto fail;
        samples = samples > 2 ? samples / 2 : 0;
    }
    EGLint actual = 0;
    eglGetConfigAttrib(egl->display, egl->config, EGL_SAMPLES, &actual);
    fprintf(stderr, "EGL samples=%d (requested %u)\n", actual, config->msaa_samples);
    egl->render = eglCreateContext(egl->display, egl->config, EGL_NO_CONTEXT, ctx);
    if (egl->render == EGL_NO_CONTEXT) goto fail;
    egl->resource = eglCreateContext(egl->display, egl->config, egl->render, ctx);
    egl->present = eglCreateContext(egl->display, egl->config, egl->render, ctx);
    egl->render_surface = eglCreatePbufferSurface(egl->display, egl->config, pb);
    egl->resource_surface = eglCreatePbufferSurface(egl->display, egl->config, pb);
    if (egl->resource == EGL_NO_CONTEXT || egl->present == EGL_NO_CONTEXT ||
        egl->render_surface == EGL_NO_SURFACE || egl->resource_surface == EGL_NO_SURFACE) goto fail;
    return egl;
fail:
    fprintf(stderr, "EGL initialization failed: 0x%x\n", eglGetError());
    wf_egl_destroy(egl);
    return NULL;
}

void wf_egl_destroy(WfEgl *egl) {
    if (!egl) return;
    if (egl->display != EGL_NO_DISPLAY) {
        /* Destroying the context releases the presentation program and VBO. */
        if (egl->present != EGL_NO_CONTEXT) eglDestroyContext(egl->display, egl->present);
        if (egl->resource != EGL_NO_CONTEXT) eglDestroyContext(egl->display, egl->resource);
        if (egl->render != EGL_NO_CONTEXT) eglDestroyContext(egl->display, egl->render);
        if (egl->resource_surface != EGL_NO_SURFACE) eglDestroySurface(egl->display, egl->resource_surface);
        if (egl->render_surface != EGL_NO_SURFACE) eglDestroySurface(egl->display, egl->render_surface);
        eglTerminate(egl->display);
    }
    g_free(egl);
}

WfEglWindow *wf_egl_window_create(WfEgl *egl, struct wl_surface *surface, int width, int height) {
    WfEglWindow *window = g_new0(WfEglWindow, 1);
    window->egl = egl;
    window->native = wl_egl_window_create(surface, width, height);
    if (window->native)
        window->surface = eglCreateWindowSurface(egl->display, egl->config,
            (EGLNativeWindowType)window->native, NULL);
    if (!window->surface) {
        fprintf(stderr, "EGL window creation failed: 0x%x\n", eglGetError());
        wf_egl_window_destroy(window);
        return NULL;
    }
    return window;
}

void wf_egl_window_resize(WfEglWindow *window, int width, int height) {
    wl_egl_window_resize(window->native, width, height, 0, 0);
}

void wf_egl_window_destroy(WfEglWindow *window) {
    if (!window) return;
    if (window->surface) eglDestroySurface(window->egl->display, window->surface);
    if (window->native) wl_egl_window_destroy(window->native);
    g_free(window);
}

static bool render_current(WfEgl *egl) {
    return eglMakeCurrent(egl->display, egl->render_surface, egl->render_surface, egl->render);
}

static bool has_extension(const char *extensions, const char *name) {
    size_t length = strlen(name);
    for (const char *p = extensions; p && (p = strstr(p, name)); p += length)
        if ((p == extensions || p[-1] == ' ') && (p[length] == '\0' || p[length] == ' ')) return true;
    return false;
}

static bool make_current(void *data) {
    WfEgl *egl = wf_host_egl(data);
    if (!render_current(egl)) return false;
    if (!egl->logged) {
        fprintf(stderr, "GL_RENDERER=%s\n", (const char *)glGetString(GL_RENDERER));
        const char *version = (const char *)glGetString(GL_VERSION);
        const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
        egl->core_msaa = version && g_str_has_prefix(version, "OpenGL ES 3.");
        egl->packed_stencil = egl->core_msaa || has_extension(extensions, "GL_OES_packed_depth_stencil");
        if (has_extension(extensions, "GL_EXT_multisampled_render_to_texture")) {
            egl->attach_msaa = (PFNGLFRAMEBUFFERTEXTURE2DMULTISAMPLEEXTPROC)
                eglGetProcAddress("glFramebufferTexture2DMultisampleEXT");
            egl->storage_msaa = (PFNGLRENDERBUFFERSTORAGEMULTISAMPLEEXTPROC)
                eglGetProcAddress("glRenderbufferStorageMultisampleEXT");
            if (!egl->storage_msaa) egl->attach_msaa = NULL;
        }
        egl->logged = true;
    }
    return true;
}

static bool clear_current(void *data) {
    WfEgl *egl = wf_host_egl(data);
    return eglMakeCurrent(egl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

static bool resource_current(void *data) {
    WfEgl *egl = wf_host_egl(data);
    return eglMakeCurrent(egl->display, egl->resource_surface, egl->resource_surface, egl->resource);
}

static void framebuffer_release(void *data) { (void)data; }
static uint32_t default_fbo(void *data) { (void)data; return 0; }
static bool unused_present(void *data) { (void)data; return false; }
static void *resolve(void *data, const char *name) { (void)data; return (void *)eglGetProcAddress(name); }

FlutterRendererConfig wf_egl_renderer(void) {
    return (FlutterRendererConfig){.type = kOpenGL, .open_gl = {
        .struct_size = sizeof(FlutterOpenGLRendererConfig), .make_current = make_current,
        .clear_current = clear_current, .make_resource_current = resource_current,
        .present = unused_present, .fbo_callback = default_fbo, .gl_proc_resolver = resolve
    }};
}

static void delete_store(GlStore *buffer) {
    glDeleteFramebuffers(1, &buffer->framebuffer);
    glDeleteFramebuffers(1, &buffer->resolve);
    glDeleteRenderbuffers(1, &buffer->color);
    glDeleteRenderbuffers(1, &buffer->depth);
    glDeleteRenderbuffers(1, &buffer->stencil);
    glDeleteTextures(1, &buffer->texture);
}

static GLuint attachment(WfEgl *egl, const GlStore *buffer, GLenum format, GLenum slot, GLsizei samples) {
    GLuint name;
    glGenRenderbuffers(1, &name);
    glBindRenderbuffer(GL_RENDERBUFFER, name);
    if (samples && egl->attach_msaa)
        egl->storage_msaa(GL_RENDERBUFFER, samples, format, buffer->width, buffer->height);
    else if (samples)
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, buffer->width, buffer->height);
    else glRenderbufferStorage(GL_RENDERBUFFER, format, buffer->width, buffer->height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, slot, GL_RENDERBUFFER, name);
    return name;
}

static bool allocate_store(WfEgl *egl, GlStore *buffer, GLsizei samples) {
    glGenTextures(1, &buffer->texture);
    glBindTexture(GL_TEXTURE_2D, buffer->texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, buffer->width, buffer->height,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &buffer->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, buffer->framebuffer);
    if (samples && egl->attach_msaa) {
        egl->attach_msaa(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffer->texture, 0, samples);
    } else if (samples) {
        buffer->color = attachment(egl, buffer, GL_RGBA8, GL_COLOR_ATTACHMENT0, samples);
    } else {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffer->texture, 0);
    }
    if (egl->impeller) {
        buffer->depth = attachment(egl, buffer, egl->packed_stencil ? GL_DEPTH24_STENCIL8_OES : GL_DEPTH_COMPONENT16,
            GL_DEPTH_ATTACHMENT, samples);
        if (egl->packed_stencil)
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, buffer->depth);
        else buffer->stencil = attachment(egl, buffer, GL_STENCIL_INDEX8, GL_STENCIL_ATTACHMENT, samples);
    }
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;
    if (!buffer->color) return true;
    glGenFramebuffers(1, &buffer->resolve);
    glBindFramebuffer(GL_FRAMEBUFFER, buffer->resolve);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffer->texture, 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

bool wf_egl_create_store(WfEgl *egl, const FlutterBackingStoreConfig *config, FlutterBackingStore *store) {
    if (!render_current(egl)) return false;
    GLint old_texture, old_draw, old_read = 0, old_renderbuffer;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_texture);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_draw);
    if (egl->core_msaa) glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &old_renderbuffer);
    GLint max_samples = 0;
    if (egl->samples && (egl->attach_msaa || egl->core_msaa)) glGetIntegerv(GL_MAX_SAMPLES, &max_samples);
    GLsizei samples = MIN((GLint)egl->samples, max_samples);
    GlStore *buffer = g_new0(GlStore, 1);
    bool complete;
    for (;;) {
        *buffer = (GlStore){.width = config->size.width, .height = config->size.height};
        complete = allocate_store(egl, buffer, samples);
        if (complete) break;
        delete_store(buffer);
        if (!samples) break;
        samples = samples > 2 ? samples / 2 : 0;
    }
    if (complete && !egl->logged_samples) {
        GLint actual_samples = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, buffer->framebuffer);
        glGetIntegerv(GL_SAMPLES, &actual_samples);
        fprintf(stderr, "GL backing-store MSAA samples=%d\n", actual_samples);
        egl->logged_samples = true;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, old_draw);
    if (egl->core_msaa) glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read);
    glBindRenderbuffer(GL_RENDERBUFFER, old_renderbuffer);
    glBindTexture(GL_TEXTURE_2D, old_texture);
    if (!complete) {
        g_free(buffer);
        return false;
    }
    store->type = kFlutterBackingStoreTypeOpenGL;
    store->user_data = buffer;
    store->open_gl = (FlutterOpenGLBackingStore){.type = kFlutterOpenGLTargetTypeFramebuffer,
        .framebuffer = {.target = GL_RGBA8_OES, .name = buffer->framebuffer, .destruction_callback = framebuffer_release}};
    return true;
}

bool wf_egl_collect_store(WfEgl *egl, const FlutterBackingStore *store) {
    GlStore *buffer = store->user_data;
    bool current = render_current(egl);
    if (current) delete_store(buffer);
    g_free(buffer);
    return current;
}

static GLuint compile(GLenum type, const char *text) {
    GLuint shader = glCreateShader(type);
    GLint ok;
    glShaderSource(shader, 1, &text, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) return shader;
    char error[512];
    glGetShaderInfoLog(shader, sizeof(error), NULL, error);
    fprintf(stderr, "OpenGL compositor shader: %s\n", error);
    glDeleteShader(shader);
    return 0;
}

static bool init_blit(WfEgl *egl) {
    const GLfloat quad[] = {-1,-1, 0,0, 1,-1, 1,0, -1,1, 0,1, 1,1, 1,1};
    GLuint vertex = compile(GL_VERTEX_SHADER,
        "attribute vec2 position; attribute vec2 uv; varying vec2 tex;"
        "void main(){ gl_Position=vec4(position,0.0,1.0); tex=uv; }");
    GLuint fragment = compile(GL_FRAGMENT_SHADER,
        "precision mediump float; varying vec2 tex; uniform sampler2D pixels;"
        "void main(){ gl_FragColor=texture2D(pixels,tex); }");
    GLuint program = 0;
    GLint linked = 0;
    if (vertex && fragment) {
        program = glCreateProgram();
        glAttachShader(program, vertex);
        glAttachShader(program, fragment);
        glBindAttribLocation(program, 0, "position");
        glBindAttribLocation(program, 1, "uv");
        glLinkProgram(program);
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
    }
    if (vertex) glDeleteShader(vertex);
    if (fragment) glDeleteShader(fragment);
    if (!linked) {
        if (program) glDeleteProgram(program);
        return false;
    }
    egl->program = program;
    glGenBuffers(1, &egl->vertices);
    glBindBuffer(GL_ARRAY_BUFFER, egl->vertices);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "pixels"), 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), NULL);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (void *)(2 * sizeof(GLfloat)));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    return true;
}

bool wf_egl_present(WfEglWindow *window, int width, int height, const FlutterPresentViewInfo *info) {
    WfEgl *egl = window->egl;
    if (!render_current(egl)) return false;
    if (egl->core_msaa && !egl->attach_msaa && egl->samples) {
        GLint draw, read;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
        for (size_t i = 0; i < info->layers_count; i++) {
            const FlutterLayer *layer = info->layers[i];
            if (layer->type != kFlutterLayerContentTypeBackingStore) continue;
            const GlStore *buffer = layer->backing_store->user_data;
            if (!buffer->resolve) continue;
            glBindFramebuffer(GL_READ_FRAMEBUFFER, buffer->framebuffer);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, buffer->resolve);
            glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
        if (scissor) glEnable(GL_SCISSOR_TEST);
    }
    glFinish(); /* The presentation context shares textures with the raster context. */
    if (!eglMakeCurrent(egl->display, window->surface, window->surface, egl->present)) return false;
    bool ok = egl->program || init_blit(egl);
    if (ok) {
        if (!window->swap_initialized) {
            window->swap_initialized = true;
            if (!eglSwapInterval(egl->display, egl->interval)) fprintf(stderr, "EGL swap interval request failed\n");
            fprintf(stderr, "EGL swap interval requested=%u\n", egl->interval);
        }
        glViewport(0, 0, width, height);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        for (size_t i = 0; i < info->layers_count; i++) {
            const FlutterLayer *layer = info->layers[i];
            if (layer->type != kFlutterLayerContentTypeBackingStore) continue;
            const GlStore *buffer = layer->backing_store->user_data;
            glBindTexture(GL_TEXTURE_2D, buffer->texture);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        ok = eglSwapBuffers(egl->display, window->surface);
        /* The next raster callback can reuse or release the source texture. */
        glFinish();
    }
    return render_current(egl) && ok;
}
