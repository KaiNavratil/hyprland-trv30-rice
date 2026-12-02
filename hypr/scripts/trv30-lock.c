/*
 * Tokyo 80s TRV30 — Failsafe Wayland Backup Lockscreen
 * Pure wl_shm + ext-session-lock-v1 + Cairo/Pango + libpam (Zero OpenGL/GPU deps).
 * Automatically engages if hyprlock crashes or fails to hold the session lock.
 */
#define _GNU_SOURCE
#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "ext-session-lock-v1-client-protocol.h"

#define MAX_OUTPUTS 16
#define MAX_PASS_LEN 256

typedef struct {
    uint32_t name;
    struct wl_output *wl_out;
    struct wl_surface *surface;
    struct ext_session_lock_surface_v1 *lock_surface;
    uint32_t width;
    uint32_t height;
    bool configured;
    bool active;
} OutputSurface;

typedef struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_keyboard *keyboard;
    struct ext_session_lock_manager_v1 *lock_mgr;
    struct ext_session_lock_v1 *lock;

    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;

    OutputSurface outputs[MAX_OUTPUTS];
    int n_outputs;

    char password[MAX_PASS_LEN];
    size_t pass_len;
    bool caps_lock;
    bool verifying;
    bool auth_failed;
    bool is_locked;
    bool running;
    int exit_code;
} LockState;

typedef struct {
    void *data;
    size_t size;
} ShmBuffer;

static LockState G = {0};

static void buffer_release(void *data, struct wl_buffer *wl_buffer) {
    ShmBuffer *buf = (ShmBuffer *)data;
    wl_buffer_destroy(wl_buffer);
    if (buf) {
        if (buf->data && buf->data != MAP_FAILED) {
            munmap(buf->data, buf->size);
        }
        free(buf);
    }
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static int pam_conv_func(int num_msg, const struct pam_message **msg,
                         struct pam_response **resp, void *appdata_ptr) {
    const char *pass = (const char *)appdata_ptr;
    if (num_msg <= 0 || num_msg > PAM_MAX_NUM_MSG) return PAM_CONV_ERR;

    struct pam_response *replies = calloc((size_t)num_msg, sizeof(struct pam_response));
    if (!replies) return PAM_BUF_ERR;

    for (int i = 0; i < num_msg; i++) {
        if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF ||
            msg[i]->msg_style == PAM_PROMPT_ECHO_ON) {
            replies[i].resp = strdup(pass ? pass : "");
        } else {
            replies[i].resp = NULL;
        }
        replies[i].resp_retcode = 0;
    }

    *resp = replies;
    return PAM_SUCCESS;
}

static bool verify_pam_password(const char *pass) {
    struct passwd *pw = getpwuid(getuid());
    if (!pw || !pw->pw_name) return false;

    const char *services[] = {"hyprlock", "login", NULL};
    for (int i = 0; services[i] != NULL; i++) {
        pam_handle_t *pamh = NULL;
        struct pam_conv conv = {
            .conv = pam_conv_func,
            .appdata_ptr = (void *)pass,
        };
        int ret = pam_start(services[i], pw->pw_name, &conv, &pamh);
        if (ret != PAM_SUCCESS) {
            if (pamh) pam_end(pamh, ret);
            continue;
        }
        ret = pam_authenticate(pamh, 0);
        if (ret == PAM_SUCCESS) {
            pam_acct_mgmt(pamh, 0);
            pam_end(pamh, ret);
            return true;
        }
        pam_end(pamh, ret);
        if (ret == PAM_AUTH_ERR || ret == PAM_MAXTRIES) {
            return false;
        }
    }
    return false;
}

static void draw_centered_text(cairo_t *cr, PangoLayout *layout, const char *font_desc,
                               const char *markup, double cx, double cy,
                               double r, double g, double b, double a) {
    PangoFontDescription *desc = pango_font_description_from_string(font_desc);
    pango_layout_set_font_description(layout, desc);
    pango_font_description_free(desc);

    pango_layout_set_markup(layout, markup, -1);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);

    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.85);
    cairo_move_to(cr, cx - tw / 2.0 + 2.0, cy - th / 2.0 + 2.0);
    pango_cairo_show_layout(cr, layout);

    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_move_to(cr, cx - tw / 2.0, cy - th / 2.0);
    pango_cairo_show_layout(cr, layout);
}

