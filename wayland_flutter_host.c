#define _GNU_SOURCE
#include "wayland_flutter_host.h"
#include "wayland_flutter_input.h"
#include "wayland_flutter_clock.h"
#include "xdg-shell.h"
#include "xdg-decoration.h"
#include "wlr-layer-shell.h"
#include "presentation-time.h"
#include "viewporter.h"
#include "fractional-scale-v1.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <wayland-egl.h>
#include <glib.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    WfHost *host;
    struct wl_output *proxy;
    uint32_t name;
    int scale, refresh;
    bool entered;
} Output;

typedef struct {
    uint64_t deadline;
    bool vsync;
    union { FlutterTask task; intptr_t baton; };
} Job;

struct WfHost {
    WfHostConfig config;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_surface *surface;
    struct xdg_wm_base *wm;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    struct zxdg_decoration_manager_v1 *decoration_manager;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wp_presentation *presentation;
    struct wp_viewporter *viewporter;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_manager_v1 *fractional_manager;
    struct wp_fractional_scale_v1 *fractional;
    GPtrArray *outputs;
    WfInput *input;
    WfFrameClock clock;
    clockid_t presentation_clock;
    struct wl_egl_window *window;
    EGLDisplay egl;
    EGLContext render_context, resource_context;
    EGLSurface render_surface, resource_surface;
    FlutterEngine engine;
    FlutterEngineAOTData aot;
    GThread *platform;
    GMutex jobs_lock, surface_lock;
    GQueue jobs;
    int wake_fd;
    int logical_w, logical_h, pending_w, pending_h, pixel_w, pixel_h;
    unsigned refresh_mhz, fractional_scale;
    int integer_scale;
    double scale;
    bool configured, closed, stopping, swap_initialized;
    gint64 swap_report, swap_sum, swap_max, resize_report, resize_max;
    unsigned swap_count, resize_count, configure_count;
    bool xdg_resize_pending;
    uint32_t xdg_resize_serial;
    int xdg_resize_w, xdg_resize_h;
    gint64 xdg_resize_last;
};

static volatile sig_atomic_t interrupted;
static void signal_handler(int sig) { (void)sig; interrupted = 1; }

static void wake(WfHost *h) {
    uint64_t n = 1;
    if (write(h->wake_fd, &n, sizeof(n)) < 0 && errno != EAGAIN && errno != EINTR)
        perror("eventfd");
}

FlutterEngine wf_host_engine(WfHost *h) { return h->engine; }
struct wl_surface *wf_host_surface(WfHost *h) { return h->surface; }
struct wl_compositor *wf_host_compositor(WfHost *h) { return h->compositor; }
void wf_host_request_close(WfHost *h) { h->closed = true; wake(h); }

void wf_host_config_init(WfHostConfig *c) {
    *c = (WfHostConfig){
        .title = "Flutter", .app_id = "flutter-wayland",
        .role = WF_XDG, .layer = WF_TOP, .width = 960, .height = 540,
        .enable_impeller = true, .lead_us = 6500, .msaa_samples = 4, .swap_interval = 1, .resize_hz = 60
    };
}

static void metrics(WfHost *h) {
    if (!h->engine) return;
    FlutterWindowMetricsEvent m = {
        .struct_size = sizeof(m), .width = h->pixel_w, .height = h->pixel_h,
        .pixel_ratio = h->scale, .view_id = 0
    };
    FlutterEngineSendWindowMetricsEvent(h->engine, &m);
    wf_input_set_target(h->input, h->surface, h->engine, h->scale, 0);
}

