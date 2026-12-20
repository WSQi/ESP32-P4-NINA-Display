/**
 * @file nina_spotify.c
 * @brief Spotify immersive player page — full-screen album art, glass deck controls, idle management.
 *
 * Layers (bottom to top):
 *   1. lv_image: Album art (720x720 or 640x640 scaled to fill)
 *   2. lv_obj:   Dim overlay (animated opacity; light for the player deck, dark for minimal)
 *   3. lv_obj:   Static top/bottom gradient scrims for legible chrome and idle caption
 *   4. lv_obj:   Glass deck — track title/artist/album, progress + thumb + times, transport discs
 *   5. lv_obj:   Top status/device pills and the right-side vertical volume capsule
 *   6. lv_obj:   Idle caption (bottom-left album/title/artist, slim progress, expand hint)
 *
 * Idle timer hides the overlay after 5s of inactivity; tap anywhere to show.
 * Normal idle keeps a clean bottom-left caption over the bottom scrim; minimal
 * mode returns to album art only. Tapping shows the glass deck; minimal overlay
 * keeps its centered track text with transport hidden.
 * Playback controls send actions via xQueueSend to spotify_action_queue.
 * LVGL refresh rate is throttled to 5000ms when idle, 33ms when active.
 */

#include "nina_spotify.h"
#include "nina_ha.h"
#include "nina_dashboard_internal.h"
#include "display_defs.h"
#include "themes.h"
#include "app_config.h"
#include "spotify_auth.h"
#include "spotify_presence.h"
#include "tasks.h"
#include "nina_empty_state.h"
#include "image_red_remap.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "esp_log.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "nina_idle_indicator.h"

static const char *TAG = "spotify_ui";

/* CJK fallback: Montserrat has no Han glyphs. Common-subset bitmap fonts are
 * chained behind the Spotify label fonts so Chinese track/artist/album text
 * renders. Montserrat still owns the primary metrics, so Latin text, layout and
 * spacing are unchanged; Han glyphs are drawn from the best matching face.
 * The three C font files are generated from Noto Sans CJK SC (SIL OFL) with
 * lv_font_conv: 40 px top-1100, 22 px top-2000, and a 22 px supplement that
 * adds all of GB2312 level 1 plus the traditional characters Noto's top list
 * misses (2/2/1 bpp). */
LV_FONT_DECLARE(lv_font_cjk_40);
LV_FONT_DECLARE(lv_font_cjk_supp_40);
LV_FONT_DECLARE(lv_font_cjk_22);
LV_FONT_DECLARE(lv_font_cjk_rest_22);
LV_FONT_DECLARE(lv_font_montserrat_bold_22);

static lv_font_t s_cjk_40, s_cjk_supp_40, s_cjk_22;
static lv_font_t s_font_48, s_font_36, s_font_28, s_font_26;
static lv_font_t s_font_24, s_font_22, s_font_20, s_font_18, s_font_16;
static lv_font_t s_font_14, s_font_bold_22;

static void spotify_fonts_init(void)
{
    static bool done = false;
    if (done) return;
    done = true;
    /* Chain: Montserrat -> 40 px CJK (top 1100) -> 22 px CJK (top 2000) ->
     * 16 px CJK (next 1500). Covers the 3500 most common Han characters; large
     * title text uses the 40 px face so Chinese titles keep their visual weight
     * next to 48/36 px Montserrat. */
    s_cjk_40 = lv_font_cjk_40;
    s_cjk_40.fallback = &s_cjk_supp_40;
    s_cjk_supp_40 = lv_font_cjk_supp_40;
    s_cjk_supp_40.fallback = &s_cjk_22;
    s_cjk_22 = lv_font_cjk_22;
    s_cjk_22.fallback = &lv_font_cjk_rest_22;
    s_font_48 = lv_font_montserrat_48;
    s_font_36 = lv_font_montserrat_36;
    s_font_28 = lv_font_montserrat_28;
    s_font_26 = lv_font_montserrat_26;
    s_font_24 = lv_font_montserrat_24;
    s_font_22 = lv_font_montserrat_22;
    s_font_20 = lv_font_montserrat_20;
    s_font_18 = lv_font_montserrat_18;
    s_font_16 = lv_font_montserrat_16;
    s_font_14 = lv_font_montserrat_14;
    s_font_bold_22 = lv_font_montserrat_bold_22;
    s_font_48.fallback = &s_cjk_40;
    s_font_36.fallback = &s_cjk_40;
    s_font_28.fallback = &s_cjk_22;
    s_font_26.fallback = &s_cjk_22;
    s_font_24.fallback = &s_cjk_22;
    s_font_22.fallback = &s_cjk_22;
    s_font_20.fallback = &s_cjk_22;
    s_font_18.fallback = &s_cjk_22;
    s_font_16.fallback = &s_cjk_22;
    s_font_14.fallback = &s_cjk_22;
    s_font_bold_22.fallback = &s_cjk_22;
}

/* ── Layout constants ────────────────────────────────────────────────── */

#define IDLE_TIMEOUT_MS_DEFAULT 5000
#define DIM_OPACITY_ACTIVE_MINIMAL 190 /* Minimal overlay: heavily dimmed art behind centered text */
#define DIM_OPACITY_ACTIVE_PLAYER   64 /* Player overlay: keep art visible under glass deck/scrims */
#define DIM_OPACITY_IDLE             0 /* Idle: art stays bright; bottom scrim carries the info */
#define PAGE_EDGE_PAD      (24 + screen_safe_inset())
#define TOP_BAR_Y          (24 + screen_safe_inset() / 2)
#define BTN_SIDE_SIZE       64        /* Prev/next frosted-glass discs */
#define BTN_PLAY_SIZE       96        /* Primary play/pause frosted-glass disc */
#define BTN_ROW_GAP         28        /* Spacing between transport discs */
#define VOL_COL_WIDTH       38        /* Touch lane; visual is an 18 px knob */
#define VOL_COL_PAD_V       12
#define VOL_ICON_WIDTH      24
#define VOL_TRACK_WIDTH     4         /* Matches the progress bar thickness */
#define VOL_TRACK_HEIGHT    (SCREEN_ROUND ? 72 : 88) /* Vertical travel */
#define VOL_COL_HEIGHT      (SCREEN_ROUND ? 132 : 152)
#define VOL_KNOB_PAD        7         /* 18 px knob = track + 2 * pad */
#define VOL_HIT_PAD         11        /* 40 px touch target around the knob */
#define VOL_SYNC_HOLD_MS    4000      /* Keep a local edit until Spotify confirms */
#define REFR_PERIOD_IDLE_MS 5000      /* Slow LVGL refresh when showing static art */
#define REFR_PERIOD_ACTIVE_MS 33      /* Normal ~30fps refresh when controls visible */

/* ── Static widget pointers ──────────────────────────────────────────── */

static lv_obj_t *spotify_page = NULL;
static lv_obj_t *img_album_art = NULL;
static lv_obj_t *dim_overlay = NULL;
static lv_obj_t *top_scrim = NULL;
static lv_obj_t *bottom_scrim = NULL;
static lv_obj_t *spotify_deck = NULL;
static lv_obj_t *now_playing_pill = NULL;
static lv_obj_t *lbl_now_playing = NULL;
static lv_obj_t *np_eq_bar[3] = {NULL, NULL, NULL};
static lv_obj_t *progress_wrap = NULL;
static lv_obj_t *progress_thumb = NULL;
static lv_obj_t *progress_thumb_halo = NULL;
static int progress_bar_value = 0;
static lv_obj_t *idle_info_cont = NULL;
static lv_obj_t *idle_track_title = NULL;
static lv_obj_t *idle_artist_name = NULL;
static lv_obj_t *idle_album_name = NULL;
static lv_obj_t *idle_progress = NULL;
static lv_obj_t *idle_expand_hint = NULL;
static lv_obj_t *lbl_idle_expand = NULL;
static lv_obj_t *track_info_cont = NULL;
static lv_obj_t *lbl_track_title = NULL;
static lv_obj_t *lbl_track_subtitle = NULL;
static lv_obj_t *lbl_artist_name = NULL;
static lv_obj_t *lbl_album_name = NULL;
static lv_obj_t *controls_zone = NULL;  /* Transparent click-absorber for bottom area */
static lv_obj_t *btn_row = NULL;
static lv_obj_t *btn_prev = NULL;
static lv_obj_t *btn_play_pause = NULL;
static lv_obj_t *btn_next = NULL;
static lv_obj_t *lbl_prev = NULL;
static lv_obj_t *lbl_play_pause = NULL;
static lv_obj_t *lbl_next = NULL;
static lv_obj_t *gloss_prev = NULL;
static lv_obj_t *gloss_play_pause = NULL;
static lv_obj_t *gloss_next = NULL;
static lv_obj_t *bar_progress = NULL;
static lv_obj_t *lbl_time_elapsed = NULL;
static lv_obj_t *lbl_time_total = NULL;
static lv_obj_t *volume_col = NULL;
static lv_obj_t *lbl_volume_icon = NULL;
static lv_obj_t *volume_slider = NULL;
static int volume_pending_value = -1;        /* -1 = no local edit in flight */
static int64_t volume_pending_until_ms = 0;  /* release hold for stale polls */

/* Minimal mode widgets (overlay content shown instead of controls when tapped) */
static lv_obj_t *minimal_info_cont = NULL;     /* Centered flex container */
static lv_obj_t *minimal_track_title = NULL;
static lv_obj_t *minimal_track_subtitle = NULL;
static lv_obj_t *minimal_artist_name = NULL;
static lv_obj_t *minimal_album_name = NULL;
static lv_obj_t *minimal_progress = NULL;      /* Optional thin progress bar */

/* Status panel — text-based setup/connecting indicator (replaces logo).
 * Page-owned so it persists as the empty/connecting state; drawn on top. */
static lv_obj_t *status_panel = NULL;
static lv_obj_t *status_title = NULL;
static lv_obj_t *status_subtitle = NULL;

/* Shared empty-state overlay for the nothing-playing idle state (IDLE-03, Plan 01). */
static lv_obj_t *idle_empty_state = NULL;

/* ── Connect device selector (on-device picker) ──────────────────────── */
#define DEVICE_ROWS (SPOTIFY_MAX_DEVICES + 1)   /* +1 = "Active device" row */
static lv_obj_t *device_pill = NULL;            /* Small icon + name button */
static lv_obj_t *device_pill_icon = NULL;
static lv_obj_t *lbl_device_pill = NULL;
static lv_obj_t *lbl_device_chevron = NULL;
static lv_obj_t *device_picker = NULL;          /* Full-screen backdrop */
static lv_obj_t *device_picker_panel = NULL;
static lv_obj_t *device_picker_title = NULL;
static lv_obj_t *device_picker_hint = NULL;
static lv_obj_t *device_picker_rows = NULL;
static lv_obj_t *device_row[DEVICE_ROWS];
static lv_obj_t *device_row_icon[DEVICE_ROWS];
static lv_obj_t *device_row_name[DEVICE_ROWS];
static lv_obj_t *device_row_check[DEVICE_ROWS];
static bool device_picker_open = false;
static bool device_fetch_pending = false;

/* Local Cast / Android TV / AirPlay players mirrored from the HA dashboard
 * poller. Shown under THIS HOME so this page can start playback on devices that
 * Spotify's Web API does not (yet) expose as Connect endpoints. */
#define LOCAL_DEVICE_ROWS HA_LOCAL_MEDIA_MAX
static lv_obj_t *local_header = NULL;
static lv_obj_t *local_row[LOCAL_DEVICE_ROWS];
static lv_obj_t *local_row_name[LOCAL_DEVICE_ROWS];
static lv_obj_t *local_row_tag[LOCAL_DEVICE_ROWS];
static ha_local_media_t local_list[HA_LOCAL_MEDIA_MAX];
static int      local_count = 0;
static uint32_t local_gen = 0;
static char     local_wait_name[HA_LOCAL_MEDIA_NAME_LEN]; /* launching here */
static int64_t  local_wait_ms = 0;
static int64_t  local_refresh_ms = 0;
static lv_timer_t *local_timer = NULL;

static lv_timer_t *idle_timer = NULL;
static bool is_idle = true;
static bool is_playing = false;
static bool has_art = false;               /* True once album art has been set */
static bool has_received_data = false;     /* True once first API response received */
static uint8_t *current_art_buf = NULL;    /* Owned RGB565 buffer */
static lv_image_dsc_t art_dsc;             /* Persistent image descriptor */

/* ── Forward declarations ────────────────────────────────────────────── */

static void create_track_info_container(void);
static void create_controls(void);
static void create_minimal_widgets(void);
static void create_idle_widgets(void);
static void create_now_playing_pill(void);
static void create_scrims(void);
static void create_status_panel(void);
static void create_device_selector(void);
static void position_volume_rail(void);
static void progress_thumb_update(int bar_val);
static void spotify_status_set(const char *title, const char *subtitle);
static void spotify_status_hide(void);
static void spotify_status_refresh(void);
static void set_idle_state(bool idle);
static void dim_anim_cb(void *var, int32_t value);
static void idle_timer_cb(lv_timer_t *timer);
static void page_touch_cb(lv_event_t *e);
static void play_pause_click_cb(lv_event_t *e);
static void prev_click_cb(lv_event_t *e);
static void next_click_cb(lv_event_t *e);
static void volume_slider_cb(lv_event_t *e);
static void volume_col_click_cb(lv_event_t *e);
static void device_pill_click_cb(lv_event_t *e);
static void device_picker_close(void);
static void device_picker_rebuild(void);
static void device_pill_update(void);
static void set_refr_period(uint32_t period_ms);

/* ── Helpers ─────────────────────────────────────────────────────────── */

static void set_refr_period(uint32_t period_ms)
{
    lv_timer_t *timer = lv_display_get_refr_timer(lv_display_get_default());
    if (timer) {
        lv_timer_set_period(timer, period_ms);
    }
}

/* ── Status panel (setup / connecting state) ─────────────────────────── */

/** Show the status panel with the given title and (optional) subtitle.
 *  A NULL/empty subtitle hides the subtitle label. Panel is brought to the
 *  foreground so it draws above album art and the dim overlay. */