static void render_output(OutputSurface *out) {
    if (!out->active || !out->configured || out->width == 0 || out->height == 0 || !G.shm) return;

    uint32_t w = out->width;
    uint32_t h = out->height;
    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, (int)w);
    size_t size = (size_t)stride * (size_t)h;

    int fd = memfd_create("trv30-lock-shm", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return;
    }

    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(G.shm, fd, (int32_t)size);
    struct wl_buffer *wl_buf = wl_shm_pool_create_buffer(pool, 0, (int32_t)w, (int32_t)h,
                                                         stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    ShmBuffer *sbuf = calloc(1, sizeof(ShmBuffer));
    if (sbuf) {
        sbuf->data = data;
        sbuf->size = size;
        wl_buffer_add_listener(wl_buf, &buffer_listener, sbuf);
    }

    cairo_surface_t *cs = cairo_image_surface_create_for_data((unsigned char *)data,
                                                              CAIRO_FORMAT_ARGB32,
                                                              (int)w, (int)h, stride);
    cairo_t *cr = cairo_create(cs);

    /* Deep CRT black background */
    cairo_set_source_rgb(cr, 0.039, 0.031, 0.031);
    cairo_paint(cr);

    /* Subtle CRT horizontal scanlines */
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.35);
    for (uint32_t y = 0; y < h; y += 4) {
        cairo_rectangle(cr, 0, y, w, 1);
    }
    cairo_fill(cr);

    /* Crisp amber CRT border frame */
    cairo_set_source_rgba(cr, 0.949, 0.647, 0.200, 0.45);
    cairo_set_line_width(cr, 2.0);
    cairo_rectangle(cr, 18.0, 18.0, (double)w - 36.0, (double)h - 36.0);
    cairo_stroke(cr);

    PangoLayout *layout = pango_cairo_create_layout(cr);

    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    char time_buf[64] = {0};
    char date_buf[64] = {0};
    if (tm_info) {
        strftime(time_buf, sizeof(time_buf), "%I:%M:%S %p", tm_info);
        strftime(date_buf, sizeof(date_buf), "%Y-%m-%d (%a)", tm_info);
    }

    double cx = (double)w / 2.0;
    double cy = (double)h / 2.0;

    draw_centered_text(cr, layout, "VCR OSD Mono 52", time_buf, cx, cy - 130.0, 0.949, 0.647, 0.200, 1.0);
    draw_centered_text(cr, layout, "VCR OSD Mono 16", date_buf, cx, cy - 68.0, 0.949, 0.647, 0.200, 0.85);
    draw_centered_text(cr, layout, "VCR OSD Mono 20", "❚❚ BACKUP LOCK ENGAGED", cx, cy - 15.0, 0.949, 0.647, 0.200, 1.0);

    /* Password input box */
    double box_w = 320.0;
    double box_h = 46.0;
    double bx = cx - box_w / 2.0;
    double by = cy + 35.0;

    cairo_set_source_rgba(cr, 0.039, 0.031, 0.031, 0.95);
    cairo_rectangle(cr, bx, by, box_w, box_h);
    cairo_fill(cr);

    if (G.auth_failed) {
        cairo_set_source_rgba(cr, 0.85, 0.26, 0.26, 1.0);
    } else {
        cairo_set_source_rgba(cr, 0.949, 0.647, 0.200, 1.0);
    }
    cairo_set_line_width(cr, 2.0);
    cairo_rectangle(cr, bx, by, box_w, box_h);
    cairo_stroke(cr);

    char display_buf[512] = {0};
    if (G.verifying) {
        snprintf(display_buf, sizeof(display_buf), "VERIFYING...");
    } else if (G.pass_len > 0) {
        size_t dots = G.pass_len > 28 ? 28 : G.pass_len;
        size_t pos = 0;
        for (size_t i = 0; i < dots && pos + 4 < sizeof(display_buf); i++) {
            display_buf[pos++] = (char)0xE2;
            display_buf[pos++] = (char)0x80;
            display_buf[pos++] = (char)0xA2; /* '•' */
            if (i + 1 < dots) display_buf[pos++] = ' ';
        }
        display_buf[pos] = '\0';
    } else if (G.auth_failed) {
        snprintf(display_buf, sizeof(display_buf), "INCORRECT PASSWORD");
    } else {
        snprintf(display_buf, sizeof(display_buf), "ENTER PASSWORD");
    }

    if (G.auth_failed && G.pass_len == 0) {
        draw_centered_text(cr, layout, "VCR OSD Mono 14", display_buf, cx, by + box_h / 2.0, 0.90, 0.30, 0.30, 1.0);
    } else {
        draw_centered_text(cr, layout, "VCR OSD Mono 14", display_buf, cx, by + box_h / 2.0, 0.949, 0.647, 0.200, 1.0);
    }

    if (G.caps_lock) {
        draw_centered_text(cr, layout, "VCR OSD Mono 12", "[ CAPS LOCK ON ]", cx, by + box_h + 24.0, 0.949, 0.647, 0.200, 0.9);
    }

    draw_centered_text(cr, layout, "VCR OSD Mono 12", "SONY DCR-TRV30  FAILSAFE SESSION LOCK",
                       240.0, (double)h - 46.0, 0.949, 0.647, 0.200, 0.75);

    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_destroy(cs);

    wl_surface_attach(out->surface, wl_buf, 0, 0);
    wl_surface_damage_buffer(out->surface, 0, 0, (int32_t)w, (int32_t)h);
    wl_surface_commit(out->surface);
}

