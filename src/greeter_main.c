#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <poll.h>
#include <pwd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <linux/input-event-codes.h>
#include <utmp.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <cairo/cairo.h>
#include <fontconfig/fontconfig.h>
#include <glib.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <pango/pangocairo.h>
#include <libintl.h>
#include <locale.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "loginui.h"
#include <sinty-system/v1.h>

#define _(text) gettext(text)
#define N_(text) (text)

/* ── model ──────────────────────────────────────────────────────────────── */

struct g_user {
    char username[256];
    char realname[256];
    cairo_surface_t *avatar;
    cairo_surface_t *bg;
};
static struct g_user users[32];
static int n_users = 0, sel_user = 0;

struct g_session {
    char name[128];
    char exec[1024];
};
static struct g_session sessions[32];
static int n_sessions = 0, sel_session = 0;

static char current_user[256] = "";
static cairo_surface_t *os_logo = NULL;

static char password[1024];
static size_t password_len = 0;
static char pending_password[1024];
static char status_text[256] = "";
static const char *gpu_text = NULL;
static const char *channel_label = NULL;
static bool auth_is_pin = false; /* SintyOS: the credential is a PIN, not a Unix password */
static bool auth_has_tpm = true;
static bool recovery_mode = false; /* --recovery: forgotten-PIN escape hatch, launched as root by sinty-greetd-launch */
static int recovery_step = 0;      /* 0 = enter recovery code, 1 = enter new PIN */
static char recovery_code[256] = "";
static bool status_error = false;
static bool awaiting_auth = false;
static bool auth_prompt_waiting = false;
static bool auth_restart_pending = false;
static int requests_in_flight = 0;
static int replies_until_cancel_ack = 0;

static int greetd_fd = -1;
static bool preview = false;
static bool running = true;
static bool handoff = false;
static double handoff_t0 = 0.0;
static double handoff_s = 0.0;
static double handoff_progress = 0.0;
static bool applying_update = false;
static double applying_t0 = 0.0;
static double applied_at = 0.0;
static cairo_surface_t *brand_logo = NULL;
static int32_t render_scale = 1;

struct rect { double x, y, w, h; bool valid; };
static struct rect user_hit[32];
static struct rect session_hit;
static struct rect power_hit;
static struct rect power_item[3];
static bool power_open = false;
static double ptr_x, ptr_y;
static LoginUiAccess access_options;
static struct rect access_hit;
enum focus { FOCUS_FIELD, FOCUS_USERS, FOCUS_SESSION, FOCUS_ACCESS, FOCUS_POWER, FOCUS_COUNT };
static enum focus focus = FOCUS_FIELD;
static int power_focus = -1;
static char said_status[128];
static LoginUiKeypad keypad;
static int keypad_default = -1;
static bool keypad_shown = false;
static bool keypad_docked = false;
static LoginUiGesture gesture;
static int surface_h = 0;

/* ── wayland globals ────────────────────────────────────────────────────── */

struct g_output {
    struct wl_output *wl_output;
    uint32_t name;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    uint32_t width, height;
    int32_t scale;
    bool configured;
    struct wl_callback *frame_cb;
    struct wl_surface *handoff_surface;
    struct zwlr_layer_surface_v1 *handoff_layer;
    bool handoff_presented;
    struct loginui_buffer *pool[2];
    struct g_output *next;
};

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static struct wl_pointer *pointer;
static struct wl_touch *touch;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct xdg_wm_base *wm_base;
static struct g_output *outputs;

static struct wl_surface *pv_surface;
static struct xdg_surface *pv_xsurf;
static struct xdg_toplevel *pv_top;
static int pv_w = 1000, pv_h = 640;
static bool pv_configured = false;
static struct loginui_buffer *pv_pool[2];

static struct xkb_context *xkb_context;
static struct xkb_keymap *xkb_keymap;
static struct xkb_state *xkb_state;

static void render_all(void);
static bool sinty_guest(void);
static void remember_login(void);
static void begin_authentication(void);
static void restart_authentication(void);
static const char *key_text(void);
static void keyd_attach(const char *username);
static char key_pin[1024];
#define BADGE_USER "sinty-badge"
static char badge_ticket[128];
static bool badge_session = false;
static bool badge_opening = false;
static bool key_foreign(void);
static void badge_open(const char *pin);
static void badge_end(void);

/* ── chrome + render ────────────────────────────────────────────────────── */

#define PANEL_RADIUS 16

static const char *auth_label(void) {
    if (recovery_mode)
        return recovery_step == 0 ? _("Recovery code") : (auth_has_tpm ? _("New PIN") : _("New passphrase"));
    return auth_is_pin ? (auth_has_tpm ? _("PIN") : _("Passphrase")) : _("Password");
}

static const char *wrong_secret(void) {
    if (!auth_is_pin) return _("Incorrect password");
    return auth_has_tpm ? _("Incorrect PIN") : _("Incorrect passphrase");
}

static const char *power_labels[3] = { N_("Sleep"), N_("Restart"), N_("Shut Down") };

static void draw_power_glyph(cairo_t *cr, double cx, double cy, double r) {
    loginui_set_color(cr, loginui_style()->text);
    cairo_set_line_width(cr, 2);
    cairo_arc(cr, cx, cy, r * 0.42, -60 * (3.14159265 / 180.0), 240 * (3.14159265 / 180.0));
    cairo_stroke(cr);
    cairo_move_to(cr, cx, cy - r * 0.55);
    cairo_line_to(cr, cx, cy - r * 0.05);
    cairo_stroke(cr);
}

/* The desktop session writes the reason it crash-looped to this unencrypted
 * tmpfs file (singularity-desktop-session). On real hardware where the crash
 * can only be seen on-device and no log can be extracted, show it here so the
 * user can photograph it. */
/* Diagnostic sources, in priority order. crypto-error.txt is written at sysinit
 * (device-key/PIN unseal failure, the TPM RC) so it is visible on the greeter
 * even when the user can never log in; last-crash.txt is the post-login desktop
 * crash. Both are unencrypted tmpfs, readable by the greeter. */
static const struct { const char *label; const char *path; } crash_srcs[] = {
    { "CRYPTO (TPM device-key / PIN unseal):", "/run/atom/crypto-error.txt" },
    { "DESKTOP:", "/run/singularity/last-crash.txt" },
};
static char crash_buf[8192];
static char *crash_lines[128];
static int crash_nlines;

static bool load_crash_text(void) {
    crash_buf[0] = 0;
    crash_nlines = 0;
    size_t off = 0;
    for (unsigned s = 0; s < sizeof crash_srcs / sizeof crash_srcs[0]; s++) {
        FILE *f = fopen(crash_srcs[s].path, "r");
        if (!f) continue;
        char tmp[4096];
        size_t n = fread(tmp, 1, sizeof tmp - 1, f);
        fclose(f);
        tmp[n] = 0;
        if (n == 0) continue;
        int w = snprintf(crash_buf + off, sizeof crash_buf - off,
                         "%s\n%s%s", crash_srcs[s].label, tmp,
                         (n && tmp[n - 1] == '\n') ? "" : "\n");
        if (w > 0) off += (size_t)w;
        if (off >= sizeof crash_buf - 1) break;
    }
    crash_buf[sizeof crash_buf - 1] = 0;
    if (off == 0) return false;
    for (char *p = crash_buf; *p && crash_nlines < 128; ) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        crash_lines[crash_nlines++] = p;
        if (!nl) break;
        p = nl + 1;
    }
    return crash_nlines > 0;
}

/* The crash panel is a diagnostic surface, not something an end user should see.
 * It is shown only when explicitly enabled: the "sinty.crashpanel" kernel cmdline
 * token (a boot-menu "diagnostics" entry, i.e. the boot shortcut) or a dev image
 * (/etc/atom/dev.enabled). Evaluated once. */
static int crash_panel_gate = -1;
static bool crash_panel_enabled(void) {
    if (crash_panel_gate >= 0) return crash_panel_gate == 1;
    crash_panel_gate = 0;
    if (access("/etc/atom/dev.enabled", F_OK) == 0) { crash_panel_gate = 1; return true; }
    FILE *f = fopen("/proc/cmdline", "r");
    if (f) {
        char cmd[1024];
        size_t n = fread(cmd, 1, sizeof cmd - 1, f);
        fclose(f);
        cmd[n] = 0;
        if (strstr(cmd, "sinty.crashpanel")) crash_panel_gate = 1;
    }
    return crash_panel_gate == 1;
}

static void draw_crash_panel(cairo_t *cr, int w, int h) {
    if (!crash_panel_enabled()) return;
    if (!load_crash_text()) return;
    double lh0 = 18;
    int maxshow = (int)((h * 0.58) / lh0);   /* fit as many lines as the panel allows */
    if (maxshow < 8) maxshow = 8;
    if (maxshow > 120) maxshow = 120;
    int start = (crash_nlines > maxshow) ? crash_nlines - maxshow : 0;
    int shown = crash_nlines - start;
    double lh = 18, pad = 14;
    double ph = (shown + 1) * lh + pad * 2 + 8;
    double pw = w * 0.86, px = (w - pw) / 2.0, py = h - ph - (loginui_compact(w, h) ? 102 : 72);
    if (py < 8) py = 8;
    const char *title = _("Desktop error - photograph this screen"), *title_font = "Sans Bold 13";
    int tw = 0, th = 0;
    loginui_text_size(cr, title_font, title, &tw, &th);
    if (tw > pw - 2 * pad) title_font = "Sans Bold 11";
    const LoginUiStyle *style = loginui_style();
    loginui_surface(cr, px, py, pw, ph, PANEL_RADIUS);
    cairo_save(cr);
    cairo_rectangle(cr, px + pad, py, pw - 2 * pad, ph);
    cairo_clip(cr);
    loginui_text(cr, title_font, title,
                 px + pad, py + pad, 0, style->error.r, style->error.g, style->error.b);
    double ty = py + pad + lh + 6;
    for (int i = start; i < crash_nlines; i++) {
        loginui_text(cr, "Monospace 10", crash_lines[i],
                     px + pad, ty, 0, style->text.r, style->text.g, style->text.b);
        ty += lh;
    }
    cairo_restore(cr);
}

static char notice_title[256];
static char notice_text[4096];
static bool notice_pending = false;
static struct rect notice_hit;

static bool policy_string(JsonObject *o, const char *key, char *out, size_t n) {
    JsonNode *node = json_object_get_member(o, key);
    if (!node || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING) return false;
    snprintf(out, n, "%s", json_node_get_string(node));
    g_strstrip(out);
    return out[0] != 0;
}