static void resize_with_ack(WfHost *h, bool ack, uint32_t serial) {
    if (!h->surface || !h->configured) return;
    double scale = h->config.scale > 0 ? h->config.scale :
        (h->fractional_scale ? h->fractional_scale / 120.0 : MAX(1, h->integer_scale));
    if (!h->viewport) scale = ceil(scale);
    int w = MAX(1, (int)llround(h->logical_w * scale));
    int ht = MAX(1, (int)llround(h->logical_h * scale));
    bool changed = w != h->pixel_w || ht != h->pixel_h || scale != h->scale;
    gint64 lock_start=g_get_monotonic_time();
    g_mutex_lock(&h->surface_lock);
    gint64 lock_wait=g_get_monotonic_time()-lock_start;
    if (ack) xdg_surface_ack_configure(h->xdg,serial);
    h->scale = scale; h->pixel_w = w; h->pixel_h = ht;
    if (h->viewport) {
        wl_surface_set_buffer_scale(h->surface, 1);
        wp_viewport_set_destination(h->viewport, h->logical_w, h->logical_h);
    } else wl_surface_set_buffer_scale(h->surface, (int)scale);
    if (changed && h->window) wl_egl_window_resize(h->window, w, ht, 0, 0);
    g_mutex_unlock(&h->surface_lock);
    if (h->config.trace_frames && changed) {
        gint64 now=g_get_monotonic_time();
        if (!h->resize_report) h->resize_report=now;
        h->resize_count++;
        h->resize_max=MAX(h->resize_max,lock_wait);
        if (now-h->resize_report>=G_USEC_PER_SEC || lock_wait>=20000) {
            fprintf(stderr,"WF_RESIZE n=%u configures=%u logical=%dx%d buffer=%dx%d max_lock_us=%" G_GINT64_FORMAT "\n",
                h->resize_count,h->configure_count,h->logical_w,h->logical_h,w,ht,h->resize_max);
            h->resize_report=now; h->resize_count=0; h->configure_count=0; h->resize_max=0;
        }
    }
    if (changed) metrics(h);
}

static void resize(WfHost *h) { resize_with_ack(h,false,0); }

static void update_output(WfHost *h) {
    int scale = 1;
    unsigned refresh = 60000;
    bool have = false;
    for (guint i = 0; i < h->outputs->len; i++) {
        Output *o = g_ptr_array_index(h->outputs, i);
        if (o->entered) {
            scale = MAX(scale, o->scale);
            refresh = have ? MAX(refresh, (unsigned)o->refresh) : (unsigned)o->refresh;
            have = true;
        }
    }
    if (!have && h->outputs->len) {
        Output *o = g_ptr_array_index(h->outputs, 0);
        scale = o->scale; refresh = o->refresh;
    }
    if (h->config.refresh_mhz) refresh = h->config.refresh_mhz;
    if (refresh != h->refresh_mhz || !h->clock.period_ns) {
        h->refresh_mhz = refresh;
        h->clock = (WfFrameClock){
            .period_ns = UINT64_C(1000000000000) / MAX(1u, refresh),
            .lead_ns = (uint64_t)h->config.lead_us * 1000
        };
    }
    h->integer_scale = MAX(1, scale);
    resize(h);
}

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
    int32_t pw, int32_t ph, int32_t sub, const char *make, const char *model, int32_t transform) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub;
    (void)make; (void)model; (void)transform;
}
static void output_mode(void *d, struct wl_output *o, uint32_t flags,
    int32_t w, int32_t ht, int32_t refresh) {
    (void)o; (void)w; (void)ht;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && refresh > 0) ((Output *)d)->refresh = refresh;
}
static void output_scale(void *d, struct wl_output *o, int32_t scale) {
    (void)o; ((Output *)d)->scale = MAX(1, scale);
}
static void output_done(void *d, struct wl_output *o) {
    (void)o; update_output(((Output *)d)->host);
}
static const struct wl_output_listener output_listener = {
    .geometry=output_geometry, .mode=output_mode, .done=output_done, .scale=output_scale
};
static void surface_output(WfHost *h, struct wl_output *out, bool entered) {
    for (guint i = 0; i < h->outputs->len; i++) {
        Output *o = g_ptr_array_index(h->outputs, i);
        if (o->proxy == out) o->entered = entered;
    }
    update_output(h);
}
static void surface_enter(void *d, struct wl_surface *s, struct wl_output *o) {
    (void)s; surface_output(d, o, true);
}
static void surface_leave(void *d, struct wl_surface *s, struct wl_output *o) {
    (void)s; surface_output(d, o, false);
}
static const struct wl_surface_listener surface_listener = {
    .enter=surface_enter, .leave=surface_leave
};
static void preferred_scale(void *d, struct wp_fractional_scale_v1 *f, uint32_t scale) {
    (void)f; WfHost *h = d; h->fractional_scale = scale; resize(h);
}
static const struct wp_fractional_scale_v1_listener fractional_listener = {
    .preferred_scale=preferred_scale
};