static void render_all(void) {
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (G.outputs[i].active && G.outputs[i].configured) {
            render_output(&G.outputs[i]);
        }
    }
    wl_display_flush(G.display);
}

static void lock_surface_configure(void *data, struct ext_session_lock_surface_v1 *surf,
                                   uint32_t serial, uint32_t width, uint32_t height) {
    OutputSurface *out = (OutputSurface *)data;
    out->width = width;
    out->height = height;
    out->configured = true;
    ext_session_lock_surface_v1_ack_configure(surf, serial);
    render_output(out);
    wl_display_flush(G.display);
}

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = {
    .configure = lock_surface_configure,
};

static void create_output_lock_surface(OutputSurface *out) {
    if (!G.compositor || !G.lock || !out->active || !out->wl_out || out->surface) return;
    out->surface = wl_compositor_create_surface(G.compositor);
    out->lock_surface = ext_session_lock_v1_get_lock_surface(G.lock, out->surface, out->wl_out);
    ext_session_lock_surface_v1_add_listener(out->lock_surface, &lock_surface_listener, out);
}

static void session_lock_locked(void *data, struct ext_session_lock_v1 *lock) {
    (void)data; (void)lock;
    G.is_locked = true;
}

static void session_lock_finished(void *data, struct ext_session_lock_v1 *lock) {
    (void)data; (void)lock;
    if (G.running) {
        G.running = false;
        G.exit_code = 2;
    }
}

static const struct ext_session_lock_v1_listener session_lock_listener = {
    .locked = session_lock_locked,
    .finished = session_lock_finished,
};

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd, uint32_t size) {
    (void)data; (void)kb;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    char *map_str = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map_str == MAP_FAILED) {
        close(fd);
        return;
    }
    if (G.xkb_state) xkb_state_unref(G.xkb_state);
    if (G.xkb_keymap) xkb_keymap_unref(G.xkb_keymap);
    G.xkb_keymap = xkb_keymap_new_from_string(G.xkb_ctx, map_str,
                                             XKB_KEYMAP_FORMAT_TEXT_V1,
                                             XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map_str, size);
    close(fd);
    if (G.xkb_keymap) {
        G.xkb_state = xkb_state_new(G.xkb_keymap);
    }
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                   uint32_t time_ms, uint32_t key, uint32_t state) {
    (void)data; (void)kb; (void)serial; (void)time_ms;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !G.xkb_state) return;

    uint32_t keycode = key + 8;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(G.xkb_state, keycode);
    bool ctrl = xkb_state_mod_name_is_active(G.xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;

    G.caps_lock = xkb_state_mod_name_is_active(G.xkb_state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_EFFECTIVE) > 0;

    if (sym == XKB_KEY_Escape || (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U))) {
        explicit_bzero(G.password, sizeof(G.password));
        G.pass_len = 0;
        G.auth_failed = false;
        render_all();
        return;
    }

    if (sym == XKB_KEY_BackSpace) {
        if (ctrl) {
            explicit_bzero(G.password, sizeof(G.password));
            G.pass_len = 0;
        } else if (G.pass_len > 0) {
            while (G.pass_len > 0 && ((unsigned char)G.password[G.pass_len - 1] & 0xC0) == 0x80) {
                G.password[--G.pass_len] = '\0';
            }
            if (G.pass_len > 0) {
                G.password[--G.pass_len] = '\0';
            }
        }
        G.auth_failed = false;
        render_all();
        return;
    }

    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        if (G.pass_len == 0) return;
        G.verifying = true;
        render_all();

        bool ok = verify_pam_password(G.password);
        explicit_bzero(G.password, sizeof(G.password));
        G.pass_len = 0;
        G.verifying = false;

        if (ok) {
            if (G.lock) {
                ext_session_lock_v1_unlock_and_destroy(G.lock);
                G.lock = NULL;
            }
            wl_display_roundtrip(G.display);
            G.exit_code = 0;
            G.running = false;
        } else {
            G.auth_failed = true;
            render_all();
        }
        return;
    }

    char utf8[32] = {0};
    int len = xkb_state_key_get_utf8(G.xkb_state, keycode, utf8, sizeof(utf8));
    if (len > 0 && !ctrl) {
        unsigned char c0 = (unsigned char)utf8[0];
        if (c0 >= 0x20 && c0 != 0x7f && G.pass_len + (size_t)len < MAX_PASS_LEN) {
            memcpy(G.password + G.pass_len, utf8, (size_t)len);
            G.pass_len += (size_t)len;
            G.password[G.pass_len] = '\0';
            G.auth_failed = false;
            render_all();
        }
    }
}