static void load_signin_notice(void) {
    const char *path = getenv("SINTY_POLICY_FILE");
    if (!path || !path[0]) path = "/var/lib/sinty-it/policy.json";
    notice_title[0] = notice_text[0] = 0;
    JsonParser *parser = json_parser_new();
    if (json_parser_load_from_file(parser, path, NULL)) {
        JsonNode *root = json_parser_get_root(parser);
        if (root && JSON_NODE_HOLDS_OBJECT(root)) {
            JsonObject *o = json_node_get_object(root);
            if (policy_string(o, "signin.notice-text", notice_text, sizeof notice_text) &&
                !policy_string(o, "signin.notice-title", notice_title, sizeof notice_title))
                snprintf(notice_title, sizeof notice_title, "%s", _("Notice"));
        }
    }
    g_object_unref(parser);
    notice_pending = notice_text[0] != 0;
}

static void accept_signin_notice(void) {
    notice_pending = false;
    notice_hit.valid = false;
    render_all();
}

static void draw_signin_notice(cairo_t *cr, int w, int h) {
    notice_hit.valid = false;
    if (!notice_pending) return;
    const LoginUiStyle *style = loginui_style();
    cairo_save(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
    cairo_paint(cr);
    cairo_restore(cr);

    double pad = 28, bh = 40, bw = 160;
    double pw = w - 32 < 560 ? w - 32 : 560;
    int title_w = 0, title_h = 0;
    loginui_text_size(cr, "Sans Bold 16", notice_title, &title_w, &title_h);

    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_from_string("Sans 12");
    pango_layout_set_font_description(layout, fd);
    pango_font_description_free(fd);
    pango_layout_set_width(layout, (int)((pw - 2 * pad) * PANGO_SCALE));
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_text(layout, notice_text, -1);
    double room = h - 2 * 24 - 2 * pad - title_h - 14 - 24 - bh;
    int text_w = 0, text_h = 0;
    pango_layout_get_pixel_size(layout, &text_w, &text_h);
    if (room > 40 && text_h > room) {
        pango_layout_set_height(layout, (int)(room * PANGO_SCALE));
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        pango_layout_get_pixel_size(layout, &text_w, &text_h);
    }

    double ph = pad + title_h + 14 + text_h + 24 + bh + pad;
    double px = (w - pw) / 2.0, py = (h - ph) / 2.0;
    loginui_surface(cr, px, py, pw, ph, PANEL_RADIUS);
    loginui_text(cr, "Sans Bold 16", notice_title, px + pad, py + pad, 0,
                 style->text.r, style->text.g, style->text.b);
    cairo_move_to(cr, px + pad, py + pad + title_h + 14);
    loginui_set_color(cr, style->text);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);

    double bx = px + pw - pad - bw, by = py + ph - pad - bh;
    loginui_rounded_rect(cr, bx, by, bw, bh, bh / 2.0);
    loginui_set_color(cr, style->accent);
    cairo_fill(cr);
    int lw = 0, lh = 0;
    loginui_text_size(cr, "Sans Bold 12", _("Accept"), &lw, &lh);
    loginui_text(cr, "Sans Bold 12", _("Accept"), bx + bw / 2.0, by + (bh - lh) / 2.0, 1,
                 style->accent_fg.r, style->accent_fg.g, style->accent_fg.b);
    notice_hit = (struct rect){ bx, by, bw, bh, true };
}

static double handoff_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void begin_handoff(void) {
    handoff = true;
    handoff_s = loginui_scene_seconds();
    handoff_t0 = handoff_now();
    handoff_progress = 0.0;
    power_open = false;
    render_all();
}

static void handoff_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)time;
    struct wl_callback **slot = data;
    wl_callback_destroy(cb);
    *slot = NULL;
}
static const struct wl_callback_listener handoff_frame_listener = { .done = handoff_frame_done };

static void render_surface(struct wl_surface *surface, struct loginui_buffer **pool, int w, int h) {
    int s = render_scale > 0 ? render_scale : 1;
    cairo_t *cr;
    struct loginui_buffer *b = loginui_pool_buffer(shm, pool, 2, w * s, h * s, &cr);
    if (!b) return;
    double ui = loginui_access_scale(&access_options);
    int pixels_w = w * s, pixels_h = h * s;
    cairo_scale(cr, s * ui, s * ui);
    w = (int)(w / ui);
    h = (int)(h / ui);

    struct g_user *u = (n_users > 0) ? &users[sel_user] : NULL;

    time_t now = time(NULL);
    struct tm tm; localtime_r(&now, &tm);
    char tbuf[32], dbuf[64];
    strftime(tbuf, sizeof tbuf, "%H:%M", &tm);
    strftime(dbuf, sizeof dbuf, _("%A, %B %e"), &tm);

    LoginUiState st = {0};
    st.width = w;
    st.height = h;
    st.username = u ? (u->realname[0] ? u->realname : u->username) : "user";
    st.time_str = tbuf;
    st.date_str = dbuf;
    st.avatar = u ? u->avatar : NULL;
    st.background = u ? u->bg : NULL;
    st.password_dots = loginui_password_chars(password, password_len);
    st.status_text = status_text[0] ? status_text : key_text() ? key_text() : (sinty_guest() ? _("Guest mode, nothing stays on this computer") : gpu_text);
    st.status_error = status_error;
    st.auth_label = auth_label();
    st.field_unfocused = focus != FOCUS_FIELD;

    bool compact = loginui_compact(w, h);
    surface_h = h;
    keypad_shown = compact && (touch || !keyboard || access_options.on[LOGINUI_ACCESS_KEYBOARD]);
    bool digits = recovery_mode ? (recovery_step == 1 && auth_is_pin && auth_has_tpm) : (auth_is_pin && auth_has_tpm);
    LoginUiKeypadPage page = digits ? LOGINUI_KEYPAD_DIGITS : LOGINUI_KEYPAD_LETTERS;
    if ((int)page != keypad_default) {
        keypad_default = (int)page;
        loginui_keypad_set_page(&keypad, page);
    }
    st.cover = keypad_shown ? gesture.cover : 0.0;
    keypad_docked = !compact && access_options.on[LOGINUI_ACCESS_KEYBOARD];
    st.keypad = keypad_shown || keypad_docked ? &keypad : NULL;
    bool covered_now = keypad_shown && gesture.cover > 0.5;

    double cx, cy, cw, ch;
    loginui_render(cr, &st, &cx, &cy, &cw, &ch);

    for (int i = 0; i < 32; i++) user_hit[i].valid = false;
    if (n_users > 1 && !covered_now) {
        double a = 44, gap = 16;
        double total = n_users * a + (n_users - 1) * gap;
        double x = (w - total) / 2.0, y = 36;
        for (int i = 0; i < n_users; i++) {
            double ux = x + i * (a + gap);
            user_hit[i] = (struct rect){ ux, y, a, a, true };
            cairo_save(cr);
            cairo_arc(cr, ux + a / 2, y + a / 2, a / 2, 0, 2 * 3.14159265);
            cairo_clip(cr);
            if (users[i].avatar) {
                int aw = cairo_image_surface_get_width(users[i].avatar);
                double sc = a / (double)aw;
                cairo_translate(cr, ux, y);
                cairo_scale(cr, sc, sc);
                cairo_set_source_surface(cr, users[i].avatar, 0, 0);
                cairo_paint(cr);
            } else {
                loginui_set_color(cr, loginui_style()->card);
                cairo_paint(cr);
            }
            cairo_restore(cr);
            if (i == sel_user) {
                cairo_arc(cr, ux + a / 2, y + a / 2, a / 2 + 2, 0, 2 * 3.14159265);
                loginui_set_color(cr, loginui_style()->focus);
                cairo_set_line_width(cr, 2);
                cairo_stroke(cr);
                if (focus == FOCUS_USERS) loginui_access_focus_ring(cr, ux - 3, y - 3, a + 6, a + 6, a / 2 + 3);
            }
        }
    }

    session_hit.valid = false;
    if (n_sessions > 0 && !covered_now) {
        const char *sname = sessions[sel_session].name;
        int tw, th;
        loginui_text_size(cr, "Sans 12", sname, &tw, &th);
        double cw2 = tw + 28, chh = 28;
        double sx = compact ? 16 : w - 16 - cw2, sy = compact ? 18 : h - 16 - chh;
        LoginUiColor text = loginui_style()->text;
        loginui_surface(cr, sx, sy, cw2, chh, chh / 2.0);
        loginui_text(cr, "Sans 12", sname, sx + cw2 / 2.0, sy + (chh - th) / 2.0, 1, text.r, text.g, text.b);
        session_hit = (struct rect){ sx, sy, cw2, chh, true };
        if (focus == FOCUS_SESSION) loginui_access_focus_ring(cr, sx, sy, cw2, chh, chh / 2.0);
    }
    (void)cx; (void)cy; (void)cw; (void)ch;

    if (os_logo && !compact && !keypad_docked) {
        int lw = cairo_image_surface_get_width(os_logo);
        int lh = cairo_image_surface_get_height(os_logo);
        cairo_set_source_surface(cr, os_logo, (w - lw) / 2.0, h - 18 - lh);
        cairo_paint_with_alpha(cr, 0.85);
    }

    double pr = 18, pcx = w - 36, pcy = 36;
    loginui_surface(cr, pcx - pr, pcy - pr, 2 * pr, 2 * pr, pr);
    draw_power_glyph(cr, pcx, pcy, pr);
    power_hit = (struct rect){ pcx - pr, pcy - pr, 2 * pr, 2 * pr, true };
    if (focus == FOCUS_POWER && !power_open)
        loginui_access_focus_ring(cr, pcx - pr, pcy - pr, 2 * pr, 2 * pr, pr);

    double acx = pcx - 2 * pr - 12;
    loginui_surface(cr, acx - pr, pcy - pr, 2 * pr, 2 * pr, pr);
    loginui_access_glyph(cr, acx, pcy, pr, loginui_style()->text);
    access_hit = (struct rect){ acx - pr, pcy - pr, 2 * pr, 2 * pr, true };
    if (focus == FOCUS_ACCESS && !access_options.open)
        loginui_access_focus_ring(cr, acx - pr, pcy - pr, 2 * pr, 2 * pr, pr);
    loginui_access_render(cr, &access_options, w - 16, pcy + pr + 8, w, h);

    for (int i = 0; i < 3; i++) power_item[i].valid = false;
    if (power_open) {
        double mw = 160, mh = 36, mx = w - 16 - mw, my = pcy + pr + 8;
        LoginUiColor text = loginui_style()->text;
        loginui_surface(cr, mx, my, mw, mh * 3 + 8, PANEL_RADIUS);
        for (int i = 0; i < 3; i++) {
            double iy = my + 4 + i * mh;
            power_item[i] = (struct rect){ mx, iy, mw, mh, true };
            if (i == power_focus) loginui_access_focus_ring(cr, mx + 7, iy + 5, mw - 14, mh - 10, 6);
            loginui_text(cr, "Sans 12", _(power_labels[i]), mx + 14, iy + (mh - 16) / 2.0, 0, text.r, text.g, text.b);
        }
    }

    draw_crash_panel(cr, w, h);
    draw_signin_notice(cr, w, h);

    if (handoff) {
        cairo_push_group(cr);
        loginui_render_brand_progress(cr, w, h, render_scale, brand_logo, 0.0, 1.0);
        loginui_render_brand_channel(cr, w, h, render_scale, channel_label, 1.0);
        cairo_pop_group_to_source(cr);
        if (handoff_progress >= 1.0) cairo_paint(cr);
        else cairo_paint_with_alpha(cr, handoff_progress);
    }

    if (applying_update) {
        double p = loginui_progress_curve(0.0, 0.9, handoff_now() - applying_t0, 20.0);
        loginui_render_brand_progress(cr, w, h, render_scale, brand_logo, p, 1.0);
        loginui_render_brand_notice(cr, w, h, render_scale, _("Installing update"), 1.0);
    }

    cairo_destroy(cr);
    wl_surface_set_buffer_scale(surface, s);
    wl_surface_attach(surface, b->wl_buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, pixels_w, pixels_h);
    wl_surface_commit(surface);
}