static void presentation_sync(void *d, struct wp_presentation_feedback *f, struct wl_output *o) {
    (void)d; (void)f; (void)o;
}
static void presented(void *d, struct wp_presentation_feedback *f, uint32_t hi,
    uint32_t lo, uint32_t ns, uint32_t refresh_ns, uint32_t sh, uint32_t sl, uint32_t flags) {
    WfHost *h = d;
    (void)sh; (void)sl; (void)flags;
    uint64_t t = (((uint64_t)hi << 32) | lo) * UINT64_C(1000000000) + ns;
    if (!h->config.refresh_mhz && refresh_ns >= 1000000 && refresh_ns <= 100000000) {
        uint64_t p = h->clock.period_ns;
        if (p > refresh_ns + 500000 || refresh_ns > p + 500000) {
            h->clock.period_ns = refresh_ns; h->clock.last_target_ns = 0;
        }
    }
    wf_clock_update(&h->clock, t, h->presentation_clock == CLOCK_MONOTONIC,
                    h->config.refresh_mhz != 0);
    wp_presentation_feedback_destroy(f);
}
static void discarded(void *d, struct wp_presentation_feedback *f) {
    (void)d; wp_presentation_feedback_destroy(f);
}
static const struct wp_presentation_feedback_listener feedback_listener = {
    .sync_output=presentation_sync, .presented=presented, .discarded=discarded
};
static void clock_id(void *d, struct wp_presentation *p, uint32_t id) {
    (void)p; ((WfHost *)d)->presentation_clock = (clockid_t)id;
}
static const struct wp_presentation_listener presentation_listener = {.clock_id=clock_id};

