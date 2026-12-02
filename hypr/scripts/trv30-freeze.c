/*
 * Tokyo 80s TRV30 — Zero-Latency Screen Freeze Overlay for Slurp
 * Displays pre-captured monitor framebuffers on wlr-layer-shell OVERLAY
 * with pass-through input so hover popups remain frozen while snipping.
 */
#include <gtk/gtk.h>
#include <gtk-layer-shell.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    GdkPixbuf *pixbuf;
    int logical_w;
    int logical_h;
} MonitorFreezeData;

static void handle_sigterm(int sig) {
    (void)sig;
    gtk_main_quit();
}

static gboolean on_draw(GtkWidget *widget, cairo_t *cr, gpointer user_data) {
    (void)widget;
    MonitorFreezeData *data = (MonitorFreezeData *)user_data;
    if (!data || !data->pixbuf) return FALSE;

    int pw = gdk_pixbuf_get_width(data->pixbuf);
    int ph = gdk_pixbuf_get_height(data->pixbuf);
    if (pw <= 0 || ph <= 0) return FALSE;

    double sx = (double)data->logical_w / (double)pw;
    double sy = (double)data->logical_h / (double)ph;

    cairo_save(cr);
    cairo_scale(cr, sx, sy);
    gdk_cairo_set_source_pixbuf(cr, data->pixbuf, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_restore(cr);

    return TRUE;
}

static gboolean signal_ready(gpointer user_data) {
    (void)user_data;
    GdkDisplay *display = gdk_display_get_default();
    if (display) gdk_display_flush(display);
    printf("READY\n");
    fflush(stdout);
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
    gtk_init(&argc, &argv);
    signal(SIGTERM, handle_sigterm);
    signal(SIGINT, handle_sigterm);

    if (argc < 2) {
        fprintf(stderr, "Usage: %s x,y,w,h,image_path ...\n", argv[0]);
        return 1;
    }

    GdkDisplay *display = gdk_display_get_default();
    if (!display) return 1;
    int n_mons = gdk_display_get_n_monitors(display);

    for (int a = 1; a < argc; a++) {
        int mx = 0, my = 0, mw = 0, mh = 0;
        char img_path[4096] = {0};
        if (sscanf(argv[a], "%d,%d,%d,%d,%4095[^\n]", &mx, &my, &mw, &mh, img_path) != 5) {
            continue;
        }

        GError *err = NULL;
        GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(img_path, &err);
        if (!pixbuf) {
            if (err) g_error_free(err);
            continue;
        }

        GdkMonitor *target_mon = NULL;
        for (int i = 0; i < n_mons; i++) {
            GdkMonitor *m = gdk_display_get_monitor(display, i);
            GdkRectangle geom;
            gdk_monitor_get_geometry(m, &geom);
            if (geom.x == mx && geom.y == my) {
                target_mon = m;
                mw = geom.width;
                mh = geom.height;
                break;
            }
        }
        if (!target_mon) {
            g_object_unref(pixbuf);
            continue;
        }

        MonitorFreezeData *mdata = g_new0(MonitorFreezeData, 1);
        mdata->pixbuf = pixbuf;
        mdata->logical_w = mw;
        mdata->logical_h = mh;

        GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_layer_init_for_window(GTK_WINDOW(win));
        gtk_layer_set_monitor(GTK_WINDOW(win), target_mon);
        gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_exclusive_zone(GTK_WINDOW(win), -1);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(win), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
        gtk_layer_set_namespace(GTK_WINDOW(win), "trv30-freeze");

        gtk_widget_set_app_paintable(win, TRUE);
        g_signal_connect(win, "draw", G_CALLBACK(on_draw), mdata);

        gtk_widget_realize(win);
        cairo_region_t *empty = cairo_region_create();
        gdk_window_input_shape_combine_region(gtk_widget_get_window(win), empty, 0, 0);
        cairo_region_destroy(empty);

        gtk_widget_show_all(win);
    }

    g_timeout_add(25, signal_ready, NULL);
    gtk_main();
    return 0;
}