static void set_cover(double target) {
    if (loginui_gesture_set_cover(&gesture, target, handoff_now())) render_all();
}

static bool cover_tick(void) {
    if (!loginui_gesture_tick(&gesture, handoff_now())) return false;
    render_all();
    return loginui_gesture_animating(&gesture);
}

static bool covered(void) {
    return loginui_gesture_covered(&gesture, keypad_shown);
}

static void say_status(void) {
    if (strcmp(said_status, status_text) == 0) return;
    snprintf(said_status, sizeof said_status, "%s", status_text);
    loginui_access_say(&access_options, status_text);
}

static void render_all(void) {
    say_status();
    if (preview) {
        if (pv_configured) render_surface(pv_surface, pv_pool, pv_w, pv_h);
        return;
    }
    for (struct g_output *o = outputs; o; o = o->next) {
        if (!o->configured) continue;
        if (handoff) {
            if (o->frame_cb) continue;
            o->frame_cb = wl_surface_frame(o->surface);
            wl_callback_add_listener(o->frame_cb, &handoff_frame_listener, &o->frame_cb);
        }
        render_scale = o->scale > 0 ? o->scale : 1;
        render_surface(o->surface, o->pool, (int)o->width, (int)o->height);
    }
}

static bool handoff_surfaces_created = false;
static void create_handoff_surfaces(void);

static bool handoff_tick(void) {
    if (!handoff) return false;
    if (handoff_surfaces_created) {
        for (struct g_output *o = outputs; o; o = o->next)
            if (o->handoff_layer && !o->handoff_presented) return false;
        return true;
    }
    bool presented = handoff_progress >= 1.0;
    for (struct g_output *o = outputs; o; o = o->next)
        if (o->frame_cb) presented = false;
    if (presented) {
        create_handoff_surfaces();
        return false;
    }
    double p = handoff_s > 0.0 ? (handoff_now() - handoff_t0) / handoff_s : 1.0;
    handoff_progress = p >= 1.0 ? 1.0 : (p < 0.0 ? 0.0 : p);
    render_all();
    return false;
}

/* ── live update between logout and login ───────────────────────────────── */

#define UPDATED_SOCK "/run/updated.sock"
#define LIVE_FAILED_PATH "/run/sinty/live/failed"
#define LIVE_RESTART_GRACE_S 30.0

static char *updated_request(const char *method, const char *path, int timeout_s, int *code) {
    *code = 0;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", UPDATED_SOCK);
    struct timeval tv = { .tv_sec = timeout_s };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(fd); return NULL; }
    char req[256];
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.0\r\nHost: localhost\r\n\r\n", method, path);
    if (write(fd, req, (size_t)n) != n) { close(fd); return NULL; }
    GString *resp = g_string_new(NULL);
    char buf[4096];
    ssize_t r;
    while ((r = read(fd, buf, sizeof buf)) > 0 && resp->len < 65536) g_string_append_len(resp, buf, r);
    close(fd);
    if (r < 0) { g_string_free(resp, TRUE); return NULL; }
    if (sscanf(resp->str, "HTTP/%*s %d", code) != 1) *code = 0;
    const char *body = strstr(resp->str, "\r\n\r\n");
    char *out = body ? g_strdup(body + 4) : NULL;
    g_string_free(resp, TRUE);
    return out;
}

static char *live_staged_class(void) {
    int code;
    char *body = updated_request("GET", "/status", 2, &code);
    if (!body) return NULL;
    char *staged = NULL;
    JsonParser *parser = json_parser_new();
    JsonNode *root = code == 200 && json_parser_load_from_data(parser, body, -1, NULL)
        ? json_parser_get_root(parser) : NULL;
    if (root && JSON_NODE_HOLDS_OBJECT(root)) {
        JsonObject *o = json_node_get_object(root);
        JsonNode *live = json_object_get_member(o, "live");
        if (g_strcmp0(json_object_get_string_member_with_default(o, "state", ""), "ready") == 0
            && live && JSON_NODE_HOLDS_OBJECT(live)) {
            JsonObject *l = json_node_get_object(live);
            const char *to = json_object_get_string_member_with_default(l, "to", "");
            char *failed = NULL;
            g_file_get_contents(LIVE_FAILED_PATH, &failed, NULL, NULL);
            const char *klass = json_object_get_string_member_with_default(l, "class", "");
            if (json_object_get_boolean_member_with_default(l, "eligible", FALSE)
                && (g_strcmp0(klass, "relogin") == 0 || g_strcmp0(klass, "silent") == 0)
                && !(failed && g_strcmp0(g_strstrip(failed), to) == 0))
                staged = g_strdup(klass);
            g_free(failed);
        }
    }
    g_object_unref(parser);
    g_free(body);
    return staged;
}

static void apply_live_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable) {
    (void)source; (void)data; (void)cancellable;
    int code;
    g_free(updated_request("POST", "/apply-live", 300, &code));
    g_task_return_boolean(task, code >= 200 && code < 300);
}

static void apply_live_done(GObject *source, GAsyncResult *res, gpointer data) {
    (void)source; (void)data;
    bool ok = g_task_propagate_boolean(G_TASK(res), NULL);
    if (!applying_update) {
        fprintf(stderr, "greeter: silent live update %s\n", ok ? "applied" : "failed");
        return;
    }
    fprintf(stderr, "greeter: live update %s\n", ok ? "applied, waiting for the compositor restart" : "failed, back to login");
    if (ok) {
        applied_at = handoff_now();
        return;
    }
    applying_update = false;
    render_all();
}

static void begin_applying_update(bool visible) {
    applying_update = visible;
    applying_t0 = handoff_now();
    GTask *task = g_task_new(NULL, NULL, apply_live_done, NULL);
    g_task_run_in_thread(task, apply_live_thread);
    g_object_unref(task);
}

static void applying_update_tick(void) {
    if (!applying_update) return;
    if (applied_at > 0.0 && handoff_now() - applied_at > LIVE_RESTART_GRACE_S) {
        applying_update = false;
        applied_at = 0.0;
    }
    render_all();
}

/* ── greetd IPC ─────────────────────────────────────────────────────────── */

static bool greetd_send(const char *json) {
    uint32_t len = (uint32_t)strlen(json);
    if (write(greetd_fd, &len, 4) != 4) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t wn = write(greetd_fd, json + off, len - off);
        if (wn <= 0) return false;
        off += (size_t)wn;
    }
    return true;
}

static void greetd_send_object(JsonBuilder *b) {
    json_builder_end_object(b);
    JsonGenerator *g = json_generator_new();
    json_generator_set_root(g, json_builder_get_root(b));
    gsize jlen = 0;
    char *json = json_generator_to_data(g, &jlen);
    if (greetd_send(json)) requests_in_flight++;
    g_free(json);
    g_object_unref(g);
    g_object_unref(b);
}

static void greetd_create_session(const char *user) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "create_session");
    json_builder_set_member_name(b, "username"); json_builder_add_string_value(b, user);
    greetd_send_object(b);
}

static bool is_plain_credential_prompt(const char *m) {
    char buf[64];
    size_t n = 0;
    for (const char *c = m; *c && n < sizeof buf - 1; c++) {
        if (*c == ':' || *c == ' ') continue;
        buf[n++] = (char) g_ascii_tolower(*c);
    }
    buf[n] = '\0';
    return n == 0 || g_strcmp0(buf, "pin") == 0 || g_strcmp0(buf, "password") == 0;
}

static void greetd_post_response(const char *response) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "post_auth_message_response");
    json_builder_set_member_name(b, "response");
    if (response) g_strlcpy(key_pin, response, sizeof key_pin);
    if (response) json_builder_add_string_value(b, response);
    else json_builder_add_null_value(b);
    greetd_send_object(b);
}

static void greetd_cancel_session(void) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "cancel_session");
    greetd_send_object(b);
    replies_until_cancel_ack = requests_in_flight;
}

static bool sinty_tier_tpm(void) {
    char *tier = NULL;
    if (g_file_get_contents("/run/sinty-key/tier", &tier, NULL, NULL)) {
        bool tpm = g_str_has_prefix(tier, "tpm");
        g_free(tier);
        return tpm;
    }
    return g_file_test("/dev/tpmrm0", G_FILE_TEST_EXISTS) || g_file_test("/dev/tpm0", G_FILE_TEST_EXISTS);
}

static bool sinty_guest(void) {
    return g_file_test("/run/sinty-key/guest", G_FILE_TEST_EXISTS);
}

static bool sinty_wait_text(char *out, size_t n) {
    struct passwd *pw = (n_users > 0) ? getpwnam(users[sel_user].username) : NULL;
    if (!pw) return false;
    char path[64], *data = NULL;
    snprintf(path, sizeof path, "/run/sinty-key/wait-%u", (unsigned)pw->pw_uid);
    if (!g_file_get_contents(path, &data, NULL, NULL)) return false;
    long long until = g_ascii_strtoll(data, NULL, 10);
    g_free(data);
    long long left = until - (long long)time(NULL);
    if (left <= 0) return false;
    if (left < 120) snprintf(out, n, _("Too many attempts. Try again in %lld seconds."), left);
    else snprintf(out, n, _("Too many attempts. Try again in %lld minutes."), (left + 59) / 60);
    return true;
}

static void begin_authentication(void) {
    bool badge = badge_ticket[0] != '\0';
    if (preview || recovery_mode || (n_users == 0 && !badge) || greetd_fd < 0 || awaiting_auth) return;
    bool showing_failure = auth_restart_pending && status_error && status_text[0] != '\0';
    awaiting_auth = true;
    auth_prompt_waiting = false;
    auth_restart_pending = false;
    pending_password[0] = '\0';
    status_error = showing_failure;
    if (badge) {
        g_strlcpy(pending_password, badge_ticket, sizeof pending_password);
        memset(badge_ticket, 0, sizeof badge_ticket);
        badge_session = true;
        snprintf(status_text, sizeof status_text, "%s", _("Opening the Sinty Key session…"));
        greetd_create_session(BADGE_USER);
        return;
    }
    if (status_text[0] == '\0')
        snprintf(status_text, sizeof status_text, "%s", _("Touch the fingerprint sensor or enter your password"));
    greetd_create_session(users[sel_user].username);
}

