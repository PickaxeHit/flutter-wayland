#include "wayland_flutter_host.h"
#include <glib.h>
#include <stdio.h>
#include <string.h>

int main(int argc,char **argv) {
    WfHostConfig c; wf_host_config_init(&c);
    gchar *assets=NULL,*icu=NULL,*aot=NULL,*title=NULL,*app_id=NULL,*layer=NULL,*anchors=NULL;
    gint width=960,height=540,zone=0,refresh=0,lead=6500,duration=0;
    gdouble scale=0;
    gboolean fullscreen=FALSE,no_impeller=FALSE,keyboard=FALSE;
    GOptionEntry opts[]={
        {"assets",0,0,G_OPTION_ARG_FILENAME,&assets,"Flutter assets directory","DIR"},
        {"icu",0,0,G_OPTION_ARG_FILENAME,&icu,"ICU data","FILE"},
        {"aot",0,0,G_OPTION_ARG_FILENAME,&aot,"AOT application library","FILE"},
        {"title",0,0,G_OPTION_ARG_STRING,&title,"Window title","TITLE"},
        {"app-id",0,0,G_OPTION_ARG_STRING,&app_id,"App ID / layer namespace","ID"},
        {"width",0,0,G_OPTION_ARG_INT,&width,"Logical width","N"},
        {"height",0,0,G_OPTION_ARG_INT,&height,"Logical height","N"},
        {"fullscreen",0,0,G_OPTION_ARG_NONE,&fullscreen,"Fullscreen xdg-toplevel",NULL},
        {"layer",0,0,G_OPTION_ARG_STRING,&layer,"Layer-shell role","background|bottom|top|overlay"},
        {"anchors",0,0,G_OPTION_ARG_STRING,&anchors,"Comma-separated layer anchors","LIST"},
        {"exclusive-zone",0,0,G_OPTION_ARG_INT,&zone,"Layer exclusive zone","N"},
        {"exclusive-keyboard",0,0,G_OPTION_ARG_NONE,&keyboard,"Request layer keyboard focus",NULL},
        {"scale",0,0,G_OPTION_ARG_DOUBLE,&scale,"Override device pixel ratio","N"},
        {"refresh-mhz",0,0,G_OPTION_ARG_INT,&refresh,"Override refresh in millihertz","N"},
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
    if (argc!=1 || !assets || !icu || width<0 || height<0 || refresh<0 || lead<0 || duration<0) {
        gchar *help=g_option_context_get_help(parser,TRUE,NULL);
        fputs(help,stderr); g_free(help); return 2;
    }
    c.assets=assets; c.icu_data=icu; c.aot_library=aot;
    if (title) c.title=title;
    if (app_id) c.app_id=app_id;
    c.width=width; c.height=height; c.fullscreen=fullscreen;
    c.exclusive_zone=zone; c.exclusive_keyboard=keyboard;
    c.scale=scale; c.refresh_mhz=refresh; c.lead_us=lead;
    c.duration_ms=duration; c.enable_impeller=!no_impeller;
    if (layer) {
        const char *names[]={"background","bottom","top","overlay"};
        int i;
        for(i=0;i<4;i++) if (!strcmp(layer,names[i])) break;
        if(i==4 || fullscreen) { fputs("Invalid layer or fullscreen combination\n",stderr); return 2; }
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
    g_free(assets);g_free(icu);g_free(aot);g_free(title);g_free(app_id);g_free(layer);g_free(anchors);
    return rc;
}