static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t mods_depressed, uint32_t mods_latched,
                         uint32_t mods_locked, uint32_t group) {
    (void)data; (void)kb; (void)serial;
    if (G.xkb_state) {
        xkb_state_update_mask(G.xkb_state, mods_depressed, mods_latched, mods_locked, 0, 0, group);
        bool caps = xkb_state_mod_name_is_active(G.xkb_state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_EFFECTIVE) > 0;
        if (caps != G.caps_lock) {
            G.caps_lock = caps;
            render_all();
        }
    }
}

static void kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener kb_listener = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_modifiers,
    .repeat_info = kb_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !G.keyboard) {
        G.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(G.keyboard, &kb_listener, NULL);
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *interface, uint32_t version) {
    (void)data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        G.compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        G.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        G.seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
        wl_seat_add_listener(G.seat, &seat_listener, NULL);
    } else if (strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0) {
        G.lock_mgr = wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            if (!G.outputs[i].active) {
                G.outputs[i].active = true;
                G.outputs[i].name = name;
                G.outputs[i].wl_out = wl_registry_bind(reg, name, &wl_output_interface, 1);
                if (G.lock) {
                    create_output_lock_surface(&G.outputs[i]);
                }
                break;
            }
        }
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (G.outputs[i].active && G.outputs[i].name == name) {
            if (G.outputs[i].lock_surface) {
                ext_session_lock_surface_v1_destroy(G.outputs[i].lock_surface);
                G.outputs[i].lock_surface = NULL;
            }
            if (G.outputs[i].surface) {
                wl_surface_destroy(G.outputs[i].surface);
                G.outputs[i].surface = NULL;
            }
            if (G.outputs[i].wl_out) {
                wl_output_destroy(G.outputs[i].wl_out);
                G.outputs[i].wl_out = NULL;
            }
            G.outputs[i].active = false;
            G.outputs[i].configured = false;
            break;
        }
    }
}

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--test-pam") == 0) {
        bool ok = verify_pam_password("__invalid_probe_pw__");
        printf("PAM check functional (rejected dummy password: %s)\n", ok ? "NO" : "YES");
        return 0;
    }

    signal(SIGPIPE, SIG_IGN);

    G.running = true;
    G.exit_code = 1;
    G.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!G.xkb_ctx) return 1;

    G.display = wl_display_connect(NULL);
    if (!G.display) return 1;

    G.registry = wl_display_get_registry(G.display);
    wl_registry_add_listener(G.registry, &reg_listener, NULL);
    wl_display_roundtrip(G.display);

    if (!G.compositor || !G.shm || !G.lock_mgr) {
        fprintf(stderr, "Missing required Wayland globals (ext_session_lock_manager_v1)\n");
        return 1;
    }

    G.lock = ext_session_lock_manager_v1_lock(G.lock_mgr);
    ext_session_lock_v1_add_listener(G.lock, &session_lock_listener, NULL);

    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (G.outputs[i].active) {
            create_output_lock_surface(&G.outputs[i]);
        }
    }
    wl_display_flush(G.display);

    int wl_fd = wl_display_get_fd(G.display);
    time_t last_draw_sec = 0;

    while (G.running) {
        while (wl_display_prepare_read(G.display) != 0) {
            if (wl_display_dispatch_pending(G.display) < 0) {
                G.running = false;
                break;
            }
        }
        if (!G.running) {
            wl_display_cancel_read(G.display);
            break;
        }
        wl_display_flush(G.display);

        struct pollfd pfd = { .fd = wl_fd, .events = POLLIN };
        int ret = poll(&pfd, 1, 500);
        if (ret > 0) {
            if (wl_display_read_events(G.display) < 0) {
                G.running = false;
                break;
            }
            if (wl_display_dispatch_pending(G.display) < 0) {
                G.running = false;
                break;
            }
        } else {
            wl_display_cancel_read(G.display);
            if (ret < 0 && errno != EINTR) {
                G.running = false;
                break;
            }
        }

        time_t now = time(NULL);
        if (now != last_draw_sec && G.running && G.is_locked) {
            last_draw_sec = now;
            render_all();
        }
    }

    explicit_bzero(G.password, sizeof(G.password));
    if (G.xkb_state) xkb_state_unref(G.xkb_state);
    if (G.xkb_keymap) xkb_keymap_unref(G.xkb_keymap);
    if (G.xkb_ctx) xkb_context_unref(G.xkb_ctx);
    if (G.display) wl_display_disconnect(G.display);
    return G.exit_code;
}