static void restart_authentication(void) {
    auth_prompt_waiting = false;
    pending_password[0] = '\0';
    if (awaiting_auth) {
        auth_restart_pending = true;
        greetd_cancel_session();
        return;
    }
    begin_authentication();
}

static void greetd_start_session(const char *exec) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "start_session");
    json_builder_set_member_name(b, "cmd");
    json_builder_begin_array(b);
    char *copy = g_strdup(exec);
    char *save = NULL;
    for (char *tok = strtok_r(copy, " ", &save); tok; tok = strtok_r(NULL, " ", &save))
        if (tok[0]) json_builder_add_string_value(b, tok);
    g_free(copy);
    json_builder_end_array(b);
    greetd_send_object(b);
}

static bool read_exact(int fd, void *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, (char *)buf + got, n - got);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

/* recovery escape hatch: the greeter stays UNPRIVILEGED. It sends {uid, code, new PIN}
 * to sinty-recoverd (root daemon) over its unix socket; the daemon runs the privileged
 * `sintykey recover`. Auth is the recovery code; a wrong one is rejected by sintykey. */
static void run_recover(const char *code, const char *newpin) {
    struct passwd *pw = (n_users > 0) ? getpwnam(users[sel_user].username) : NULL;
    if (!pw) { snprintf(status_text, sizeof status_text, "%s", _("User not found")); status_error = true; recovery_step = 0; render_all(); return; }
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    /* bound the round-trip: this runs on the Wayland event-loop thread, so a hung
     * recoverd would freeze the whole greeter (no login for anyone). A timeout reads
     * as failure (fail-closed) and returns control. */
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    if (s >= 0) {
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    struct sockaddr_un a; memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, "/run/sinty-recoverd.sock", sizeof a.sun_path - 1);
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        if (s >= 0) close(s);
        snprintf(status_text, sizeof status_text, "%s", _("Recovery service unavailable"));
        status_error = true; recovery_step = 0; render_all(); return;
    }
    dprintf(s, "%u\n%s\n%s\n", (unsigned)pw->pw_uid, code, newpin);
    char resp[32] = {0};
    ssize_t n = read(s, resp, sizeof resp - 1);
    close(s);
    if (n >= 3 && strncmp(resp, "OK\n", 3) == 0) {
        snprintf(status_text, sizeof status_text, "%s", _("PIN reset. Log in with your new PIN."));
        status_error = false;
        recovery_mode = false; recovery_step = 0; /* back to the normal login, same session */
        restart_authentication();
    } else if (n > 0 && strncmp(resp, "BLOCKED", 7) == 0) {
        snprintf(status_text, sizeof status_text, "%s", _("Too many attempts. Try again later."));
        status_error = true; recovery_step = 0;
    } else {
        snprintf(status_text, sizeof status_text, "%s", _("Recovery failed. Check your recovery code."));
        status_error = true; recovery_step = 0;
    }
    render_all();
}

static void submit_recovery(void) {
    if (recovery_step == 0) {
        g_strlcpy(recovery_code, password, sizeof recovery_code);
        memset(password, 0, sizeof password); password_len = 0;
        recovery_step = 1;
        status_text[0] = '\0'; status_error = false;
        render_all();
        return;
    }
    char newpin[1024]; g_strlcpy(newpin, password, sizeof newpin);
    memset(password, 0, sizeof password); password_len = 0;
    run_recover(recovery_code, newpin);
    memset(recovery_code, 0, sizeof recovery_code);
    memset(newpin, 0, sizeof newpin);
}

static void submit_password(void) {
    if (password_len == 0) return;
    if (recovery_mode) { submit_recovery(); return; }
    if (key_foreign() && !badge_session) {
        if (!badge_opening) badge_open(password);
        memset(password, 0, sizeof password);
        password_len = 0;
        render_all();
        return;
    }
    if (n_users == 0) return;
    if (!awaiting_auth) begin_authentication();
    g_strlcpy(pending_password, password, sizeof pending_password);
    memset(password, 0, sizeof password);
    password_len = 0;
    if (auth_prompt_waiting) {
        greetd_post_response(pending_password);
        pending_password[0] = '\0';
        auth_prompt_waiting = false;
        snprintf(status_text, sizeof status_text, "%s", _("Authenticating…"));
    } else {
        snprintf(status_text, sizeof status_text, "%s", _("Waiting for fingerprint or password prompt"));
    }
    status_error = false;
    render_all();
    wl_display_flush(display);
    if (preview) { snprintf(status_text, sizeof status_text, "%s", _("Preview")); render_all(); return; }
}

static void greetd_handle(void) {
    uint32_t len = 0;
    if (!read_exact(greetd_fd, &len, 4)) { running = false; return; }
    if (len == 0 || len > 65536) return;
    char *payload = malloc(len + 1);
    if (!payload) return;
    if (!read_exact(greetd_fd, payload, len)) { free(payload); running = false; return; }
    payload[len] = '\0';
    if (requests_in_flight > 0) requests_in_flight--;
    if (replies_until_cancel_ack > 0) {
        if (--replies_until_cancel_ack == 0) {
            awaiting_auth = false;
            auth_prompt_waiting = false;
            if (auth_restart_pending && !recovery_mode) begin_authentication();
        }
        free(payload);
        return;
    }

    JsonParser *p = json_parser_new();
    if (json_parser_load_from_data(p, payload, len, NULL)) {
        JsonNode *rn = json_parser_get_root(p);
        if (rn && JSON_NODE_HOLDS_OBJECT(rn)) {
            JsonObject *root = json_node_get_object(rn);
            const char *type = json_object_has_member(root, "type")
                ? json_object_get_string_member(root, "type") : "";
            if (g_strcmp0(type, "auth_message") == 0) {
                const char *amt = json_object_has_member(root, "auth_message_type")
                    ? json_object_get_string_member(root, "auth_message_type") : "";
                if (g_strcmp0(amt, "error") == 0 || g_strcmp0(amt, "info") == 0) {
                    const char *m = json_object_has_member(root, "auth_message")
                        ? json_object_get_string_member(root, "auth_message") : "";
                    snprintf(status_text, sizeof status_text, "%s", m);
                    status_error = (g_strcmp0(amt, "error") == 0);
                    greetd_post_response(NULL);
                    render_all();
                } else {
                    const char *m = json_object_has_member(root, "auth_message")
                        ? json_object_get_string_member(root, "auth_message") : "Password";
                    if (pending_password[0] != '\0') {
                        greetd_post_response(pending_password);
                        pending_password[0] = '\0';
                        auth_prompt_waiting = false;
                        snprintf(status_text, sizeof status_text, "%s", _("Authenticating…"));
                        status_error = false;
                    } else {
                        auth_prompt_waiting = true;
                        if (!status_error) {
                            if (is_plain_credential_prompt(m)) status_text[0] = '\0';
                            else snprintf(status_text, sizeof status_text, "%s", m);
                        }
                    }
                    render_all();
                }
            } else if (g_strcmp0(type, "success") == 0) {
                if (awaiting_auth) {
                    awaiting_auth = false;
                    auth_prompt_waiting = false;
                    if (!badge_session) {
                        remember_login();
                        keyd_attach(users[sel_user].username);
                    }
                    if (n_sessions > 0) greetd_start_session(sessions[sel_session].exec);
                    wl_display_flush(display);
                    if (preview || outputs == NULL) running = false;
                    else begin_handoff();
                }
            } else if (g_strcmp0(type, "error") == 0) {
                const char *desc = json_object_has_member(root, "description")
                    ? json_object_get_string_member(root, "description") : _("Authentication failed");
                bool was_authenticating = awaiting_auth;
                bool requested_restart = auth_restart_pending;
                awaiting_auth = false;
                auth_prompt_waiting = false;
                auth_restart_pending = false;
                memset(password, 0, sizeof password);
                memset(pending_password, 0, sizeof pending_password);
                memset(key_pin, 0, sizeof key_pin);
                password_len = 0;
                if (requested_restart) {
                    status_text[0] = '\0';
                    status_error = false;
                } else {
                    const char *etype = json_object_has_member(root, "error_type")
                        ? json_object_get_string_member(root, "error_type") : "";
                    bool wrong = g_strcmp0(etype, "auth_error") == 0 || g_str_has_prefix(desc, "pam_");
                    if (!sinty_wait_text(status_text, sizeof status_text))
                        snprintf(status_text, sizeof status_text, "%s", wrong ? wrong_secret() : desc);
                    status_error = true;
                }
                if (badge_session && !requested_restart) {
                    badge_session = false;
                    badge_end();
                    snprintf(status_text, sizeof status_text, "%s", _("The Sinty Key session failed to start."));
                    status_error = true;
                }
                bool failed = status_error;
                if (was_authenticating && !recovery_mode) {
                    auth_restart_pending = true;
                    greetd_cancel_session();
                }
                status_error = failed;
                render_all();
            }
        }
    }
    g_object_unref(p);
    free(payload);
}

static bool greetd_connect(void) {
    const char *path = getenv("GREETD_SOCK");
    if (!path) return false;
    greetd_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (greetd_fd < 0) return false;
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
    if (connect(greetd_fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        close(greetd_fd); greetd_fd = -1; return false;
    }
    return true;
}

static void power_action(int which) {
    if (preview) return;
    /* Drive power via login1 on the system bus. Under sinit there is no systemd, so
     * `systemctl reboot/poweroff` was a no-op; sinty-logind serves login1 as root and
     * maps Reboot/PowerOff/Suspend to sinit reboot/poweroff and the kernel. */
    const char *method = which == 0 ? "Suspend"
                       : which == 1 ? "Reboot"
                                    : "PowerOff";
    char *cmd = g_strdup_printf(
        "gdbus call --system --dest org.freedesktop.login1 "
        "--object-path /org/freedesktop/login1 "
        "--method org.freedesktop.login1.Manager.%s false", method);
    g_spawn_command_line_async(cmd, NULL);
    g_free(cmd);
}

/* ── users / sessions / assets ──────────────────────────────────────────── */

static cairo_surface_t *load_login_screen_bg(void) {
    const char *dir = "/var/lib/singularity/login-screen";
    char path[256];
    snprintf(path, sizeof path, "%s/background-color", dir);
    char *text = NULL;
    if (g_file_get_contents(path, &text, NULL, NULL)) {
        unsigned int r = 0, g = 0, b = 0;
        int ok = sscanf(g_strstrip(text), "#%02x%02x%02x", &r, &g, &b) == 3;
        g_free(text);
        if (ok) {
            cairo_surface_t *solid = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 16, 16);
            cairo_t *cr = cairo_create(solid);
            cairo_set_source_rgb(cr, r / 255.0, g / 255.0, b / 255.0);
            cairo_paint(cr);
            cairo_destroy(cr);
            return solid;
        }
    }
    snprintf(path, sizeof path, "%s/background", dir);
    if (access(path, R_OK) == 0) return loginui_load_wallpaper(path, 960);
    return NULL;
}