static void spotify_status_set(const char *title, const char *subtitle)
{
    if (!status_panel) return;
    if (status_title) lv_label_set_text(status_title, title ? title : "");
    if (status_subtitle) {
        if (subtitle && subtitle[0]) {
            lv_label_set_text(status_subtitle, subtitle);
            lv_obj_remove_flag(status_subtitle, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(status_subtitle, "");
            lv_obj_add_flag(status_subtitle, LV_OBJ_FLAG_HIDDEN);
        }
    }
    lv_obj_remove_flag(status_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(status_panel);
}

static void spotify_status_hide(void)
{
    if (status_panel) lv_obj_add_flag(status_panel, LV_OBJ_FLAG_HIDDEN);
}

/** Compute the current setup/connection state from auth + config and either
 *  show the matching status text or hide the panel (when art is showing or
 *  authorized playback data has arrived). */
static void spotify_status_refresh(void)
{
    if (!status_panel) return;

    const app_config_t *cfg = app_config_get();
    spotify_auth_state_t state = spotify_auth_get_state();

    /* Presence pause overrides album art and the normal authorized state. The
     * account is still linked, but its person is away/unknown so the poller has
     * stopped and the page must not look like a normal now-playing screen. */
    if (cfg->spotify_enabled && state == SPOTIFY_AUTH_AUTHORIZED &&
        (!spotify_presence_account_active() || spotify_presence_is_suspended())) {
        char title[64];
        char sub[96];
        spotify_presence_get_pause_message(title, sizeof(title),
                                           sub, sizeof(sub));
        spotify_status_set(title, sub);
        return;
    }

    /* Art present, or data received while playing -> nothing to announce. */
    if (has_art) {
        spotify_status_hide();
        return;
    }

    if (cfg->spotify_client_id[0] == '\0') {
        spotify_status_set("Spotify Not Set Up", "Add your Client ID in the web UI");
        return;
    }

    switch (state) {
        case SPOTIFY_AUTH_NONE:
            spotify_status_set("Spotify Not Connected", "Link your account in the web UI");
            return;
        case SPOTIFY_AUTH_ERROR:
            spotify_status_set("Spotify Sign-In Needed", "Re-link your account in the web UI");
            return;
        case SPOTIFY_AUTH_AUTHORIZED:
        default:
            if (!has_received_data) {
                spotify_status_set("Connecting to Spotify...", "");
                return;
            }
            /* Authorized and data has arrived (nothing-playing handled by the
             * existing track_info_cont path) — keep the panel hidden. */
            spotify_status_hide();
            return;
    }
}

/** Update label text only if it changed — avoids restarting scroll animation. */
static void label_set_text_if_changed(lv_obj_t *label, const char *text)
{
    const char *cur = lv_label_get_text(label);
    if (cur && strcmp(cur, text) == 0) return;
    lv_label_set_text(label, text);
}

/** Copy and uppercase ASCII text (album captions use uppercase styling). */
static void uppercase_copy(const char *src, char *out, size_t out_size)
{
    if (!out || out_size == 0) return;
    if (!src) src = "";
    size_t i = 0;
    for (; src[i] && i + 1 < out_size; i++) {
        char c = src[i];
        out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    out[i] = '\0';
}

/** Check if text inside parentheses/brackets contains a version/edition keyword.
 *  Case-insensitive substring match against common Spotify metadata suffixes. */
static bool is_version_keyword(const char *start, size_t len)
{
    static const char *keywords[] = {
        "remaster", "remix", "live", "edit", "version", "deluxe", "mix",
        "acoustic", "demo", "mono", "stereo", "anniversary", "bonus",
        "extended", "radio", "single", "original", "alternate", "session",
        "stripped", "instrumental", "explicit", "clean", "feat", "from", NULL
    };
    /* Build a lowercase copy for case-insensitive search */
    char lower[128];
    size_t clen = len < sizeof(lower) - 1 ? len : sizeof(lower) - 1;
    for (size_t i = 0; i < clen; i++) {
        lower[i] = (start[i] >= 'A' && start[i] <= 'Z') ? start[i] + 32 : start[i];
    }
    lower[clen] = '\0';

    for (const char **kw = keywords; *kw; kw++) {
        if (strstr(lower, *kw)) return true;
    }
    return false;
}

/** Split track title at " - " or before "("/"[" (only if it contains a version keyword)
 *  into main + subtitle buffers.  Parentheses that are part of the song name
 *  (e.g., "Don't You (Forget About Me)") are left in the title. */
static void split_track_title(const char *raw, char *main_out, size_t main_size,
                               char *sub_out, size_t sub_size)
{
    if (!raw || !main_out || main_size == 0) return;
    if (sub_out && sub_size > 0) sub_out[0] = '\0';

    /* Rule 1: split at " - " (version/remaster separator) */
    const char *sep = strstr(raw, " - ");
    if (sep) {
        size_t prefix_len = (size_t)(sep - raw);
        if (prefix_len < main_size) {
            memcpy(main_out, raw, prefix_len);
            main_out[prefix_len] = '\0';
            const char *after = sep + 3; /* skip " - " */
            if (sub_out && sub_size > 0) {
                strncpy(sub_out, after, sub_size - 1);
                sub_out[sub_size - 1] = '\0';
            }
            return;
        }
    }

    /* Rule 2: split before '(' or '[' only if contents match a version keyword */
    const char *p = raw;
    while (*p) {
        if (*p == '(' || *p == '[') {
            char close = (*p == '(') ? ')' : ']';
            const char *end = strchr(p + 1, close);
            size_t inner_len = end ? (size_t)(end - p - 1) : strlen(p + 1);
            if (is_version_keyword(p + 1, inner_len)) {
                size_t prefix_len = (size_t)(p - raw);
                while (prefix_len > 0 && raw[prefix_len - 1] == ' ') prefix_len--;
                if (prefix_len < main_size) {
                    memcpy(main_out, raw, prefix_len);
                    main_out[prefix_len] = '\0';
                    if (sub_out && sub_size > 0) {
                        strncpy(sub_out, p, sub_size - 1);
                        sub_out[sub_size - 1] = '\0';
                    }
                    return;
                }
            }
        }
        p++;
    }

    /* Fallback: copy as-is, no subtitle */
    strncpy(main_out, raw, main_size - 1);
    main_out[main_size - 1] = '\0';
}

/** Split album name before "(" or "[" for wrapped display. */
static void split_album_name(const char *raw, char *out, size_t out_size)
{
    if (!raw || !out || out_size == 0) return;

    const char *p = raw;
    while (*p && *p != '(' && *p != '[') p++;
    if (*p) {
        size_t prefix_len = (size_t)(p - raw);
        while (prefix_len > 0 && raw[prefix_len - 1] == ' ') prefix_len--;
        if (prefix_len + 1 < out_size) {
            memcpy(out, raw, prefix_len);
            out[prefix_len] = '\n';
            size_t tail_len = strlen(p);
            size_t remain = out_size - prefix_len - 1;
            if (tail_len >= remain) tail_len = remain - 1;
            memcpy(out + prefix_len + 1, p, tail_len);
            out[prefix_len + 1 + tail_len] = '\0';
            return;
        }
    }

    strncpy(out, raw, out_size - 1);
    out[out_size - 1] = '\0';
}

/** Apply scroll or wrap mode to all track info labels based on config. */
static void apply_label_long_mode(void)
{
    bool scroll = app_config_get()->spotify_scroll_text;

    lv_label_long_mode_t mode = scroll ? LV_LABEL_LONG_SCROLL_CIRCULAR
                                       : LV_LABEL_LONG_WRAP;
    lv_obj_t *active_labels[] = {
        lbl_track_title, lbl_track_subtitle, lbl_artist_name, lbl_album_name,
        minimal_track_title, minimal_track_subtitle, minimal_artist_name,
        minimal_album_name,
    };
    for (size_t i = 0; i < sizeof(active_labels) / sizeof(active_labels[0]); i++) {
        lv_obj_t *label = active_labels[i];
        if (!label) continue;
        lv_label_set_long_mode(label, mode);
        if (scroll) lv_obj_set_style_anim_duration(label,
            lv_anim_speed_clamped(60, 1000, 20000), 0);
    }

    /* The idle caption is deliberately static while the refresh timer is
     * throttled to 5 s, so it always uses a single-line ellipsis. */
    lv_obj_t *idle_labels[] = {
        idle_track_title, idle_artist_name, idle_album_name,
    };
    for (size_t i = 0; i < sizeof(idle_labels) / sizeof(idle_labels[0]); i++) {
        if (idle_labels[i]) lv_label_set_long_mode(idle_labels[i], LV_LABEL_LONG_DOT);
    }

    /* Height overflow protection. The deck card lives in the lower part of
     * the screen, so cap wrapped text to a two-line block (never let a very
     * long title push the transport row off-screen). */
    if (track_info_cont) {
        if (scroll)
            lv_obj_set_style_max_height(track_info_cont, LV_SIZE_CONTENT, 0);
        else
            lv_obj_set_style_max_height(track_info_cont, 170, 0);
    }
    if (minimal_info_cont) {
        if (scroll)
            lv_obj_set_style_max_height(minimal_info_cont, LV_SIZE_CONTENT, 0);
        else
            lv_obj_set_style_max_height(minimal_info_cont, 400, 0);
    }
}

/* ── Page creation ───────────────────────────────────────────────────── */

lv_obj_t *spotify_page_create(lv_obj_t *parent)
{
    spotify_fonts_init();
    spotify_page = lv_obj_create(parent);
    lv_obj_set_size(spotify_page, screen_size(), screen_size());
    /* Full bleed: the album art fills the panel edge to edge. Centring rather
     * than negating a literal pad, so the root stays on the panel centre
     * whatever main_cont's pad is. On square a 720 root centred in the 688
     * content box lands at (-16,-16), exactly what the literal produced. */
    lv_obj_center(spotify_page);
    lv_obj_set_style_pad_all(spotify_page, 0, 0);
    lv_obj_set_style_border_width(spotify_page, 0, 0);
    lv_obj_set_style_radius(spotify_page, 0, 0);
    lv_obj_set_style_bg_color(spotify_page, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(spotify_page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(spotify_page, LV_OBJ_FLAG_SCROLLABLE);

    /* 1. Album art image (full-screen, scaled from top-left to fill 720x720) */
    img_album_art = lv_image_create(spotify_page);
    lv_obj_set_pos(img_album_art, 0, 0);
    lv_image_set_pivot(img_album_art, 0, 0);
    lv_obj_add_flag(img_album_art, LV_OBJ_FLAG_HIDDEN); /* Hidden until art arrives */

    has_art = false;

    /* 2. Dim overlay (semi-transparent black, animated) */
    dim_overlay = lv_obj_create(spotify_page);
    lv_obj_set_size(dim_overlay, screen_size(), screen_size());
    lv_obj_set_style_bg_color(dim_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(dim_overlay, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(dim_overlay, 0, 0);
    lv_obj_set_style_radius(dim_overlay, 0, 0);
    lv_obj_remove_flag(dim_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(dim_overlay, LV_OBJ_FLAG_CLICKABLE);

    /* 2b. Static cinematic scrims: subtle top darkening for the status pills,
     * and a bottom gradient so idle text and the glass deck always read. */
    create_scrims();

    /* 3. Glass control deck (track info + progress + transport) */
    create_track_info_container();

    /* 4. Progress bar + time labels + buttons + volume capsule */
    create_controls();

    /* 4b. Top-left status pill */
    create_now_playing_pill();

    /* 5. Minimal mode widgets and the new idle caption (hidden by default) */
    create_minimal_widgets();
    create_idle_widgets();

    /* 6. Status panel — text-based setup/connecting indicator, created last so
     * it draws above album art and the dim overlay. Hidden until needed. */
    create_status_panel();

    /* 7. Nothing-playing idle empty-state (IDLE-03).  Created after the status
     * panel so it layers on top.  Hidden until nina_spotify_set_idle() fires. */
    idle_empty_state = nina_empty_state_create(spotify_page,
                                               ICON_MUSIC_OFF,
                                               "Nothing Playing",
                                               "Start playback in Spotify",
                                               0);
    if (idle_empty_state) {
        lv_obj_move_foreground(idle_empty_state);
        lv_obj_add_flag(idle_empty_state, LV_OBJ_FLAG_FLOATING);
        lv_obj_set_size(idle_empty_state, LV_PCT(100), LV_PCT(100));
        lv_obj_set_pos(idle_empty_state, 0, 0);
        /* Opaque black backdrop so the status panel does not bleed through
         * (BUG-1 fix: mirrors stale_overlay bg_color/bg_opa pattern). */
        lv_obj_set_style_bg_color(idle_empty_state, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(idle_empty_state, LV_OPA_COVER, 0);
    }

    /* 8. Connect device selector — small pill + picker, above everything. */
    create_device_selector();

    /* Touch handler on entire page */
    lv_obj_add_event_cb(spotify_page, page_touch_cb, LV_EVENT_CLICKED, NULL);

    /* Idle timer (paused initially, started when page shown).
     * Timeout comes from config; 0 = never auto-hide. */
    uint8_t timeout_s = app_config_get()->spotify_overlay_timeout_s;
    uint32_t timeout_ms = timeout_s > 0 ? (uint32_t)timeout_s * 1000 : IDLE_TIMEOUT_MS_DEFAULT;
    idle_timer = lv_timer_create(idle_timer_cb, timeout_ms, NULL);
    lv_timer_pause(idle_timer);

    /* Apply the initial state explicitly (the static is_idle starts true, so
     * flip it to force the show/hide pass for the freshly built widgets). */
    is_idle = false;
    set_idle_state(true);

    nina_idle_indicator_create(spotify_page, LV_ALIGN_BOTTOM_MID, false);

    /* Show the correct setup/connecting status immediately. */
    spotify_status_refresh();

    return spotify_page;
}

/* ── Background scrims ───────────────────────────────────────────────── */

static void style_scrim(lv_obj_t *obj, lv_opa_t top_opa, lv_opa_t bottom_opa)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_bg_color(obj, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_color(obj, lv_color_black(), 0);
    lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_opa(obj, top_opa, 0);
    lv_obj_set_style_bg_grad_opa(obj, bottom_opa, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
}

static void create_scrims(void)
{
    top_scrim = lv_obj_create(spotify_page);
    style_scrim(top_scrim, 130, LV_OPA_TRANSP);
    lv_obj_set_size(top_scrim, screen_size(), 170 + screen_safe_inset());
    lv_obj_set_pos(top_scrim, 0, 0);

    bottom_scrim = lv_obj_create(spotify_page);
    style_scrim(bottom_scrim, LV_OPA_TRANSP, 228);
    lv_obj_set_size(bottom_scrim, screen_size(), (screen_size() * 60) / 100);
    lv_obj_align(bottom_scrim, LV_ALIGN_BOTTOM_MID, 0, 0);
}

/* ── Glass control deck + track info ─────────────────────────────────── */

static void create_track_info_container(void)
{
    /* Floating bottom glass card. Auto-height keeps round panels usable when
     * wrapped titles grow taller; the card grows upward from the bottom. */
    spotify_deck = lv_obj_create(spotify_page);
    lv_obj_remove_style_all(spotify_deck);
    lv_obj_set_width(spotify_deck, screen_size() - 2 * PAGE_EDGE_PAD);
    lv_obj_set_height(spotify_deck, LV_SIZE_CONTENT);
    lv_obj_align(spotify_deck, LV_ALIGN_BOTTOM_MID, 0, -PAGE_EDGE_PAD);
    lv_obj_set_style_radius(spotify_deck, 28, 0);
    lv_obj_set_style_bg_color(spotify_deck, lv_color_hex(0x16191F), 0);
    lv_obj_set_style_bg_opa(spotify_deck, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_color(spotify_deck, lv_color_hex(0x090B10), 0);
    lv_obj_set_style_bg_grad_dir(spotify_deck, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_opa(spotify_deck, 225, 0);
    lv_obj_set_style_bg_grad_opa(spotify_deck, 245, 0);
    lv_obj_set_style_border_width(spotify_deck, 1, 0);
    lv_obj_set_style_border_color(spotify_deck, lv_color_white(), 0);
    lv_obj_set_style_border_opa(spotify_deck, 34, 0);
    lv_obj_set_style_pad_top(spotify_deck, 22, 0);
    lv_obj_set_style_pad_bottom(spotify_deck, 22, 0);
    lv_obj_set_style_pad_left(spotify_deck, 26, 0);
    lv_obj_set_style_pad_right(spotify_deck, 26, 0);
    lv_obj_set_style_pad_row(spotify_deck, 0, 0);
    lv_obj_set_flex_flow(spotify_deck, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(spotify_deck, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(spotify_deck, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(spotify_deck, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(spotify_deck, LV_OBJ_FLAG_HIDDEN);

    track_info_cont = lv_obj_create(spotify_deck);
    lv_obj_remove_style_all(track_info_cont);
    lv_obj_set_width(track_info_cont, LV_PCT(100));
    lv_obj_set_height(track_info_cont, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(track_info_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(track_info_cont, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(track_info_cont, 0, 0);
    lv_obj_set_style_pad_row(track_info_cont, 0, 0);
    lv_obj_remove_flag(track_info_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(track_info_cont, LV_OBJ_FLAG_CLICKABLE);

    /* Track title — large white, left aligned, tight tracking */
    lbl_track_title = lv_label_create(track_info_cont);
    lv_label_set_text(lbl_track_title, "");
    lv_obj_set_style_text_font(lbl_track_title, &s_font_48, 0);
    lv_obj_set_style_text_color(lbl_track_title, lv_color_white(), 0);
    lv_obj_set_style_text_align(lbl_track_title, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_letter_space(lbl_track_title, -1, 0);
    lv_obj_set_width(lbl_track_title, LV_PCT(100));

    /* Track subtitle (smaller, for remaster/edition info in wrap mode) */
    lbl_track_subtitle = lv_label_create(track_info_cont);
    lv_label_set_text(lbl_track_subtitle, "");
    lv_obj_set_style_text_font(lbl_track_subtitle, &s_font_28, 0);
    lv_obj_set_style_text_color(lbl_track_subtitle, lv_color_hex(0x9CA3AF), 0);
    lv_obj_set_style_text_align(lbl_track_subtitle, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_margin_top(lbl_track_subtitle, 2, 0);
    lv_obj_set_width(lbl_track_subtitle, LV_PCT(100));
    lv_obj_add_flag(lbl_track_subtitle, LV_OBJ_FLAG_HIDDEN);

    /* Artist name — semibold, bright neutral */
    lbl_artist_name = lv_label_create(track_info_cont);
    lv_label_set_text(lbl_artist_name, "");
    lv_obj_set_style_text_font(lbl_artist_name, &s_font_bold_22, 0);
    lv_obj_set_style_text_color(lbl_artist_name, lv_color_hex(0xD6DBE3), 0);
    lv_obj_set_style_text_align(lbl_artist_name, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_margin_top(lbl_artist_name, 6, 0);
    lv_obj_set_width(lbl_artist_name, LV_PCT(100));

    /* Album name — small uppercase caption, letter-spaced */
    lbl_album_name = lv_label_create(track_info_cont);
    lv_label_set_text(lbl_album_name, "");
    lv_obj_set_style_text_font(lbl_album_name, &s_font_14, 0);
    lv_obj_set_style_text_color(lbl_album_name, lv_color_hex(0x8F96A1), 0);
    lv_obj_set_style_text_align(lbl_album_name, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_letter_space(lbl_album_name, 2, 0);
    lv_obj_set_style_margin_top(lbl_album_name, 5, 0);
    lv_obj_set_width(lbl_album_name, LV_PCT(100));

    apply_label_long_mode();
}

/* ── Progress bar + time labels + buttons ────────────────────────────── */

/* Frosted-glass transport styling. Every colour here is restricted to white
 * shades on standard themes (Spotify-branded chrome) and red shades on Red
 * Night; the glass is built from an alpha-gradient fill, a 1 px rim, and a
 * soft top sheen layer — no drop shadow, since LVGL renders blurred shadows
 * for circular widgets with visible square corners. */
static lv_style_transition_dsc_t s_btn_transition;
static bool s_btn_transition_ready = false;

static void glass_transition_init(void)
{
    if (s_btn_transition_ready) return;
    static const lv_style_prop_t props[] = {
        LV_STYLE_BG_MAIN_OPA, LV_STYLE_BG_GRAD_OPA, LV_STYLE_BORDER_OPA,
        LV_STYLE_TEXT_OPA, LV_STYLE_PROP_INV
    };
    lv_style_transition_dsc_init(&s_btn_transition, props,
                                 lv_anim_path_ease_out, 140, 0, NULL);
    s_btn_transition_ready = true;
}

static void style_transport_button(lv_obj_t *btn, lv_obj_t *icon,
                                   lv_obj_t *gloss, bool primary)
{
    if (!btn) return;

    bool red = theme_is_red_night(current_theme);
    lv_color_t fill = red ? lv_color_hex(current_theme->bento_border)
                          : lv_color_white();
    lv_color_t fill_end = red ? fill
                              : (primary ? lv_color_hex(0xE4EAF7)
                                         : lv_color_white());
    lv_color_t rim = red ? lv_color_hex(current_theme->text_color)
                         : lv_color_white();
    lv_color_t icon_c = primary
        ? (red ? lv_color_hex(current_theme->text_color)
               : lv_color_hex(0x101319))
        : (red ? lv_color_hex(current_theme->text_color) : lv_color_white());
    lv_color_t sheen_c = red ? lv_color_hex(current_theme->text_color)
                             : lv_color_white();

    lv_opa_t main_opa, grad_opa, rim_opa, sheen_opa;
    lv_opa_t pressed_main, pressed_grad, pressed_rim;
    if (primary) {
        if (red) {
            main_opa = 190; grad_opa = 130; rim_opa = 195; sheen_opa = 85;
            pressed_main = 230; pressed_grad = 175; pressed_rim = 255;
        } else {
            main_opa = 255; grad_opa = 245; rim_opa = 255; sheen_opa = 85;
            pressed_main = 255; pressed_grad = 255; pressed_rim = 255;
        }
    } else {
        if (red) {
            main_opa = 66; grad_opa = 18; rim_opa = 105; sheen_opa = 60;
            pressed_main = 105; pressed_grad = 36; pressed_rim = 170;
        } else {
            main_opa = 34; grad_opa = 12; rim_opa = 52; sheen_opa = 28;
            pressed_main = 72; pressed_grad = 28; pressed_rim = 112;
        }
    }

    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, fill, 0);
    lv_obj_set_style_bg_main_opa(btn, main_opa, 0);
    lv_obj_set_style_bg_grad_dir(btn, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_grad_color(btn, fill_end, 0);
    lv_obj_set_style_bg_grad_opa(btn, grad_opa, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, rim, 0);
    lv_obj_set_style_border_opa(btn, rim_opa, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_outline_width(btn, 0, 0);
    lv_obj_set_style_bg_main_opa(btn, pressed_main, LV_STATE_PRESSED);
    lv_obj_set_style_bg_grad_opa(btn, pressed_grad, LV_STATE_PRESSED);
    lv_obj_set_style_border_opa(btn, pressed_rim, LV_STATE_PRESSED);

    glass_transition_init();
    lv_obj_set_style_transition(btn, &s_btn_transition, 0);

    if (gloss) {
        lv_obj_set_style_bg_color(gloss, sheen_c, 0);
        lv_obj_set_style_bg_grad_color(gloss, sheen_c, 0);
        lv_obj_set_style_bg_main_opa(gloss, sheen_opa, 0);
        lv_obj_set_style_bg_grad_opa(gloss, LV_OPA_TRANSP, 0);
    }
    if (icon) {
        lv_obj_set_style_text_color(icon, icon_c, 0);
    }
}

/* Volume slider palette: matches the progress line (white/gray in standard
 * themes, red chrome in Red Night) so it reads as part of the same control
 * stack instead of a separate card. */
static void style_volume_control(void)
{
    if (!volume_slider) return;

    bool red = theme_is_red_night(current_theme);
    lv_color_t track_c = red ? lv_color_hex(current_theme->bento_border)
                             : lv_color_hex(0x4A505A);
    lv_color_t fill_c  = red ? lv_color_hex(current_theme->progress_color)
                             : lv_color_hex(current_theme ? current_theme->progress_color
                                                          : 0x2563eb);
    lv_color_t knob_c  = red ? lv_color_hex(current_theme->text_color)
                             : lv_color_white();
    lv_color_t icon_c  = red ? lv_color_hex(current_theme->label_color)
                             : lv_color_hex(0xC4C9D2);

    lv_obj_set_style_bg_color(volume_slider, track_c, LV_PART_MAIN);
    lv_obj_set_style_bg_color(volume_slider, fill_c, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(volume_slider, knob_c, LV_PART_KNOB);
    if (lbl_volume_icon) {
        lv_obj_set_style_text_color(lbl_volume_icon, icon_c, 0);
    }
}

static const char *volume_icon_symbol(int volume)
{
    if (volume <= 0) return LV_SYMBOL_MUTE;
    if (volume < 50) return LV_SYMBOL_VOLUME_MID;
    return LV_SYMBOL_VOLUME_MAX;
}

static void volume_update_icon(int volume)
{
    if (!lbl_volume_icon) return;
    label_set_text_if_changed(lbl_volume_icon, volume_icon_symbol(volume));
}

static void restart_idle_timer(void)
{
    if (is_idle || !idle_timer) return;
    uint8_t timeout_s = app_config_get()->spotify_overlay_timeout_s;
    if (timeout_s == 0) return;
    lv_timer_set_period(idle_timer, (uint32_t)timeout_s * 1000);
    lv_timer_reset(idle_timer);
    lv_timer_resume(idle_timer);
}

/* Soft specular sheen across the upper half of a glass disc. Created before
 * the icon so the glyph stays crisp above the highlight; non-clickable so
 * taps fall through to the button. */
static lv_obj_t *create_glass_sheen(lv_obj_t *parent, int size, bool primary)
{
    lv_obj_t *gloss = lv_obj_create(parent);
    lv_obj_remove_style_all(gloss);
    lv_obj_remove_flag(gloss, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(gloss, size * 76 / 100,
                    size * (primary ? 42 : 46) / 100);
    lv_obj_align(gloss, LV_ALIGN_TOP_MID, 0, primary ? 6 : 4);
    lv_obj_set_style_radius(gloss, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(gloss, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(gloss, lv_color_white(), 0);
    lv_obj_set_style_bg_grad_dir(gloss, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_grad_color(gloss, lv_color_white(), 0);
    lv_obj_set_style_bg_main_opa(gloss, 72, 0);
    lv_obj_set_style_bg_grad_opa(gloss, LV_OPA_TRANSP, 0);
    return gloss;
}

static void create_glass_button(lv_obj_t *parent, lv_obj_t **btn_out,
                                lv_obj_t **lbl_out, lv_obj_t **gloss_out,
                                int size, const char *symbol,
                                const lv_font_t *font, bool primary,
                                lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, size / 2, 0);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *gloss = create_glass_sheen(btn, size, primary);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, symbol);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_center(lbl);

    style_transport_button(btn, lbl, gloss, primary);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    *btn_out = btn;
    *lbl_out = lbl;
    *gloss_out = gloss;
}

static void progress_thumb_update(int bar_val)
{
    if (bar_val < 0) bar_val = 0;
    if (bar_val > 1000) bar_val = 1000;
    progress_bar_value = bar_val;
    if (bar_progress) lv_bar_set_value(bar_progress, bar_val, LV_ANIM_ON);
    if (!progress_thumb || !progress_wrap) return;

    lv_obj_update_layout(bar_progress);
    lv_coord_t w = lv_obj_get_width(bar_progress);
    lv_coord_t h = lv_obj_get_height(bar_progress);
    if (w <= 0) return;
    lv_coord_t x = (lv_coord_t)(((int64_t)w * bar_val + 500) / 1000);
    lv_coord_t cy = lv_obj_get_y(bar_progress) + h / 2;
    lv_obj_set_pos(progress_thumb, x - 8, cy - 8);
    if (progress_thumb_halo) {
        lv_obj_set_pos(progress_thumb_halo, x - 13, cy - 13);
    }
}

static void position_volume_rail(void)
{
    if (!volume_col || !spotify_deck) return;
    lv_obj_update_layout(spotify_deck);
    lv_obj_align_to(volume_col, spotify_deck, LV_ALIGN_OUT_TOP_RIGHT, -6, -14);
}

static void create_controls(void)
{
    /* Transparent content stack inside the glass deck. The deck itself is
     * clickable, so taps on its empty surface are absorbed instead of
     * toggling the overlay through the page click handler. */
    controls_zone = lv_obj_create(spotify_deck);
    lv_obj_remove_style_all(controls_zone);
    lv_obj_set_width(controls_zone, LV_PCT(100));
    lv_obj_set_height(controls_zone, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(controls_zone, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(controls_zone, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(controls_zone, 0, 0);
    lv_obj_set_style_pad_row(controls_zone, 0, 0);
    lv_obj_remove_flag(controls_zone, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(controls_zone, LV_OBJ_FLAG_CLICKABLE);

    /* Progress block: track + thumb/halo + elapsed/total row. Plain absolute
     * layout keeps the decorative thumb/halo out of the flex flow. */
    progress_wrap = lv_obj_create(controls_zone);
    lv_obj_remove_style_all(progress_wrap);
    lv_obj_set_width(progress_wrap, LV_PCT(100));
    lv_obj_set_height(progress_wrap, 46);
    lv_obj_set_style_pad_all(progress_wrap, 0, 0);
    lv_obj_set_style_margin_top(progress_wrap, 8, 0);
    lv_obj_add_flag(progress_wrap, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_remove_flag(progress_wrap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(progress_wrap, LV_OBJ_FLAG_CLICKABLE);

    bar_progress = lv_bar_create(progress_wrap);
    lv_obj_set_width(bar_progress, LV_PCT(100));
    lv_obj_set_height(bar_progress, 6);
    lv_obj_set_pos(bar_progress, 0, 10);
    lv_obj_set_style_radius(bar_progress, 3, 0);
    lv_obj_set_style_radius(bar_progress, 3, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar_progress, lv_color_hex(0x4A505A), 0);
    lv_obj_set_style_bg_color(bar_progress,
        lv_color_hex(current_theme ? current_theme->progress_color : 0x2563eb),
        LV_PART_INDICATOR);
    lv_bar_set_range(bar_progress, 0, 1000);
    lv_bar_set_value(bar_progress, 0, LV_ANIM_OFF);

    progress_thumb_halo = lv_obj_create(progress_wrap);
    lv_obj_remove_style_all(progress_thumb_halo);
    lv_obj_set_size(progress_thumb_halo, 26, 26);
    lv_obj_set_style_radius(progress_thumb_halo, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(progress_thumb_halo,
        lv_color_hex(current_theme ? current_theme->progress_color : 0x2563eb), 0);
    lv_obj_set_style_bg_opa(progress_thumb_halo, 54, 0);
    lv_obj_remove_flag(progress_thumb_halo, LV_OBJ_FLAG_SCROLLABLE |
                                             LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(progress_thumb_halo, 0, 0);

    progress_thumb = lv_obj_create(progress_wrap);
    lv_obj_remove_style_all(progress_thumb);
    lv_obj_set_size(progress_thumb, 16, 16);
    lv_obj_set_style_radius(progress_thumb, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(progress_thumb, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(progress_thumb, LV_OPA_COVER, 0);
    lv_obj_remove_flag(progress_thumb, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(progress_thumb, 0, 5);

    lv_obj_t *times_row = lv_obj_create(progress_wrap);
    lv_obj_remove_style_all(times_row);
    lv_obj_set_width(times_row, LV_PCT(100));
    lv_obj_set_height(times_row, LV_SIZE_CONTENT);
    lv_obj_set_pos(times_row, 0, 24);
    lv_obj_set_flex_flow(times_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(times_row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(times_row, 0, 0);
    lv_obj_remove_flag(times_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(times_row, LV_OBJ_FLAG_CLICKABLE);

    lbl_time_elapsed = lv_label_create(times_row);
    lv_obj_set_style_text_font(lbl_time_elapsed, &s_font_16, 0);
    lv_obj_set_style_text_color(lbl_time_elapsed, lv_color_hex(0xE5E7EB), 0);
    lv_label_set_text(lbl_time_elapsed, "0:00");

    lbl_time_total = lv_label_create(times_row);
    lv_obj_set_style_text_font(lbl_time_total, &s_font_16, 0);
    lv_obj_set_style_text_color(lbl_time_total, lv_color_hex(0x8A909A), 0);
    lv_label_set_text(lbl_time_total, "0:00");

    /* Button row — floating frosted-glass transport */
    btn_row = lv_obj_create(controls_zone);
    lv_obj_remove_style_all(btn_row);
    lv_obj_set_width(btn_row, LV_PCT(100));
    lv_obj_set_height(btn_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btn_row, BTN_ROW_GAP, 0);
    lv_obj_set_style_pad_all(btn_row, 0, 0);
    lv_obj_set_style_margin_top(btn_row, 14, 0);
    lv_obj_remove_flag(btn_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(btn_row, LV_OBJ_FLAG_CLICKABLE);

    create_glass_button(btn_row, &btn_prev, &lbl_prev, &gloss_prev,
                        BTN_SIDE_SIZE, LV_SYMBOL_PREV,
                        &s_font_26, false, prev_click_cb);
    create_glass_button(btn_row, &btn_play_pause, &lbl_play_pause,
                        &gloss_play_pause, BTN_PLAY_SIZE, LV_SYMBOL_PLAY,
                        &s_font_36, true, play_pause_click_cb);
    create_glass_button(btn_row, &btn_next, &lbl_next, &gloss_next,
                        BTN_SIDE_SIZE, LV_SYMBOL_NEXT,
                        &s_font_26, false, next_click_cb);

    /* Vertical volume capsule: right side, just above the deck. */
    spotify_playback_t cached;
    spotify_client_get_cached_playback(&cached);
    int initial_volume = cached.has_volume ? cached.volume_percent : 50;
    if (initial_volume < 0) initial_volume = 0;
    if (initial_volume > 100) initial_volume = 100;

    volume_col = lv_obj_create(spotify_page);
    lv_obj_remove_style_all(volume_col);
    lv_obj_set_size(volume_col, VOL_COL_WIDTH, VOL_COL_HEIGHT);
    lv_obj_set_style_radius(volume_col, VOL_COL_WIDTH / 2, 0);
    lv_obj_set_style_bg_color(volume_col, lv_color_hex(0x090C11), 0);
    lv_obj_set_style_bg_opa(volume_col, 145, 0);
    lv_obj_set_style_border_width(volume_col, 1, 0);
    lv_obj_set_style_border_color(volume_col, lv_color_white(), 0);
    lv_obj_set_style_border_opa(volume_col, 36, 0);
    lv_obj_set_style_pad_top(volume_col, VOL_COL_PAD_V, 0);
    lv_obj_set_style_pad_bottom(volume_col, VOL_COL_PAD_V - 1, 0);
    lv_obj_set_style_pad_row(volume_col, 0, 0);
    lv_obj_set_flex_flow(volume_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(volume_col, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(volume_col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(volume_col, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(volume_col, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(volume_col, volume_col_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(volume_col, LV_OBJ_FLAG_HIDDEN);

    volume_slider = lv_slider_create(volume_col);
    lv_obj_set_width(volume_slider, VOL_TRACK_WIDTH);
    lv_obj_set_height(volume_slider, VOL_TRACK_HEIGHT);
    lv_slider_set_range(volume_slider, 0, 100);
    lv_slider_set_value(volume_slider, initial_volume, LV_ANIM_OFF);
    lv_obj_set_style_radius(volume_slider, VOL_TRACK_WIDTH / 2, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(volume_slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(volume_slider, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(volume_slider, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(volume_slider, VOL_TRACK_WIDTH / 2,
                            LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(volume_slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(volume_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(volume_slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_border_width(volume_slider, 0, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(volume_slider, 0, LV_PART_KNOB);
    lv_obj_set_style_outline_width(volume_slider, 0, LV_PART_KNOB);
    lv_obj_set_style_pad_all(volume_slider, VOL_KNOB_PAD, LV_PART_KNOB);
    lv_obj_set_ext_click_area(volume_slider, VOL_HIT_PAD);
    lv_obj_remove_flag(volume_slider, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(volume_slider, volume_slider_cb,
                        LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(volume_slider, volume_slider_cb,
                        LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(volume_slider, volume_slider_cb,
                        LV_EVENT_PRESS_LOST, NULL);

    lbl_volume_icon = lv_label_create(volume_col);
    lv_obj_set_width(lbl_volume_icon, VOL_ICON_WIDTH);
    lv_obj_set_style_text_align(lbl_volume_icon, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lbl_volume_icon, &s_font_18, 0);
    lv_label_set_text(lbl_volume_icon, volume_icon_symbol(initial_volume));

    style_volume_control();
    position_volume_rail();
}

/* ── Connect device selector (small pill + compact picker) ───────────── */

static lv_color_t device_accent_color(void)
{
    return lv_color_hex(current_theme ? current_theme->progress_color : 0x1DB954);
}

static lv_color_t device_row_text_color(bool selected)
{
    if (selected) return device_accent_color();
    if (theme_is_red_night(current_theme)) {
        return lv_color_hex(current_theme->label_color);
    }
    return lv_color_hex(0xE5E7EB);
}

static void device_pill_update(void)
{
    if (!lbl_device_pill) return;

    char name[SPOTIFY_MAX_DEVICE_NAME_LEN];
    char target[SPOTIFY_MAX_DEVICE_ID_LEN];
    spotify_client_get_target_device(target, sizeof(target));

    if (target[0] == '\0') {
        spotify_playback_t pb;
        spotify_client_get_cached_playback(&pb);
        snprintf(name, sizeof(name), "%s",
                 pb.device_name[0] ? pb.device_name : "Active device");
    } else {
        spotify_device_info_t devs[SPOTIFY_MAX_DEVICES];
        int n = spotify_client_get_devices(devs, SPOTIFY_MAX_DEVICES);
        name[0] = '\0';
        for (int i = 0; i < n; i++) {
            if (strcmp(devs[i].id, target) == 0) {
                snprintf(name, sizeof(name), "%s", devs[i].name);
                break;
            }
        }
        if (name[0] == '\0') snprintf(name, sizeof(name), "Spotify device");
    }

    /* A local player is booting Spotify; show the target name until it
     * registers and the transfer completes (or the 90 s window expires). */
    if (local_wait_name[0]) {
        snprintf(name, sizeof(name), "%s", local_wait_name);
    }

    label_set_text_if_changed(lbl_device_pill, name);

    /* Hug short device names and ellipsize long ones inside the pill. */
    int max_w = SCREEN_ROUND ? 150 : 190;
    lv_point_t sz;
    lv_text_get_size(&sz, name, &s_font_16, 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    int w = sz.x;
    if (w < 44) w = 44;
    if (w > max_w) w = max_w;
    lv_obj_set_width(lbl_device_pill, w);
}

/* ── THIS HOME: local HA players ─────────────────────────────────────── */

/* Device names rarely match exactly across HA and Spotify ("Living Room" vs
 * "Living Room HomePod"), so compare case-folded with spaces removed and fall
 * back to a substring test for names long enough to be meaningful. */
static bool local_name_match(const char *a, const char *b)
{
    if (!a || !b) return false;
    char na[HA_LOCAL_MEDIA_NAME_LEN];
    char nb[HA_LOCAL_MEDIA_NAME_LEN];
    size_t j = 0;
    for (const char *p = a; *p && j + 1 < sizeof(na); p++) {
        unsigned char c = (unsigned char)*p;
        if (c == ' ' || c == '\t') continue;
        na[j++] = (char)tolower(c);
    }
    na[j] = '\0';
    j = 0;
    for (const char *p = b; *p && j + 1 < sizeof(nb); p++) {
        unsigned char c = (unsigned char)*p;
        if (c == ' ' || c == '\t') continue;
        nb[j++] = (char)tolower(c);
    }
    nb[j] = '\0';
    if (!na[0] || !nb[0]) return false;
    if (strcmp(na, nb) == 0) return true;
    if (strlen(na) >= 3 && strstr(nb, na)) return true;
    if (strlen(nb) >= 3 && strstr(na, nb)) return true;
    return false;
}

static const char *local_platform_tag(const char *platform)
{
    if (strcmp(platform, "cast") == 0) return "CAST";
    if (strcmp(platform, "androidtv") == 0) return "ANDROID";
    if (strcmp(platform, "appletv") == 0) return "AIRPLAY";
    return "";
}

/* Refresh the cached list from the HA poller's lock-free mirror. A torn read
 * keeps the previous list (the next tick retries). */
static int local_sync(void)
{
    int n = ha_page_local_media_copy(local_list, LOCAL_DEVICE_ROWS);
    if (n < 0) return local_count;
    local_gen = ha_page_local_media_gen();
    local_count = n;
    return n;
}

/* After launching Spotify on a local player, switch playback to it as soon as
 * it registers as a Connect endpoint (best effort; the timer gives up at 90 s). */
static bool local_try_transfer(void)
{
    if (!local_wait_name[0]) return false;

    spotify_device_info_t devs[SPOTIFY_MAX_DEVICES];
    int n = spotify_client_get_devices(devs, SPOTIFY_MAX_DEVICES);
    for (int i = 0; i < n; i++) {
        if (!local_name_match(local_wait_name, devs[i].name)) continue;

        spotify_client_stage_transfer(devs[i].id);
        if (spotify_action_queue) {
            spotify_action_t action = SPOTIFY_ACTION_TRANSFER;
            xQueueSend(spotify_action_queue, &action, 0);
        }
        spotify_kick_poll();
        if (lbl_device_pill) label_set_text_if_changed(lbl_device_pill, devs[i].name);
        local_wait_name[0] = '\0';
        return true;
    }
    return false;
}

/* 1 Hz housekeeping: pull in a freshly fetched HA list while the picker is
 * open, and drive the launch-then-transfer wait. */
static void local_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    if (device_picker_open && local_gen != ha_page_local_media_gen()) {
        device_picker_rebuild();
    }

    if (!local_wait_name[0]) return;
    if (local_try_transfer()) return;

    int64_t now_ms = esp_timer_get_time() / 1000;
    if (now_ms - local_wait_ms > 90000) {
        local_wait_name[0] = '\0';
        device_pill_update();
        return;
    }
    if (now_ms - local_refresh_ms > 4000) {
        local_refresh_ms = now_ms;
        if (spotify_action_queue) {
            spotify_action_t action = SPOTIFY_ACTION_REFRESH_DEVICES;
            xQueueSend(spotify_action_queue, &action, 0);
            spotify_kick_poll();
        }
    }
}

static void local_row_click_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    if (!spotify_presence_account_active()) return;

    lv_obj_t *row = lv_event_get_target(e);
    int idx = row ? (int)(intptr_t)lv_obj_get_user_data(row) : -1;
    if (idx < 0 || idx >= local_count) return;
    const ha_local_media_t *d = &local_list[idx];

    /* If Spotify already exposes the device (its app is running there), just
     * move playback to it. */
    spotify_device_info_t devs[SPOTIFY_MAX_DEVICES];
    int n = spotify_client_get_devices(devs, SPOTIFY_MAX_DEVICES);
    for (int i = 0; i < n; i++) {
        if (!local_name_match(d->name, devs[i].name)) continue;
        spotify_client_stage_transfer(devs[i].id);
        if (spotify_action_queue) {
            spotify_action_t action = SPOTIFY_ACTION_TRANSFER;
            xQueueSend(spotify_action_queue, &action, 0);
        }
        spotify_kick_poll();
        if (lbl_device_pill) label_set_text_if_changed(lbl_device_pill, devs[i].name);
        device_picker_close();
        return;
    }

    /* Launch Spotify on the player; the wait timer transfers once it appears. */
    ha_page_play_spotify_local(d->entity_id, d->platform);
    snprintf(local_wait_name, sizeof(local_wait_name), "%s", d->name);
    local_wait_ms = esp_timer_get_time() / 1000;
    local_refresh_ms = 0;
    device_pill_update();
    device_picker_close();
}

static void device_picker_rebuild(void)
{
    if (!device_picker_rows) return;

    char target[SPOTIFY_MAX_DEVICE_ID_LEN];
    spotify_client_get_target_device(target, sizeof(target));
    spotify_device_info_t devs[SPOTIFY_MAX_DEVICES];
    int n = spotify_client_get_devices(devs, SPOTIFY_MAX_DEVICES);

    /* Row 0: follow the active device. Named devices below pin the target. */
    bool active_selected = (target[0] == '\0');
    lv_obj_remove_flag(device_row[0], LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(device_row_name[0], "Follow active device");
    lv_obj_set_style_text_color(device_row_name[0],
        device_row_text_color(active_selected), 0);
    if (active_selected) lv_obj_remove_flag(device_row_check[0], LV_OBJ_FLAG_HIDDEN);
    else                 lv_obj_add_flag(device_row_check[0], LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < SPOTIFY_MAX_DEVICES; i++) {
        lv_obj_t *row = device_row[i + 1];
        if (i < n) {
            lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
            char nm[SPOTIFY_MAX_DEVICE_NAME_LEN + 12];
            snprintf(nm, sizeof(nm), "%s%s", devs[i].name,
                     devs[i].is_active ? "  (active)" : "");
            lv_label_set_text(device_row_name[i + 1], nm);
            bool sel = (strcmp(devs[i].id, target) == 0);
            lv_obj_set_style_text_color(device_row_name[i + 1],
                device_row_text_color(sel), 0);
            if (sel) lv_obj_remove_flag(device_row_check[i + 1], LV_OBJ_FLAG_HIDDEN);
            else     lv_obj_add_flag(device_row_check[i + 1], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* THIS HOME: HA-local players. Devices that Spotify already lists are
     * skipped (the Spotify row above is the right target for those). */
    int local_n = local_sync();
    int local_shown = 0;
    for (int i = 0; i < LOCAL_DEVICE_ROWS; i++) {
        if (local_row[i]) lv_obj_add_flag(local_row[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (local_header) lv_obj_add_flag(local_header, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < local_n && i < LOCAL_DEVICE_ROWS; i++) {
        const ha_local_media_t *d = &local_list[i];
        bool dup = false;
        for (int j = 0; j < n; j++) {
            if (local_name_match(d->name, devs[j].name)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        lv_obj_t *row = local_row[local_shown];
        if (!row) break;
        lv_label_set_text(local_row_name[local_shown], d->name);
        lv_label_set_text(local_row_tag[local_shown],
                          local_platform_tag(d->platform));
        lv_obj_set_user_data(row, (void *)(intptr_t)i);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
        if (local_header) lv_obj_remove_flag(local_header, LV_OBJ_FLAG_HIDDEN);
        local_shown++;
    }

    if (device_picker_hint) {
        if (n == 0 && local_shown == 0) {
            const char *hint;
            if (spotify_auth_get_state() != SPOTIFY_AUTH_AUTHORIZED) {
                hint = "Link Spotify in the web settings";
            } else {
                hint = device_fetch_pending ? "Searching for devices..." : "No devices found";
            }
            lv_label_set_text(device_picker_hint, hint);
            lv_obj_remove_flag(device_picker_hint, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(device_picker_hint, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* Keep the panel inside the screen: with many Spotify devices plus locals
     * the row list scrolls instead of overflowing. */
    int buttons = 1 + n + local_shown;
    int children = buttons + (local_shown > 0 ? 1 : 0);
    int needed = buttons * 52 + (children > 1 ? (children - 1) * 6 : 0) +
                 (local_shown > 0 ? 20 : 0);
    int max_h = screen_size() - 200;
    lv_obj_set_height(device_picker_rows,
                      needed < max_h ? needed : max_h);
    lv_obj_add_flag(device_picker_rows, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(device_picker_rows, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(device_picker_rows, LV_SCROLLBAR_MODE_OFF);

    device_pill_update();
}

static void device_picker_close(void)
{
    if (!device_picker_open) return;
    device_picker_open = false;
    device_fetch_pending = false;
    if (device_picker) lv_obj_add_flag(device_picker, LV_OBJ_FLAG_HIDDEN);

    /* Resume the idle timer only if the overlay itself is still showing. */
    if (!is_idle) {
        uint8_t timeout_s = app_config_get()->spotify_overlay_timeout_s;
        if (timeout_s > 0 && idle_timer) {
            lv_timer_set_period(idle_timer, (uint32_t)timeout_s * 1000);
            lv_timer_reset(idle_timer);
            lv_timer_resume(idle_timer);
        }
    }
}

static void device_picker_backdrop_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    device_picker_close();
}

static void device_picker_panel_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
}

static void device_row_click_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    if (!spotify_presence_account_active()) return;
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    char id[SPOTIFY_MAX_DEVICE_ID_LEN] = "";
    char name[SPOTIFY_MAX_DEVICE_NAME_LEN] = "Active device";
    if (idx >= 0) {
        spotify_device_info_t devs[SPOTIFY_MAX_DEVICES];
        int n = spotify_client_get_devices(devs, SPOTIFY_MAX_DEVICES);
        if (idx >= n) return;
        snprintf(id, sizeof(id), "%s", devs[idx].id);
        snprintf(name, sizeof(name), "%s", devs[idx].name);
    }

    /* Stage on the LVGL thread (no NVS/TLS here); the poll task performs the
     * transfer over its shared keep-alive connection. */
    spotify_client_stage_transfer(id);
    if (spotify_action_queue) {
        spotify_action_t action = SPOTIFY_ACTION_TRANSFER;
        xQueueSend(spotify_action_queue, &action, 0);
    }
    spotify_kick_poll();

    if (lbl_device_pill) label_set_text_if_changed(lbl_device_pill, name);
    device_picker_close();
}

static void device_pill_click_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    if (!spotify_presence_account_active()) return;
    if (device_picker_open) return;

    device_picker_open = true;
    device_fetch_pending = (spotify_auth_get_state() == SPOTIFY_AUTH_AUTHORIZED);
    /* Warm the HA-local list (kept awake by a short poll burst when the HA
     * page is not visible); the 1 Hz timer rebuilds when it lands. */
    ha_page_request_local_media();
    device_picker_rebuild();
    if (device_picker) {
        lv_obj_remove_flag(device_picker, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(device_picker);
    }
    /* Don't let the overlay auto-hide while the picker is open. */
    if (idle_timer) lv_timer_pause(idle_timer);

    if (device_fetch_pending && spotify_action_queue) {
        spotify_action_t action = SPOTIFY_ACTION_REFRESH_DEVICES;
        xQueueSend(spotify_action_queue, &action, 0);
        spotify_kick_poll();
    }
}

static void create_device_selector(void)
{
    lv_color_t text_c = lv_color_hex(0xE5E7EB);
    lv_color_t dim_c  = lv_color_hex(0x9CA3AF);

    /* Small glass pill: speaker icon + current device name, top right. */
    device_pill = lv_button_create(spotify_page);
    lv_obj_remove_style_all(device_pill);
    lv_obj_set_height(device_pill, 38);
    lv_obj_set_width(device_pill, LV_SIZE_CONTENT);
    lv_obj_align(device_pill, LV_ALIGN_TOP_RIGHT, -PAGE_EDGE_PAD, TOP_BAR_Y);
    lv_obj_set_style_radius(device_pill, 19, 0);
    lv_obj_set_style_bg_color(device_pill, lv_color_hex(0x090C11), 0);
    lv_obj_set_style_bg_opa(device_pill, 175, 0);
    lv_obj_set_style_border_width(device_pill, 1, 0);
    lv_obj_set_style_border_color(device_pill, lv_color_white(), 0);
    lv_obj_set_style_border_opa(device_pill, 36, 0);
    lv_obj_set_style_pad_left(device_pill, 12, 0);
    lv_obj_set_style_pad_right(device_pill, 11, 0);
    lv_obj_set_style_pad_ver(device_pill, 0, 0);
    lv_obj_set_flex_flow(device_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(device_pill, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(device_pill, 8, 0);
    lv_obj_remove_flag(device_pill, LV_OBJ_FLAG_SCROLLABLE);

    text_c = lv_color_hex(0xE8EDF5);
    dim_c  = lv_color_hex(0x9CA3AF);

    device_pill_icon = lv_label_create(device_pill);
    lv_label_set_text(device_pill_icon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_font(device_pill_icon, &s_font_18, 0);
    lv_obj_set_style_text_color(device_pill_icon, text_c, 0);

    lbl_device_pill = lv_label_create(device_pill);
    lv_label_set_text(lbl_device_pill, "Active device");
    lv_obj_set_style_text_font(lbl_device_pill, &s_font_16, 0);
    lv_obj_set_style_text_color(lbl_device_pill, text_c, 0);
    lv_obj_set_style_text_align(lbl_device_pill, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(lbl_device_pill, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl_device_pill, 90);

    lbl_device_chevron = lv_label_create(device_pill);
    lv_label_set_text(lbl_device_chevron, LV_SYMBOL_DOWN);
    lv_obj_set_style_text_font(lbl_device_chevron, &s_font_14, 0);
    lv_obj_set_style_text_color(lbl_device_chevron, dim_c, 0);

    lv_obj_add_event_cb(device_pill, device_pill_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(device_pill, LV_OBJ_FLAG_HIDDEN);

    /* Full-screen backdrop; taps outside the panel dismiss the picker. */
    device_picker = lv_obj_create(spotify_page);
    lv_obj_remove_style_all(device_picker);
    lv_obj_set_size(device_picker, screen_size(), screen_size());
    lv_obj_set_pos(device_picker, 0, 0);
    lv_obj_set_style_bg_color(device_picker, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(device_picker, LV_OPA_60, 0);
    lv_obj_remove_flag(device_picker, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(device_picker, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(device_picker, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(device_picker, device_picker_backdrop_cb, LV_EVENT_CLICKED, NULL);

    /* Compact centered panel. */
    device_picker_panel = lv_obj_create(device_picker);
    lv_obj_remove_style_all(device_picker_panel);
    int pw = screen_size() - 2 * (60 + screen_safe_inset());
    if (pw > 480) pw = 480;
    if (pw < 280) pw = 280;
    lv_obj_set_width(device_picker_panel, pw);
    lv_obj_set_height(device_picker_panel, LV_SIZE_CONTENT);
    lv_obj_align(device_picker_panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(device_picker_panel, 18, 0);
    lv_obj_set_style_bg_color(device_picker_panel, lv_color_hex(0x1A1A1A), 0);
    lv_obj_set_style_bg_opa(device_picker_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(device_picker_panel, 1, 0);
    lv_obj_set_style_border_color(device_picker_panel, lv_color_hex(0x2F3542), 0);
    lv_obj_set_style_pad_all(device_picker_panel, 18, 0);
    lv_obj_set_style_pad_row(device_picker_panel, 8, 0);
    lv_obj_set_flex_flow(device_picker_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(device_picker_panel, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(device_picker_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(device_picker_panel, device_picker_panel_cb, LV_EVENT_CLICKED, NULL);

    device_picker_title = lv_label_create(device_picker_panel);
    lv_label_set_text(device_picker_title, "Connect");
    lv_obj_set_style_text_font(device_picker_title, &s_font_26, 0);
    lv_obj_set_style_text_color(device_picker_title, lv_color_white(), 0);
    lv_obj_set_width(device_picker_title, LV_PCT(100));

    device_picker_hint = lv_label_create(device_picker_panel);
    lv_label_set_text(device_picker_hint, "");
    lv_obj_set_style_text_font(device_picker_hint, &s_font_18, 0);
    lv_obj_set_style_text_color(device_picker_hint, dim_c, 0);
    lv_obj_set_width(device_picker_hint, LV_PCT(100));
    lv_label_set_long_mode(device_picker_hint, LV_LABEL_LONG_WRAP);
    lv_obj_add_flag(device_picker_hint, LV_OBJ_FLAG_HIDDEN);

    device_picker_rows = lv_obj_create(device_picker_panel);
    lv_obj_remove_style_all(device_picker_rows);
    lv_obj_set_width(device_picker_rows, LV_PCT(100));
    lv_obj_set_height(device_picker_rows, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(device_picker_rows, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(device_picker_rows, 6, 0);

    for (int i = 0; i < DEVICE_ROWS; i++) {
        lv_obj_t *row = lv_button_create(device_picker_rows);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, 52);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x2A2A2A), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        device_row_icon[i] = lv_label_create(row);
        lv_label_set_text(device_row_icon[i], LV_SYMBOL_AUDIO);
        lv_obj_set_style_text_font(device_row_icon[i], &s_font_18, 0);
        lv_obj_set_style_text_color(device_row_icon[i], dim_c, 0);

        device_row_name[i] = lv_label_create(row);
        lv_label_set_text(device_row_name[i], "");
        lv_obj_set_style_text_font(device_row_name[i], &s_font_18, 0);
        lv_obj_set_style_text_color(device_row_name[i], text_c, 0);
        lv_obj_set_flex_grow(device_row_name[i], 1);
        lv_label_set_long_mode(device_row_name[i], LV_LABEL_LONG_DOT);
        lv_obj_set_width(device_row_name[i], 10);  /* flex-grow fills the row */

        device_row_check[i] = lv_label_create(row);
        lv_label_set_text(device_row_check[i], LV_SYMBOL_OK);
        lv_obj_set_style_text_font(device_row_check[i], &s_font_18, 0);
        lv_obj_set_style_text_color(device_row_check[i], device_accent_color(), 0);
        lv_obj_add_flag(device_row_check[i], LV_OBJ_FLAG_HIDDEN);

        lv_obj_add_event_cb(row, device_row_click_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)(i - 1));
        device_row[i] = row;
        if (i > 0) lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }

    /* THIS HOME: local Cast / Android TV / AirPlay players from Home Assistant.
     * Tapping launches Spotify there (or transfers if it is already a Connect
     * endpoint), so devices the Web API does not list are still reachable. */
    local_header = lv_label_create(device_picker_rows);
    lv_label_set_text(local_header, "THIS HOME");
    lv_obj_set_style_text_font(local_header, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(local_header, dim_c, 0);
    lv_obj_set_style_text_letter_space(local_header, 2, 0);
    lv_obj_set_style_pad_top(local_header, 4, 0);
    lv_obj_add_flag(local_header, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < LOCAL_DEVICE_ROWS; i++) {
        lv_obj_t *row = lv_button_create(device_picker_rows);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, 52);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x2A2A2A), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *icon = lv_label_create(row);
        lv_label_set_text(icon, LV_SYMBOL_AUDIO);
        lv_obj_set_style_text_font(icon, &s_font_18, 0);
        lv_obj_set_style_text_color(icon, dim_c, 0);

        local_row_name[i] = lv_label_create(row);
        lv_label_set_text(local_row_name[i], "");
        lv_obj_set_style_text_font(local_row_name[i], &s_font_18, 0);
        lv_obj_set_style_text_color(local_row_name[i], text_c, 0);
        lv_obj_set_flex_grow(local_row_name[i], 1);
        lv_label_set_long_mode(local_row_name[i], LV_LABEL_LONG_DOT);
        lv_obj_set_width(local_row_name[i], 10);  /* flex-grow fills the row */

        local_row_tag[i] = lv_label_create(row);
        lv_label_set_text(local_row_tag[i], "");
        lv_obj_set_style_text_font(local_row_tag[i], &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(local_row_tag[i], dim_c, 0);
        lv_obj_set_style_text_letter_space(local_row_tag[i], 1, 0);

        lv_obj_add_event_cb(row, local_row_click_cb, LV_EVENT_CLICKED, NULL);
        local_row[i] = row;
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }

    local_timer = lv_timer_create(local_timer_cb, 1000, NULL);

    device_picker_rebuild();
    device_pill_update();
}

/* ── Top-left now-playing status pill ────────────────────────────────── */

static void create_now_playing_pill(void)
{
    lv_color_t accent = lv_color_hex(current_theme ? current_theme->progress_color
                                                   : 0x2563eb);
    now_playing_pill = lv_obj_create(spotify_page);
    lv_obj_remove_style_all(now_playing_pill);
    lv_obj_set_height(now_playing_pill, 38);
    lv_obj_set_width(now_playing_pill, LV_SIZE_CONTENT);
    lv_obj_align(now_playing_pill, LV_ALIGN_TOP_LEFT, PAGE_EDGE_PAD, TOP_BAR_Y);
    lv_obj_set_style_radius(now_playing_pill, 19, 0);
    lv_obj_set_style_bg_color(now_playing_pill, lv_color_hex(0x090C11), 0);
    lv_obj_set_style_bg_opa(now_playing_pill, 175, 0);
    lv_obj_set_style_border_width(now_playing_pill, 1, 0);
    lv_obj_set_style_border_color(now_playing_pill, lv_color_white(), 0);
    lv_obj_set_style_border_opa(now_playing_pill, 36, 0);
    lv_obj_set_style_pad_left(now_playing_pill, 14, 0);
    lv_obj_set_style_pad_right(now_playing_pill, 15, 0);
    lv_obj_set_style_pad_ver(now_playing_pill, 0, 0);
    lv_obj_set_flex_flow(now_playing_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(now_playing_pill, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(now_playing_pill, 8, 0);
    lv_obj_remove_flag(now_playing_pill, LV_OBJ_FLAG_SCROLLABLE |
                                         LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *eq = lv_obj_create(now_playing_pill);
    lv_obj_remove_style_all(eq);
    lv_obj_set_size(eq, 14, 14);
    lv_obj_remove_flag(eq, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    static const lv_coord_t eq_x[3] = {0, 5, 10};
    static const lv_coord_t eq_y[3] = {6, 0, 4};
    static const lv_coord_t eq_h[3] = {8, 14, 10};
    for (int i = 0; i < 3; i++) {
        lv_obj_t *bar = lv_obj_create(eq);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 3, eq_h[i]);
        lv_obj_set_pos(bar, eq_x[i], eq_y[i]);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_bg_color(bar, accent, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        np_eq_bar[i] = bar;
    }

    lbl_now_playing = lv_label_create(now_playing_pill);
    lv_label_set_text(lbl_now_playing, "NOW PLAYING");
    lv_obj_set_style_text_font(lbl_now_playing, &s_font_14, 0);
    lv_obj_set_style_text_color(lbl_now_playing, lv_color_hex(0xE8EDF5), 0);
    lv_obj_set_style_text_letter_space(lbl_now_playing, 1, 0);

    lv_obj_add_flag(now_playing_pill, LV_OBJ_FLAG_HIDDEN);
}

/* ── Idle caption (normal idle state) ────────────────────────────────── */

static void create_idle_widgets(void)
{
    lv_color_t accent = lv_color_hex(current_theme ? current_theme->progress_color
                                                   : 0x2563eb);
    const int safe = screen_safe_inset();

    idle_info_cont = lv_obj_create(spotify_page);
    lv_obj_remove_style_all(idle_info_cont);
    lv_obj_set_width(idle_info_cont, screen_size() - 118 - 2 * safe);
    lv_obj_set_height(idle_info_cont, LV_SIZE_CONTENT);
    lv_obj_align(idle_info_cont, LV_ALIGN_BOTTOM_LEFT,
                 32 + safe, -(32 + safe));
    lv_obj_set_flex_flow(idle_info_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(idle_info_cont, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(idle_info_cont, 0, 0);
    lv_obj_set_style_pad_row(idle_info_cont, 0, 0);
    lv_obj_remove_flag(idle_info_cont, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_CLICKABLE);

    idle_album_name = lv_label_create(idle_info_cont);
    lv_label_set_text(idle_album_name, "");
    lv_obj_set_style_text_font(idle_album_name, &s_font_14, 0);
    lv_obj_set_style_text_color(idle_album_name, lv_color_hex(0xB0B5BD), 0);
    lv_obj_set_style_text_align(idle_album_name, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_letter_space(idle_album_name, 2, 0);
    lv_label_set_long_mode(idle_album_name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(idle_album_name, LV_PCT(100));

    idle_track_title = lv_label_create(idle_info_cont);
    lv_label_set_text(idle_track_title, "");
    lv_obj_set_style_text_font(idle_track_title, &s_font_36, 0);
    lv_obj_set_style_text_color(idle_track_title, lv_color_white(), 0);
    lv_obj_set_style_text_align(idle_track_title, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_letter_space(idle_track_title, -1, 0);
    lv_obj_set_style_margin_top(idle_track_title, 8, 0);
    lv_label_set_long_mode(idle_track_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(idle_track_title, LV_PCT(100));

    idle_artist_name = lv_label_create(idle_info_cont);
    lv_label_set_text(idle_artist_name, "");
    lv_obj_set_style_text_font(idle_artist_name, &s_font_20, 0);
    lv_obj_set_style_text_color(idle_artist_name, lv_color_hex(0xCFD4DC), 0);
    lv_obj_set_style_text_align(idle_artist_name, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_margin_top(idle_artist_name, 8, 0);
    lv_label_set_long_mode(idle_artist_name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(idle_artist_name, LV_PCT(100));

    idle_progress = lv_bar_create(idle_info_cont);
    lv_obj_set_width(idle_progress, LV_PCT(100));
    lv_obj_set_height(idle_progress, 3);
    lv_obj_set_style_margin_top(idle_progress, 16, 0);
    lv_obj_set_style_radius(idle_progress, 2, 0);
    lv_obj_set_style_radius(idle_progress, 2, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(idle_progress, lv_color_hex(0x4A505A), 0);
    lv_obj_set_style_bg_color(idle_progress, accent, LV_PART_INDICATOR);
    lv_bar_set_range(idle_progress, 0, 1000);
    lv_bar_set_value(idle_progress, 0, LV_ANIM_OFF);
    lv_obj_add_flag(idle_progress, LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_flag(idle_info_cont, LV_OBJ_FLAG_HIDDEN);

    idle_expand_hint = lv_obj_create(spotify_page);
    lv_obj_remove_style_all(idle_expand_hint);
    lv_obj_set_size(idle_expand_hint, 44, 44);
    lv_obj_align(idle_expand_hint, LV_ALIGN_BOTTOM_RIGHT,
                 -(24 + safe), -(38 + safe));
    lv_obj_set_style_radius(idle_expand_hint, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(idle_expand_hint, lv_color_hex(0x090C11), 0);
    lv_obj_set_style_bg_opa(idle_expand_hint, 145, 0);
    lv_obj_set_style_border_width(idle_expand_hint, 1, 0);
    lv_obj_set_style_border_color(idle_expand_hint, lv_color_white(), 0);
    lv_obj_set_style_border_opa(idle_expand_hint, 36, 0);
    lv_obj_remove_flag(idle_expand_hint, LV_OBJ_FLAG_SCROLLABLE |
                                         LV_OBJ_FLAG_CLICKABLE);

    lbl_idle_expand = lv_label_create(idle_expand_hint);
    lv_label_set_text(lbl_idle_expand, LV_SYMBOL_UP);
    lv_obj_set_style_text_font(lbl_idle_expand, &s_font_18, 0);
    lv_obj_set_style_text_color(lbl_idle_expand, lv_color_hex(0xE8EDF5), 0);
    lv_obj_center(lbl_idle_expand);

    lv_obj_add_flag(idle_expand_hint, LV_OBJ_FLAG_HIDDEN);
}

/* ── Minimal mode widgets ────────────────────────────────────────────── */

static void create_minimal_widgets(void)
{
    /* Centered flex container for track info (shown on tap in minimal mode) */
    minimal_info_cont = lv_obj_create(spotify_page);
    lv_obj_set_size(minimal_info_cont, 600, LV_SIZE_CONTENT);
    lv_obj_align(minimal_info_cont, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_flex_flow(minimal_info_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(minimal_info_cont, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(minimal_info_cont, 0, 0);
    lv_obj_set_style_bg_opa(minimal_info_cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(minimal_info_cont, 0, 0);
    lv_obj_remove_flag(minimal_info_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(minimal_info_cont, LV_OBJ_FLAG_CLICKABLE);

    /* Track title — large, white, tight tracking */
    minimal_track_title = lv_label_create(minimal_info_cont);
    lv_label_set_text(minimal_track_title, "");
    lv_obj_set_style_text_font(minimal_track_title, &s_font_48, 0);
    lv_obj_set_style_text_color(minimal_track_title, lv_color_white(), 0);
    lv_obj_set_style_text_align(minimal_track_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_letter_space(minimal_track_title, -2, 0);
    lv_obj_set_width(minimal_track_title, 600);

    /* Track subtitle (smaller, for remaster/edition info in wrap mode) */
    minimal_track_subtitle = lv_label_create(minimal_info_cont);
    lv_label_set_text(minimal_track_subtitle, "");
    lv_obj_set_style_text_font(minimal_track_subtitle, &s_font_36, 0);
    lv_obj_set_style_text_color(minimal_track_subtitle, lv_color_make(0xAA, 0xAA, 0xAA), 0);
    lv_obj_set_style_text_align(minimal_track_subtitle, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_letter_space(minimal_track_subtitle, -2, 0);
    lv_obj_set_width(minimal_track_subtitle, 600);
    lv_obj_add_flag(minimal_track_subtitle, LV_OBJ_FLAG_HIDDEN);

    /* Artist name — medium, light gray, slight letter spacing */
    minimal_artist_name = lv_label_create(minimal_info_cont);
    lv_label_set_text(minimal_artist_name, "");
    lv_obj_set_style_text_font(minimal_artist_name, &s_font_36, 0);
    lv_obj_set_style_text_color(minimal_artist_name, lv_color_make(0xD1, 0xD5, 0xDB), 0);
    lv_obj_set_style_text_align(minimal_artist_name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_letter_space(minimal_artist_name, 1, 0);
    lv_obj_set_style_margin_top(minimal_artist_name, 20, 0);
    lv_obj_set_width(minimal_artist_name, 600);

    /* Album name — small, medium gray, very wide letter spacing, uppercase */
    minimal_album_name = lv_label_create(minimal_info_cont);
    lv_label_set_text(minimal_album_name, "");
    lv_obj_set_style_text_font(minimal_album_name, &s_font_28, 0);
    lv_obj_set_style_text_color(minimal_album_name, lv_color_make(0x9C, 0xA3, 0xAF), 0);
    lv_obj_set_style_text_align(minimal_album_name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_letter_space(minimal_album_name, 7, 0);
    lv_obj_set_style_margin_top(minimal_album_name, 15, 0);
    lv_obj_set_width(minimal_album_name, 600);

    apply_label_long_mode();

    /* Progress bar — pill-shaped, vibrant blue fill, below text block */
    minimal_progress = lv_bar_create(spotify_page);
    lv_obj_set_size(minimal_progress, 432, 10);
    lv_obj_align_to(minimal_progress, minimal_info_cont, LV_ALIGN_OUT_BOTTOM_MID, 0, 50);
    lv_obj_set_style_radius(minimal_progress, 5, 0);
    lv_obj_set_style_radius(minimal_progress, 5, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(minimal_progress, lv_color_hex(0x1F2937), 0);
    lv_obj_set_style_bg_color(minimal_progress, lv_color_hex(0x2563EB), LV_PART_INDICATOR);
    lv_bar_set_range(minimal_progress, 0, 1000);
    lv_bar_set_value(minimal_progress, 0, LV_ANIM_OFF);

    /* Start minimal widgets hidden — shown by set_idle_state when tapped */
    lv_obj_add_flag(minimal_info_cont, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(minimal_progress, LV_OBJ_FLAG_HIDDEN);
}

/* ── Status panel (setup / connecting) creation ──────────────────────── */

static void create_status_panel(void)
{
    /* Full-screen centered container, themed background so it isn't a blank
     * black screen. Mirrors the wait-overlay layout (centered title/subtitle). */
    status_panel = lv_obj_create(spotify_page);
    lv_obj_remove_style_all(status_panel);
    lv_obj_set_size(status_panel, screen_size(), screen_size());
    lv_obj_set_pos(status_panel, 0, 0);
    lv_obj_set_style_bg_color(status_panel,
        lv_color_hex(current_theme ? current_theme->bg_main : 0x000000), 0);
    lv_obj_set_style_bg_opa(status_panel, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(status_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(status_panel, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(status_panel, 16, 0);
    lv_obj_remove_flag(status_panel, LV_OBJ_FLAG_SCROLLABLE);
    /* Let taps/swipes pass through to the page so navigation still works. */
    lv_obj_remove_flag(status_panel, LV_OBJ_FLAG_CLICKABLE);

    status_title = lv_label_create(status_panel);
    lv_label_set_text(status_title, "");
    lv_obj_set_style_text_font(status_title, &s_font_48, 0);
    lv_obj_set_style_text_color(status_title,
        lv_color_hex(current_theme ? current_theme->text_color : 0xFFFFFF), 0);
    lv_obj_set_style_text_align(status_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(status_title, LV_PCT(85));

    status_subtitle = lv_label_create(status_panel);
    lv_label_set_text(status_subtitle, "");
    lv_obj_set_style_text_font(status_subtitle, &s_font_24, 0);
    lv_obj_set_style_text_color(status_subtitle,
        lv_color_hex(current_theme ? current_theme->label_color : 0x999999), 0);
    lv_obj_set_style_text_align(status_subtitle, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(status_subtitle, LV_PCT(85));

    lv_obj_add_flag(status_panel, LV_OBJ_FLAG_HIDDEN);
}

/* ── Idle / active state management ──────────────────────────────────── */

static void dim_anim_cb(void *var, int32_t value)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

/* Called when the idle fade-out animation finishes — safe to throttle now */
static void idle_anim_done_cb(lv_anim_t *a)
{
    (void)a;
    if (is_idle && (has_art || has_received_data)) {
        set_refr_period(REFR_PERIOD_IDLE_MS);
    }
}

static void set_idle_state(bool idle)
{
    if (is_idle == idle) return;
    is_idle = idle;

    bool minimal = app_config_get()->spotify_minimal_mode;
    bool show_progress = app_config_get()->spotify_show_progress_bar;
    lv_opa_t target_opa;
    if (minimal) {
        target_opa = idle ? DIM_OPACITY_IDLE : DIM_OPACITY_ACTIVE_MINIMAL;
    } else {
        target_opa = idle ? DIM_OPACITY_IDLE : DIM_OPACITY_ACTIVE_PLAYER;
    }

    /* Animate dim overlay opacity */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, dim_overlay);
    lv_anim_set_values(&a, lv_obj_get_style_bg_opa(dim_overlay, 0), target_opa);
    lv_anim_set_time(&a, 400);
    lv_anim_set_exec_cb(&a, dim_anim_cb);
    if (idle) {
        /* Defer refresh throttle until fade-out animation finishes,
         * otherwise the 5 s idle period kills the smooth transition. */
        lv_anim_set_completed_cb(&a, idle_anim_done_cb);
    }
    lv_anim_start(&a);

    /* Scrims belong to the player (normal) presentation only; minimal mode
     * keeps its clean heavily-dimmed art/art-only look. */
    if (top_scrim) {
        if (minimal) lv_obj_add_flag(top_scrim, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(top_scrim, LV_OBJ_FLAG_HIDDEN);
    }
    if (bottom_scrim) {
        if (minimal) lv_obj_add_flag(bottom_scrim, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(bottom_scrim, LV_OBJ_FLAG_HIDDEN);
    }

    /* Volume rail: only on the full player overlay (never minimal/idle). */
    if (volume_col) {
        if (idle || minimal) lv_obj_add_flag(volume_col, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(volume_col, LV_OBJ_FLAG_HIDDEN);
    }

    if (idle) {
        /* Idle never shows the deck, controls, or minimal-overlay widgets. */
        if (spotify_deck) lv_obj_add_flag(spotify_deck, LV_OBJ_FLAG_HIDDEN);
        if (controls_zone) lv_obj_add_flag(controls_zone, LV_OBJ_FLAG_HIDDEN);
        if (track_info_cont) lv_obj_add_flag(track_info_cont, LV_OBJ_FLAG_HIDDEN);
        if (minimal_info_cont) lv_obj_add_flag(minimal_info_cont, LV_OBJ_FLAG_HIDDEN);
        if (minimal_progress) lv_obj_add_flag(minimal_progress, LV_OBJ_FLAG_HIDDEN);

        if (minimal) {
            /* Minimal idle: album art only (unless the API says nothing is
             * playing, in which case keep the fallback caption visible). */
            if (idle_info_cont) lv_obj_add_flag(idle_info_cont, LV_OBJ_FLAG_HIDDEN);
            if (idle_expand_hint) lv_obj_add_flag(idle_expand_hint, LV_OBJ_FLAG_HIDDEN);
            if (idle_progress) lv_obj_add_flag(idle_progress, LV_OBJ_FLAG_HIDDEN);
            if (!has_art && has_received_data && minimal_info_cont) {
                lv_obj_remove_flag(minimal_info_cont, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            /* Normal idle: ambient bottom-left caption over the bottom scrim. */
            if (idle_info_cont) lv_obj_remove_flag(idle_info_cont, LV_OBJ_FLAG_HIDDEN);
            if (idle_expand_hint) lv_obj_remove_flag(idle_expand_hint, LV_OBJ_FLAG_HIDDEN);
            if (idle_progress) {
                if (show_progress) lv_obj_remove_flag(idle_progress, LV_OBJ_FLAG_HIDDEN);
                else lv_obj_add_flag(idle_progress, LV_OBJ_FLAG_HIDDEN);
            }
        }
    } else if (minimal) {
        /* Minimal overlay: centered track info, optional progress bar */
        if (spotify_deck) lv_obj_add_flag(spotify_deck, LV_OBJ_FLAG_HIDDEN);
        if (controls_zone) lv_obj_add_flag(controls_zone, LV_OBJ_FLAG_HIDDEN);
        if (track_info_cont) lv_obj_add_flag(track_info_cont, LV_OBJ_FLAG_HIDDEN);
        if (idle_info_cont) lv_obj_add_flag(idle_info_cont, LV_OBJ_FLAG_HIDDEN);
        if (idle_expand_hint) lv_obj_add_flag(idle_expand_hint, LV_OBJ_FLAG_HIDDEN);
        if (idle_progress) lv_obj_add_flag(idle_progress, LV_OBJ_FLAG_HIDDEN);
        if (minimal_info_cont) lv_obj_remove_flag(minimal_info_cont, LV_OBJ_FLAG_HIDDEN);
        if (minimal_progress) {
            if (show_progress) lv_obj_remove_flag(minimal_progress, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(minimal_progress, LV_OBJ_FLAG_HIDDEN);
        }
        set_refr_period(REFR_PERIOD_ACTIVE_MS);
    } else {
        /* Player overlay: glass deck with track info, progress and controls. */
        if (minimal_info_cont) lv_obj_add_flag(minimal_info_cont, LV_OBJ_FLAG_HIDDEN);
        if (minimal_progress) lv_obj_add_flag(minimal_progress, LV_OBJ_FLAG_HIDDEN);
        if (idle_info_cont) lv_obj_add_flag(idle_info_cont, LV_OBJ_FLAG_HIDDEN);
        if (idle_expand_hint) lv_obj_add_flag(idle_expand_hint, LV_OBJ_FLAG_HIDDEN);
        if (idle_progress) lv_obj_add_flag(idle_progress, LV_OBJ_FLAG_HIDDEN);

        if (spotify_deck) lv_obj_remove_flag(spotify_deck, LV_OBJ_FLAG_HIDDEN);
        if (track_info_cont) lv_obj_remove_flag(track_info_cont, LV_OBJ_FLAG_HIDDEN);
        if (controls_zone) lv_obj_remove_flag(controls_zone, LV_OBJ_FLAG_HIDDEN);
        if (lbl_artist_name) lv_obj_remove_flag(lbl_artist_name, LV_OBJ_FLAG_HIDDEN);
        if (lbl_album_name) lv_obj_remove_flag(lbl_album_name, LV_OBJ_FLAG_HIDDEN);
        if (lbl_track_subtitle) {
            if (lv_label_get_text(lbl_track_subtitle)[0] != '\0') {
                lv_obj_remove_flag(lbl_track_subtitle, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(lbl_track_subtitle, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (progress_wrap) {
            if (show_progress) lv_obj_remove_flag(progress_wrap, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(progress_wrap, LV_OBJ_FLAG_HIDDEN);
        }
        set_refr_period(REFR_PERIOD_ACTIVE_MS);
    }

    apply_label_long_mode();

    /* Top chrome follows the overlay; the picker must not stay open once the
     * overlay auto-hides. */
    if (now_playing_pill) {
        if (idle) lv_obj_add_flag(now_playing_pill, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(now_playing_pill, LV_OBJ_FLAG_HIDDEN);
    }
    if (device_pill) {
        if (idle) {
            lv_obj_add_flag(device_pill, LV_OBJ_FLAG_HIDDEN);
            device_picker_close();
        } else {
            lv_obj_remove_flag(device_pill, LV_OBJ_FLAG_HIDDEN);
            device_pill_update();
        }
    }

    /* Re-position the rail and progress thumb after the deck becomes visible
     * or its text block changed height. */
    if (!idle && !minimal) {
        position_volume_rail();
        progress_thumb_update(progress_bar_value);
    }
}

static void idle_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    set_idle_state(true);
    lv_timer_pause(idle_timer);
}

static void page_touch_cb(lv_event_t *e)
{
    (void)e;
    if (is_idle) {
        /* Tap to show overlay */
        set_idle_state(false);
        /* Start idle timer (skip if timeout is 0 = always visible) */
        uint8_t timeout_s = app_config_get()->spotify_overlay_timeout_s;
        if (timeout_s > 0) {
            lv_timer_set_period(idle_timer, (uint32_t)timeout_s * 1000);
            lv_timer_reset(idle_timer);
            lv_timer_resume(idle_timer);
        }
    } else {
        /* Tap to dismiss overlay */
        set_idle_state(true);
        lv_timer_pause(idle_timer);
    }
}

/* ── Playback control callbacks ──────────────────────────────────────── */

static void play_pause_click_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    if (!spotify_presence_account_active()) return;
    spotify_action_t action = is_playing ? SPOTIFY_ACTION_PAUSE : SPOTIFY_ACTION_PLAY;
    xQueueSend(spotify_action_queue, &action, 0); /* Don't block LVGL thread */
    spotify_kick_poll();

    /* Toggle local state immediately for responsive UI */
    is_playing = !is_playing;
    if (lbl_play_pause) {
        lv_label_set_text(lbl_play_pause,
                          is_playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }
}

static void prev_click_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    if (!spotify_presence_account_active()) return;
    spotify_action_t action = SPOTIFY_ACTION_PREV;
    xQueueSend(spotify_action_queue, &action, 0);
    spotify_kick_poll();
}

static void next_click_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    if (!spotify_presence_account_active()) return;
    spotify_action_t action = SPOTIFY_ACTION_NEXT;
    xQueueSend(spotify_action_queue, &action, 0);
    spotify_kick_poll();
}

static void volume_commit(int v)
{
    /* Hold the locally shown value until Spotify confirms it, so the next
     * poll cannot snap the knob backward while the PUT is still in flight. */
    int64_t now_ms = esp_timer_get_time() / 1000;
    volume_pending_value = v;
    volume_pending_until_ms = now_ms + VOL_SYNC_HOLD_MS;
    if (!spotify_presence_account_active()) return;
    spotify_client_stage_volume(v);
    if (spotify_action_queue) {
        spotify_action_t action = SPOTIFY_ACTION_VOLUME;
        xQueueSend(spotify_action_queue, &action, 0);
    }
    spotify_kick_poll();
}

static void volume_slider_cb(lv_event_t *e)
{
    if (!volume_slider) return;
    lv_event_code_t code = lv_event_get_code(e);
    int v = (int)lv_slider_get_value(volume_slider);
    if (v < 0) v = 0;
    if (v > 100) v = 100;

    volume_update_icon(v);
    restart_idle_timer();

    if (code == LV_EVENT_VALUE_CHANGED) {
        /* Dragging: update only the local preview; commit once on release so
         * one drag sends one request with the final percentage. */
        volume_pending_value = v;
        volume_pending_until_ms = esp_timer_get_time() / 1000 + VOL_SYNC_HOLD_MS;
        return;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        volume_commit(v);
    }
}

static void volume_col_click_cb(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    if (!volume_slider) return;

    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    lv_area_t a;
    lv_obj_get_coords(volume_slider, &a);
    /* Ignore taps on the speaker glyph; only the rail sets a level. */
    if (p.y < a.y1 || p.y > a.y2) return;

    int32_t h = a.y2 - a.y1 + 1;
    if (h <= 0) return;
    /* Non-reversed vertical slider: top is 100%, bottom is 0%. */
    int v = (int)(((a.y2 - p.y) * 100 + h / 2) / h);
    if (v < 0) v = 0;
    if (v > 100) v = 100;

    lv_slider_set_value(volume_slider, v, LV_ANIM_OFF);
    volume_update_icon(v);
    restart_idle_timer();
    volume_commit(v);
}

/* ── Public API: update ──────────────────────────────────────────────── */

void nina_spotify_update(const spotify_playback_t *data)
{
    if (!spotify_page || !data) return;

    has_received_data = true;
    is_playing = data->is_playing;

    /* Real track data has arrived — hide the nothing-playing empty state (IDLE-03). */
    nina_empty_state_hide(idle_empty_state);

    bool minimal = app_config_get()->spotify_minimal_mode;
    bool scroll = app_config_get()->spotify_scroll_text;

    if (minimal) {
        /* Minimal mode: update minimal labels */
        if (scroll) {
            label_set_text_if_changed(minimal_track_title, data->track_title);
            if (minimal_track_subtitle) {
                lv_label_set_text(minimal_track_subtitle, "");
                lv_obj_add_flag(minimal_track_subtitle, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            char main_buf[256], sub_buf[256];
            split_track_title(data->track_title, main_buf, sizeof(main_buf),
                              sub_buf, sizeof(sub_buf));
            label_set_text_if_changed(minimal_track_title, main_buf);
            if (minimal_track_subtitle) {
                if (sub_buf[0]) {
                    label_set_text_if_changed(minimal_track_subtitle, sub_buf);
                    lv_obj_remove_flag(minimal_track_subtitle, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_label_set_text(minimal_track_subtitle, "");
                    lv_obj_add_flag(minimal_track_subtitle, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
        label_set_text_if_changed(minimal_artist_name, data->artist_name);

        char album_buf[256];
        if (scroll) {
            strncpy(album_buf, data->album_name, sizeof(album_buf) - 1);
            album_buf[sizeof(album_buf) - 1] = '\0';
        } else {
            split_album_name(data->album_name, album_buf, sizeof(album_buf));
        }
        for (int i = 0; album_buf[i]; i++) {
            if (album_buf[i] >= 'a' && album_buf[i] <= 'z') album_buf[i] -= 32;
        }
        label_set_text_if_changed(minimal_album_name, album_buf);

        /* Keep the normal-mode idle caption in sync if minimal mode is later
         * switched off while the page is idle. */
        if (idle_track_title) {
            label_set_text_if_changed(idle_track_title,
                                      lv_label_get_text(minimal_track_title));
        }
        if (idle_artist_name) {
            label_set_text_if_changed(idle_artist_name, data->artist_name);
        }
        if (idle_album_name) {
            char idle_album[256];
            uppercase_copy(data->album_name, idle_album, sizeof(idle_album));
            label_set_text_if_changed(idle_album_name, idle_album);
        }
    } else {
        /* Player overlay + idle caption share the same track metadata, but the
         * active deck can wrap/scroll while the idle caption stays an ellipsis. */
        if (scroll) {
            label_set_text_if_changed(lbl_track_title, data->track_title);
            if (lbl_track_subtitle) {
                lv_label_set_text(lbl_track_subtitle, "");
                lv_obj_add_flag(lbl_track_subtitle, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            char main_buf[256], sub_buf[256];
            split_track_title(data->track_title, main_buf, sizeof(main_buf),
                              sub_buf, sizeof(sub_buf));
            label_set_text_if_changed(lbl_track_title, main_buf);
            if (lbl_track_subtitle) {
                if (sub_buf[0] && !is_idle) {
                    label_set_text_if_changed(lbl_track_subtitle, sub_buf);
                    lv_obj_remove_flag(lbl_track_subtitle, LV_OBJ_FLAG_HIDDEN);
                } else {
                    /* The subtitle returns on the next tap via set_idle_state(false). */
                    label_set_text_if_changed(lbl_track_subtitle, sub_buf[0] ? sub_buf : "");
                    lv_obj_add_flag(lbl_track_subtitle, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
        label_set_text_if_changed(lbl_artist_name, data->artist_name);

        char album_buf[256];
        if (scroll) {
            uppercase_copy(data->album_name, album_buf, sizeof(album_buf));
        } else {
            split_album_name(data->album_name, album_buf, sizeof(album_buf));
            for (int i = 0; album_buf[i]; i++) {
                if (album_buf[i] >= 'a' && album_buf[i] <= 'z') album_buf[i] -= 32;
            }
        }
        label_set_text_if_changed(lbl_album_name, album_buf);

        /* Mirror into the bottom-left idle caption. */
        if (idle_track_title) {
            label_set_text_if_changed(idle_track_title,
                                      lv_label_get_text(lbl_track_title));
        }
        if (idle_artist_name) {
            label_set_text_if_changed(idle_artist_name, data->artist_name);
        }
        char idle_album[256];
        uppercase_copy(data->album_name, idle_album, sizeof(idle_album));
        if (idle_album_name) {
            label_set_text_if_changed(idle_album_name, idle_album);
        }

        /* Update play/pause icon */
        if (lbl_play_pause) {
            lv_label_set_text(lbl_play_pause,
                              data->is_playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        }
    }

    /* Update progress bars and time labels (active deck, idle line, minimal). */
    if (data->duration_ms > 0) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        int64_t elapsed_since_fetch = now_ms - data->fetched_at_ms;
        int current_progress = data->progress_ms;
        if (data->is_playing && elapsed_since_fetch > 0) {
            current_progress += (int)elapsed_since_fetch;
            if (current_progress > data->duration_ms) {
                current_progress = data->duration_ms;
            }
        }

        int bar_val = (int)((int64_t)current_progress * 1000 / data->duration_ms);
        progress_thumb_update(bar_val);
        if (idle_progress) lv_bar_set_value(idle_progress, bar_val, LV_ANIM_ON);
        if (minimal_progress) lv_bar_set_value(minimal_progress, bar_val, LV_ANIM_ON);

        if (lbl_time_elapsed && lbl_time_total) {
            char buf[16];
            int elapsed_s = current_progress / 1000;
            snprintf(buf, sizeof(buf), "%d:%02d", elapsed_s / 60, elapsed_s % 60);
            lv_label_set_text(lbl_time_elapsed, buf);

            int total_s = data->duration_ms / 1000;
            snprintf(buf, sizeof(buf), "%d:%02d", total_s / 60, total_s % 60);
            lv_label_set_text(lbl_time_total, buf);
        }
    }

    /* Keep the volume capsule anchored above the deck after text height changes. */
    if (!minimal && !is_idle) {
        position_volume_rail();
    }

    /* Volume slider — mirror the active device while no local edit is in
     * flight; keep the user's value during drag / until Spotify confirms. */
    if (volume_slider && data->has_volume) {
        int vol = data->volume_percent;
        if (vol < 0) vol = 0;
        if (vol > 100) vol = 100;
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (volume_pending_value >= 0 &&
            (vol == volume_pending_value || now_ms >= volume_pending_until_ms)) {
            volume_pending_value = -1;
        }
        if (volume_pending_value < 0 && !lv_slider_is_dragged(volume_slider)) {
            lv_slider_set_value(volume_slider, vol, LV_ANIM_OFF);
            volume_update_icon(vol);
        }
    }

    /* Keep the Connect pill in sync with the active/target device. */
    device_pill_update();

    /* A valid track means the presence pause (if any) is over; hide the status
     * panel on the first data frame instead of waiting for an art download. */
    spotify_status_refresh();
}

/* ── Public API: album art ───────────────────────────────────────────── */

void nina_spotify_set_album_art(const uint8_t *rgb565_data, uint32_t w, uint32_t h,
                                 uint32_t data_size)
{
    if (!img_album_art) return;

    /* Free previous buffer */
    if (current_art_buf) {
        free(current_art_buf);
        current_art_buf = NULL;
    }

    if (!rgb565_data || data_size == 0) {
        /* Don't pass NULL to lv_image_set_src -- hide the widget instead */
        lv_obj_add_flag(img_album_art, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(img_album_art, LV_OBJ_FLAG_HIDDEN);

    /* Take ownership of the buffer */
    current_art_buf = (uint8_t *)rgb565_data;

    /* Set up LVGL image descriptor */
    memset(&art_dsc, 0, sizeof(art_dsc));
    art_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    art_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    art_dsc.header.w = w;
    art_dsc.header.h = h;
    art_dsc.header.stride = w * 2; /* RGB565 = 2 bytes per pixel */
    art_dsc.data = current_art_buf;
    art_dsc.data_size = data_size;

    /* Red Night: remap album art to red shades in place (self-gates; no-op
     * in non-red themes, so Spotify branding is untouched otherwise).
     * w*h is the committed RGB565 pixel count. */
    image_red_remap_rgb565((uint16_t *)current_art_buf, (size_t)w * h);

    lv_image_set_src(img_album_art, &art_dsc);

    /* Hide status panel now that we have album art */
    if (!has_art) {
        spotify_status_hide();
        has_art = true;
        /* Now safe to throttle refresh if idle */
        if (is_idle) {
            set_refr_period(REFR_PERIOD_IDLE_MS);
        }
    }

    /* Scale to fill 720x720 screen from top-left corner.
     * Pivot is (0,0) so scaling expands right and down, filling the screen.
     * lv_image_set_scale uses 256 = 1.0x. */
    if (w > 0 && w < screen_size()) {
        uint32_t scale = (screen_size() * 256 + w / 2) / w;  /* round to nearest */
        lv_image_set_scale(img_album_art, scale);
    } else {
        lv_image_set_scale(img_album_art, 256);
    }

    ESP_LOGI(TAG, "Album art set: %lux%lu (%lu bytes)", (unsigned long)w,
             (unsigned long)h, (unsigned long)data_size);
}

/* ── Public API: idle / nothing playing ──────────────────────────────── */

void nina_spotify_set_idle(void)
{
    if (!spotify_page) return;

    /* Clear track info */
    lv_label_set_text(lbl_track_title, "Not Playing");
    if (lbl_track_subtitle) {
        lv_label_set_text(lbl_track_subtitle, "");
        lv_obj_add_flag(lbl_track_subtitle, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(lbl_artist_name, "");
    lv_label_set_text(lbl_album_name, "");

    /* Also clear minimal mode labels */
    if (minimal_track_title) lv_label_set_text(minimal_track_title, "Nothing Playing");
    if (minimal_track_subtitle) {
        lv_label_set_text(minimal_track_subtitle, "");
        lv_obj_add_flag(minimal_track_subtitle, LV_OBJ_FLAG_HIDDEN);
    }
    if (minimal_artist_name) lv_label_set_text(minimal_artist_name, "");
    if (minimal_album_name) lv_label_set_text(minimal_album_name, "");
    if (minimal_progress) lv_bar_set_value(minimal_progress, 0, LV_ANIM_OFF);

    /* Clear the idle caption too */
    if (idle_track_title) lv_label_set_text(idle_track_title, "Not Playing");
    if (idle_artist_name) lv_label_set_text(idle_artist_name, "");
    if (idle_album_name) lv_label_set_text(idle_album_name, "");
    if (idle_progress) lv_bar_set_value(idle_progress, 0, LV_ANIM_OFF);

    /* Reset progress */
    progress_thumb_update(0);
    lv_label_set_text(lbl_time_elapsed, "0:00");
    lv_label_set_text(lbl_time_total, "0:00");
    volume_pending_value = -1;

    /* Update play button to show play icon */
    is_playing = false;
    if (lbl_play_pause) {
        lv_label_set_text(lbl_play_pause, LV_SYMBOL_PLAY);
    }

    /* Hide album art */
    if (current_art_buf) {
        free(current_art_buf);
        current_art_buf = NULL;
    }
    has_art = false;
    lv_obj_add_flag(img_album_art, LV_OBJ_FLAG_HIDDEN);

    /* Hide the status panel — we've heard from the API, nothing is playing.
     * The branded empty-state overlay (IDLE-03) now provides the idle message;
     * the old track_info_cont / minimal_info_cont paths remain as fallback. */
    has_received_data = true;
    spotify_status_hide();

    /* Show the shared empty-state component (Plan 01, IDLE-03). */
    nina_empty_state_show(idle_empty_state);
}

void nina_spotify_set_fetch_failed(void)
{
    if (!spotify_page || has_received_data) return;
    /* A failed first fetch (rate limit, network error, ...) must not leave the
     * status panel on "Connecting to Spotify..." forever. Fall back to the
     * nothing-playing screen; a later successful poll replaces it with real
     * playback data or another idempotent idle update. */
    nina_spotify_set_idle();
}

/* ── Public API: theme ───────────────────────────────────────────────── */

void spotify_page_apply_theme(void)
{
    if (!spotify_page || !current_theme) return;

    bool red = theme_is_red_night(current_theme);
    lv_color_t accent   = lv_color_hex(current_theme->progress_color);
    lv_color_t title_c  = red ? lv_color_hex(current_theme->text_color)   /* bright red */
                              : lv_color_white();
    lv_color_t subtitle_c = red ? lv_color_hex(current_theme->label_color) /* dim red */
                                : lv_color_hex(0x9CA3AF);
    lv_color_t artist_c = red ? lv_color_hex(current_theme->text_color)
                              : lv_color_hex(0xD6DBE3);
    lv_color_t album_c  = red ? lv_color_hex(current_theme->label_color)
                              : lv_color_hex(0x8F96A1);
    lv_color_t track_c  = red ? lv_color_hex(current_theme->bento_border)
                              : lv_color_hex(0x4A505A);
    lv_color_t elapsed_c = red ? lv_color_hex(current_theme->text_color)
                               : lv_color_hex(0xE5E7EB);
    lv_color_t total_c  = red ? lv_color_hex(current_theme->label_color)
                              : lv_color_hex(0x8A909A);
    lv_color_t chrome_bg = red ? lv_color_hex(current_theme->bento_bg)
                               : lv_color_hex(0x090C11);
    lv_color_t chrome_border = red ? lv_color_hex(current_theme->bento_border)
                                   : lv_color_white();
    lv_opa_t chrome_border_opa = red ? 200 : 36;
    lv_color_t chrome_text = red ? lv_color_hex(current_theme->text_color)
                                 : lv_color_hex(0xE8EDF5);
    lv_color_t chrome_dim  = red ? lv_color_hex(current_theme->label_color)
                                 : lv_color_hex(0x9CA3AF);

    /* Active deck text */
    if (lbl_track_title)   lv_obj_set_style_text_color(lbl_track_title, title_c, 0);
    if (lbl_track_subtitle) lv_obj_set_style_text_color(lbl_track_subtitle, subtitle_c, 0);
    if (lbl_artist_name)   lv_obj_set_style_text_color(lbl_artist_name, artist_c, 0);
    if (lbl_album_name)    lv_obj_set_style_text_color(lbl_album_name, album_c, 0);
    if (minimal_track_title) {
        lv_obj_set_style_text_color(minimal_track_title,
            red ? title_c : lv_color_white(), 0);
    }
    if (minimal_track_subtitle) {
        lv_obj_set_style_text_color(minimal_track_subtitle,
            red ? lv_color_hex(current_theme->label_color)
                : lv_color_make(0xAA, 0xAA, 0xAA), 0);
    }
    if (minimal_artist_name) {
        lv_obj_set_style_text_color(minimal_artist_name,
            red ? lv_color_hex(current_theme->label_color)
                : lv_color_make(0xD1, 0xD5, 0xDB), 0);
    }
    if (minimal_album_name) {
        lv_obj_set_style_text_color(minimal_album_name,
            red ? lv_color_hex(current_theme->label_color)
                : lv_color_make(0x9C, 0xA3, 0xAF), 0);
    }

    /* Idle caption */
    if (idle_track_title) lv_obj_set_style_text_color(idle_track_title, title_c, 0);
    if (idle_artist_name) lv_obj_set_style_text_color(idle_artist_name, artist_c, 0);
    if (idle_album_name)  lv_obj_set_style_text_color(idle_album_name, album_c, 0);

    /* Times */
    if (lbl_time_elapsed) lv_obj_set_style_text_color(lbl_time_elapsed, elapsed_c, 0);
    if (lbl_time_total)   lv_obj_set_style_text_color(lbl_time_total, total_c, 0);

    /* Progress bars */
    if (bar_progress) {
        lv_obj_set_style_bg_color(bar_progress, track_c, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar_progress, accent, LV_PART_INDICATOR);
    }
    if (progress_thumb) {
        lv_obj_set_style_bg_color(progress_thumb,
            red ? lv_color_hex(current_theme->text_color) : lv_color_white(), 0);
    }
    if (progress_thumb_halo) {
        lv_obj_set_style_bg_color(progress_thumb_halo, accent, 0);
    }
    if (minimal_progress) {
        lv_obj_set_style_bg_color(minimal_progress,
            red ? lv_color_hex(current_theme->bento_border)
                : lv_color_hex(0x1F2937), LV_PART_MAIN);
        lv_obj_set_style_bg_color(minimal_progress, accent, LV_PART_INDICATOR);
    }
    if (idle_progress) {
        lv_obj_set_style_bg_color(idle_progress, track_c, LV_PART_MAIN);
        lv_obj_set_style_bg_color(idle_progress, accent, LV_PART_INDICATOR);
    }

    /* Deck */
    if (spotify_deck) {
        lv_obj_set_style_bg_color(spotify_deck,
            red ? lv_color_hex(current_theme->bento_bg) : lv_color_hex(0x16191F), 0);
        lv_obj_set_style_bg_main_opa(spotify_deck, red ? 230 : 225, 0);
        lv_obj_set_style_bg_grad_color(spotify_deck,
            red ? lv_color_hex(current_theme->bento_bg) : lv_color_hex(0x090B10), 0);
        lv_obj_set_style_bg_grad_opa(spotify_deck, red ? 250 : 245, 0);
        lv_obj_set_style_border_color(spotify_deck, chrome_border, 0);
        lv_obj_set_style_border_opa(spotify_deck, red ? 200 : 34, 0);
    }

    /* Top pills, volume capsule and idle expand chip */
    if (now_playing_pill) {
        lv_obj_set_style_bg_color(now_playing_pill, chrome_bg, 0);
        lv_obj_set_style_bg_opa(now_playing_pill, 175, 0);
        lv_obj_set_style_border_color(now_playing_pill, chrome_border, 0);
        lv_obj_set_style_border_opa(now_playing_pill, chrome_border_opa, 0);
    }
    if (lbl_now_playing) lv_obj_set_style_text_color(lbl_now_playing, chrome_text, 0);
    for (int i = 0; i < 3; i++) {
        if (np_eq_bar[i]) {
            lv_obj_set_style_bg_color(np_eq_bar[i],
                red ? lv_color_hex(current_theme->text_color) : accent, 0);
        }
    }
    if (device_pill) {
        lv_obj_set_style_bg_color(device_pill, chrome_bg, 0);
        lv_obj_set_style_bg_opa(device_pill, 175, 0);
        lv_obj_set_style_border_color(device_pill, chrome_border, 0);
        lv_obj_set_style_border_opa(device_pill, chrome_border_opa, 0);
    }
    if (device_pill_icon) lv_obj_set_style_text_color(device_pill_icon, chrome_text, 0);
    if (lbl_device_pill)  lv_obj_set_style_text_color(lbl_device_pill, chrome_text, 0);
    if (lbl_device_chevron) lv_obj_set_style_text_color(lbl_device_chevron, chrome_dim, 0);
    if (volume_col) {
        lv_obj_set_style_bg_color(volume_col, chrome_bg, 0);
        lv_obj_set_style_bg_opa(volume_col, 145, 0);
        lv_obj_set_style_border_color(volume_col, chrome_border, 0);
        lv_obj_set_style_border_opa(volume_col, chrome_border_opa, 0);
    }
    if (idle_expand_hint) {
        lv_obj_set_style_bg_color(idle_expand_hint, chrome_bg, 0);
        lv_obj_set_style_bg_opa(idle_expand_hint, 145, 0);
        lv_obj_set_style_border_color(idle_expand_hint, chrome_border, 0);
        lv_obj_set_style_border_opa(idle_expand_hint, chrome_border_opa, 0);
    }
    if (lbl_idle_expand) lv_obj_set_style_text_color(lbl_idle_expand, chrome_text, 0);

    /* Transport buttons + volume slider palette. */
    style_transport_button(btn_prev, lbl_prev, gloss_prev, false);
    style_transport_button(btn_play_pause, lbl_play_pause,
                           gloss_play_pause, true);
    style_transport_button(btn_next, lbl_next, gloss_next, false);
    style_volume_control();

    /* Status panel inherits theme colors (themed background + title/subtitle). */
    if (status_panel) {
        lv_obj_set_style_bg_color(status_panel,
            lv_color_hex(current_theme->bg_main), 0);
    }
    if (status_title) {
        lv_obj_set_style_text_color(status_title,
            lv_color_hex(current_theme->text_color), 0);
    }
    if (status_subtitle) {
        lv_obj_set_style_text_color(status_subtitle,
            lv_color_hex(current_theme->label_color), 0);
    }

    /* Apply theme to the nothing-playing empty state (IDLE-03). */
    if (idle_empty_state) {
        nina_empty_state_apply_theme(idle_empty_state, current_theme,
                                     app_config_get()->color_brightness);
    }

    /* Picker chrome. Rebuild rows too so the selected-row text colour follows
     * the theme. */
    if (device_pill) {
        lv_color_t pill_bg  = red ? lv_color_hex(current_theme->bento_bg)
                                  : lv_color_hex(0x1A1A1A);
        lv_color_t row_bg   = red ? lv_color_hex(current_theme->bento_bg)
                                  : lv_color_hex(0x2A2A2A);
        lv_color_t border   = red ? lv_color_hex(current_theme->bento_border)
                                  : lv_color_hex(0x2F3542);
        lv_color_t txt      = red ? lv_color_hex(current_theme->text_color)
                                  : lv_color_hex(0xE5E7EB);
        lv_color_t dim      = red ? lv_color_hex(current_theme->label_color)
                                  : lv_color_hex(0x9CA3AF);

        if (device_picker_panel) {
            lv_obj_set_style_bg_color(device_picker_panel, pill_bg, 0);
            lv_obj_set_style_border_color(device_picker_panel, border, 0);
        }
        if (device_picker_title) {
            lv_obj_set_style_text_color(device_picker_title,
                red ? lv_color_hex(current_theme->text_color) : lv_color_white(), 0);
        }
        if (device_picker_hint) {
            lv_obj_set_style_text_color(device_picker_hint, dim, 0);
        }
        for (int i = 0; i < DEVICE_ROWS; i++) {
            if (device_row[i])      lv_obj_set_style_bg_color(device_row[i], row_bg, 0);
            if (device_row_icon[i]) lv_obj_set_style_text_color(device_row_icon[i], dim, 0);
            if (device_row_check[i]) {
                lv_obj_set_style_text_color(device_row_check[i], device_accent_color(), 0);
            }
        }
        for (int i = 0; i < LOCAL_DEVICE_ROWS; i++) {
            if (local_row[i])      lv_obj_set_style_bg_color(local_row[i], row_bg, 0);
            if (local_row_name[i]) lv_obj_set_style_text_color(local_row_name[i],
                                                               txt, 0);
            if (local_row_tag[i])  lv_obj_set_style_text_color(local_row_tag[i],
                                                               dim, 0);
        }
        if (local_header) {
            lv_obj_set_style_text_color(local_header, dim, 0);
        }
        device_picker_rebuild();
    }

    lv_obj_invalidate(spotify_page);
}

/* ── Public API: show / hide lifecycle ───────────────────────────────── */

void nina_spotify_on_show(void)
{
    if (!spotify_page) return;

    ESP_LOGI(TAG, "Spotify page shown");

    /* Warm the local Cast/AirPlay list so the picker opens with rows. */
    ha_page_request_local_media();

    bool force_overlay = app_config_get()->spotify_overlay_visible;
    if (force_overlay) {
        /* Config says show overlay — start with minimal overlay visible */
        is_idle = true; /* Force transition */
        set_idle_state(false);
    } else {
        /* Start in idle state (just album art, no overlay) — works for both modes.
         * set_idle_state will show the correct widgets when user taps. */
        is_idle = false; /* Force transition */
        set_idle_state(true);
    }

    /* Show the correct setup/connecting status (or hide it if art/data present)
     * so the right state appears immediately when landing on the page. */
    spotify_status_refresh();
    /* Ensure the poll task wakes immediately for an active-page refresh. */
    spotify_kick_poll();

    /* If a target device is pinned but we haven't resolved its friendly name
     * yet (fresh boot), fetch the device list once so the pill reads right. */
    char target[SPOTIFY_MAX_DEVICE_ID_LEN];
    spotify_client_get_target_device(target, sizeof(target));
    if (target[0] && spotify_client_devices_revision() == 0 &&
        spotify_auth_get_state() == SPOTIFY_AUTH_AUTHORIZED && spotify_action_queue) {
        spotify_action_t action = SPOTIFY_ACTION_REFRESH_DEVICES;
        xQueueSend(spotify_action_queue, &action, 0);
        spotify_kick_poll();
    }
}

void nina_spotify_on_hide(void)
{
    if (!spotify_page) return;

    ESP_LOGI(TAG, "Spotify page hidden");

    /* Stop idle timer */
    if (idle_timer) {
        lv_timer_pause(idle_timer);
    }

    /* Dismiss the Connect picker if it was open. */
    device_picker_close();

    /* Restore normal refresh rate when leaving Spotify page */
    set_refr_period(REFR_PERIOD_ACTIVE_MS);
}

void nina_spotify_refresh_layout(void)
{
    if (!spotify_page) return;
    /* Update label long modes in case scroll/wrap config changed */
    apply_label_long_mode();

    bool force_overlay = app_config_get()->spotify_overlay_visible;
    if (force_overlay) {
        /* Config says show overlay — force overlay on */
        is_idle = true;  /* Force re-transition */
        set_idle_state(false);
    } else if (!is_idle) {
        /* Config says hide overlay but it's showing — force idle */
        set_idle_state(true);
    } else {
        /* Idle already: re-run to reflect minimal/progress changes. */
        is_idle = false;  /* Force re-transition */
        set_idle_state(true);
    }
}

void nina_spotify_free_art(void)
{
    if (current_art_buf) {
        if (img_album_art) {
            lv_image_set_src(img_album_art, NULL);
            lv_obj_add_flag(img_album_art, LV_OBJ_FLAG_HIDDEN);
        }
        free(current_art_buf);
        current_art_buf = NULL;
        has_art = false;
        ESP_LOGI(TAG, "Album art buffer freed");
    }

    /* Re-evaluate the status panel: if no API data yet, show the
     * setup/connecting state; otherwise it stays hidden. */
    spotify_status_refresh();
}

/* ── Public API: status panel refresh ────────────────────────────────── */

void nina_spotify_refresh_status(void)
{
    if (!spotify_page) return;
    spotify_status_refresh();
}

/* ── Public API: device list refreshed ───────────────────────────────── */

void nina_spotify_devices_updated(void)
{
    if (!spotify_page) return;
    device_fetch_pending = false;
    device_pill_update();
    if (device_picker_open) {
        device_picker_rebuild();
    }
    /* A device we launched Spotify on just registered: move playback there. */
    if (local_wait_name[0]) {
        local_try_transfer();
    }
}
