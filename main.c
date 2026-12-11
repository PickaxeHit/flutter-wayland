#include "wayland_flutter_host.h"
#include <glib.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>

int main(int argc,char **argv) {
    setlocale(LC_ALL, "");
    WfHostConfig c; wf_host_config_init(&c);
    gchar *assets=NULL,*icu=NULL,*aot=NULL,*title=NULL,*app_id=NULL,*layer=NULL,*anchors=NULL,*decoration=NULL;
    gchar *bundle=NULL,*entrypoint=NULL,**dart_argv=NULL;
    gchar *renderer=NULL,**window_titles=NULL;
    gint width=960,height=540,zone=0,refresh=0,lead=6500,duration=0;
    gint msaa=4, swap_interval=1, resize_hz=60;
    gdouble scale=0;
    gboolean fullscreen=FALSE,no_impeller=FALSE,keyboard=FALSE,trace_frames=FALSE;
    GOptionEntry opts[]={
        {"bundle",0,0,G_OPTION_ARG_FILENAME,&bundle,"Flutter Linux bundle directory","DIR"},
        {"assets",0,0,G_OPTION_ARG_FILENAME,&assets,"Flutter assets directory","DIR"},
        {"icu",0,0,G_OPTION_ARG_FILENAME,&icu,"ICU data","FILE"},
        {"aot",0,0,G_OPTION_ARG_FILENAME,&aot,"AOT application library","FILE"},
        {"entrypoint",0,0,G_OPTION_ARG_STRING,&entrypoint,"Dart entrypoint (defaults to main)","NAME"},
        {"dart-arg",0,0,G_OPTION_ARG_STRING_ARRAY,&dart_argv,"Argument passed to Dart (repeatable)","VALUE"},
        {"renderer",0,0,G_OPTION_ARG_STRING,&renderer,"Rendering backend","opengl|vulkan|vulkan-impeller"},
        {"window",0,0,G_OPTION_ARG_STRING_ARRAY,&window_titles,"Open an extra startup window (repeatable)","TITLE"},
        {"title",0,0,G_OPTION_ARG_STRING,&title,"Window title","TITLE"},
        {"app-id",0,0,G_OPTION_ARG_STRING,&app_id,"App ID / layer namespace","ID"},
        {"width",0,0,G_OPTION_ARG_INT,&width,"Logical width","N"},
        {"height",0,0,G_OPTION_ARG_INT,&height,"Logical height","N"},
        {"decoration",0,0,G_OPTION_ARG_STRING,&decoration,"XDG decoration preference","auto|server|none"},
        {"fullscreen",0,0,G_OPTION_ARG_NONE,&fullscreen,"Fullscreen xdg-toplevel",NULL},
        {"layer",0,0,G_OPTION_ARG_STRING,&layer,"Layer-shell role","background|bottom|top|overlay"},
        {"anchors",0,0,G_OPTION_ARG_STRING,&anchors,"Comma-separated layer anchors","LIST"},
        {"exclusive-zone",0,0,G_OPTION_ARG_INT,&zone,"Layer exclusive zone","N"},
        {"exclusive-keyboard",0,0,G_OPTION_ARG_NONE,&keyboard,"Request layer keyboard focus",NULL},
        {"scale",0,0,G_OPTION_ARG_DOUBLE,&scale,"Override device pixel ratio","N"},
        {"refresh-mhz",0,0,G_OPTION_ARG_INT,&refresh,"Override refresh in millihertz","N"},
        {"resize-hz",0,0,G_OPTION_ARG_INT,&resize_hz,"Maximum XDG resize updates per second (0 uncapped)","N"},
        {"swap-interval",0,0,G_OPTION_ARG_INT,&swap_interval,"EGL swap interval (0 or 1)","N"},
        {"trace-frames",0,0,G_OPTION_ARG_NONE,&trace_frames,"Log slow swaps and resize lock waits",NULL},
        {"msaa",0,0,G_OPTION_ARG_INT,&msaa,"OpenGL Impeller MSAA samples (0, 2, 4, 8)","N"},
        {"lead-us",0,0,G_OPTION_ARG_INT,&lead,"Vsync render lead in microseconds","N"},
        {"duration-ms",0,0,G_OPTION_ARG_INT,&duration,"Exit after a smoke-test interval","N"},
        {"no-impeller",0,0,G_OPTION_ARG_NONE,&no_impeller,"Use Skia instead of Impeller",NULL},
        {NULL}
    };
    GOptionContext *parser=g_option_context_new("- native Wayland Flutter embedder");
    g_option_context_add_main_entries(parser,opts,NULL);
    GError *error=NULL;
    if (!g_option_context_parse(parser,&argc,&argv,&error)) {
        fprintf(stderr,"%s\n",error->message); g_error_free(error); return 2;
    }
    if (bundle) {
        if (!assets) assets=g_build_filename(bundle,"data","flutter_assets",NULL);
        if (!icu) icu=g_build_filename(bundle,"data","icudtl.dat",NULL);
        if (!aot) {
            gchar *library=g_build_filename(bundle,"lib","libapp.so",NULL);
            if (g_file_test(library,G_FILE_TEST_IS_REGULAR)) aot=library;
            else g_free(library);
        }
    }
    if (argc!=1 || !assets || !icu || width<0 || height<0 || refresh<0 || lead<0 || duration<0) {
        gchar *help=g_option_context_get_help(parser,TRUE,NULL);
        fputs(help,stderr); g_free(help); return 2;
    }
    if (!g_file_test(assets,G_FILE_TEST_IS_DIR) || !g_file_test(icu,G_FILE_TEST_IS_REGULAR) ||
        (aot && !g_file_test(aot,G_FILE_TEST_IS_REGULAR))) {
        fprintf(stderr,"Invalid Flutter bundle paths (assets: %s, ICU: %s, AOT: %s)\n",
            assets,icu,aot?aot:"none");
        return 2;
    }
    c.assets=assets; c.icu_data=icu; c.aot_library=aot;
    c.entrypoint=entrypoint;
    c.dart_argc=dart_argv?g_strv_length(dart_argv):0;
    c.dart_argv=(const char *const *)dart_argv;
    c.window_titles=(const char *const *)window_titles;
    if (renderer) {
        if (!strcmp(renderer,"vulkan")) c.renderer=WF_RENDERER_VULKAN;
        else if (!strcmp(renderer,"vulkan-impeller")) c.renderer=WF_RENDERER_VULKAN_IMPELLER;
        else if (strcmp(renderer,"opengl")) { fputs("Invalid rendering backend\n",stderr); return 2; }
    }
    if (title) c.title=title;
    if (app_id) c.app_id=app_id;
    c.width=width; c.height=height; c.fullscreen=fullscreen;
    c.exclusive_zone=zone; c.exclusive_keyboard=keyboard;
    c.scale=scale; c.refresh_mhz=refresh; c.lead_us=lead;
    if (msaa!=0 && msaa!=2 && msaa!=4 && msaa!=8) { fputs("Invalid MSAA sample count\n",stderr); return 2; }
    if (swap_interval<0 || swap_interval>1) { fputs("Invalid swap interval\n",stderr); return 2; }
    if (resize_hz<0 || resize_hz>1000) { fputs("Invalid resize rate\n",stderr); return 2; }
    c.resize_hz=resize_hz;
    c.swap_interval=swap_interval; c.trace_frames=trace_frames;
    c.msaa_samples=msaa;
    c.duration_ms=duration; c.enable_impeller=!no_impeller;
    if (decoration) {
        if (!strcmp(decoration,"auto")) c.decoration=WF_DECORATION_AUTO;
        else if (!strcmp(decoration,"server")) c.decoration=WF_DECORATION_SERVER;
        else if (!strcmp(decoration,"none")) c.decoration=WF_DECORATION_NONE;
        else { fputs("Invalid decoration mode\n",stderr); return 2; }
    }
    if (layer) {
        const char *names[]={"background","bottom","top","overlay"};
        int i;
        for(i=0;i<4;i++) if (!strcmp(layer,names[i])) break;
        if(i==4 || fullscreen) { fputs("Invalid layer or fullscreen combination\n",stderr); return 2; }
        if (c.decoration==WF_DECORATION_SERVER) { fputs("Layer surfaces cannot have server decorations\n",stderr); return 2; }
        c.role=WF_LAYER; c.layer=i;
        if(anchors) {
            gchar **parts=g_strsplit(anchors,",",-1);
            for(gchar **p=parts;*p;p++) {
                if(!strcmp(*p,"top")) c.anchors|=WF_ANCHOR_TOP;
                else if(!strcmp(*p,"bottom")) c.anchors|=WF_ANCHOR_BOTTOM;
                else if(!strcmp(*p,"left")) c.anchors|=WF_ANCHOR_LEFT;
                else if(!strcmp(*p,"right")) c.anchors|=WF_ANCHOR_RIGHT;
                else { fprintf(stderr,"Unknown anchor: %s\n",*p); return 2; }
            }
            g_strfreev(parts);
        }
        if ((!width && (c.anchors&(WF_ANCHOR_LEFT|WF_ANCHOR_RIGHT))!=(WF_ANCHOR_LEFT|WF_ANCHOR_RIGHT)) ||
            (!height && (c.anchors&(WF_ANCHOR_TOP|WF_ANCHOR_BOTTOM))!=(WF_ANCHOR_TOP|WF_ANCHOR_BOTTOM))) {
            fputs("Zero layer dimension requires opposite anchors\n",stderr); return 2;
        }
    }
    int rc=wf_host_run(&c);
    g_option_context_free(parser);
    g_free(assets);g_free(icu);g_free(aot);g_free(title);g_free(app_id);g_free(layer);g_free(anchors);g_free(decoration);
    g_free(bundle);g_free(entrypoint);g_strfreev(dart_argv);
    g_free(renderer);g_strfreev(window_titles);
    return rc;
}