static cairo_surface_t *load_user_bg(const char *user) {
    cairo_surface_t *bg = load_login_screen_bg();
    if (bg) return bg;

    char acc[600];
    snprintf(acc, sizeof acc, "/var/lib/AccountsService/users/%s", user);
    GKeyFile *kf = g_key_file_new();
    if (g_key_file_load_from_file(kf, acc, G_KEY_FILE_NONE, NULL)) {
        char *b = g_key_file_get_string(kf, "com.singularity.Desktop", "Background", NULL);
        if (b && b[0]) bg = loginui_load_wallpaper(b, 960);
        g_free(b);
    }
    g_key_file_free(kf);

    if (!bg && current_user[0] && g_strcmp0(user, current_user) == 0) {
        GSettingsSchemaSource *src = g_settings_schema_source_get_default();
        if (src && g_settings_schema_source_lookup(src, "dev.sinty.desktop", TRUE)) {
            GSettings *s = g_settings_new("dev.sinty.desktop");
            char *uri = g_settings_get_string(s, "background-picture-uri");
            if (uri && uri[0]) bg = loginui_load_wallpaper(uri, 960);
            g_free(uri);
            g_object_unref(s);
        }
    }

    if (!bg) {
        const char *standard = loginui_default_wallpaper();
        if (standard) bg = loginui_load_wallpaper(standard, 960);
    }
    return bg;
}

static cairo_surface_t *load_user_avatar(const char *user) {
    char p[600];
    snprintf(p, sizeof p, "/var/lib/AccountsService/icons/%s", user);
    if (access(p, R_OK) == 0) return loginui_load_avatar(p, 92);
    snprintf(p, sizeof p, "/home/%s/.face", user);
    if (access(p, R_OK) == 0) return loginui_load_avatar(p, 92);
    return NULL;
}

static void load_users(void) {
    struct passwd *pw;
    setpwent();
    while ((pw = getpwent()) != NULL && n_users < 32) {
        if (pw->pw_uid < 1000 || pw->pw_uid >= 65000) continue;
        if (!pw->pw_shell || strstr(pw->pw_shell, "nologin") || strstr(pw->pw_shell, "/false"))
            continue;
        struct g_user *u = &users[n_users++];
        snprintf(u->username, sizeof u->username, "%s", pw->pw_name);
        if (pw->pw_gecos && pw->pw_gecos[0]) {
            snprintf(u->realname, sizeof u->realname, "%s", pw->pw_gecos);
            char *comma = strchr(u->realname, ','); if (comma) *comma = '\0';
        }
        if (u->realname[0] == '\0') memcpy(u->realname, u->username, sizeof u->realname);
        u->avatar = load_user_avatar(u->username);
        u->bg = load_user_bg(u->username);
    }
    endpwent();
}

static void load_sessions(void) {
    const char *dirs[] = {
        "/opt/local/share/wayland-sessions",
        "/usr/local/share/wayland-sessions",
        "/usr/share/wayland-sessions",
        NULL
    };
    for (int i = 0; dirs[i] && n_sessions < 32; i++) {
        GDir *d = g_dir_open(dirs[i], 0, NULL);
        if (!d) continue;
        const char *name;
        while ((name = g_dir_read_name(d)) != NULL && n_sessions < 32) {
            if (!g_str_has_suffix(name, ".desktop")) continue;
            char *full = g_build_filename(dirs[i], name, NULL);
            GKeyFile *kf = g_key_file_new();
            if (g_key_file_load_from_file(kf, full, G_KEY_FILE_NONE, NULL)) {
                char *exec = g_key_file_get_string(kf, "Desktop Entry", "Exec", NULL);
                char *nm = g_key_file_get_string(kf, "Desktop Entry", "Name", NULL);
                if (exec && exec[0]) {
                    struct g_session *s = &sessions[n_sessions];
                    snprintf(s->exec, sizeof s->exec, "%s", exec);
                    snprintf(s->name, sizeof s->name, "%s", (nm && nm[0]) ? nm : name);
                    if (strstr(name, "singularity") || strstr(exec, "singularity")) sel_session = n_sessions;
                    n_sessions++;
                }
                g_free(exec); g_free(nm);
            }
            g_key_file_free(kf);
            g_free(full);
        }
        g_dir_close(d);
    }
}

static char *state_path(void) {
    return g_build_filename(g_get_user_state_dir(), "singularity-greeter", "state", NULL);
}

static int find_user(const char *name) {
    if (!name || !name[0]) return -1;
    for (int i = 0; i < n_users; i++)
        if (strcmp(users[i].username, name) == 0) return i;
    return -1;
}

static int find_session(const char *name) {
    if (!name || !name[0]) return -1;
    for (int i = 0; i < n_sessions; i++)
        if (strcmp(sessions[i].name, name) == 0) return i;
    return -1;
}

static GSettings *greeter_settings(void) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    GSettingsSchema *schema = src ? g_settings_schema_source_lookup(src, "dev.sinty.greeter", TRUE) : NULL;
    if (!schema) return NULL;
    gboolean has_key = g_settings_schema_has_key(schema, "last-user");
    g_settings_schema_unref(schema);
    return has_key ? g_settings_new("dev.sinty.greeter") : NULL;
}

static int wtmp_last_user(void) {
    int found = -1;
    int64_t newest = -1;
    utmpname(_PATH_WTMP);
    setutent();
    struct utmp *entry;
    while ((entry = getutent()) != NULL) {
        if (entry->ut_type != USER_PROCESS) continue;
        char name[sizeof entry->ut_user + 1];
        memcpy(name, entry->ut_user, sizeof entry->ut_user);
        name[sizeof entry->ut_user] = '\0';
        int index = find_user(name);
        if (index < 0 || (int64_t)entry->ut_tv.tv_sec < newest) continue;
        newest = entry->ut_tv.tv_sec;
        found = index;
    }
    endutent();
    return found;
}

static void restore_session_for_user(void) {
    char *path = state_path();
    GKeyFile *kf = g_key_file_new();
    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
        char *name = g_key_file_get_string(kf, "sessions", users[sel_user].username, NULL);
        int index = find_session(name);
        if (index >= 0) sel_session = index;
        g_free(name);
    }
    g_key_file_free(kf);
    g_free(path);
}

static void restore_last_user(void) {
    if (n_users == 0) return;
    int index = -1;
    char *path = state_path();
    GKeyFile *kf = g_key_file_new();
    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
        char *name = g_key_file_get_string(kf, "greeter", "last-user", NULL);
        index = find_user(name);
        g_free(name);
    }
    g_key_file_free(kf);
    g_free(path);

    if (index < 0) {
        GSettings *settings = greeter_settings();
        if (settings) {
            char *name = g_settings_get_string(settings, "last-user");
            index = find_user(name);
            g_free(name);
            g_object_unref(settings);
        }
    }
    if (index < 0) index = wtmp_last_user();
    sel_user = index >= 0 ? index : 0;
    restore_session_for_user();
}

static void remember_login(void) {
    if (n_users == 0) return;
    const char *user = users[sel_user].username;
    char *path = state_path();
    char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    GKeyFile *kf = g_key_file_new();
    g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
    g_key_file_set_string(kf, "greeter", "last-user", user);
    if (n_sessions > 0) g_key_file_set_string(kf, "sessions", user, sessions[sel_session].name);
    if (!g_key_file_save_to_file(kf, path, NULL))
        fprintf(stderr, "greeter: cannot remember the last user in %s\n", path);
    g_key_file_free(kf);
    g_free(dir);
    g_free(path);

    GSettings *settings = greeter_settings();
    if (settings) {
        g_settings_set_string(settings, "last-user", user);
        g_settings_sync();
        g_object_unref(settings);
    }
}

static bool try_logo_file(const char *name) {
    if (!name || !name[0]) return false;
    const char *tpl[] = {
        "/opt/local/share/icons/hicolor/scalable/apps/%s.svg",
        "/usr/local/share/icons/hicolor/scalable/apps/%s.svg",
        "/usr/share/icons/hicolor/scalable/apps/%s.svg",
        "/usr/share/pixmaps/%s.svg",
        "/usr/share/pixmaps/%s.png",
        "/usr/share/icons/hicolor/256x256/apps/%s.png",
        NULL
    };
    for (int i = 0; tpl[i]; i++) {
        char p[1024];
        snprintf(p, sizeof p, tpl[i], name);
        if (access(p, R_OK) == 0) { os_logo = loginui_load_image(p, -1, 13); if (os_logo) return true; }
    }
    return false;
}

static void find_os_logo(void) {
    char logo[128] = "", id[128] = "";
    char *content = NULL;
    if (g_file_get_contents("/etc/os-release", &content, NULL, NULL)) {
        char **lines = g_strsplit(content, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *v = NULL, *dst = NULL; size_t n = 0;
            if (g_str_has_prefix(lines[i], "LOGO=")) { v = lines[i] + 5; dst = logo; n = sizeof logo; }
            else if (g_str_has_prefix(lines[i], "ID=")) { v = lines[i] + 3; dst = id; n = sizeof id; }
            if (v) {
                char *t = g_strdup(v);
                g_strstrip(t);
                if (t[0] == '"') memmove(t, t + 1, strlen(t));
                char *q = strchr(t, '"'); if (q) *q = '\0';
                snprintf(dst, n, "%s", t);
                g_free(t);
            }
        }
        g_strfreev(lines);
        g_free(content);
    }
    auth_is_pin = (id[0] != '\0' && g_str_has_prefix(id, "sinty"));
    auth_has_tpm = sinty_tier_tpm();
    if (try_logo_file(logo)) return;
    if (try_logo_file(id)) return;
    try_logo_file("emblem-singularity");
}

/* ── pointer ────────────────────────────────────────────────────────────── */

static bool in_rect(struct rect *r) {
    return r->valid && ptr_x >= r->x && ptr_x <= r->x + r->w &&
           ptr_y >= r->y && ptr_y <= r->y + r->h;
}

static void say_field(void) {
    struct g_user *u = n_users > 0 ? &users[sel_user] : NULL;
    char text[600];
    snprintf(text, sizeof text, _("%s. %s, text field."),
             u ? (u->realname[0] ? u->realname : u->username) : _("Login screen"), auth_label());
    loginui_access_say(&access_options, text);
}

static void say_focus(void) {
    char text[600];
    switch (focus) {
    case FOCUS_FIELD:
        say_field();
        return;
    case FOCUS_USERS:
        snprintf(text, sizeof text, _("User %s, %d of %d. Use the left and right arrows to change."),
                 users[sel_user].realname[0] ? users[sel_user].realname : users[sel_user].username, sel_user + 1, n_users);
        break;
    case FOCUS_SESSION:
        snprintf(text, sizeof text, _("Session %s. Press Space to change."), sessions[sel_session].name);
        break;
    case FOCUS_ACCESS:
        snprintf(text, sizeof text, "%s", _("Accessibility, button."));
        break;
    default:
        snprintf(text, sizeof text, "%s", _("Power, button."));
        break;
    }
    loginui_access_say(&access_options, text);
}