static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t serial) {
    (void)d; xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = {.ping=wm_ping};
static void decoration_configure(void *d, struct zxdg_toplevel_decoration_v1 *obj, uint32_t mode) {
    (void)d; (void)obj;
    fprintf(stderr,"XDG decoration: %s (compositor selected)\n", mode==ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE?"server-side":"client-side (no native frame drawn)");
}
static const struct zxdg_toplevel_decoration_v1_listener decoration_listener = {.configure=decoration_configure};
static void top_configure(void *d, struct xdg_toplevel *top, int32_t w, int32_t ht,
    struct wl_array *states) {
    (void)top; (void)states; WfHost *h = d;
    h->pending_w = w; h->pending_h = ht;
}
static void top_close(void *d, struct xdg_toplevel *top) { (void)top; wf_host_request_close(d); }
static const struct xdg_toplevel_listener top_listener = {
    .configure=top_configure, .close=top_close
};
/* Keep only the newest configure until the next resize slot. The first
 * configure is synchronous so that the initial EGL surface has a size. */
static void apply_xdg_resize(WfHost *h) {
    h->logical_w=h->xdg_resize_w;
    h->logical_h=h->xdg_resize_h;
    h->xdg_resize_pending=false;
    h->configured=true;
    h->xdg_resize_last=g_get_monotonic_time();
    resize_with_ack(h,true,h->xdg_resize_serial);
}
static int xdg_resize_delay(WfHost *h) {
    if (!h->xdg_resize_pending) return 1000;
    gint64 period=h->config.resize_hz ?
        (G_USEC_PER_SEC+h->config.resize_hz-1)/h->config.resize_hz : 0;
    gint64 left=h->xdg_resize_last+period-g_get_monotonic_time();
    return left>0 ? (int)((left+999)/1000) : 0;
}
static void xdg_configure(void *d, struct xdg_surface *s, uint32_t serial) {
    (void)s; WfHost *h=d;
    int w=h->pending_w>0 ? h->pending_w : (h->xdg_resize_pending?h->xdg_resize_w:h->logical_w);
    int ht=h->pending_h>0 ? h->pending_h : (h->xdg_resize_pending?h->xdg_resize_h:h->logical_h);
    h->xdg_resize_w=w; h->xdg_resize_h=ht;
    h->xdg_resize_serial=serial;
    h->xdg_resize_pending=true;
    h->configure_count++;
    if (!h->configured) apply_xdg_resize(h);
}
static const struct xdg_surface_listener xdg_listener = {.configure=xdg_configure};
static void layer_configure(void *d, struct zwlr_layer_surface_v1 *s,
    uint32_t serial, uint32_t w, uint32_t ht) {
    WfHost *h = d;
    zwlr_layer_surface_v1_ack_configure(s, serial);
    if (w) h->logical_w = w;
    if (ht) h->logical_h = ht;
    h->configured = true; resize(h);
}
static void layer_close(void *d, struct zwlr_layer_surface_v1 *s) {
    (void)s; wf_host_request_close(d);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure=layer_configure, .closed=layer_close
};

static void global(void *d, struct wl_registry *r, uint32_t n, const char *s, uint32_t v) {
    WfHost *h = d;
    if (!strcmp(s, wl_compositor_interface.name) && !h->compositor && v >= 3)
        h->compositor = wl_registry_bind(r,n,&wl_compositor_interface,MIN(v,4));
    else if (!strcmp(s, xdg_wm_base_interface.name) && !h->wm) {
        h->wm = wl_registry_bind(r,n,&xdg_wm_base_interface,1);
        xdg_wm_base_add_listener(h->wm,&wm_listener,h);
    } else if (!strcmp(s,zxdg_decoration_manager_v1_interface.name) && !h->decoration_manager) {
        h->decoration_manager=wl_registry_bind(r,n,&zxdg_decoration_manager_v1_interface,1);
    } else if (!strcmp(s,zwlr_layer_shell_v1_interface.name) && !h->layer_shell)
        h->layer_shell = wl_registry_bind(r,n,&zwlr_layer_shell_v1_interface,1);
    else if (!strcmp(s,wp_presentation_interface.name) && !h->presentation) {
        h->presentation = wl_registry_bind(r,n,&wp_presentation_interface,1);
        wp_presentation_add_listener(h->presentation,&presentation_listener,h);
    } else if (!strcmp(s,wp_viewporter_interface.name) && !h->viewporter)
        h->viewporter = wl_registry_bind(r,n,&wp_viewporter_interface,1);
    else if (!strcmp(s,wp_fractional_scale_manager_v1_interface.name) && !h->fractional_manager)
        h->fractional_manager = wl_registry_bind(r,n,&wp_fractional_scale_manager_v1_interface,1);
    else if (!strcmp(s,wl_output_interface.name) && v >= 2) {
        Output *o = g_new0(Output,1);
        o->host=h; o->name=n; o->scale=1; o->refresh=60000;
        o->proxy=wl_registry_bind(r,n,&wl_output_interface,2);
        wl_output_add_listener(o->proxy,&output_listener,o);
        g_ptr_array_add(h->outputs,o);
    } else wf_input_bind_global(h->input,r,n,s,v);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t n) {
    (void)r; WfHost *h = d;
    for (guint i=0; i<h->outputs->len; i++) {
        Output *o=g_ptr_array_index(h->outputs,i);
        if (o->name==n) {
            wl_output_destroy(o->proxy);
            g_ptr_array_remove_index(h->outputs,i); g_free(o);
            update_output(h); break;
        }
    }
}
static const struct wl_registry_listener registry_listener = {.global=global,.global_remove=global_remove};

static bool init_wayland(WfHost *h) {
    h->display = wl_display_connect(NULL);
    if (!h->display) { perror("wl_display_connect"); return false; }
    h->registry = wl_display_get_registry(h->display);
    wl_registry_add_listener(h->registry,&registry_listener,h);
    if (wl_display_roundtrip(h->display)<0 || wl_display_roundtrip(h->display)<0) return false;
    if (!h->compositor || (h->config.role==WF_LAYER ? !h->layer_shell : !h->wm)) {
        fprintf(stderr,"Required Wayland surface role is unavailable\n"); return false;
    }
    h->surface=wl_compositor_create_surface(h->compositor);
    wl_surface_add_listener(h->surface,&surface_listener,h);
    if (h->viewporter) h->viewport=wp_viewporter_get_viewport(h->viewporter,h->surface);
    if (h->fractional_manager && h->viewport) {
        h->fractional=wp_fractional_scale_manager_v1_get_fractional_scale(h->fractional_manager,h->surface);
        wp_fractional_scale_v1_add_listener(h->fractional,&fractional_listener,h);
    }
    if (h->config.role==WF_LAYER) {
        h->layer_surface=zwlr_layer_shell_v1_get_layer_surface(h->layer_shell,h->surface,NULL,
            h->config.layer,h->config.app_id);
        zwlr_layer_surface_v1_add_listener(h->layer_surface,&layer_listener,h);
        zwlr_layer_surface_v1_set_size(h->layer_surface,h->config.width,h->config.height);
        zwlr_layer_surface_v1_set_anchor(h->layer_surface,h->config.anchors);
        zwlr_layer_surface_v1_set_exclusive_zone(h->layer_surface,h->config.exclusive_zone);
        zwlr_layer_surface_v1_set_keyboard_interactivity(h->layer_surface,h->config.exclusive_keyboard ?
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE :
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    } else {
        h->xdg=xdg_wm_base_get_xdg_surface(h->wm,h->surface);
        xdg_surface_add_listener(h->xdg,&xdg_listener,h);
        h->toplevel=xdg_surface_get_toplevel(h->xdg);
        xdg_toplevel_add_listener(h->toplevel,&top_listener,h);
        xdg_toplevel_set_title(h->toplevel,h->config.title);
        xdg_toplevel_set_app_id(h->toplevel,h->config.app_id);
        if (h->decoration_manager) {
            h->decoration=zxdg_decoration_manager_v1_get_toplevel_decoration(h->decoration_manager,h->toplevel);
            zxdg_toplevel_decoration_v1_add_listener(h->decoration,&decoration_listener,h);
            zxdg_toplevel_decoration_v1_set_mode(h->decoration,h->config.decoration==WF_DECORATION_NONE ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        } else {
            fprintf(stderr,"XDG decoration protocol unavailable; using undecorated window\n");
        }
        if (h->config.fullscreen) xdg_toplevel_set_fullscreen(h->toplevel,NULL);
    }
    wl_surface_commit(h->surface);
    while (!h->configured && !h->closed && !interrupted)
        if (wl_display_dispatch(h->display)<0) return false;
    if (!h->configured || h->closed || interrupted) return false;
    update_output(h);
    return true;
}

static bool make_current(void *d) {
    WfHost *h=d;
    if (!eglMakeCurrent(h->egl,h->render_surface,h->render_surface,h->render_context)) return false;
    if (!h->swap_initialized) {
        h->swap_initialized=true;
        if (!eglSwapInterval(h->egl,h->config.swap_interval)) fprintf(stderr,"EGL swap interval request failed\n");
        fprintf(stderr,"EGL swap interval requested=%u\n",h->config.swap_interval);
        fprintf(stderr,"GL_RENDERER=%s\n",(const char *)glGetString(GL_RENDERER));
        GLint actual_samples=0, sample_buffers=0;
        glGetIntegerv(GL_SAMPLES,&actual_samples);
        glGetIntegerv(GL_SAMPLE_BUFFERS,&sample_buffers);
        fprintf(stderr,"GL framebuffer: samples=%d buffers=%d\n",actual_samples,sample_buffers);
    }
    return true;
}
static bool clear_current(void *d) {
    WfHost *h=d; return eglMakeCurrent(h->egl,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
}
static bool resource_current(void *d) {
    WfHost *h=d; return eglMakeCurrent(h->egl,h->resource_surface,h->resource_surface,h->resource_context);
}
static uint32_t fbo(void *d) { (void)d; return 0; }
static void *resolve(void *d,const char *name) { (void)d; return (void *)eglGetProcAddress(name); }
static bool present(void *d) {
    WfHost *h=d;
    g_mutex_lock(&h->surface_lock);
    if (h->presentation) {
        struct wp_presentation_feedback *f=wp_presentation_feedback(h->presentation,h->surface);
        wp_presentation_feedback_add_listener(f,&feedback_listener,h);
    }
    gint64 swap_start=g_get_monotonic_time();
    bool ok=eglSwapBuffers(h->egl,h->render_surface);
    gint64 swap_us=g_get_monotonic_time()-swap_start;
    if (h->config.trace_frames) {
        gint64 now=g_get_monotonic_time();
        if (!h->swap_report) h->swap_report=now;
        h->swap_count++; h->swap_sum+=swap_us; h->swap_max=MAX(h->swap_max,swap_us);
        if (now-h->swap_report>=G_USEC_PER_SEC || swap_us>=30000) {
            fprintf(stderr,"WF_SWAP n=%u mean_us=%" G_GINT64_FORMAT " max_us=%" G_GINT64_FORMAT "\n",
                h->swap_count,h->swap_sum/h->swap_count,h->swap_max);
            h->swap_report=now; h->swap_count=0; h->swap_sum=0; h->swap_max=0;
        }
    }
    g_mutex_unlock(&h->surface_lock);
    wake(h);
    return ok;
}
static bool init_egl(WfHost *h) {
    h->egl=eglGetDisplay((EGLNativeDisplayType)h->display);
    if (h->egl==EGL_NO_DISPLAY || !eglInitialize(h->egl,NULL,NULL) || !eglBindAPI(EGL_OPENGL_ES_API))
        return false;
    EGLint attrs[]={EGL_SURFACE_TYPE,EGL_WINDOW_BIT|EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,
        EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_STENCIL_SIZE,8,
        EGL_SAMPLE_BUFFERS,0,EGL_SAMPLES,0,EGL_NONE};
    EGLint ctx[]={EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE};
    EGLint pb[]={EGL_WIDTH,1,EGL_HEIGHT,1,EGL_NONE};
    EGLConfig config; EGLint n;
    unsigned samples=h->config.enable_impeller ? h->config.msaa_samples : 0;
    for (;;) {
        attrs[sizeof(attrs)/sizeof(attrs[0])-4]=samples ? 1 : 0;
        attrs[sizeof(attrs)/sizeof(attrs[0])-2]=samples;
        if (eglChooseConfig(h->egl,attrs,&config,1,&n) && n) break;
        if (!samples) return false;
        samples=samples>2 ? samples/2 : 0;
    }
    EGLint actual=0;
    eglGetConfigAttrib(h->egl,config,EGL_SAMPLES,&actual);
    fprintf(stderr,"EGL samples=%d (requested %u)\n",actual,h->config.msaa_samples);
    h->window=wl_egl_window_create(h->surface,h->pixel_w,h->pixel_h);
    if (!h->window) return false;
    h->render_surface=eglCreateWindowSurface(h->egl,config,(EGLNativeWindowType)h->window,NULL);
    h->render_context=eglCreateContext(h->egl,config,EGL_NO_CONTEXT,ctx);
    if (h->render_surface==EGL_NO_SURFACE || h->render_context==EGL_NO_CONTEXT) return false;
    h->resource_context=eglCreateContext(h->egl,config,h->render_context,ctx);
    h->resource_surface=eglCreatePbufferSurface(h->egl,config,pb);
    return h->resource_context!=EGL_NO_CONTEXT && h->resource_surface!=EGL_NO_SURFACE;
}

static gint compare_job(gconstpointer a,gconstpointer b,gpointer d) {
    (void)d; const Job *x=a,*y=b;
    return (x->deadline>y->deadline)-(x->deadline<y->deadline);
}
static void enqueue(WfHost *h,Job *j) {
    g_mutex_lock(&h->jobs_lock);
    if (!h->stopping) { g_queue_insert_sorted(&h->jobs,j,compare_job,NULL); j=NULL; }
    g_mutex_unlock(&h->jobs_lock);
    g_free(j); wake(h);
}
static bool here(void *d) { return g_thread_self()==((WfHost *)d)->platform; }
static void post(FlutterTask task,uint64_t target,void *d) {
    Job *j=g_new0(Job,1); j->task=task; j->deadline=target; enqueue(d,j);
}
static void vsync(void *d,intptr_t baton) {
    Job *j=g_new0(Job,1); j->vsync=true; j->baton=baton; enqueue(d,j);
}
static int run_jobs(WfHost *h) {
    /* Bound a batch so Wayland events cannot starve during heavy Dart work. */
    for (unsigned i=0;i<256;i++) {
        uint64_t now=FlutterEngineGetCurrentTime();
        g_mutex_lock(&h->jobs_lock);
        Job *j=g_queue_peek_head(&h->jobs);
        if (!j || j->deadline>now) {
            int wait=j ? (int)MIN((j->deadline-now+999999)/1000000,1000u) : 1000;
            g_mutex_unlock(&h->jobs_lock); return wait;
        }
        g_queue_pop_head(&h->jobs);
        g_mutex_unlock(&h->jobs_lock);
        if (j->vsync) {
            WfFrameWindow f=wf_clock_next(&h->clock,now,h->presentation_clock==CLOCK_MONOTONIC);
            FlutterEngineOnVsync(h->engine,j->baton,f.start_ns,f.target_ns);
        } else FlutterEngineRunTask(h->engine,&j->task);
        g_free(j);
    }
    return 0;
}
static void platform_message(const FlutterPlatformMessage *m,void *d) {
    WfHost *h=d;
    if (h->config.message && h->config.message(h,m,h->config.userdata)) return;
    if (m->response_handle)
        FlutterEngineSendPlatformMessageResponse(h->engine,m->response_handle,NULL,0);
}
static bool init_engine(WfHost *h) {
    FlutterRendererConfig renderer={.type=kOpenGL,.open_gl={
        .struct_size=sizeof(FlutterOpenGLRendererConfig),.make_current=make_current,
        .clear_current=clear_current,.present=present,.fbo_callback=fbo,
        .make_resource_current=resource_current,.gl_proc_resolver=resolve}};
    FlutterTaskRunnerDescription task={.struct_size=sizeof(task),.user_data=h,
        .runs_task_on_current_thread_callback=here,.post_task_callback=post,.identifier=1};
    FlutterCustomTaskRunners runners={.struct_size=sizeof(runners),.platform_task_runner=&task};
    const char *flags[]={"flutter-wayland","--disable-vm-service",
        h->config.enable_impeller ? "--enable-impeller" : "--disable-impeller"};
    FlutterProjectArgs args={.struct_size=sizeof(args),.assets_path=h->config.assets,
        .icu_data_path=h->config.icu_data,.command_line_argc=3,.command_line_argv=flags,
        .custom_task_runners=&runners,.platform_message_callback=platform_message,
        .vsync_callback=vsync,.shutdown_dart_vm_when_done=true};
    if (FlutterEngineRunsAOTCompiledDartCode()) {
        if (!h->config.aot_library) { fprintf(stderr,"AOT engine requires --aot\n"); return false; }
        FlutterEngineAOTDataSource src={.type=kFlutterEngineAOTDataSourceTypeElfPath,
            .elf_path=h->config.aot_library};
        if (FlutterEngineCreateAOTData(&src,&h->aot)!=kSuccess) return false;
        args.aot_data=h->aot;
    }
    if (FlutterEngineRun(FLUTTER_ENGINE_VERSION,&renderer,&args,h,&h->engine)!=kSuccess) return false;
    metrics(h);
    return true;
}

static int event_loop(WfHost *h) {
    int fd=wl_display_get_fd(h->display);
    uint64_t end=h->config.duration_ms ? FlutterEngineGetCurrentTime()+
        (uint64_t)h->config.duration_ms*1000000 : 0;
    while (!h->closed && !interrupted) {
        if (wl_display_dispatch_pending(h->display)<0) return 1;
        if (h->xdg_resize_pending && xdg_resize_delay(h)==0) apply_xdg_resize(h);
        int wait=run_jobs(h);
        wait=MIN(wait,xdg_resize_delay(h));
        if (h->closed || interrupted) break;
        if (end) {
            uint64_t now=FlutterEngineGetCurrentTime();
            if (now>=end) break;
            wait=MIN(wait,(int)MIN((end-now+999999)/1000000,1000u));
        }
        if (wl_display_prepare_read(h->display)!=0) continue;
        int flushed=wl_display_flush(h->display);
        if (flushed<0 && errno!=EAGAIN) { wl_display_cancel_read(h->display); return 1; }
        struct pollfd fds[]={{.fd=fd,.events=POLLIN|(flushed<0?POLLOUT:0)},
                            {.fd=h->wake_fd,.events=POLLIN}};
        int n=poll(fds,2,wait);
        if (n>0 && (fds[0].revents&POLLIN)) {
            if (wl_display_read_events(h->display)<0) return 1;
        } else wl_display_cancel_read(h->display);
        if (n<0 && errno!=EINTR) return 1;
        if (fds[0].revents&(POLLERR|POLLHUP|POLLNVAL)) return 1;
        if (fds[1].revents&POLLIN) {
            uint64_t count;
            while (read(h->wake_fd,&count,sizeof(count))<0 && errno==EINTR) {}
        }
    }
    return 0;
}

static void destroy(WfHost *h) {
    g_mutex_lock(&h->jobs_lock); h->stopping=true; g_mutex_unlock(&h->jobs_lock);
    if (h->input) wf_input_free(h->input);
    if (h->engine) FlutterEngineShutdown(h->engine);
    if (h->aot) FlutterEngineCollectAOTData(h->aot);
    g_queue_clear_full(&h->jobs,g_free);
    if (h->egl!=EGL_NO_DISPLAY) {
        eglMakeCurrent(h->egl,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
        if (h->resource_surface!=EGL_NO_SURFACE) eglDestroySurface(h->egl,h->resource_surface);
        if (h->render_surface!=EGL_NO_SURFACE) eglDestroySurface(h->egl,h->render_surface);
        if (h->resource_context!=EGL_NO_CONTEXT) eglDestroyContext(h->egl,h->resource_context);
        if (h->render_context!=EGL_NO_CONTEXT) eglDestroyContext(h->egl,h->render_context);
        eglTerminate(h->egl);
    }
    if (h->window) wl_egl_window_destroy(h->window);
    if (h->fractional) wp_fractional_scale_v1_destroy(h->fractional);
    if (h->viewport) wp_viewport_destroy(h->viewport);
    if (h->decoration) zxdg_toplevel_decoration_v1_destroy(h->decoration);
    if (h->toplevel) xdg_toplevel_destroy(h->toplevel);
    if (h->xdg) xdg_surface_destroy(h->xdg);
    if (h->layer_surface) zwlr_layer_surface_v1_destroy(h->layer_surface);
    if (h->surface) wl_surface_destroy(h->surface);
    if (h->fractional_manager) wp_fractional_scale_manager_v1_destroy(h->fractional_manager);
    if (h->viewporter) wp_viewporter_destroy(h->viewporter);
    if (h->presentation) wp_presentation_destroy(h->presentation);
    if (h->layer_shell) wl_proxy_destroy((struct wl_proxy *)h->layer_shell);
    if (h->decoration_manager) zxdg_decoration_manager_v1_destroy(h->decoration_manager);
    if (h->wm) xdg_wm_base_destroy(h->wm);
    for (guint i=0;i<h->outputs->len;i++) {
        Output *o=g_ptr_array_index(h->outputs,i); wl_output_destroy(o->proxy); g_free(o);
    }
    g_ptr_array_free(h->outputs,TRUE);
    if (h->compositor) wl_compositor_destroy(h->compositor);
    if (h->registry) wl_registry_destroy(h->registry);
    if (h->display) wl_display_disconnect(h->display);
    if (h->wake_fd>=0) close(h->wake_fd);
    g_mutex_clear(&h->jobs_lock); g_mutex_clear(&h->surface_lock);
}
int wf_host_run(const WfHostConfig *c) {
    if (!c || !c->assets || !c->icu_data || c->width<0 || c->height<0 ||
        !isfinite(c->scale) || c->scale<0 || c->scale>8) return 2;
    WfHost h={.config=*c,.platform=g_thread_self(),.presentation_clock=(clockid_t)-1,
        .logical_w=c->width?c->width:960,.logical_h=c->height?c->height:540,
        .integer_scale=1,.wake_fd=-1};
    g_mutex_init(&h.jobs_lock); g_mutex_init(&h.surface_lock); g_queue_init(&h.jobs);
    h.outputs=g_ptr_array_new(); h.input=wf_input_new();
    h.wake_fd=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
    struct sigaction sa={.sa_handler=signal_handler},old_int,old_term;
    sigemptyset(&sa.sa_mask); interrupted=0;
    sigaction(SIGINT,&sa,&old_int); sigaction(SIGTERM,&sa,&old_term);
    int rc=1;
    if (h.wake_fd<0) perror("eventfd");
    else if (!init_wayland(&h)) fprintf(stderr,"Wayland initialization failed\n");
    else if (!init_egl(&h)) fprintf(stderr,"EGL initialization failed: 0x%x\n",eglGetError());
    else if (!init_engine(&h)) fprintf(stderr,"Flutter initialization failed\n");
    else {
        fprintf(stderr,"Wayland %s: logical %dx%d, buffer %dx%d, scale %.3f, refresh %.3f Hz\n",
            c->role==WF_LAYER?"layer":"xdg",h.logical_w,h.logical_h,h.pixel_w,h.pixel_h,
            h.scale,h.refresh_mhz/1000.0);
        rc=event_loop(&h);
    }
    destroy(&h);
    sigaction(SIGINT,&old_int,NULL); sigaction(SIGTERM,&old_term,NULL);
    return rc;
}