static void set_focus(enum focus next) {
    focus = next;
    say_focus();
    render_all();
}

static bool focusable(enum focus f) {
    if (f == FOCUS_USERS) return n_users > 1;
    if (f == FOCUS_SESSION) return n_sessions > 1;
    return true;
}

static void move_focus(int step) {
    int next = focus;
    do next = (next + step + FOCUS_COUNT) % FOCUS_COUNT; while (!focusable((enum focus)next));
    set_focus((enum focus)next);
}

static void select_user(int i) {
    sel_user = i;
    restore_session_for_user();
    status_text[0] = '\0';
    memset(password, 0, sizeof password);
    password_len = 0;
    restart_authentication();
}

static void next_session(void) {
    sel_session = (sel_session + 1) % n_sessions;
}

static void toggle_access(int option) {
    if (!loginui_access_toggle(&access_options, option)) return;
    loginui_access_save(&access_options);
    if (option == LOGINUI_ACCESS_READER && access_options.on[option] && !access_options.open) say_focus();
    render_all();
}

static void open_power(bool open, bool from_keyboard) {
    power_open = open;
    power_focus = open && from_keyboard ? 0 : -1;
    if (open) loginui_access_open(&access_options, false, false);
    if (power_focus >= 0) loginui_access_say(&access_options, _(power_labels[0]));
}

static void open_access(bool open, bool from_keyboard) {
    if (open) power_open = false;
    loginui_access_open(&access_options, open, from_keyboard);
}

static void pointer_click(void) {
    if (access_options.open) {
        int option = loginui_access_option_at(&access_options, ptr_x, ptr_y);
        if (option >= 0) { toggle_access(option); return; }
        if (loginui_access_contains(&access_options, ptr_x, ptr_y)) return;
        open_access(false, false);
        if (in_rect(&access_hit)) { render_all(); return; }
    }
    if (power_open) {
        for (int i = 0; i < 3; i++) if (in_rect(&power_item[i])) { power_open = false; power_action(i); render_all(); return; }
        if (!in_rect(&power_hit)) { power_open = false; render_all(); return; }
    }
    if (in_rect(&power_hit)) { open_power(!power_open, false); render_all(); return; }
    if (in_rect(&access_hit)) { open_access(true, false); render_all(); return; }
    if (in_rect(&session_hit) && n_sessions > 1) { next_session(); render_all(); return; }
    for (int i = 0; i < n_users; i++) if (in_rect(&user_hit[i])) { select_user(i); render_all(); return; }
    if (focus != FOCUS_FIELD) set_focus(FOCUS_FIELD);
}

static bool power_key(xkb_keysym_t sym) {
    switch (sym) {
    case XKB_KEY_Escape: power_open = false; break;
    case XKB_KEY_Down: case XKB_KEY_Tab: power_focus = (power_focus + 1) % 3; break;
    case XKB_KEY_Up: case XKB_KEY_ISO_Left_Tab: power_focus = (power_focus + 2) % 3; break;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space:
        if (power_focus < 0) return true;
        power_open = false;
        power_action(power_focus);
        render_all();
        return true;
    default: return false;
    }
    if (power_open) loginui_access_say(&access_options, _(power_labels[power_focus]));
    else say_focus();
    render_all();
    return true;
}

static bool focus_key(xkb_keysym_t sym) {
    if (focus == FOCUS_FIELD) return false;
    bool activate = sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space;
    if (focus == FOCUS_USERS && (sym == XKB_KEY_Left || sym == XKB_KEY_Right)) {
        select_user((sel_user + (sym == XKB_KEY_Right ? 1 : n_users - 1)) % n_users);
        say_focus();
    } else if (!activate) {
        return false;
    } else if (focus == FOCUS_USERS) {
        focus = FOCUS_FIELD;
        say_focus();
    } else if (focus == FOCUS_SESSION) {
        next_session();
        say_focus();
    } else if (focus == FOCUS_ACCESS) {
        open_access(true, true);
    } else {
        open_power(true, true);
    }
    render_all();
    return true;
}

static void type_text(const char *buf, size_t n) {
    if (n > 0 && (unsigned char)buf[0] >= 0x20 && password_len + n < sizeof password - 1) {
        memcpy(password + password_len, buf, n);
        password_len += n;
        password[password_len] = '\0';
        status_text[0] = '\0';
        loginui_access_say(&access_options, "star");
        render_all();
    }
}

static void erase_last(void) {
    if (password_len > 0) loginui_access_say(&access_options, "deleted");
    while (password_len > 0 && ((unsigned char)password[password_len - 1] & 0xC0) == 0x80)
        password[--password_len] = '\0';
    if (password_len > 0) password[--password_len] = '\0';
    status_text[0] = '\0';
    render_all();
}

static void keypad_activate(int i) {
    char text[8];
    switch (loginui_keypad_activate(&keypad, i, text, sizeof text)) {
    case LOGINUI_KEYPAD_TEXT: type_text(text, strlen(text)); break;
    case LOGINUI_KEYPAD_BACKSPACE: erase_last(); break;
    case LOGINUI_KEYPAD_ENTER: submit_password(); render_all(); break;
    default: render_all(); break;
    }
}

static void input_press(double x, double y) {
    if (handoff || applying_update) return;
    ptr_x = x; ptr_y = y;
    if (notice_pending) {
        if (in_rect(&notice_hit)) accept_signin_notice();
        return;
    }
    if (power_open || in_rect(&power_hit) || access_options.open || in_rect(&access_hit)) {
        gesture.last_input = handoff_now();
        gesture.pressing = false;
        pointer_click();
        return;
    }
    if (keypad_docked) {
        gesture.last_input = handoff_now();
        keypad.pressed = loginui_keypad_key_at(&keypad, x, y);
        if (keypad.pressed >= 0) render_all();
        else pointer_click();
        return;
    }
    int before = keypad.pressed;
    LoginUiGestureEvent ev = loginui_gesture_press(&gesture, &keypad, keypad_shown, x, y, handoff_now());
    if (keypad_shown && keypad.pressed >= 0 && keypad.pressed != before) sinty_haptic_key();
    switch (ev) {
    case LOGINUI_GESTURE_REDRAW: render_all(); break;
    case LOGINUI_GESTURE_TAP: pointer_click(); break;
    default: break;
    }
}

static void input_motion(double x, double y) {
    ptr_x = x; ptr_y = y;
    if (keypad_docked) return;
    if (loginui_gesture_motion(&gesture, &keypad, keypad_shown, x, y, surface_h, handoff_now()) == LOGINUI_GESTURE_REDRAW)
        render_all();
}

static void input_release(double x, double y) {
    if (notice_pending) return;
    int key = -1;
    if (keypad_docked) {
        key = keypad.pressed;
        keypad.pressed = -1;
        if (key < 0) return;
        if (loginui_keypad_key_at(&keypad, x, y) == key) keypad_activate(key);
        render_all();
        return;
    }
    switch (loginui_gesture_release(&gesture, &keypad, keypad_shown, x, y, handoff_now(), &key)) {
    case LOGINUI_GESTURE_REDRAW: render_all(); break;
    case LOGINUI_GESTURE_KEY: keypad_activate(key); break;
    default: break;
    }
}

static double to_ui(wl_fixed_t v) {
    return wl_fixed_to_double(v) / loginui_access_scale(&access_options);
}

static void pt_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) {
    ptr_x = to_ui(x); ptr_y = to_ui(y);
}
static void pt_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) {}
static void pt_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    input_motion(to_ui(x), to_ui(y));
}
static void pt_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time,
                      uint32_t button, uint32_t state) {
    if (button != BTN_LEFT) return;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) input_press(ptr_x, ptr_y);
    else input_release(ptr_x, ptr_y);
}
static void pt_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {}
static void pt_frame(void *d, struct wl_pointer *p) {}
static void pt_axis_source(void *d, struct wl_pointer *p, uint32_t s) {}
static void pt_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void pt_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {}
static const struct wl_pointer_listener pointer_listener = {
    .enter = pt_enter, .leave = pt_leave, .motion = pt_motion, .button = pt_button,
    .axis = pt_axis, .frame = pt_frame, .axis_source = pt_axis_source,
    .axis_stop = pt_axis_stop, .axis_discrete = pt_axis_discrete,
};

static void tc_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time,
                    struct wl_surface *sf, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    if (gesture.touch_id >= 0) return;
    gesture.touch_id = id;
    gesture.touch_x = to_ui(x); gesture.touch_y = to_ui(y);
    input_press(gesture.touch_x, gesture.touch_y);
}
static void tc_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id) {
    if (id != gesture.touch_id) return;
    gesture.touch_id = -1;
    input_release(gesture.touch_x, gesture.touch_y);
}
static void tc_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    if (id != gesture.touch_id) return;
    gesture.touch_x = to_ui(x); gesture.touch_y = to_ui(y);
    input_motion(gesture.touch_x, gesture.touch_y);
}
static void tc_frame(void *d, struct wl_touch *t) {}
static void tc_cancel(void *d, struct wl_touch *t) {
    if (loginui_gesture_cancel(&gesture, &keypad)) render_all();
}
static void tc_shape(void *d, struct wl_touch *t, int32_t id, wl_fixed_t major, wl_fixed_t minor) {}
static void tc_orientation(void *d, struct wl_touch *t, int32_t id, wl_fixed_t orientation) {}
static const struct wl_touch_listener touch_listener = {
    .down = tc_down, .up = tc_up, .motion = tc_motion, .frame = tc_frame,
    .cancel = tc_cancel, .shape = tc_shape, .orientation = tc_orientation,
};

/* ── keyboard ───────────────────────────────────────────────────────────── */

static void kb_keymap(void *d, struct wl_keyboard *kb, uint32_t format, int fd, uint32_t size) {
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    if (xkb_keymap) xkb_keymap_unref(xkb_keymap);
    if (xkb_state) xkb_state_unref(xkb_state);
    xkb_keymap = xkb_keymap_new_from_string(xkb_context, map,
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (xkb_keymap) {
        xkb_state = xkb_state_new(xkb_keymap);
        loginui_keypad_set_keymap(&keypad, xkb_keymap);
        render_all();
    }
}
static void kb_enter(void *d, struct wl_keyboard *kb, uint32_t s, struct wl_surface *sf, struct wl_array *keys) {}
static void kb_leave(void *d, struct wl_keyboard *kb, uint32_t s, struct wl_surface *sf) {}
static void kb_modifiers(void *d, struct wl_keyboard *kb, uint32_t s,
                         uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp) {
    if (xkb_state) xkb_state_update_mask(xkb_state, dep, lat, lck, 0, 0, grp);
}
static void kb_repeat(void *d, struct wl_keyboard *kb, int32_t rate, int32_t delay) {}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                   uint32_t time, uint32_t key, uint32_t state) {
    if (handoff || applying_update || !xkb_state || state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
    gesture.last_input = handoff_now();
    if (covered()) set_cover(0.0);
    xkb_keycode_t kc = key + 8;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state, kc);

    if (notice_pending) {
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) accept_signin_notice();
        return;
    }

    bool alt = xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
    bool logo = xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0;
    bool shift = xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
    int option = loginui_access_shortcut(sym, logo, alt);
    if (option >= 0) { toggle_access(option); return; }

    switch (loginui_access_key(&access_options, sym, shift, &option)) {
    case LOGINUI_ACCESS_KEY_TOGGLE: toggle_access(option); return;
    case LOGINUI_ACCESS_KEY_CLOSED: say_focus(); render_all(); return;
    case LOGINUI_ACCESS_KEY_USED: render_all(); return;
    default: break;
    }
    if (power_open && power_key(sym)) return;
    if (focus_key(sym)) return;
    if (focus != FOCUS_FIELD && sym != XKB_KEY_Tab && sym != XKB_KEY_ISO_Left_Tab && sym != XKB_KEY_F1 &&
        xkb_keysym_to_utf32(sym) != 0) {
        focus = FOCUS_FIELD;
        if (sym == XKB_KEY_Escape) say_focus();
    }

    switch (sym) {
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        loginui_access_say(&access_options, _("Signing in"));
        submit_password();
        return;
    case XKB_KEY_BackSpace:
        erase_last();
        return;
    case XKB_KEY_Escape:
        if (recovery_mode) { recovery_mode = false; recovery_step = 0; restart_authentication(); }
        memset(password, 0, sizeof password); password_len = 0; status_text[0] = '\0';
        power_open = false;
        render_all();
        return;
    case XKB_KEY_Tab:
        move_focus(shift ? -1 : 1);
        return;
    case XKB_KEY_ISO_Left_Tab:
        move_focus(-1);
        return;
    case XKB_KEY_F1:
        /* Forgot PIN? Enter the in-process recovery mode (the greeter stays unprivileged;
         * the actual recover goes to sinty-recoverd). SintyOS only. */
        if (!recovery_mode && auth_is_pin) {
            recovery_mode = true;
            recovery_step = 0;
            auth_restart_pending = false;
            if (awaiting_auth) greetd_cancel_session();
            memset(password, 0, sizeof password); password_len = 0;
            status_text[0] = '\0'; status_error = false;
            render_all();
        }
        return;
    default: break;
    }

    char buf[8];
    int n = xkb_state_key_get_utf8(xkb_state, kc, buf, sizeof buf);
    if (n > 0) type_text(buf, (size_t)n);
}
static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = kb_keymap, .enter = kb_enter, .leave = kb_leave,
    .key = kb_key, .modifiers = kb_modifiers, .repeat_info = kb_repeat,
};

/* ── surfaces ───────────────────────────────────────────────────────────── */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t w, uint32_t h) {
    struct g_output *o = data;
    o->width = w; o->height = h; o->configured = true;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    render_scale = o->scale > 0 ? o->scale : 1;
    render_surface(o->surface, o->pool, (int)w, (int)h);
}
static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) { running = false; }
static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_configure, .closed = layer_closed,
};

static void create_layer_surface(struct g_output *o) {
    if (o->layer_surface || !layer_shell) return;
    o->surface = wl_compositor_create_surface(compositor);
    o->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        layer_shell, o->surface, o->wl_output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "greeter");
    zwlr_layer_surface_v1_set_anchor(o->layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(o->layer_surface, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer_surface,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    zwlr_layer_surface_v1_add_listener(o->layer_surface, &layer_surface_listener, o);
    wl_surface_commit(o->surface);
}

static void handoff_presented(void *data, struct wl_callback *cb, uint32_t time) {
    (void)time;
    struct g_output *o = data;
    wl_callback_destroy(cb);
    o->handoff_presented = true;
}
static const struct wl_callback_listener handoff_presented_listener = { .done = handoff_presented };

static void handoff_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                              uint32_t serial, uint32_t w, uint32_t h) {
    struct g_output *o = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    int s = o->scale > 0 ? o->scale : 1;
    cairo_t *cr;
    struct loginui_buffer *b = loginui_create_buffer(shm, w * s, h * s, &cr);
    if (!b) { o->handoff_presented = true; return; }
    cairo_scale(cr, s, s);
    loginui_render_brand_progress(cr, (int)w, (int)h, o->scale > 0 ? o->scale : 1, brand_logo, 0.0, 1.0);
    loginui_render_brand_channel(cr, (int)w, (int)h, o->scale > 0 ? o->scale : 1, channel_label, 1.0);
    cairo_destroy(cr);
    struct wl_callback *cb = wl_surface_frame(o->handoff_surface);
    wl_callback_add_listener(cb, &handoff_presented_listener, o);
    wl_surface_set_buffer_scale(o->handoff_surface, s);
    wl_surface_attach(o->handoff_surface, b->wl_buffer, 0, 0);
    wl_surface_damage_buffer(o->handoff_surface, 0, 0, w * s, h * s);
    wl_surface_commit(o->handoff_surface);
}
static void handoff_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    struct g_output *o = data;
    o->handoff_presented = true;
}
static const struct zwlr_layer_surface_v1_listener handoff_layer_listener = {
    .configure = handoff_configure, .closed = handoff_closed,
};

static void create_handoff_surfaces(void) {
    handoff_surfaces_created = true;
    for (struct g_output *o = outputs; o; o = o->next) {
        if (!o->configured || !layer_shell) continue;
        o->handoff_surface = wl_compositor_create_surface(compositor);
        o->handoff_layer = zwlr_layer_shell_v1_get_layer_surface(
            layer_shell, o->handoff_surface, o->wl_output,
            ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "singularity-handoff");
        zwlr_layer_surface_v1_set_anchor(o->handoff_layer,
            ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(o->handoff_layer, -1);
        zwlr_layer_surface_v1_add_listener(o->handoff_layer, &handoff_layer_listener, o);
        wl_surface_commit(o->handoff_surface);
    }
}

static void xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    xdg_surface_ack_configure(xs, serial);
    pv_configured = true;
    render_surface(pv_surface, pv_pool, pv_w, pv_h);
}
static const struct xdg_surface_listener xdg_surface_listener = { .configure = xdg_surface_configure };

static void xdg_top_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
    if (w > 0) pv_w = w;
    if (h > 0) pv_h = h;
}
static void xdg_top_close(void *data, struct xdg_toplevel *t) { running = false; }
static const struct xdg_toplevel_listener xdg_toplevel_listener = {
    .configure = xdg_top_configure, .close = xdg_top_close,
};

static void wm_base_ping(void *d, struct xdg_wm_base *b, uint32_t serial) { xdg_wm_base_pong(b, serial); }
static const struct xdg_wm_base_listener wm_base_listener = { .ping = wm_base_ping };

static void create_preview_window(void) {
    pv_surface = wl_compositor_create_surface(compositor);
    pv_xsurf = xdg_wm_base_get_xdg_surface(wm_base, pv_surface);
    xdg_surface_add_listener(pv_xsurf, &xdg_surface_listener, NULL);
    pv_top = xdg_surface_get_toplevel(pv_xsurf);
    xdg_toplevel_add_listener(pv_top, &xdg_toplevel_listener, NULL);
    xdg_toplevel_set_title(pv_top, "Singularity Greeter (preview)");
    wl_surface_commit(pv_surface);
}

/* ── registry ───────────────────────────────────────────────────────────── */

static void seat_capabilities(void *data, struct wl_seat *s, uint32_t caps) {
    (void)data;
    bool has_keyboard = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    bool has_pointer = (caps & WL_SEAT_CAPABILITY_POINTER) != 0;
    bool has_touch = (caps & WL_SEAT_CAPABILITY_TOUCH) != 0;
    if (has_touch && !touch) {
        touch = wl_seat_get_touch(s);
        wl_touch_add_listener(touch, &touch_listener, NULL);
    } else if (!has_touch && touch) {
        wl_touch_release(touch);
        touch = NULL;
        gesture.touch_id = -1;
    }
    if (has_keyboard && !keyboard) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
    } else if (!has_keyboard && keyboard) {
        wl_keyboard_release(keyboard);
        keyboard = NULL;
    }
    if (has_pointer && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    } else if (!has_pointer && pointer) {
        wl_pointer_release(pointer);
        pointer = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *s, const char *name) {
    (void)data; (void)s; (void)name;
}

static const struct wl_seat_listener seat_listener = { seat_capabilities, seat_name };

static void output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t sub, const char *make,
                            const char *model, int32_t transform) {}
static void output_mode(void *data, struct wl_output *o, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh) {}
static void output_done(void *data, struct wl_output *o) {}
static void output_scale(void *data, struct wl_output *wo, int32_t factor) {
    struct g_output *o = data;
    o->scale = factor > 0 ? factor : 1;
}
static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode,
    .done = output_done, .scale = output_scale,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version) {
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        struct g_output *o = calloc(1, sizeof(*o));
        o->name = name;
        o->wl_output = wl_registry_bind(reg, name, &wl_output_interface, version < 3 ? version : 3);
        o->scale = 1;
        wl_output_add_listener(o->wl_output, &output_listener, o);
        o->next = outputs;
        outputs = o;
    }
}
static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    struct g_output **pp = &outputs;
    while (*pp) {
        if ((*pp)->name == name) {
            struct g_output *dead = *pp;
            *pp = dead->next;
            if (dead->layer_surface) zwlr_layer_surface_v1_destroy(dead->layer_surface);
            if (dead->surface) wl_surface_destroy(dead->surface);
            if (dead->wl_output) wl_output_destroy(dead->wl_output);
            free(dead);
            return;
        }
        pp = &(*pp)->next;
    }
}
static const struct wl_registry_listener registry_listener = { reg_global, reg_remove };

/* ── main ───────────────────────────────────────────────────────────────── */

/* Startup phase timing. The greeter is the last thing between the boot splash
 * and a usable login, so when it is slow the whole boot looks slow. Printing the
 * elapsed time per phase is the only way to see which one costs, rather than
 * guessing from the outside. */
static double t_start_ms;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void phase(const char *what) {
    fprintf(stderr, "greeter: +%7.1fms %s\n", now_ms() - t_start_ms, what);
}

static GDBusProxy *keyd;
static char key_device[64], key_owner[64], key_state[16];
static bool badge_allowed = false;

static bool key_foreign(void) {
    return keyd && badge_allowed && key_device[0] && key_owner[0] && find_user(key_owner) < 0 &&
           strcmp(key_state, "locked") == 0;
}

static void badge_reply(GObject *source, GAsyncResult *res, gpointer data) {
    GError *err = NULL;
    GVariant *v = g_dbus_proxy_call_finish(G_DBUS_PROXY(source), res, &err);
    badge_opening = false;
    if (!v) {
        char *name = err ? g_dbus_error_get_remote_error(err) : NULL;
        const char *why = _("Couldn't open the Sinty Key.");
        if (name && g_str_has_suffix(name, ".WrongPin")) why = _("Incorrect PIN");
        else if (name && g_str_has_suffix(name, ".Disabled")) why = _("This computer does not open sessions from a Sinty Key.");
        else if (name && g_str_has_suffix(name, ".Unverified")) why = _("Unverified system, the Sinty Key stays locked.");
        else if (name && g_str_has_suffix(name, ".Busy")) why = "A Sinty Key session is already open.";
        else if (name && g_str_has_suffix(name, ".SecurityKeyRequired")) why = _("Insert this Sinty Key's security key and touch it.");
        snprintf(status_text, sizeof status_text, "%s", why);
        status_error = true;
        g_free(name);
        g_clear_error(&err);
        render_all();
        return;
    }
    const char *user = NULL, *ticket = NULL;
    g_variant_get(v, "(&s&s)", &user, &ticket);
    g_strlcpy(badge_ticket, ticket, sizeof badge_ticket);
    g_variant_unref(v);
    restart_authentication();
    render_all();
}

static void badge_open(const char *pin) {
    badge_opening = true;
    snprintf(status_text, sizeof status_text, "%s", _("Opening the Sinty Key…"));
    status_error = false;
    g_dbus_proxy_call(keyd, "Badge", g_variant_new("(ss)", key_device, pin),
                      G_DBUS_CALL_FLAGS_NONE, 60000, NULL, badge_reply, NULL);
}

static void badge_end(void) {
    if (!keyd) return;
    g_dbus_proxy_call(keyd, "EndBadge", NULL, G_DBUS_CALL_FLAGS_NONE, 20000, NULL, NULL, NULL);
}

static bool key_for_selected(void) {
    if (!key_device[0] || n_users == 0) return false;
    return !key_owner[0] || strcmp(key_owner, users[sel_user].username) == 0;
}

static const char *key_text(void) {
    if (key_foreign()) return _("Sinty Key from another computer. Enter its PIN.");
    if (!key_for_selected()) return NULL;
    if (strcmp(key_state, "copy") == 0) return _("This Sinty Key is an older copy. Open it with the recovery code.");
    if (strcmp(key_state, "locked") == 0) return _("Sinty Key connected. Enter your PIN.");
    return _("Sinty Key open");
}

static void keyd_refresh(void) {
    key_device[0] = key_owner[0] = key_state[0] = '\0';
    GVariant *v = keyd ? g_dbus_proxy_get_cached_property(keyd, "Present") : NULL;
    if (v && g_variant_is_of_type(v, G_VARIANT_TYPE("a(ssss)"))) {
        GVariantIter it;
        const char *dev, *id, *owner, *state;
        g_variant_iter_init(&it, v);
        while (g_variant_iter_next(&it, "(&s&s&s&s)", &dev, &id, &owner, &state)) {
            if (key_device[0] && find_user(key_owner) >= 0) break;
            g_strlcpy(key_device, dev, sizeof key_device);
            g_strlcpy(key_owner, owner, sizeof key_owner);
            g_strlcpy(key_state, state, sizeof key_state);
        }
    }
    if (v) g_variant_unref(v);
    GVariant *a = keyd ? g_dbus_proxy_get_cached_property(keyd, "BadgeAllowed") : NULL;
    badge_allowed = a && g_variant_is_of_type(a, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(a);
    if (a) g_variant_unref(a);
    int i = key_owner[0] ? find_user(key_owner) : -1;
    if (i >= 0 && i != sel_user && password_len == 0 && !recovery_mode && !awaiting_auth) {
        sel_user = i;
        restore_session_for_user();
        status_text[0] = '\0';
        restart_authentication();
    }
    render_all();
}

static void keyd_changed(GDBusProxy *proxy, GVariant *changed, GStrv invalidated, gpointer data) {
    keyd_refresh();
}

static void keyd_owner_changed(GObject *proxy, GParamSpec *pspec, gpointer data) {
    keyd_refresh();
}

static void keyd_ready(GObject *source, GAsyncResult *res, gpointer data) {
    keyd = g_dbus_proxy_new_for_bus_finish(res, NULL);
    if (!keyd) return;
    g_signal_connect(keyd, "g-properties-changed", G_CALLBACK(keyd_changed), NULL);
    g_signal_connect(keyd, "notify::g-name-owner", G_CALLBACK(keyd_owner_changed), NULL);
    keyd_refresh();
}

static void keyd_attach(const char *username) {
    if (keyd && key_pin[0] && key_device[0] && strcmp(key_state, "locked") == 0 &&
        (!key_owner[0] || strcmp(key_owner, username) == 0)) {
        g_dbus_proxy_call(keyd, "Attach", g_variant_new("(sss)", key_device, username, key_pin),
                          G_DBUS_CALL_FLAGS_NONE, 20000, NULL, NULL, NULL);
        g_dbus_connection_flush_sync(g_dbus_proxy_get_connection(keyd), NULL, NULL);
    }
    memset(key_pin, 0, sizeof key_pin);
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");
    bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
    bind_textdomain_codeset(GETTEXT_PACKAGE, "UTF-8");
    textdomain(GETTEXT_PACKAGE);
    loginui_gesture_init(&gesture);
    loginui_access_load(&access_options);
    t_start_ms = now_ms();
    phase("main entered");
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--preview") == 0) preview = true;
        if (strcmp(argv[i], "--recovery") == 0) recovery_mode = true;
    }
    if (getenv("SINGULARITY_GREETER_PREVIEW")) preview = true;
    gpu_text = loginui_gpu_notice("/sys");
    channel_label = loginui_update_channel(NULL);
    if (gpu_text) fprintf(stderr, "greeter: %s\n", gpu_text);

    /* Initialize fontconfig explicitly before any cairo text/font use. cairo
     * otherwise auto-inits it on first use and fontconfig prints the "using
     * without calling FcInit()" warning to stderr on every launch. */
    FcInit();
    phase("fontconfig ready");

    struct passwd *me = getpwuid(getuid());
    if (me && me->pw_name) snprintf(current_user, sizeof current_user, "%s", me->pw_name);

    load_users();
    phase("users loaded");
    if (!recovery_mode) load_signin_notice();
    load_sessions();
    phase("sessions loaded");
    restore_last_user();
    phase("last user restored");
    g_dbus_proxy_new_for_bus(G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_NONE, NULL, "dev.sinty.Key1", "/dev/sinty/Key1",
                             "dev.sinty.Key1", NULL, keyd_ready, NULL);
    find_os_logo();
    brand_logo = loginui_load_brand_logo();
    phase("logo loaded");

    if (!preview && !recovery_mode && !greetd_connect()) {
        fprintf(stderr, "greeter: cannot connect to greetd ($GREETD_SOCK)\n");
        return 1;
    }

    phase("greetd connected");
    display = wl_display_connect(NULL);
    if (!display) { fprintf(stderr, "greeter: cannot connect to Wayland display\n"); return 1; }

    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);

    if (!compositor || !shm || !seat || (!preview && !layer_shell) || (preview && !wm_base)) {
        fprintf(stderr, "greeter: compositor missing required globals\n");
        return 1;
    }

    phase("wayland globals bound");
    xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    loginui_keypad_init(&keypad, xkb_keymap, LOGINUI_KEYPAD_LETTERS);
    phase("xkb ready");

    char *live_class = preview || recovery_mode ? NULL : live_staged_class();
    if (live_class) begin_applying_update(strcmp(live_class, "relogin") == 0);
    g_free(live_class);

    if (preview) {
        create_preview_window();
    } else {
        for (struct g_output *o = outputs; o; o = o->next) create_layer_surface(o);
    }
    wl_display_roundtrip(display);

    phase("first surface committed");
    say_field();
    begin_authentication();
    int wfd = wl_display_get_fd(display);
    int last_min = -1;
    GMainContext *ctx = g_main_context_default();
    GPollFD gfds[64];
    while (running) {
        while (wl_display_prepare_read(display) != 0)
            wl_display_dispatch_pending(display);
        wl_display_flush(display);

        gboolean acq = g_main_context_acquire(ctx);
        gint max_pri = 0, gl_timeout = -1;
        int nf = 0;
        if (acq) {
            g_main_context_prepare(ctx, &max_pri);
            nf = g_main_context_query(ctx, max_pri, &gl_timeout, gfds, G_N_ELEMENTS(gfds));
            if (nf > (int)G_N_ELEMENTS(gfds)) nf = G_N_ELEMENTS(gfds);
        }

        struct pollfd pfds[2 + G_N_ELEMENTS(gfds)];
        pfds[0].fd = wfd; pfds[0].events = POLLIN; pfds[0].revents = 0;
        pfds[1].fd = handoff ? -1 : greetd_fd; pfds[1].events = POLLIN; pfds[1].revents = 0;
        for (int i = 0; i < nf; i++) {
            pfds[i + 2].fd = gfds[i].fd;
            pfds[i + 2].events = gfds[i].events;
            pfds[i + 2].revents = 0;
        }

        bool idle_armed = password_len == 0 && !awaiting_auth && !recovery_mode;
        int timeout = handoff || applying_update ? 100
            : loginui_next_wakeup(&gesture, keypad_shown, idle_armed, handoff_now(), 30.0);
        if (gl_timeout >= 0 && gl_timeout < timeout) timeout = gl_timeout;

        int pr = poll(pfds, 2 + nf, timeout);

        if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            wl_display_cancel_read(display);
            running = false;
            break;
        }
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            if (wl_display_read_events(display) < 0) {
                running = false;
                break;
            }
        } else {
            wl_display_cancel_read(display);
        }
        if (wl_display_dispatch_pending(display) < 0) {
            running = false;
            break;
        }

        if (greetd_fd >= 0 && !handoff && pr > 0 && (pfds[1].revents & (POLLIN | POLLHUP))) greetd_handle();
        if (acq) {
            for (int i = 0; i < nf; i++) gfds[i].revents = pfds[i + 2].revents;
            g_main_context_check(ctx, max_pri, gfds, nf);
            g_main_context_dispatch(ctx);
            g_main_context_release(ctx);
        }
        if (handoff_tick()) { running = false; break; }
        if (handoff) continue;
        applying_update_tick();
        cover_tick();
        if (loginui_caret_tick()) render_all();
        if (password_len == 0 && !awaiting_auth && !recovery_mode &&
            loginui_gesture_idle(&gesture, keypad_shown, handoff_now(), 30.0))
            set_cover(1.0);

        time_t now = time(NULL);
        struct tm tm; localtime_r(&now, &tm);
        if (tm.tm_min != last_min) { last_min = tm.tm_min; render_all(); }
    }

    if (wl_display_get_error(display) == 0) wl_display_roundtrip(display);
    return 0;
}
