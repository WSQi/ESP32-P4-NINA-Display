/**
 * @file nina_ha.c
 * @brief Home Assistant dashboard page — customizable 4x4 absolute grid.
 *
 * The page renders the layout from main/ha_dashboard.c (shared with the web
 * builder and the host tests). Each tile is a bento card placed on a fixed 4x4
 * grid scaled to the panel: sizes are 1x1, 2x1, 1x2 and 2x2, and the saved
 * layout guarantees no overlap or out-of-bounds cells.
 *
 * Per-domain widgets: toggle domains (light/switch/input_boolean/fan/
 * humidifier/climate/water_heater) react to a tile tap; button fires press;
 * cover opens/closes; media_player plays/pauses; vacuum/mower starts/pauses.
 * Lights, fans, covers and humidifiers get a slider on tiles with room for one.
 * Climate/water_heater get target-temperature +/- buttons on 2x2 tiles.
 * Cameras/images show a periodic JPEG snapshot decoded into PSRAM.
 *
 * Threading: every LVGL call here runs under the display lock held by the
 * caller, except ha_page_camera_offer(), which is called from the HA poll task
 * and takes the display lock itself. Service calls are queued (never executed
 * on the LVGL task); the poll task drains them.
 */

#include "nina_ha.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "display_defs.h"
#include "jpeg_utils.h"
#include "nina_dashboard.h"           /* nina_dashboard_get_active_page */
#include "nina_dashboard_internal.h"  /* current_theme, OUTER_PADDING, screen_size() */
#include "page_registry.h"        /* PAGE_REF_HA/HA2/HA3 for legacy pin migration */
#include "nina_empty_state.h"
#include "page_conn.h"
#include "tasks.h"                     /* ha_kick_poll */
#include "themes.h"
#include "ui_helpers.h"
#include "ui_round.h"
#include "ui_styles.h"
#include "bsp/esp-bsp.h"               /* bsp_display_lock / bsp_display_unlock */
#include "bsp/display.h"

static const char *TAG = "nina_ha";

/* Material Symbols Outlined subset (24 px, Apache 2.0) for HA domain chips.
 * Generated with lv_font_conv; codepoint macros below are UTF-8 literals. */
LV_FONT_DECLARE(lv_font_material_ha_24);
#define HA_ICON_LIGHT   "\xee\xa4\x8f"  /* U+E90F lightbulb */
#define HA_ICON_SWITCH  "\xef\x87\x94"  /* U+F1D4 outlet */
#define HA_ICON_CLIMATE "\xef\x81\xb6"  /* U+F076 thermostat */
#define HA_ICON_FAN     "\xef\x85\xa8"  /* U+F168 mode_fan */
#define HA_ICON_COVER   "\xee\x8a\x86"  /* U+E286 blinds */
#define HA_ICON_SENSOR  "\xee\xa7\xa4"  /* U+E9E4 speed */
#define HA_ICON_BINARY  "\xef\x86\xb5"  /* U+F1B5 sensor_door */
#define HA_ICON_MEDIA   "\xee\x81\x90"  /* U+E050 volume_up */
#define HA_ICON_CAMERA  "\xee\x90\x92"  /* U+E412 photo_camera */
#define HA_ICON_VACUUM  "\xf3\xbf\xbd\xad"  /* U+FFF6D vacuum_2 */
#define HA_ICON_ALARM   "\xee\xa7\xa0"  /* U+E9E0 shield */
#define HA_ICON_WEATHER "\xef\x85\xb2"  /* U+F172 partly_cloudy_day */
#define HA_ICON_DROPLET "\xee\x9e\x98"  /* U+E798 water_drop */
#define HA_ICON_POWER   "\xee\x98\xbc"  /* U+E63C power */

#define HA_COLS       4
#define HA_ROWS       4
#define HA_GAP        12

#define HA_TILE_PAD   12
#define HA_CHIP_SIZE  30

/* Rich media tiles mix Latin and CJK titles/artists. The CJK face available
 * here is a 22 px common-glyph subset. Its rare-glyph fallback must also be
 * 22 px: the general-purpose 16 px fallback (still used by the native Spotify
 * page for its smaller labels) made rare characters visually smaller than the
 * common ones in the same title. So the tile uses a 22 px rare-glyph set and
 * every CJK glyph lands on one baseline at one size. Latin stays Montserrat
 * first because the CJK subset has no ASCII. */
LV_FONT_DECLARE(lv_font_cjk_22);
LV_FONT_DECLARE(lv_font_cjk_rest_22);
static lv_font_t s_cjk22;            /* cjk22 + 22 px rare-glyph fallback */
static lv_font_t s_media_title_font; /* Montserrat 24 -> cjk22 */
static lv_font_t s_media_title_sm;   /* Montserrat 22 -> cjk22 (2x2 media) */
static lv_font_t s_media_artist_font;/* Montserrat 20 -> cjk22 */
static lv_font_t s_media_artist_sm;  /* Montserrat 14 -> cjk22 (2x2 media) */
static lv_font_t s_media_title_lg;   /* Montserrat 32 -> cjk22 (4x2 hero) */
static lv_font_t s_media_artist_lg;  /* Montserrat 22 -> cjk22 (4x2 hero) */
static bool      s_media_font_ready;

static void media_fonts_init(void)
{
    if (s_media_font_ready) return;

    s_cjk22 = lv_font_cjk_22;
    s_cjk22.fallback = &lv_font_cjk_rest_22;

    s_media_title_font = lv_font_montserrat_24;
    s_media_title_font.fallback = &s_cjk22;

    s_media_title_sm = lv_font_montserrat_22;
    s_media_title_sm.fallback = &s_cjk22;

    s_media_artist_font = lv_font_montserrat_20;
    s_media_artist_font.fallback = &s_cjk22;

    s_media_artist_sm = lv_font_montserrat_14;
    s_media_artist_sm.fallback = &s_cjk22;

    s_media_title_lg = lv_font_montserrat_32;
    s_media_title_lg.fallback = &s_cjk22;

    s_media_artist_lg = lv_font_montserrat_22;
    s_media_artist_lg.fallback = &s_cjk22;

    s_media_font_ready = true;
}

/* Per-domain accent used by the icon chip and the value when the tile has no
 * explicit colour. Matches the design's coloured chips on a dark bento. */
static uint32_t domain_accent(ha_domain_t domain) {
    switch (domain) {
    case HA_DOMAIN_LIGHT:        return 0xf3a34f;  /* amber   */
    case HA_DOMAIN_SWITCH:
    case HA_DOMAIN_INPUT_BOOLEAN:return 0x7ecca0;  /* green   */
    case HA_DOMAIN_BUTTON:       return 0xe8786a;  /* coral   */
    case HA_DOMAIN_CLIMATE:
    case HA_DOMAIN_WATER_HEATER: return 0xe18a5f;  /* coral-orange */
    case HA_DOMAIN_FAN:          return 0x6bbecf;  /* cyan/teal */
    case HA_DOMAIN_HUMIDIFIER:   return 0x65bebe;  /* teal    */
    case HA_DOMAIN_COVER:        return 0x7ecca0;  /* green   */
    case HA_DOMAIN_ALARM:        return 0x7ecca0;  /* green when disarmed */
    case HA_DOMAIN_MEDIA_PLAYER: return 0x71a9f4;  /* blue    */
    case HA_DOMAIN_VACUUM:
    case HA_DOMAIN_LAWN_MOWER:   return 0x8fd18a;  /* soft green */
    case HA_DOMAIN_WEATHER:      return 0x65bebe;  /* teal    */
    case HA_DOMAIN_CAMERA:
    case HA_DOMAIN_IMAGE:        return 0x60a5fa;  /* blue    */
    case HA_DOMAIN_BINARY_SENSOR:return 0x74ccb5;  /* mint    */
    case HA_DOMAIN_SENSOR:
    case HA_DOMAIN_UNKNOWN:
    default:                     return 0x65bebe;  /* teal    */
    }
}

/* Map the schema's icon key onto the HA Material Symbols subset. The default
 * key for binary sensors is "gauge" (shared with generic sensors), so the
 * domain disambiguates it to the contact/door glyph. Unknown keys and domains
 * fall back to the gauge glyph. */
static const char *symbol_for_icon(const char *icon, ha_domain_t domain) {
    const char *k = (icon && icon[0]) ? icon : ha_icon_for_domain(domain);
    if (strcmp(k, "light") == 0) return HA_ICON_LIGHT;
    if (strcmp(k, "switch") == 0) return HA_ICON_SWITCH;
    if (strcmp(k, "button") == 0) return HA_ICON_POWER;
    if (strcmp(k, "thermostat") == 0) return HA_ICON_CLIMATE;
    if (strcmp(k, "fan") == 0) return HA_ICON_FAN;
    if (strcmp(k, "droplet") == 0) return HA_ICON_DROPLET;
    if (strcmp(k, "blinds") == 0) return HA_ICON_COVER;
    if (strcmp(k, "shield") == 0) return HA_ICON_ALARM;
    if (strcmp(k, "music") == 0) return HA_ICON_MEDIA;
    if (strcmp(k, "robot") == 0 || strcmp(k, "mower") == 0) return HA_ICON_VACUUM;
    if (strcmp(k, "weather") == 0) return HA_ICON_WEATHER;
    if (strcmp(k, "camera") == 0) return HA_ICON_CAMERA;
    if (strcmp(k, "gauge") == 0) {
        return (domain == HA_DOMAIN_BINARY_SENSOR) ? HA_ICON_BINARY : HA_ICON_SENSOR;
    }
    /* Unrecognized key: follow the domain family, else the sensor gauge. */
    switch (domain) {
    case HA_DOMAIN_LIGHT: return HA_ICON_LIGHT;
    case HA_DOMAIN_SWITCH:
    case HA_DOMAIN_INPUT_BOOLEAN: return HA_ICON_SWITCH;
    case HA_DOMAIN_BUTTON: return HA_ICON_POWER;
    case HA_DOMAIN_CLIMATE:
    case HA_DOMAIN_WATER_HEATER: return HA_ICON_CLIMATE;
    case HA_DOMAIN_FAN: return HA_ICON_FAN;
    case HA_DOMAIN_HUMIDIFIER: return HA_ICON_DROPLET;
    case HA_DOMAIN_COVER: return HA_ICON_COVER;
    case HA_DOMAIN_ALARM: return HA_ICON_ALARM;
    case HA_DOMAIN_MEDIA_PLAYER: return HA_ICON_MEDIA;
    case HA_DOMAIN_VACUUM:
    case HA_DOMAIN_LAWN_MOWER: return HA_ICON_VACUUM;
    case HA_DOMAIN_WEATHER: return HA_ICON_WEATHER;
    case HA_DOMAIN_CAMERA:
    case HA_DOMAIN_IMAGE: return HA_ICON_CAMERA;
    case HA_DOMAIN_BINARY_SENSOR: return HA_ICON_BINARY;
    default: return HA_ICON_SENSOR;
    }
}

static inline uint32_t theme_text(int gb) {
    return current_theme ? app_config_apply_brightness(current_theme->text_color, gb) : 0xa3a3a3;
}
static inline uint32_t theme_label(int gb) {
    return current_theme ? app_config_apply_brightness(current_theme->label_color, gb) : 0x6b7280;
}

/* Lighten a 0xRRGGBB colour toward white by pct%. */
static uint32_t lift_color(uint32_t c, int pct)
{
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    r += (255 - r) * pct / 100;
    g += (255 - g) * pct / 100;
    b += (255 - b) * pct / 100;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

/* Mix colour a with pct_b% of colour b. */
static uint32_t mix_color(uint32_t a, uint32_t b, int pct_b)
{
    int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
    int r = (ar * (100 - pct_b) + br * pct_b) / 100;
    int g = (ag * (100 - pct_b) + bg * pct_b) / 100;
    int bl = (ab * (100 - pct_b) + bb * pct_b) / 100;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

/* Flat V3 tinted card colors. The LCD's colour pipeline renders wide
 * low-alpha gradients as visible bands, so the reference look is built from
 * solid tinted surfaces and a crisp flat fill strip instead of gradients. */
static uint32_t tile_card_bg(uint32_t accent)
{
    bool rnight = current_theme && theme_is_red_night(current_theme);
    uint32_t base = rnight ? 0x0b0000 : 0x102033;
    uint32_t card = mix_color(base, accent, 32);
    if (rnight) card = theme_red_luma(card);
    return card;
}

static uint32_t tile_fill_bg(uint32_t accent)
{
    bool rnight = current_theme && theme_is_red_night(current_theme);
    uint32_t base = rnight ? 0x0b0000 : 0x102033;
    uint32_t fill = mix_color(base, accent, 54);
    if (rnight) fill = theme_red_luma(fill);
    return fill;
}

static uint32_t theme_accent(uint32_t accent)
{
    if (current_theme && theme_is_red_night(current_theme)) {
        return theme_red_luma(accent);
    }
    return accent;
}

static uint32_t tile_title_color(int gb)
{
    if (current_theme && theme_is_red_night(current_theme)) {
        return theme_text(gb);
    }
    return app_config_apply_brightness(0xffffff, gb);
}

static uint32_t tile_sub_color(int gb)
{
    if (current_theme && theme_is_red_night(current_theme)) {
        return theme_label(gb);
    }
    return app_config_apply_brightness(0xc7d0dc, gb);
}

static uint32_t ink_for_accent(uint32_t c)
{
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    int lum = (r * 299 + g * 587 + b * 114) / 1000;
    return lum >= 135 ? 0x111b29 : 0xf7f9fd;
}

static inline void set_text_if_changed(lv_obj_t *lbl, const char *text) {
    if (!lbl) return;
    const char *cur = lv_label_get_text(lbl);
    if (!cur || strcmp(cur, text) != 0) {
        lv_label_set_text(lbl, text);
    }
}
static inline void set_color_if_changed(lv_obj_t *obj, uint32_t *cached, uint32_t color) {
    if (!obj || !cached || *cached == color) return;
    *cached = color;
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
}

/* ── Widget storage ───────────────────────────────────────────────────── */

typedef struct {
    lv_obj_t *tile;
    lv_obj_t *chip;
    lv_obj_t *icon;
    lv_obj_t *label;
    lv_obj_t *pill;
    lv_obj_t *value;
    lv_obj_t *unit;
    lv_obj_t *secondary;
    lv_obj_t *slider;
    lv_obj_t *temp_row;
    lv_obj_t *temp_value;
    lv_obj_t *cover_row;
    lv_obj_t *cover_open;
    lv_obj_t *cover_stop;
    lv_obj_t *cover_close;
    lv_obj_t *img;
    lv_obj_t *cam_hint;
    lv_obj_t *alarm_btn;
    lv_obj_t *alarm_lbl;
    lv_obj_t *fill;            /* light brightness fill behind the card content */
    int       slider_pct;      /* custom level-bar fill, 0..100 */
    bool      bar_dragging;    /* custom level-bar touch drag in progress */

    /* Rich media_player card (artwork + transport). */
    lv_obj_t *media_art;
    lv_obj_t *media_overline;
    lv_obj_t *media_title;
    lv_obj_t *media_artist;
    lv_obj_t *media_progress;
    lv_obj_t *media_bar;
    lv_obj_t *media_elapsed;
    lv_obj_t *media_total;
    lv_obj_t *media_controls;
    lv_obj_t *media_prev;
    lv_obj_t *media_play;
    lv_obj_t *media_next;
    lv_obj_t *media_play_lbl;
    lv_obj_t *media_ph;
    lv_obj_t *media_picker;     /* "Play on" device picker (large cards only) */
    lv_obj_t *media_sheet;      /* source list overlay, hidden until opened */
    lv_obj_t *media_sheet_list;
    lv_obj_t *media_rim;        /* 1 px card outline drawn above the artwork */
    int       media_art_px;

    /* A local cast target was just asked to open Spotify: wait (briefly) for
     * it to appear in the entity's source_list, then switch to it. */
    char      cast_wait[HA_LOCAL_MEDIA_NAME_LEN];
    int64_t   cast_wait_ms;

    int       press_x;
    bool      dragging;
    bool      dragged;
    int       drag_pct;

    lv_image_dsc_t dsc;
    uint8_t       *pixels;
    bool           has_pixels;

    ha_tile_cfg_t     cfg;
    ha_entity_view_t  view;
    bool              view_valid;
    bool              has_rendered;
    bool              pending;     /* an action is awaiting poll confirmation */
    ha_entity_view_t  pre_view;    /* view before the pending action */
    int64_t           action_ms;   /* when the pending action was sent */

    uint32_t cached_value_color;
    uint32_t cached_accent;
    int      w, h;
    int      text_w;           /* header text column width for font fitting */
} ha_tile_w_t;

static lv_obj_t *s_parent = NULL;
/* One independent top-level page root per HA sub-page. The page registry
 * registers HA1/HA2/HA3 as real device pages, so the global nav owns which one
 * is visible; there is no internal pager any more. Each root keeps its grid,
 * empty-state overlay and stale label across config rebuilds. */
static lv_obj_t *s_roots[HA_DASH_MAX_PAGES];
static lv_obj_t *s_grids[HA_DASH_MAX_PAGES];
static lv_obj_t *s_overlays[HA_DASH_MAX_PAGES];
static lv_obj_t *s_stale_lbls[HA_DASH_MAX_PAGES];
static int       s_page_count = 1;
static bool      s_stale = false;

static ha_dashboard_t s_layout;
static ha_tile_w_t    s_tiles[HA_DASH_MAX_TILES];
static int            s_tile_count = 0;

/* Local cast/AirPlay players for the "Play on" sheet. Copied out of ha_data_t
 * in ha_page_update while the data mutex is held, so the LVGL callbacks never
 * touch poll-task state directly. */
static ha_local_media_t s_local_media[HA_LOCAL_MEDIA_MAX];
static int              s_local_media_count = 0;
static uint32_t         s_local_media_gen = 0;
static bool             s_local_media_loaded = false;
static bool             s_local_media_requested = false;

/* Layout-generation guard. ha_page_refresh_config() rebuilds from the RAM
 * config the moment a preview/save lands, but the last published ha_data_t may
 * still describe the PREVIOUS layout until the poll task catches up. Without
 * this, the periodic ha_page_update() would see the (stale) poll snapshot
 * differ from s_layout and rebuild the old layout right over the new one.
 * Only a payload from a NEWER generation may re-sync the widget tree. */
static uint32_t s_seen_gen = 0;
static bool     s_refresh_applied = false;

/* ── Service-call helpers ─────────────────────────────────────────────── */

static void queue_service(ha_domain_t domain, const char *service,
                          const char *entity_id) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.domain, sizeof(call.domain), "%s", ha_domain_name(domain));
    snprintf(call.service, sizeof(call.service), "%s", service);
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    ha_client_request_service(&call);
    ha_kick_poll();
}

/* Same as queue_service() plus a string argument (media_player.select_source). */
static void queue_service_source(ha_domain_t domain, const char *service,
                                 const char *entity_id, const char *source) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.domain, sizeof(call.domain), "%s", ha_domain_name(domain));
    snprintf(call.service, sizeof(call.service), "%s", service);
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_source = true;
    snprintf(call.source, sizeof(call.source), "%s", source ? source : "");
    ha_client_request_service(&call);
    ha_kick_poll();
}

/* media_player.play_media used to launch the Spotify app on a local target
 * (Cast / Android TV / Apple TV). The id is the platform's Spotify app. */
static void queue_service_media_app(const char *entity_id, const char *type,
                                    const char *media_id) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.domain, sizeof(call.domain), "media_player");
    snprintf(call.service, sizeof(call.service), "play_media");
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_media = true;
    snprintf(call.media_content_type, sizeof(call.media_content_type), "%s", type);
    snprintf(call.media_content_id, sizeof(call.media_content_id), "%s", media_id);
    ha_client_request_service(&call);
    ha_kick_poll();
}

/* ── Tile callbacks ───────────────────────────────────────────────────── */

static void render_tile(ha_tile_w_t *tw, const ha_entity_view_t *view,
                        bool valid, int gb);
static void tile_update_fill(ha_tile_w_t *tw, int pct);

/* Optimistic feedback: after queuing a control, update the cached view so the
 * tile reflects the action immediately instead of waiting for the next poll.
 * ha_page_update() skips this tile for a short hold window so a poll that
 * returns the pre-action state cannot flash the old value back. */
static void ha_optimistic_apply(ha_tile_w_t *tw) {
    if (!tw) return;
    tw->action_ms = esp_timer_get_time() / 1000;
    tw->pending = true;
    tw->view.available = true;
    tw->view_valid = true;
    tw->has_rendered = true;
    ha_entity_view_t v = tw->view;
    render_tile(tw, &v, true, app_config_get()->color_brightness);
}

/* An action is confirmed once the poll shows a different on/off state or a
 * brightness level that moved by at least 2 points from the pre-action
 * snapshot. Text/secondary churn alone must NOT count: a stale poll that still
 * reports the old state but the previous brightness would otherwise look like
 * confirmation and revert the tile. */
static bool ha_action_confirmed(const ha_entity_view_t *nv,
                                const ha_entity_view_t *pre) {
    if (!nv || !pre) return false;
    if (nv->available != pre->available) return true;
    if (nv->on != pre->on) return true;
    int d = nv->percent - pre->percent;
    if (d < 0) d = -d;
    return d >= 2;
}

static void tile_clicked_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    /* A drag just set the level (light); don't also toggle on the click that
     * LVGL emits after the release. */
    if (tw->dragged) { tw->dragged = false; return; }
    if (!tw->view.available || tw->cfg.entity_id[0] == '\0') return;

    const ha_domain_info_t *info = ha_domain_info(tw->cfg.domain);
    const char *service = NULL;

    switch (tw->cfg.domain) {
    case HA_DOMAIN_COVER:
        service = tw->view.on ? "close_cover" : "open_cover";
        break;
    case HA_DOMAIN_MEDIA_PLAYER:
        service = tw->view.on ? "media_pause" : "media_play";
        break;
    case HA_DOMAIN_VACUUM:
        service = tw->view.on ? "pause" : "start";
        break;
    case HA_DOMAIN_LAWN_MOWER:
        service = tw->view.on ? "pause" : "start_mowing";
        break;
    case HA_DOMAIN_ALARM:
        return;   /* never disarm on a stray tap */
    default:
        if (info->primary_service[0] != '\0') {
            service = info->primary_service;
        }
        break;
    }
    if (!service || !service[0]) return;

    /* Optimistic feedback before the network round-trip. Capture the last
     * poll-confirmed view so the update loop can tell when the poll reflects
     * this action (and only then accept it). */
    tw->pre_view = tw->view;
    switch (tw->cfg.domain) {
    case HA_DOMAIN_COVER:
        tw->view.on = (strcmp(service, "open_cover") == 0);
        snprintf(tw->view.value, sizeof(tw->view.value), "%s",
                 (strcmp(service, "open_cover") == 0) ? "Opening" :
                 (strcmp(service, "close_cover") == 0) ? "Closing" : "Stopped");
        break;
    case HA_DOMAIN_MEDIA_PLAYER:
        tw->view.on = (strcmp(service, "media_play") == 0);
        break;
    case HA_DOMAIN_VACUUM:
    case HA_DOMAIN_LAWN_MOWER:
        tw->view.on = (strcmp(service, "start") == 0 ||
                       strcmp(service, "start_mowing") == 0);
        break;
    case HA_DOMAIN_BUTTON:
        snprintf(tw->view.value, sizeof(tw->view.value), "Pressed");
        break;
    case HA_DOMAIN_ALARM:
        break;
    default:
        tw->view.on = !tw->view.on;
        snprintf(tw->view.value, sizeof(tw->view.value), "%s",
                 tw->view.on ? "On" : "Off");
        break;
    }
    queue_service(tw->cfg.domain, service, tw->cfg.entity_id);
    ha_optimistic_apply(tw);
}

/* ── Flat HomeTiles-style level bar for brightness / speed tiles ───────── */
static bool ha_area_intersect(const lv_area_t *a, const lv_area_t *b, lv_area_t *out) {
    out->x1 = a->x1 > b->x1 ? a->x1 : b->x1;
    out->y1 = a->y1 > b->y1 ? a->y1 : b->y1;
    out->x2 = a->x2 < b->x2 ? a->x2 : b->x2;
    out->y2 = a->y2 < b->y2 ? a->y2 : b->y2;
    return out->x1 <= out->x2 && out->y1 <= out->y2;
}

static void ha_draw_flat_rect(lv_layer_t *layer, const lv_area_t *area,
                              lv_color_t color, int radius) {
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.base.layer = layer;
    d.bg_color = color;
    d.bg_opa = LV_OPA_COVER;
    d.border_opa = LV_OPA_TRANSP;
    d.radius = radius;
    lv_draw_rect(layer, &d, area);
}

static void ha_levelbar_draw_cb(lv_event_t *e) {
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_obj_t *bar = lv_event_get_current_target(e);
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!layer || !bar || !tw) return;
    int pct = tw->slider_pct;
    if (pct <= 0) return;
    if (pct > 100) pct = 100;

    lv_area_t area;
    lv_obj_get_coords(bar, &area);
    int w = lv_area_get_width(&area);
    int h = lv_area_get_height(&area);
    if (w < 8 || h < 6) return;

    int radius = lv_obj_get_style_radius(bar, LV_PART_MAIN);
    if (radius > h / 2) radius = h / 2;
    int end_radius = h / 4;
    if (end_radius < 2) end_radius = 2;
    int min_fill = radius + end_radius;
    if (min_fill > w) min_fill = w;
    int fill = pct >= 100 ? w : (w * pct + 50) / 100;
    if (fill < min_fill) fill = min_fill;
    if (fill > w) fill = w;

    lv_color_t accent = lv_color_hex(tw->cached_accent);
    const lv_area_t clip_ori = layer->_clip_area;
    lv_area_t clip;
    lv_area_t start_range = { area.x1, area.y1, area.x1 + fill - end_radius - 1, area.y2 };
    if (ha_area_intersect(&clip_ori, &start_range, &clip)) {
        layer->_clip_area = clip;
        ha_draw_flat_rect(layer, &area, accent, radius);
    }
    lv_area_t end_range = { area.x1 + fill - end_radius, area.y1, area.x1 + fill - 1, area.y2 };
    if (ha_area_intersect(&clip_ori, &end_range, &clip)) {
        layer->_clip_area = clip;
        lv_area_t end_piece = { area.x1 + fill - 2 * end_radius, area.y1,
                                area.x1 + fill - 1, area.y2 };
        ha_draw_flat_rect(layer, &end_piece, accent, end_radius);
    }
    layer->_clip_area = clip_ori;

    /* Card-coloured handle line at the fill end (HomeTiles level_bar). */
    int hw = h * 7 / 100;
    if (hw < 3) hw = 3;
    int hh = h * 42 / 100;
    if (hh < 6) hh = 6;
    int cx = area.x1 + fill - 1;
    int hx = cx - hw / 2;
    int hy = area.y1 + (h - hh) / 2;
    lv_area_t handle = { hx, hy, hx + hw - 1, hy + hh - 1 };
    ha_draw_flat_rect(layer, &handle,
                      lv_obj_get_style_bg_color(tw->tile, LV_PART_MAIN), hw / 2);
}

static int ha_bar_pct_at_x(ha_tile_w_t *tw, lv_coord_t x) {
    if (!tw || !tw->slider) return 0;
    lv_area_t area;
    lv_obj_get_coords(tw->slider, &area);
    int w = lv_area_get_width(&area);
    if (w <= 0) return 0;
    int rel = (int)x - area.x1;
    int pct = (rel * 100 + w / 2) / w;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static void ha_bar_update_from_point(ha_tile_w_t *tw) {
    lv_indev_t *indev = lv_indev_active();
    if (!tw || !indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int pct = ha_bar_pct_at_x(tw, p.x);
    if (pct != tw->slider_pct) {
        tw->slider_pct = pct;
        if (tw->slider) lv_obj_invalidate(tw->slider);
    }
}

static void slider_pressed_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw || !tw->view.available || tw->cfg.entity_id[0] == '\0') return;
    tw->bar_dragging = true;
    tw->pre_view = tw->view;
    ha_bar_update_from_point(tw);
}

static void slider_pressing_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw || !tw->bar_dragging) return;
    ha_bar_update_from_point(tw);
}

static void slider_clicked_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
}

static void slider_cancel_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    tw->bar_dragging = false;
    if (tw->view_valid) {
        tw->slider_pct = tw->view.percent;
        if (tw->slider) lv_obj_invalidate(tw->slider);
    }
}

static void slider_released_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_target(e);
    if (!tw || !slider || !tw->view.available || tw->cfg.entity_id[0] == '\0') return;
    if (tw->bar_dragging) ha_bar_update_from_point(tw);
    tw->bar_dragging = false;

    int pct = tw->slider_pct;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", tw->cfg.entity_id);

    switch (tw->cfg.domain) {
    case HA_DOMAIN_LIGHT:
        snprintf(call.domain, sizeof(call.domain), "light");
        if (pct <= 0) {
            snprintf(call.service, sizeof(call.service), "turn_off");
        } else {
            snprintf(call.service, sizeof(call.service), "turn_on");
            call.has_brightness = true;
            call.brightness = (pct * 255) / 100;
        }
        break;
    case HA_DOMAIN_FAN:
        snprintf(call.domain, sizeof(call.domain), "fan");
        snprintf(call.service, sizeof(call.service), "set_percentage");
        call.has_percentage = true;
        call.percentage = pct;
        break;
    case HA_DOMAIN_COVER:
        snprintf(call.domain, sizeof(call.domain), "cover");
        snprintf(call.service, sizeof(call.service), "set_cover_position");
        call.has_position = true;
        call.position = pct;
        break;
    case HA_DOMAIN_HUMIDIFIER:
        snprintf(call.domain, sizeof(call.domain), "humidifier");
        snprintf(call.service, sizeof(call.service), "set_humidity");
        call.has_percentage = true;
        call.percentage = pct;
        break;
    default:
        return;
    }
    /* Optimistic feedback: reflect the new level now; the update loop holds
     * this until the poll reflects the change (the pre-drag value must not
     * flash back). */
    tw->pre_view = tw->view;
    tw->view.percent = pct;
    switch (tw->cfg.domain) {
    case HA_DOMAIN_LIGHT:
        tw->view.on = (pct > 0);
        snprintf(tw->view.value, sizeof(tw->view.value), "%s", tw->view.on ? "On" : "Off");
        snprintf(tw->view.secondary, sizeof(tw->view.secondary),
                 "Brightness %d%%", pct);
        break;
    case HA_DOMAIN_HUMIDIFIER:
        snprintf(tw->view.secondary, sizeof(tw->view.secondary), "%d%%", pct);
        break;
    case HA_DOMAIN_FAN:
        snprintf(tw->view.secondary, sizeof(tw->view.secondary), "%d%%", pct);
        break;
    default:
        break;
    }
    ha_client_request_service(&call);
    ha_kick_poll();
    ha_optimistic_apply(tw);
}

static void temp_step(ha_tile_w_t *tw, float delta) {
    if (!tw || !tw->view.available || tw->cfg.entity_id[0] == '\0') return;
    float target = tw->view.target + delta;
    if (target < 5.0f) target = 5.0f;
    if (target > 35.0f) target = 35.0f;
    tw->view.target = target;

    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.domain, sizeof(call.domain), "%s", ha_domain_name(tw->cfg.domain));
    snprintf(call.service, sizeof(call.service), "set_temperature");
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", tw->cfg.entity_id);
    call.has_temperature = true;
    call.temperature = target;
    ha_client_request_service(&call);
    ha_kick_poll();

    if (tw->temp_value) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f", (double)target);
        set_text_if_changed(tw->temp_value, buf);
    }
}

static void temp_up_cb(lv_event_t *e)   { temp_step((ha_tile_w_t *)lv_event_get_user_data(e),  0.5f); }
static void temp_down_cb(lv_event_t *e) { temp_step((ha_tile_w_t *)lv_event_get_user_data(e), -0.5f); }

/* Alarm panels never change state on a stray tile tap. This dedicated button
 * arms (away) when disarmed and disarms when armed, so the action is always
 * deliberate and labelled. */
static void alarm_btn_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw || !tw->view.available || tw->cfg.entity_id[0] == '\0') return;
    queue_service(HA_DOMAIN_ALARM, tw->view.on ? "alarm_disarm" : "alarm_arm_away",
                  tw->cfg.entity_id);
}

/* Covers get explicit open / stop / close buttons. A slider is wrong here:
 * it reads like a scrollbar and a horizontal drag fights the page-swipe
 * gesture, which is exactly the reported symptom. */
static void cover_send(ha_tile_w_t *tw, const char *service) {
    if (!tw || !tw->view.available || tw->cfg.entity_id[0] == '\0') return;
    queue_service(HA_DOMAIN_COVER, service, tw->cfg.entity_id);
}
static void cover_open_cb(lv_event_t *e)  { cover_send((ha_tile_w_t *)lv_event_get_user_data(e), "open_cover"); }
static void cover_stop_cb(lv_event_t *e)  { cover_send((ha_tile_w_t *)lv_event_get_user_data(e), "stop_cover"); }
static void cover_close_cb(lv_event_t *e) { cover_send((ha_tile_w_t *)lv_event_get_user_data(e), "close_cover"); }

/* Direct brightness control: a horizontal drag anywhere on a light tile dims /
 * brightens it; a plain tap is left to tile_clicked_cb (toggle). No separate
 * slider — the whole card is the control, per the design. */
static void light_send_percent(ha_tile_w_t *tw, int pct)
{
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.domain, sizeof(call.domain), "light");
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", tw->cfg.entity_id);

    /* pre_view was captured on PRESSED (before the live drag changed the
     * percent); do not recapture it here or the confirmation test is fooled. */
    if (pct <= 0) {
        snprintf(call.service, sizeof(call.service), "turn_off");
        tw->view.on = false;
        snprintf(tw->view.value, sizeof(tw->view.value), "Off");
    } else {
        snprintf(call.service, sizeof(call.service), "turn_on");
        call.has_brightness = true;
        call.brightness = (pct * 255) / 100;
        tw->view.on = true;
        snprintf(tw->view.value, sizeof(tw->view.value), "On");
    }
    tw->view.percent = pct;
    snprintf(tw->view.secondary, sizeof(tw->view.secondary), "Brightness %d%%", pct);

    ha_client_request_service(&call);
    ha_kick_poll();
    ha_optimistic_apply(tw);
}

static void light_pressed_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_indev_t *indev = lv_indev_active();
    if (!tw || !indev) return;
    lv_point_t p; lv_indev_get_point(indev, &p);
    tw->press_x  = p.x;
    tw->dragging = false;
    tw->dragged  = false;
    tw->drag_pct = tw->view.percent;
    /* Snapshot the last poll-confirmed view BEFORE the live drag mutates
     * percent, so confirmation compares against the real pre-action state. */
    tw->pre_view = tw->view;
}

static void light_pressing_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_indev_t *indev = lv_indev_active();
    if (!tw || !indev) return;
    lv_point_t p; lv_indev_get_point(indev, &p);
    int dx = p.x - tw->press_x;
    if (abs(dx) > 14) tw->dragging = true;
    if (!tw->dragging) return;

    int w = lv_obj_get_content_width(tw->tile);
    if (w <= 0) return;
    int np = tw->drag_pct + (dx * 100) / w;
    if (np < 0) np = 0;
    if (np > 100) np = 100;
    tw->view.percent = np;
    tile_update_fill(tw, np);
}

static void light_released_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    if (tw->dragging) {
        tw->dragged = true;      /* suppress the CLICKED that follows this press */
        light_send_percent(tw, tw->view.percent);
    }
    tw->dragging = false;
}

/* ── Build helpers ────────────────────────────────────────────────────── */

static void grid_metrics(int *cell_w, int *cell_h) {
    int w = ui_page_root_size();
    *cell_w = (w - (HA_COLS - 1) * HA_GAP) / HA_COLS;
    *cell_h = (w - (HA_ROWS - 1) * HA_GAP) / HA_ROWS;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text,
                            const lv_font_t *font, uint32_t color) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text ? text : "");
    return l;
}

/* HomeTiles-style text fitting: step the state/subtitle font down through the
 * existing Montserrat ladder until the line fits the tile's text column. The
 * fallback keeps the smallest font and lets LV_LABEL_LONG_DOT ellipsize. */
static const lv_font_t *ha_fit_font(const char *text, int width, const lv_font_t *largest) {
    if (!text || width <= 0 || !largest) return largest;
    static const lv_font_t *const ladder[] = {
        &lv_font_montserrat_16, &lv_font_montserrat_14,
        &lv_font_montserrat_12, &lv_font_montserrat_10,
    };
    const int max_h = lv_font_get_line_height(largest);
    const lv_font_t *pick = largest;
    for (size_t i = 0; i < sizeof(ladder) / sizeof(ladder[0]); i++) {
        if (lv_font_get_line_height(ladder[i]) > max_h) continue;
        pick = ladder[i];
        lv_point_t size;
        lv_text_get_size(&size, text, ladder[i], 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (size.x <= width) return ladder[i];
    }
    return pick;
}

static void ha_set_fitted_text(lv_obj_t *lbl, const char *text, int width,
                               const lv_font_t *largest) {
    if (!lbl) return;
    const lv_font_t *f = ha_fit_font(text, width, largest);
    if (lv_obj_get_style_text_font(lbl, LV_PART_MAIN) != f) {
        lv_obj_set_style_text_font(lbl, f, 0);
    }
    const int lh = lv_font_get_line_height(f);
    if (lv_obj_get_height(lbl) != lh) lv_obj_set_height(lbl, lh);
    set_text_if_changed(lbl, text);
}

/* Full-height accent fill strip across the left edge of a tile (V3 style). */
static void tile_add_fill(ha_tile_w_t *tw, uint32_t accent, int w, int h, int pad)
{
    lv_obj_t *fill = lv_obj_create(tw->tile);
    lv_obj_remove_style_all(fill);
    lv_obj_add_flag(fill, LV_OBJ_FLAG_FLOATING);
    lv_obj_clear_flag(fill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(fill, -pad, -pad);
    lv_obj_set_size(fill, 0, h);
    lv_obj_set_style_bg_color(fill, lv_color_hex(tile_fill_bg(accent)), 0);
    lv_obj_set_style_bg_grad_dir(fill, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(fill, 0, 0);
    lv_obj_set_style_radius(fill, 0, 0);
    lv_obj_set_style_clip_corner(tw->tile, true, 0);
    tw->fill = fill;
}

static void tile_update_fill(ha_tile_w_t *tw, int pct)
{
    if (!tw || !tw->fill) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int tw_w = lv_obj_get_width(tw->tile);
    int tw_h = lv_obj_get_height(tw->tile);
    if (tw_w <= 0) return;
    int fw = (tw_w * pct + 50) / 100;
    lv_obj_set_size(tw->fill, fw, tw_h > 0 ? tw_h : 0);
}

static void tile_apply_bg(ha_tile_w_t *tw, uint32_t accent)
{
    if (!tw || !tw->tile || tw->cfg.has_bg) return;
    lv_obj_set_style_bg_color(tw->tile, lv_color_hex(tile_card_bg(accent)), 0);
    lv_obj_set_style_bg_grad_dir(tw->tile, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_opa(tw->tile, LV_OPA_COVER, 0);
}

/* Solid pastel icon tile with a dark or white glyph depending on luminance. */
static lv_obj_t *make_chip(lv_obj_t *parent, const char *symbol, uint32_t accent,
                           int size, lv_obj_t **icon_out)
{
    lv_obj_t *chip = lv_obj_create(parent);
    lv_obj_remove_style_all(chip);
    lv_obj_clear_flag(chip, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(chip, size, size);
    lv_obj_set_style_radius(chip, (size * 36) / 100, 0);
    lv_obj_set_style_bg_color(chip, lv_color_hex(accent), 0);
    lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(chip, 1, 0);
    lv_obj_set_style_border_color(chip, lv_color_white(), 0);
    lv_obj_set_style_border_opa(chip, 48, 0);
    lv_obj_set_style_shadow_width(chip, 0, 0);

    lv_obj_t *icon = make_label(chip, symbol ? symbol : "", &lv_font_material_ha_24,
                                ink_for_accent(accent));
    lv_obj_center(icon);
    if (icon_out) *icon_out = icon;
    return chip;
}

/* V3 header: solid icon tile + stacked title / subtitle. */
static lv_obj_t *build_header(ha_tile_w_t *tw, const ha_tile_cfg_t *cfg,
                              uint32_t accent, int gb, int chip_size,
                              bool large_title)
{
    lv_obj_t *header = lv_obj_create(tw->tile);
    lv_obj_remove_style_all(header);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(header, LV_PCT(100));
    lv_obj_set_height(header, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(header, 0, 0);
    bool tiny = (tw->cfg.w == 1);
    lv_obj_set_style_pad_column(header, tiny ? 7 : 9, 0);

    tw->chip = make_chip(header, symbol_for_icon(cfg->icon, cfg->domain),
                         accent, chip_size, &tw->icon);

    int content_w = lv_obj_get_content_width(tw->tile);
    if (content_w <= 0) {
        content_w = lv_obj_get_width(tw->tile) -
                    2 * lv_obj_get_style_pad_left(tw->tile, LV_PART_MAIN);
    }
    tw->text_w = content_w - chip_size - (tiny ? 7 : 9);
    if (tw->text_w < 30) tw->text_w = 30;

    lv_obj_t *htxt = lv_obj_create(header);
    lv_obj_remove_style_all(htxt);
    lv_obj_clear_flag(htxt, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(htxt, 10);
    lv_obj_set_flex_grow(htxt, 1);
    lv_obj_set_height(htxt, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(htxt, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(htxt, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(htxt, 0, 0);
    lv_obj_set_style_pad_row(htxt, 1, 0);

    const lv_font_t *tf = large_title ? &lv_font_montserrat_16 : &lv_font_montserrat_14;
    tw->label = make_label(htxt, cfg->label, tf, tile_title_color(gb));
    if (tw->cfg.w == 1) {
        /* Narrow tiles trade a little tracking for full entity-name fit. */
        lv_obj_set_style_text_letter_space(tw->label, -1, 0);
    }
    lv_obj_set_width(tw->label, LV_PCT(100));
    lv_obj_set_height(tw->label, lv_font_get_line_height(tf));
    lv_label_set_long_mode(tw->label, LV_LABEL_LONG_DOT);

    tw->pill = make_label(htxt, "", &lv_font_montserrat_12, tile_sub_color(gb));
    lv_obj_set_width(tw->pill, LV_PCT(100));
    lv_obj_set_height(tw->pill, lv_font_get_line_height(&lv_font_montserrat_12));
    lv_label_set_long_mode(tw->pill, LV_LABEL_LONG_DOT);

    return header;
}

/* Round tinted action button with a centred symbol. LVGL gives every child
 * the GESTURE_BUBBLE flag by default (lv_obj.c), so a horizontal drag on a
 * control bubbles up to the screen and flips the page. Clearing it here keeps
 * button/slider interaction inside the tile. */
static lv_obj_t *make_round_btn(lv_obj_t *parent, const char *symbol,
                                uint32_t accent, lv_event_cb_t cb, ha_tile_w_t *tw) {
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 44, 44);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x08101d), 0);
    lv_obj_set_style_bg_opa(btn, 90, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_white(), 0);
    lv_obj_set_style_border_opa(btn, 38, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(accent), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, 150, LV_STATE_PRESSED);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, tw);
    lv_obj_t *l = make_label(btn, symbol, &lv_font_montserrat_18,
                             tile_title_color(app_config_get()->color_brightness));
    lv_obj_center(l);
    return btn;
}

static lv_obj_t *make_wide_btn(lv_obj_t *parent, const char *symbol,
                               const char *text, uint32_t accent,
                               lv_event_cb_t cb, ha_tile_w_t *tw)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_width(btn, LV_PCT(100));
    lv_obj_set_height(btn, 44);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x08101d), 0);
    lv_obj_set_style_bg_opa(btn, 84, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_white(), 0);
    lv_obj_set_style_border_opa(btn, 34, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(accent), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, 150, LV_STATE_PRESSED);
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btn, 8, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, tw);
    uint32_t ink = tile_title_color(app_config_get()->color_brightness);
    lv_obj_t *il = make_label(btn, symbol, &lv_font_montserrat_16, ink);
    lv_obj_t *tl = make_label(btn, text, &lv_font_montserrat_14, ink);
    lv_obj_clear_flag(il, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(tl, LV_OBJ_FLAG_CLICKABLE);
    return btn;
}

static const lv_font_t *value_font_for(const ha_tile_cfg_t *cfg) {
    int area = cfg->w * cfg->h;
    if (area >= 4) {
        if (cfg->domain == HA_DOMAIN_CLIMATE || cfg->domain == HA_DOMAIN_WATER_HEATER) {
            return &lv_font_montserrat_48;
        }
        if (cfg->domain == HA_DOMAIN_ALARM) return &lv_font_montserrat_32;
        return &lv_font_montserrat_40;
    }
    if (area >= 2) return &lv_font_montserrat_28;
    return &lv_font_montserrat_24;
}

/* ── Rich media_player tile ───────────────────────────────────────────── */

static void build_media_tile(ha_tile_w_t *tw, const ha_tile_cfg_t *cfg,
                             uint32_t accent, int tile_w, int tile_h);
static void render_media_tile(ha_tile_w_t *tw, const ha_entity_view_t *view,
                              bool valid, int gb, uint32_t accent);

static void media_send(ha_tile_w_t *tw, const char *service) {
    if (!tw || tw->cfg.entity_id[0] == '\0' || !tw->view.available) return;

    if (strcmp(service, "media_play") == 0 || strcmp(service, "media_pause") == 0) {
        tw->pre_view = tw->view;
        tw->view.on = (strcmp(service, "media_play") == 0);
        queue_service(HA_DOMAIN_MEDIA_PLAYER, service, tw->cfg.entity_id);
        ha_optimistic_apply(tw);
    } else {
        queue_service(HA_DOMAIN_MEDIA_PLAYER, service, tw->cfg.entity_id);
        ha_kick_poll();
    }
}

static void media_prev_cb(lv_event_t *e) {
    media_send((ha_tile_w_t *)lv_event_get_user_data(e), "media_previous_track");
}
static void media_next_cb(lv_event_t *e) {
    media_send((ha_tile_w_t *)lv_event_get_user_data(e), "media_next_track");
}
static void media_play_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    media_send(tw, tw->view.on ? "media_pause" : "media_play");
}

static const lv_font_t *media_symbol_font(int size) {
    if (size >= 54) return &lv_font_montserrat_28;
    if (size >= 42) return &lv_font_montserrat_24;
    if (size >= 32) return &lv_font_montserrat_20;
    return &lv_font_montserrat_16;
}

/* Transport button. Completely invisible at rest (the glyph alone floats on the
 * cover); pressing draws a soft glass ring, so the only chrome you ever see is
 * the tap feedback. */
static lv_obj_t *make_media_btn(lv_obj_t *parent, const char *symbol, int size,
                                bool primary, lv_event_cb_t cb, ha_tile_w_t *tw,
                                lv_obj_t **out_lbl) {
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_color(btn,
        primary ? lv_color_hex(0xf7f9fd) : lv_color_hex(0x08101d), 0);
    lv_obj_set_style_bg_opa(btn, primary ? LV_OPA_COVER : 92, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_white(), 0);
    lv_obj_set_style_border_opa(btn, primary ? 130 : 42, 0);
    lv_obj_set_style_bg_color(btn, lv_color_white(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, primary ? LV_OPA_COVER : LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_t *lbl = make_label(btn, symbol, media_symbol_font(size),
                               primary ? 0x101b2b : 0xf7f9fd);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, tw);
    if (out_lbl) *out_lbl = lbl;
    return btn;
}

static lv_obj_t *media_text_label(lv_obj_t *parent, uint32_t color,
                                  const lv_font_t *font) {
    lv_obj_t *l = make_label(parent, "", font, color);
    lv_obj_set_width(l, LV_PCT(100));
    /* Pin one line: with a content height the DOT long-mode would keep the
     * wrapped second line and push into the progress row on the 2x1/1x1. */
    lv_obj_set_height(l, lv_font_get_line_height(font));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

static void media_fmt_time(int seconds, char *out, size_t out_len) {
    if (seconds < 0) seconds = 0;
    snprintf(out, out_len, "%d:%02d", seconds / 60, seconds % 60);
}

static lv_obj_t *media_make_text_label(lv_obj_t *parent, const lv_font_t *font,
                                       uint32_t color, int lines)
{
    lv_obj_t *l = make_label(parent, "", font, color);
    lv_obj_set_width(l, LV_PCT(100));
    lv_coord_t lh = lv_font_get_line_height(font);
    if (lines <= 1) {
        lv_obj_set_height(l, lh);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    } else {
        lv_obj_set_height(l, lh * lines);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    }
    return l;
}

static void media_build_art_in(lv_obj_t *parent, ha_tile_w_t *tw,
                               uint32_t accent, int w, int h)
{
    tw->media_art = lv_obj_create(parent);
    lv_obj_remove_style_all(tw->media_art);
    lv_obj_set_size(tw->media_art, w, h);
    lv_obj_clear_flag(tw->media_art, LV_OBJ_FLAG_SCROLLABLE |
                                       LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(tw->media_art, lv_color_hex(tile_card_bg(accent)), 0);
    lv_obj_set_style_bg_opa(tw->media_art, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(tw->media_art, 22, 0);
    lv_obj_set_style_border_width(tw->media_art, 1, 0);
    lv_obj_set_style_border_color(tw->media_art, lv_color_white(), 0);
    lv_obj_set_style_border_opa(tw->media_art, 38, 0);
    lv_obj_set_style_clip_corner(tw->media_art, true, 0);
    tw->media_art_px = (w < h) ? w : h;

    tw->img = lv_image_create(tw->media_art);
    lv_obj_set_size(tw->img, LV_PCT(100), LV_PCT(100));
    lv_obj_center(tw->img);
    lv_image_set_inner_align(tw->img, LV_IMAGE_ALIGN_COVER);
    lv_obj_clear_flag(tw->img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(tw->img, LV_OBJ_FLAG_HIDDEN);

    tw->media_ph = make_label(tw->media_art, LV_SYMBOL_AUDIO,
                              &lv_font_montserrat_28, ink_for_accent(accent));
    lv_obj_center(tw->media_ph);
    lv_obj_set_style_text_opa(tw->media_ph, LV_OPA_50, 0);
}

/* Text block shared by every size: source/“now playing”, title, artist.
 * `big` selects the larger pair used by the full-width 4x2 hero card. */
static lv_obj_t *media_build_info(ha_tile_w_t *tw, lv_obj_t *parent,
                                  bool overline, bool big) {
    lv_obj_t *info = lv_obj_create(parent);
    lv_obj_remove_style_all(info);
    lv_obj_clear_flag(info, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(info, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(info, LV_PCT(100));
    lv_obj_set_height(info, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(info, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(info, 0, 0);

    if (overline) {
        tw->media_overline = make_label(info, "NOW PLAYING",
                                        &lv_font_montserrat_12, 0xffffff);
        lv_obj_set_style_text_letter_space(tw->media_overline, 2, 0);
        lv_obj_set_style_text_opa(tw->media_overline, LV_OPA_70, 0);
        lv_obj_set_width(tw->media_overline, LV_PCT(100));
        lv_label_set_long_mode(tw->media_overline, LV_LABEL_LONG_DOT);
    }

    tw->media_title = media_text_label(
        info, 0xffffff, big ? &s_media_title_lg : &s_media_title_font);
    tw->media_artist = media_text_label(
        info, 0xc8c8c8, big ? &s_media_artist_lg : &s_media_artist_font);
    return info;
}

/* Progress bar + elapsed/total. Hidden when the entity reports no duration
 * (live radio, some TVs). */
static void media_build_progress(ha_tile_w_t *tw, lv_obj_t *parent,
                                 uint32_t accent, bool show_times) {
    tw->media_progress = lv_obj_create(parent);
    lv_obj_remove_style_all(tw->media_progress);
    lv_obj_clear_flag(tw->media_progress, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(tw->media_progress, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(tw->media_progress, LV_PCT(100));
    lv_obj_set_height(tw->media_progress, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(tw->media_progress, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tw->media_progress, 4, 0);

    tw->media_bar = lv_bar_create(tw->media_progress);
    lv_obj_set_width(tw->media_bar, LV_PCT(100));
    lv_obj_set_height(tw->media_bar, 4);
    lv_bar_set_range(tw->media_bar, 0, 1000);
    lv_bar_set_value(tw->media_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(tw->media_bar, 2, 0);
    lv_obj_set_style_radius(tw->media_bar, 2, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(tw->media_bar, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(tw->media_bar, LV_OPA_20, 0);
    lv_obj_set_style_bg_color(tw->media_bar, lv_color_hex(lift_color(accent, 30)),
                              LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(tw->media_bar, LV_OPA_COVER, LV_PART_INDICATOR);

    if (show_times) {
        lv_obj_t *row = lv_obj_create(tw->media_progress);
        lv_obj_remove_style_all(row);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        tw->media_elapsed = make_label(row, "0:00", &lv_font_montserrat_12, 0xb8b8b8);
        tw->media_total = make_label(row, "0:00", &lv_font_montserrat_12, 0xb8b8b8);
    }
}

static void media_build_controls(ha_tile_w_t *tw, lv_obj_t *parent,
                                 int play_size, int side_size) {
    tw->media_controls = lv_obj_create(parent);
    lv_obj_remove_style_all(tw->media_controls);
    lv_obj_clear_flag(tw->media_controls, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(tw->media_controls, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(tw->media_controls, LV_PCT(100));
    lv_obj_set_height(tw->media_controls, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(tw->media_controls, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tw->media_controls, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(tw->media_controls,
                                play_size >= 54 ? 18 : (play_size >= 40 ? 12 : 8), 0);

    tw->media_prev = make_media_btn(tw->media_controls, LV_SYMBOL_PREV,
                                    side_size, false, media_prev_cb, tw, NULL);
    tw->media_play = make_media_btn(tw->media_controls, LV_SYMBOL_PLAY,
                                    play_size, true, media_play_cb, tw,
                                    &tw->media_play_lbl);
    tw->media_next = make_media_btn(tw->media_controls, LV_SYMBOL_NEXT,
                                    side_size, false, media_next_cb, tw, NULL);
}

/* Artwork frame. The cover is clipped by the tile's rounded corner; the image
 * is exactly PPA-scaled to this box when the fetched cover is square, so LVGL
 * does not re-scale it on every redraw. */
static void media_build_art(ha_tile_w_t *tw, uint32_t accent,
                            int x, int y, int w, int h) {
    tw->media_art = lv_obj_create(tw->tile);
    lv_obj_remove_style_all(tw->media_art);
    lv_obj_set_pos(tw->media_art, x, y);
    lv_obj_set_size(tw->media_art, w, h);
    lv_obj_clear_flag(tw->media_art, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(tw->media_art, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(tw->media_art, lv_color_hex(tile_card_bg(accent)), 0);
    lv_obj_set_style_bg_opa(tw->media_art, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(tw->media_art,
                            lv_obj_get_style_radius(tw->tile, 0), 0);
    lv_obj_set_style_clip_corner(tw->media_art, true, 0);
    tw->media_art_px = (w < h) ? w : h;

    tw->img = lv_image_create(tw->media_art);
    lv_obj_set_size(tw->img, LV_PCT(100), LV_PCT(100));
    lv_obj_center(tw->img);
    lv_image_set_inner_align(tw->img, LV_IMAGE_ALIGN_COVER);
    lv_obj_clear_flag(tw->img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(tw->img, LV_OBJ_FLAG_HIDDEN);

    tw->media_ph = make_label(tw->media_art, LV_SYMBOL_AUDIO,
                              &lv_font_montserrat_28, lift_color(accent, 35));
    lv_obj_center(tw->media_ph);
    lv_obj_set_style_text_opa(tw->media_ph, LV_OPA_60, 0);
}

/* Full-tile dimming layer. A single translucent black sheet keeps the whole
 * cover evenly muted (no hard band across the artwork) while the overlaid type
 * stays readable. */
static lv_obj_t *media_build_dim(ha_tile_w_t *tw, lv_opa_t opa) {
    lv_obj_t *dim = lv_obj_create(tw->tile);
    lv_obj_remove_style_all(dim);
    lv_obj_clear_flag(dim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(dim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(dim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(dim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(dim, opa, 0);
    return dim;
}

static lv_obj_t *media_build_panel(ha_tile_w_t *tw, int x, int y, int w, int h) {
    lv_obj_t *panel = lv_obj_create(tw->tile);
    lv_obj_remove_style_all(panel);
    lv_obj_set_pos(panel, x, y);
    lv_obj_set_size(panel, w, h);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(panel, 14, 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    return panel;
}

/* ── "Play on" device picker ───────────────────────────────────────────── */

/* Row user-data encoding: source rows carry their source index, local cast
 * targets are offset into a disjoint range. */
#define MEDIA_ROW_LOCAL_BASE 1000

static void media_sheet_close(ha_tile_w_t *tw) {
    if (tw && tw->media_sheet) {
        lv_obj_add_flag(tw->media_sheet, LV_OBJ_FLAG_HIDDEN);
    }
}

static void media_sheet_bg_cb(lv_event_t *e) {
    media_sheet_close(lv_event_get_user_data(e));
}

/* Device names rarely match exactly across HA and Spotify ("Living Room" vs
 * "Living Room HomePod"), so compare case-folded with spaces removed and fall
 * back to a substring test for names long enough to be meaningful. */
static bool media_name_match(const char *a, const char *b) {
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

static const char *media_platform_tag(const char *platform) {
    if (strcmp(platform, "cast") == 0) return "CAST";
    if (strcmp(platform, "androidtv") == 0) return "ANDROID";
    if (strcmp(platform, "appletv") == 0) return "AIRPLAY";
    return "";
}

static void media_sheet_fill(ha_tile_w_t *tw);

static void media_source_click(ha_tile_w_t *tw, int idx) {
    if (!tw || idx < 0 || idx >= tw->view.media_source_count) return;
    const char *src = tw->view.media_sources[idx];
    snprintf(tw->view.media_source, sizeof(tw->view.media_source), "%s", src);
    tw->cast_wait[0] = '\0';
    tw->action_ms = esp_timer_get_time() / 1000;
    queue_service_source(HA_DOMAIN_MEDIA_PLAYER, "select_source",
                         tw->cfg.entity_id, src);
    media_sheet_close(tw);
}

/* A local player is not necessarily known to Spotify yet. If it already is
 * (the app is open there), switch to it. Otherwise launch Spotify on it; the
 * render pass below switches playback once the device shows up in
 * source_list. */
static void media_local_click(ha_tile_w_t *tw, int idx) {
    if (!tw || idx < 0 || idx >= s_local_media_count) return;
    const ha_local_media_t *d = &s_local_media[idx];

    for (int i = 0; i < tw->view.media_source_count; i++) {
        if (media_name_match(d->name, tw->view.media_sources[i])) {
            media_source_click(tw, i);
            return;
        }
    }

    const char *type = "app";
    const char *app_id = "com.spotify.tv.android";
    if (strcmp(d->platform, "cast") == 0) {
        /* HA's cast integration launches an arbitrary receiver from JSON. */
        type = "cast";
        app_id = "{\"app_id\":\"CC32E753\"}";
    } else if (strcmp(d->platform, "appletv") == 0) {
        app_id = "com.spotify.client";
    }
    queue_service_media_app(d->entity_id, type, app_id);

    snprintf(tw->cast_wait, sizeof(tw->cast_wait), "%s", d->name);
    tw->cast_wait_ms = esp_timer_get_time() / 1000;
    media_sheet_close(tw);
}

static void media_sheet_row_cb(lv_event_t *e) {
    ha_tile_w_t *tw = lv_event_get_user_data(e);
    lv_obj_t *row = lv_event_get_target(e);
    if (!tw || !row) return;
    int code = (int)(intptr_t)lv_obj_get_user_data(row);
    if (code >= MEDIA_ROW_LOCAL_BASE) {
        media_local_click(tw, code - MEDIA_ROW_LOCAL_BASE);
    } else {
        media_source_click(tw, code);
    }
}

static void media_sheet_header(lv_obj_t *list, const char *text) {
    lv_obj_t *lbl = make_label(list, text, &lv_font_montserrat_10, 0x9a9188);
    lv_obj_set_style_text_letter_space(lbl, 2, 0);
    lv_obj_set_style_pad_top(lbl, 2, 0);
}

static void media_sheet_hint(lv_obj_t *list, const char *text) {
    lv_obj_t *lbl = make_label(list, text, &lv_font_montserrat_12, 0x9a9188);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_pad_top(lbl, 6, 0);
}

static lv_obj_t *media_sheet_row(ha_tile_w_t *tw, const char *name, bool current,
                                 const char *tag, int code) {
    lv_obj_t *row = lv_button_create(tw->media_sheet_list);
    lv_obj_set_size(row, LV_PCT(100), 44);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_hor(row, 12, 0);
    lv_obj_set_style_pad_column(row, 9, 0);
    lv_obj_set_style_bg_color(row, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(row, current ? LV_OPA_20 : LV_OPA_10, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, lv_color_white(), 0);
    lv_obj_set_style_border_opa(row, current ? LV_OPA_30 : LV_OPA_10, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_user_data(row, (void *)(intptr_t)code);
    lv_obj_add_event_cb(row, media_sheet_row_cb, LV_EVENT_CLICKED, tw);

    lv_obj_t *icon = make_label(row, LV_SYMBOL_AUDIO, &lv_font_montserrat_14,
                                current ? 0xffffff : 0x9a9188);
    (void)icon;

    lv_obj_t *lbl = make_label(row, name, &s_media_artist_font,
                               current ? 0xffffff : 0xe6ddd3);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(lbl, 1);
    lv_obj_set_width(lbl, 10);   /* flex-grow supplies the real width */

    if (current) {
        lv_obj_t *check = make_label(row, LV_SYMBOL_OK, &lv_font_montserrat_12,
                                     0xfaf6f1);
        (void)check;
    } else if (tag && tag[0]) {
        lv_obj_t *t = make_label(row, tag, &lv_font_montserrat_10, 0x9a9188);
        lv_obj_set_style_text_letter_space(t, 1, 0);
    }
    return row;
}

static void media_sheet_fill(ha_tile_w_t *tw) {
    if (!tw || !tw->media_sheet_list) return;

    lv_obj_clean(tw->media_sheet_list);
    const ha_entity_view_t *v = &tw->view;
    int rows = 0;

    if (v->media_source_count > 0) {
        media_sheet_header(tw->media_sheet_list, "SPOTIFY");
        for (int i = 0; i < v->media_source_count; i++) {
            bool current = strcmp(v->media_sources[i], v->media_source) == 0;
            media_sheet_row(tw, v->media_sources[i], current, "", i);
            rows++;
        }
    }

    int local_rows = 0;
    for (int i = 0; i < s_local_media_count; i++) {
        const ha_local_media_t *d = &s_local_media[i];
        /* The tile's own Spotify entity is not a casting target. */
        if (strcmp(d->entity_id, tw->cfg.entity_id) == 0) continue;
        bool dup = false;
        for (int s = 0; s < v->media_source_count; s++) {
            if (media_name_match(d->name, v->media_sources[s])) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        if (local_rows == 0) media_sheet_header(tw->media_sheet_list, "THIS HOME");
        media_sheet_row(tw, d->name, false, media_platform_tag(d->platform),
                        MEDIA_ROW_LOCAL_BASE + i);
        local_rows++;
        rows++;
    }

    if (rows == 0) {
        media_sheet_hint(tw->media_sheet_list,
                         s_local_media_loaded ? "No Spotify devices found"
                                              : "Searching for devices...");
    }
}

static void media_sheet_show(ha_tile_w_t *tw) {
    if (!tw || !tw->media_sheet || !tw->media_sheet_list) return;

    media_sheet_fill(tw);
    lv_obj_remove_flag(tw->media_sheet, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(tw->media_sheet);

    /* Refresh the local cast list in the background; the poll task publishes
     * it and ha_page_update() refills this sheet when it lands. */
    ha_client_request_local_media();
    ha_kick_poll();
}

static void media_picker_cb(lv_event_t *e) {
    media_sheet_show(lv_event_get_user_data(e));
}

/* Speaker button + the sheet it opens. Both are created for a card; render
 * hides the button while the entity is unavailable. */
/* The picker mark: a loudspeaker cabinet with a tweeter dot and a woofer ring,
 * matching the supplied icon. Drawn from primitives so it stays crisp at every
 * button size. Secondary weight (warm off-white) so it sits with prev/next
 * rather than competing with the play button. */
static void media_build_connect_glyph(lv_obj_t *parent, int btn_size) {
    int h = (btn_size * 15) / 32;
    int w = (h * 2) / 3;
    if (w < 11) w = 11;
    if (h < 16) h = 16;

    lv_obj_t *cab = lv_obj_create(parent);
    lv_obj_remove_style_all(cab);
    lv_obj_clear_flag(cab, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(cab, w, h);
    lv_obj_center(cab);
    lv_obj_set_style_radius(cab, (h * 12) / 100, 0);
    lv_obj_set_style_border_width(cab, 2, 0);
    lv_obj_set_style_border_color(cab, lv_color_hex(0xe6ddd3), 0);
    lv_obj_set_style_border_opa(cab, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(cab, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(cab, 0, 0);

    int tw_d = w / 6;
    if (tw_d < 2) tw_d = 2;
    lv_obj_t *tweeter = lv_obj_create(cab);
    lv_obj_remove_style_all(tweeter);
    lv_obj_clear_flag(tweeter, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(tweeter, tw_d, tw_d);
    lv_obj_set_style_radius(tweeter, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(tweeter, lv_color_hex(0xe6ddd3), 0);
    lv_obj_set_style_bg_opa(tweeter, LV_OPA_COVER, 0);
    lv_obj_align(tweeter, LV_ALIGN_TOP_MID, 0, (h * 20) / 100);

    int wo_d = w - 4;
    if (wo_d < 7) wo_d = 7;
    lv_obj_t *woofer = lv_obj_create(cab);
    lv_obj_remove_style_all(woofer);
    lv_obj_clear_flag(woofer, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(woofer, wo_d, wo_d);
    lv_obj_set_style_radius(woofer, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(woofer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(woofer, 2, 0);
    lv_obj_set_style_border_color(woofer, lv_color_hex(0xe6ddd3), 0);
    lv_obj_set_style_border_opa(woofer, LV_OPA_COVER, 0);
    lv_obj_align(woofer, LV_ALIGN_BOTTOM_MID, 0, -(h * 6) / 100);
}

/* @p row is the transport row: a grow spacer pushes the button to its far
 * right edge, so the picker shares the row's padding, baseline and pressed
 * treatment with prev/next. When @p row is NULL the button floats on the tile
 * at (@p x, @p y) instead (2x2's top-right corner). */
static void media_build_picker(ha_tile_w_t *tw, lv_obj_t *row, int btn_size,
                               int pad, int x, int y) {
    if (row) {
        lv_obj_t *sp = lv_obj_create(row);
        lv_obj_remove_style_all(sp);
        lv_obj_clear_flag(sp, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(sp, 1, 1);
        lv_obj_set_flex_grow(sp, 1);
    }

    lv_obj_t *btn = lv_button_create(row ? row : tw->tile);
    if (!row) {
        lv_obj_add_flag(btn, LV_OBJ_FLAG_FLOATING);
        lv_obj_set_pos(btn, x, y);
    }
    lv_obj_set_size(btn, btn_size, btn_size);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x08101d), 0);
    lv_obj_set_style_bg_opa(btn, 92, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_white(), 0);
    lv_obj_set_style_border_opa(btn, 42, 0);
    lv_obj_set_style_bg_color(btn, lv_color_white(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, media_picker_cb, LV_EVENT_CLICKED, tw);
    media_build_connect_glyph(btn, btn_size);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN);
    tw->media_picker = btn;

    lv_obj_t *sheet = lv_obj_create(tw->tile);
    lv_obj_remove_style_all(sheet);
    lv_obj_add_flag(sheet, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_pos(sheet, 0, 0);
    lv_obj_set_size(sheet, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_radius(sheet, lv_obj_get_style_radius(tw->tile, 0), 0);
    lv_obj_set_style_bg_color(sheet, lv_color_hex(0x08101d), 0);
    lv_obj_set_style_bg_opa(sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(sheet, pad, 0);
    lv_obj_set_style_pad_row(sheet, 10, 0);
    lv_obj_set_flex_flow(sheet, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_event_cb(sheet, media_sheet_bg_cb, LV_EVENT_CLICKED, tw);
    lv_obj_add_flag(sheet, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *head = lv_obj_create(sheet);
    lv_obj_remove_style_all(head);
    lv_obj_clear_flag(head, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_width(head, LV_PCT(100));
    lv_obj_set_height(head, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *title = make_label(head, "PLAY ON", &lv_font_montserrat_12, 0xfaf6f1);
    lv_obj_set_style_text_letter_space(title, 2, 0);
    lv_obj_set_style_text_opa(title, LV_OPA_60, 0);

    lv_obj_t *close = lv_button_create(head);
    lv_obj_set_size(close, 26, 26);
    lv_obj_set_style_radius(close, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(close, 0, 0);
    lv_obj_set_style_pad_all(close, 0, 0);
    lv_obj_set_style_bg_opa(close, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(close, lv_color_white(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(close, LV_OPA_10, LV_STATE_PRESSED);
    lv_obj_add_event_cb(close, media_sheet_bg_cb, LV_EVENT_CLICKED, tw);
    lv_obj_t *xl = make_label(close, LV_SYMBOL_CLOSE, &lv_font_montserrat_12,
                              0x9a9188);
    lv_obj_center(xl);

    lv_obj_t *list = lv_obj_create(sheet);
    lv_obj_remove_style_all(list);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(list, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 6, 0);
    lv_obj_set_style_pad_bottom(list, 2, 0);

    tw->media_sheet = sheet;
    tw->media_sheet_list = list;
}

static void build_media_tile(ha_tile_w_t *tw, const ha_tile_cfg_t *cfg,
                             uint32_t accent, int tile_w, int tile_h) {
    media_fonts_init();
    int gb = app_config_get()->color_brightness;
    uint32_t title_c = tile_title_color(gb);
    uint32_t sub_c = tile_sub_color(gb);

    lv_obj_set_style_radius(tw->tile, 24, 0);
    lv_obj_set_style_border_width(tw->tile, 1, 0);
    lv_obj_set_style_border_color(tw->tile, lv_color_hex(accent), 0);
    lv_obj_set_style_border_opa(tw->tile, 70, 0);
    lv_obj_set_style_clip_corner(tw->tile, true, 0);
    lv_obj_add_flag(tw->tile, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tw->tile, tile_clicked_cb, LV_EVENT_CLICKED, tw);

    if (cfg->w == 4 && cfg->h == 2) {
        /* 4x2 hero: colored card, 184 px album thumb, text middle, controls
         * right, fill-strip progress behind the whole card. */
        const int pad = 24;
        lv_obj_set_style_pad_all(tw->tile, pad, 0);
        lv_obj_set_style_pad_column(tw->tile, 22, 0);
        lv_obj_set_style_pad_row(tw->tile, 0, 0);
        lv_obj_set_flex_flow(tw->tile, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(tw->tile, LV_FLEX_ALIGN_SPACE_BETWEEN,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        tile_add_fill(tw, accent, tile_w, tile_h, pad);

        media_build_art_in(tw->tile, tw, accent, 184, 184);

        lv_obj_t *info = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(info);
        lv_obj_clear_flag(info, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(info, 10);
        lv_obj_set_flex_grow(info, 1);
        lv_obj_set_height(info, tile_h - 2 * pad);
        lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(info, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_all(info, 0, 0);
        lv_obj_set_style_pad_row(info, 0, 0);

        lv_obj_t *ovrow = lv_obj_create(info);
        lv_obj_remove_style_all(ovrow);
        lv_obj_clear_flag(ovrow, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(ovrow, LV_PCT(100));
        lv_obj_set_height(ovrow, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(ovrow, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(ovrow, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(ovrow, 9, 0);
        tw->chip = make_chip(ovrow, symbol_for_icon(cfg->icon, cfg->domain),
                             accent, 38, &tw->icon);
        tw->media_overline = make_label(ovrow, "NOW PLAYING",
                                        &lv_font_montserrat_12, sub_c);
        lv_obj_set_style_text_letter_space(tw->media_overline, 2, 0);

        tw->media_title = media_make_text_label(info, &s_media_title_lg, title_c, 2);
        lv_obj_set_style_margin_top(tw->media_title, 10, 0);
        tw->media_artist = media_make_text_label(info, &s_media_artist_lg, sub_c, 1);
        lv_obj_set_style_margin_top(tw->media_artist, 6, 0);
        media_build_progress(tw, info, accent, true);
        lv_obj_set_style_margin_top(tw->media_progress, 10, 0);

        lv_obj_t *right = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(right);
        lv_obj_clear_flag(right, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(right, 164);
        lv_obj_set_height(right, tile_h - 2 * pad);
        lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(right, LV_FLEX_ALIGN_END,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(right, 0, 0);
        media_build_controls(tw, right, 56, 46);
        media_build_picker(tw, NULL, 44, 12, tile_w - pad - 44, pad);
    } else if (cfg->w == 2 && cfg->h == 2) {
        /* 2x2: colored card, header icon + label/status, album thumb left,
         * track info and transport right. */
        const int pad = 14;
        lv_obj_set_style_pad_all(tw->tile, pad, 0);
        lv_obj_set_style_pad_row(tw->tile, 0, 0);
        lv_obj_set_flex_flow(tw->tile, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(tw->tile, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        tile_add_fill(tw, accent, tile_w, tile_h, pad);
        build_header(tw, cfg, accent, gb, 38, true);

        lv_obj_t *body = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(body);
        lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(body, LV_PCT(100));
        lv_obj_set_height(body, 0);
        lv_obj_set_flex_grow(body, 1);
        lv_obj_set_style_margin_top(body, 10, 0);
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(body, 0, 0);
        lv_obj_set_style_pad_column(body, 14, 0);

        media_build_art_in(body, tw, accent, 126, 126);

        lv_obj_t *info = lv_obj_create(body);
        lv_obj_remove_style_all(info);
        lv_obj_clear_flag(info, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(info, 10);
        lv_obj_set_flex_grow(info, 1);
        lv_obj_set_height(info, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(info, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_all(info, 0, 0);
        lv_obj_set_style_pad_row(info, 0, 0);

        tw->media_title = media_make_text_label(info, &s_media_title_sm, title_c, 2);
        tw->media_artist = media_make_text_label(info, &s_media_artist_sm, sub_c, 1);
        lv_obj_set_style_margin_top(tw->media_artist, 4, 0);
        media_build_progress(tw, info, accent, true);
        lv_obj_set_style_margin_top(tw->media_progress, 6, 0);
        media_build_controls(tw, info, 48, 40);
        lv_obj_set_style_margin_top(tw->media_controls, 8, 0);
        lv_obj_set_flex_align(tw->media_controls, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        media_build_picker(tw, NULL, 36, 12, tile_w - pad - 36, pad);
    } else if (cfg->w == 2 && cfg->h == 1) {
        /* 2x1: colored card, header, art left, text/transport right. */
        const int pad = 14;
        lv_obj_set_style_pad_all(tw->tile, pad, 0);
        lv_obj_set_style_pad_row(tw->tile, 0, 0);
        lv_obj_set_flex_flow(tw->tile, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(tw->tile, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        tile_add_fill(tw, accent, tile_w, tile_h, pad);
        build_header(tw, cfg, accent, gb, 34, false);

        lv_obj_t *body = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(body);
        lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(body, LV_PCT(100));
        lv_obj_set_height(body, 0);
        lv_obj_set_flex_grow(body, 1);
        lv_obj_set_style_margin_top(body, 4, 0);
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(body, 0, 0);
        lv_obj_set_style_pad_column(body, 10, 0);

        media_build_art_in(body, tw, accent, 76, 76);
        lv_obj_t *info = lv_obj_create(body);
        lv_obj_remove_style_all(info);
        lv_obj_clear_flag(info, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(info, 10);
        lv_obj_set_flex_grow(info, 1);
        lv_obj_set_height(info, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(info, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_all(info, 0, 0);
        lv_obj_set_style_pad_row(info, 0, 0);
        tw->media_title = media_make_text_label(info, &s_media_artist_font, title_c, 1);
        tw->media_artist = media_make_text_label(info, &s_media_artist_sm, sub_c, 1);
        lv_obj_set_style_margin_top(tw->media_artist, 3, 0);
        media_build_controls(tw, info, 36, 30);
        lv_obj_set_style_margin_top(tw->media_controls, 5, 0);
        lv_obj_set_flex_align(tw->media_controls, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        media_build_picker(tw, tw->media_controls, 26, 8, 0, 0);
    } else if (cfg->w == 1 && cfg->h == 2) {
        /* 1x2: colored card, header, square art, text and transport below. */
        const int pad = 14;
        lv_obj_set_style_pad_all(tw->tile, pad, 0);
        lv_obj_set_style_pad_row(tw->tile, 0, 0);
        lv_obj_set_flex_flow(tw->tile, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(tw->tile, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        tile_add_fill(tw, accent, tile_w, tile_h, pad);
        build_header(tw, cfg, accent, gb, 32, false);

        lv_obj_t *artwrap = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(artwrap);
        lv_obj_clear_flag(artwrap, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(artwrap, LV_PCT(100));
        lv_obj_set_height(artwrap, tile_w - 2 * pad);
        lv_obj_set_style_margin_top(artwrap, 8, 0);
        media_build_art_in(artwrap, tw, accent, tile_w - 2 * pad, tile_w - 2 * pad);

        lv_obj_t *info = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(info);
        lv_obj_clear_flag(info, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(info, LV_PCT(100));
        lv_obj_set_height(info, 0);
        lv_obj_set_flex_grow(info, 1);
        lv_obj_set_style_margin_top(info, 6, 0);
        lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(info, LV_FLEX_ALIGN_END,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_all(info, 0, 0);
        lv_obj_set_style_pad_row(info, 0, 0);
        tw->media_title = media_make_text_label(info, &s_media_artist_font, title_c, 1);
        tw->media_artist = media_make_text_label(info, &s_media_artist_sm, sub_c, 1);
        lv_obj_set_style_margin_top(tw->media_artist, 2, 0);
        media_build_controls(tw, info, 36, 30);
        lv_obj_set_style_margin_top(tw->media_controls, 5, 0);
        lv_obj_set_flex_align(tw->media_controls, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    } else {
        /* 1x1: compact reference-style speaker tile with fill progress and
         * transport; track title/artist occupy the header lines. */
        const int pad = 10;
        lv_obj_set_style_pad_all(tw->tile, pad, 0);
        lv_obj_set_style_pad_row(tw->tile, 0, 0);
        lv_obj_set_flex_flow(tw->tile, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(tw->tile, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        tile_add_fill(tw, accent, tile_w, tile_h, pad);
        build_header(tw, cfg, accent, gb, 32, false);

        lv_obj_t *body = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(body);
        lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(body, LV_PCT(100));
        lv_obj_set_height(body, 0);
        lv_obj_set_flex_grow(body, 1);
        lv_obj_set_style_margin_top(body, 2, 0);
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(body, LV_FLEX_ALIGN_END,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(body, 0, 0);
        media_build_controls(tw, body, 30, 26);
        lv_obj_set_flex_align(tw->media_controls, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
}

static void button_caption(const char *raw, char *out, size_t out_len)
{
    out[0] = '\0';
    if (raw && raw[0]) {
        const char *t = strchr(raw, 'T');
        if (!t) t = strchr(raw, 't');
        if (!t) t = strchr(raw, ' ');
        if (!t) t = strrchr(raw, ' ');
        if (t && t[1] && t[2] && t[3] == ':' && t[4] && t[5]) {
            snprintf(out, out_len, "Last used %.5s", t + 1);
            return;
        }
        const char *colon = strchr(raw, ':');
        if (colon && colon >= raw + 2) {
            const char *hh = colon - 2;
            if (isdigit((unsigned char)hh[0]) && isdigit((unsigned char)hh[1])) {
                snprintf(out, out_len, "Last used %.5s", hh);
                return;
            }
        }
    }
    snprintf(out, out_len, "Tap to run");
}

static void build_tile(ha_tile_w_t *tw, const ha_tile_cfg_t *cfg, int index) {
    memset(tw, 0, sizeof(*tw));
    tw->cfg = *cfg;
    tw->w = cfg->w;
    tw->h = cfg->h;
    tw->cached_value_color = UINT32_MAX;
    tw->cached_accent = UINT32_MAX;

    int cw, ch;
    grid_metrics(&cw, &ch);
    int x = cfg->x * (cw + HA_GAP);
    int y = cfg->y * (ch + HA_GAP);
    int w = cfg->w * cw + (cfg->w - 1) * HA_GAP;
    int h = cfg->h * ch + (cfg->h - 1) * HA_GAP;

    int gb = app_config_get()->color_brightness;
    uint32_t base_accent = cfg->has_accent
                               ? app_config_apply_brightness(cfg->accent, gb)
                               : app_config_apply_brightness(domain_accent(cfg->domain), gb);
    uint32_t accent = theme_accent(base_accent);
    bool rnight = current_theme && theme_is_red_night(current_theme);

    tw->tile = create_bento_box(s_grids[cfg->page < HA_DASH_MAX_PAGES ? cfg->page : 0]);
    lv_obj_set_pos(tw->tile, x, y);
    lv_obj_set_size(tw->tile, w, h);
    lv_obj_clear_flag(tw->tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(tw->tile, 24, 0);

    int pad = (cfg->w >= 2 && cfg->h >= 2) ? 18 :
              (cfg->w >= 2) ? 16 : 12;
    lv_obj_set_style_pad_all(tw->tile, pad, 0);
    lv_obj_set_style_pad_row(tw->tile, 0, 0);
    lv_obj_set_flex_flow(tw->tile, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(tw->tile, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    if (cfg->has_bg) {
        uint32_t card = app_config_apply_brightness(cfg->bg, gb);
        if (rnight) card = theme_red_luma(card);
        lv_obj_set_style_bg_color(tw->tile, lv_color_hex(card), 0);
        lv_obj_set_style_bg_grad_dir(tw->tile, LV_GRAD_DIR_NONE, 0);
        lv_obj_set_style_bg_opa(tw->tile, LV_OPA_COVER, 0);
    } else {
        tile_apply_bg(tw, accent);
    }
    lv_obj_set_style_border_width(tw->tile, 1, 0);
    lv_obj_set_style_border_color(tw->tile, lv_color_hex(accent), 0);
    lv_obj_set_style_border_opa(tw->tile, 70, 0);

    /* Rich media player has its own card layout. */
    if (cfg->domain == HA_DOMAIN_MEDIA_PLAYER) {
        build_media_tile(tw, cfg, accent, w, h);
        return;
    }

    bool camera = (cfg->domain == HA_DOMAIN_CAMERA || cfg->domain == HA_DOMAIN_IMAGE);
    if (camera) {
        lv_obj_set_style_pad_all(tw->tile, 14, 0);
        build_header(tw, cfg, accent, gb, (cfg->w >= 2 && cfg->h >= 2) ? 38 : 32,
                     cfg->w >= 2);

        lv_obj_t *shot = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(shot);
        lv_obj_clear_flag(shot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(shot, LV_PCT(100));
        lv_obj_set_height(shot, 0);
        lv_obj_set_flex_grow(shot, 1);
        lv_obj_set_style_margin_top(shot, 10, 0);
        lv_obj_set_style_radius(shot, 18, 0);
        lv_obj_set_style_clip_corner(shot, true, 0);
        lv_obj_set_style_bg_color(shot, lv_color_hex(0x0a1220), 0);
        lv_obj_set_style_bg_opa(shot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(shot, 1, 0);
        lv_obj_set_style_border_color(shot, lv_color_white(), 0);
        lv_obj_set_style_border_opa(shot, 32, 0);

        tw->img = lv_image_create(shot);
        lv_obj_set_size(tw->img, LV_PCT(100), LV_PCT(100));
        lv_obj_center(tw->img);
        lv_image_set_inner_align(tw->img, LV_IMAGE_ALIGN_COVER);
        lv_obj_clear_flag(tw->img, LV_OBJ_FLAG_CLICKABLE);

        tw->cam_hint = make_label(shot, "No snapshot", &lv_font_montserrat_14,
                                  tile_sub_color(gb));
        lv_obj_center(tw->cam_hint);
        return;
    }

    int area = cfg->w * cfg->h;
    int chip_size = (cfg->w >= 2 && cfg->h >= 2) ? 38 :
                    (cfg->w >= 2 ? 34 : 32);
    bool large_title = (cfg->w >= 2);
    bool room = area >= 2;
    bool actionable = (cfg->domain == HA_DOMAIN_LIGHT ||
                       cfg->domain == HA_DOMAIN_SWITCH ||
                       cfg->domain == HA_DOMAIN_INPUT_BOOLEAN ||
                       cfg->domain == HA_DOMAIN_BUTTON ||
                       cfg->domain == HA_DOMAIN_CLIMATE ||
                       cfg->domain == HA_DOMAIN_FAN ||
                       cfg->domain == HA_DOMAIN_HUMIDIFIER ||
                       cfg->domain == HA_DOMAIN_WATER_HEATER ||
                       cfg->domain == HA_DOMAIN_COVER ||
                       cfg->domain == HA_DOMAIN_MEDIA_PLAYER ||
                       cfg->domain == HA_DOMAIN_VACUUM ||
                       cfg->domain == HA_DOMAIN_LAWN_MOWER);

    /* Action / button tiles have a dedicated hierarchy: icon top-left, large
     * action title, short "last used" caption + action badge. */
    if (cfg->domain == HA_DOMAIN_BUTTON) {
        lv_obj_t *header = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(header);
        lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(header, LV_PCT(100));
        lv_obj_set_height(header, LV_SIZE_CONTENT);
        tw->chip = make_chip(header, symbol_for_icon(cfg->icon, cfg->domain),
                             accent, chip_size, &tw->icon);

        lv_obj_t *body = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(body);
        lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(body, LV_PCT(100));
        lv_obj_set_height(body, 0);
        lv_obj_set_flex_grow(body, 1);
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(body, LV_FLEX_ALIGN_END,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_all(body, 0, 0);
        lv_obj_set_style_pad_row(body, 0, 0);

        const lv_font_t *af = large_title ? &lv_font_montserrat_18
                                          : &lv_font_montserrat_16;
        tw->label = make_label(body, cfg->label, af, tile_title_color(gb));
        lv_obj_set_width(tw->label, LV_PCT(100));
        lv_obj_set_height(tw->label, lv_font_get_line_height(af) * 2);
        lv_label_set_long_mode(tw->label, LV_LABEL_LONG_WRAP);

        lv_obj_t *brow = lv_obj_create(body);
        lv_obj_remove_style_all(brow);
        lv_obj_clear_flag(brow, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(brow, LV_PCT(100));
        lv_obj_set_height(brow, LV_SIZE_CONTENT);
        lv_obj_set_style_margin_top(brow, 6, 0);
        lv_obj_set_flex_flow(brow, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(brow, LV_FLEX_ALIGN_SPACE_BETWEEN,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(brow, 8, 0);

        tw->secondary = make_label(brow, "Tap to run", &lv_font_montserrat_12,
                                   tile_sub_color(gb));
        lv_obj_set_width(tw->secondary, 10);
        lv_obj_set_flex_grow(tw->secondary, 1);
        lv_obj_set_height(tw->secondary, lv_font_get_line_height(&lv_font_montserrat_12));
        lv_label_set_long_mode(tw->secondary, LV_LABEL_LONG_DOT);

        int badge = area >= 4 ? 42 : 34;
        lv_obj_t *b = lv_obj_create(brow);
        lv_obj_remove_style_all(b);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(b, badge, badge);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x08101d), 0);
        lv_obj_set_style_bg_opa(b, 92, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_border_color(b, lv_color_white(), 0);
        lv_obj_set_style_border_opa(b, 36, 0);
        lv_obj_t *bi = make_label(b, LV_SYMBOL_PLAY,
                                  &lv_font_montserrat_16, tile_title_color(gb));
        lv_obj_center(bi);

        lv_obj_add_flag(tw->tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tw->tile, tile_clicked_cb, LV_EVENT_CLICKED, tw);
        return;
    }

    /* Accent fill strip for brightness / position / speed domains. */
    if (cfg->domain == HA_DOMAIN_LIGHT || cfg->domain == HA_DOMAIN_COVER ||
        cfg->domain == HA_DOMAIN_FAN || cfg->domain == HA_DOMAIN_HUMIDIFIER) {
        tile_add_fill(tw, accent, w, h, pad);
    }

    build_header(tw, cfg, accent, gb, chip_size, large_title);

    if (cfg->domain == HA_DOMAIN_COVER) {
        lv_obj_t *crow = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(crow);
        lv_obj_clear_flag(crow, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(crow, LV_PCT(100));
        lv_obj_set_height(crow, 0);
        lv_obj_set_flex_grow(crow, 1);
        lv_obj_set_style_margin_top(crow, 6, 0);
        lv_obj_set_flex_flow(crow, (cfg->w >= 2) ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
        if (cfg->w >= 2) {
            lv_obj_set_flex_align(crow, LV_FLEX_ALIGN_SPACE_BETWEEN,
                                  LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
            lv_obj_set_style_pad_column(crow, 8, 0);
        } else {
            lv_obj_set_flex_align(crow, LV_FLEX_ALIGN_SPACE_BETWEEN,
                                  LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
            lv_obj_set_style_pad_row(crow, 8, 0);
        }

        lv_obj_t *text = lv_obj_create(crow);
        lv_obj_remove_style_all(text);
        lv_obj_clear_flag(text, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        if (cfg->w >= 2) {
            lv_obj_set_flex_grow(text, 1);
            lv_obj_set_width(text, 0);
            lv_obj_set_height(text, LV_SIZE_CONTENT);
        } else {
            lv_obj_set_width(text, LV_PCT(100));
            lv_obj_set_height(text, LV_SIZE_CONTENT);
        }
        lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(text, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_row(text, 2, 0);

        tw->value = make_label(text, "--", &lv_font_montserrat_28, tile_title_color(gb));
        lv_obj_set_width(tw->value, LV_PCT(100));
        lv_obj_set_height(tw->value, lv_font_get_line_height(&lv_font_montserrat_28));
        lv_label_set_long_mode(tw->value, LV_LABEL_LONG_DOT);

        tw->secondary = make_label(text, "", &lv_font_montserrat_12, tile_sub_color(gb));
        lv_obj_set_width(tw->secondary, LV_PCT(100));
        lv_obj_set_height(tw->secondary, lv_font_get_line_height(&lv_font_montserrat_12));
        lv_label_set_long_mode(tw->secondary, LV_LABEL_LONG_DOT);

        if (room) {
            lv_obj_t *btns = lv_obj_create(crow);
            lv_obj_remove_style_all(btns);
            lv_obj_clear_flag(btns, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            if (cfg->w >= 2) {
                lv_obj_set_size(btns, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
                lv_obj_set_style_bg_color(btns, lv_color_hex(0x08101d), 0);
                lv_obj_set_style_bg_opa(btns, 76, 0);
                lv_obj_set_style_border_width(btns, 1, 0);
                lv_obj_set_style_border_color(btns, lv_color_white(), 0);
                lv_obj_set_style_border_opa(btns, 30, 0);
                lv_obj_set_style_radius(btns, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_pad_all(btns, 4, 0);
                lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
                lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_CENTER,
                                      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
                lv_obj_set_style_pad_column(btns, 4, 0);
                tw->cover_open  = make_round_btn(btns, LV_SYMBOL_UP,   accent, cover_open_cb,  tw);
                tw->cover_stop  = make_round_btn(btns, LV_SYMBOL_STOP, accent, cover_stop_cb,  tw);
                tw->cover_close = make_round_btn(btns, LV_SYMBOL_DOWN, accent, cover_close_cb, tw);
            } else {
                lv_obj_set_width(btns, LV_PCT(100));
                lv_obj_set_height(btns, LV_SIZE_CONTENT);
                lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_COLUMN);
                lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_START,
                                      LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
                lv_obj_set_style_pad_row(btns, 8, 0);
                tw->cover_open  = make_wide_btn(btns, LV_SYMBOL_UP,   "Open",  accent, cover_open_cb,  tw);
                tw->cover_stop  = make_wide_btn(btns, LV_SYMBOL_STOP, "Stop",  accent, cover_stop_cb,  tw);
                tw->cover_close = make_wide_btn(btns, LV_SYMBOL_DOWN, "Close", accent, cover_close_cb, tw);
            }
        }
        tw->cover_row = crow;
    } else {
        lv_obj_t *body = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(body);
        lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(body, LV_PCT(100));
        lv_obj_set_height(body, 0);
        lv_obj_set_flex_grow(body, 1);
        lv_obj_set_style_margin_top(body, 4, 0);
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(body, LV_FLEX_ALIGN_END,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_all(body, 0, 0);
        lv_obj_set_style_pad_row(body, 0, 0);

        lv_obj_t *vrow = lv_obj_create(body);
        lv_obj_remove_style_all(vrow);
        lv_obj_clear_flag(vrow, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(vrow, LV_PCT(100));
        lv_obj_set_height(vrow, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(vrow, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(vrow, LV_FLEX_ALIGN_SPACE_BETWEEN,
                              LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
        lv_obj_set_style_pad_all(vrow, 0, 0);
        lv_obj_set_style_pad_column(vrow, 8, 0);

        tw->secondary = make_label(vrow, "", &lv_font_montserrat_12, tile_sub_color(gb));
        lv_obj_set_width(tw->secondary, 10);
        lv_obj_set_flex_grow(tw->secondary, 1);
        lv_obj_set_height(tw->secondary, lv_font_get_line_height(&lv_font_montserrat_12));
        lv_label_set_long_mode(tw->secondary, LV_LABEL_LONG_DOT);

        lv_obj_t *valwrap = lv_obj_create(vrow);
        lv_obj_remove_style_all(valwrap);
        lv_obj_clear_flag(valwrap, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(valwrap, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(valwrap, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(valwrap, LV_FLEX_ALIGN_END,
                              LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
        lv_obj_set_style_pad_all(valwrap, 0, 0);
        lv_obj_set_style_pad_column(valwrap, 2, 0);

        const lv_font_t *vf = value_font_for(cfg);
        tw->value = make_label(valwrap, "--", vf, tile_title_color(gb));
        lv_obj_set_width(tw->value, LV_SIZE_CONTENT);
        lv_obj_set_height(tw->value, lv_font_get_line_height(vf));
        lv_label_set_long_mode(tw->value, LV_LABEL_LONG_CLIP);

        tw->unit = make_label(valwrap, "", &lv_font_montserrat_16, tile_sub_color(gb));
        lv_obj_set_width(tw->unit, LV_SIZE_CONTENT);
        lv_obj_set_height(tw->unit, lv_font_get_line_height(&lv_font_montserrat_16));
        lv_label_set_long_mode(tw->unit, LV_LABEL_LONG_CLIP);

        bool slider_domain = (cfg->domain == HA_DOMAIN_LIGHT ||
                              cfg->domain == HA_DOMAIN_FAN ||
                              cfg->domain == HA_DOMAIN_HUMIDIFIER);
        if (room && slider_domain) {
            /* HomeTiles-style flat level bar: rounded track + custom-drawn
             * fill/end cap/handle line, full-bar touch with no knob hit box. */
            tw->slider = lv_obj_create(body);
            lv_obj_remove_style_all(tw->slider);
            lv_obj_set_width(tw->slider, LV_PCT(100));
            lv_obj_set_height(tw->slider, 20);
            lv_obj_set_style_margin_top(tw->slider, 10, 0);
            lv_obj_set_style_radius(tw->slider, 10, 0);
            lv_obj_set_style_bg_color(tw->slider,
                lv_color_hex(rnight ? 0x130202 : 0x0b1626), 0);
            lv_obj_set_style_bg_opa(tw->slider, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(tw->slider, 1, 0);
            lv_obj_set_style_border_color(tw->slider,
                lv_color_hex(rnight ? 0x3a1212 : 0xffffff), 0);
            lv_obj_set_style_border_opa(tw->slider, 20, 0);
            lv_obj_clear_flag(tw->slider, LV_OBJ_FLAG_SCROLLABLE |
                                             LV_OBJ_FLAG_GESTURE_BUBBLE |
                                             LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_obj_add_flag(tw->slider, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
            lv_obj_add_event_cb(tw->slider, ha_levelbar_draw_cb,
                                LV_EVENT_DRAW_MAIN_END, tw);
            lv_obj_add_event_cb(tw->slider, slider_pressed_cb, LV_EVENT_PRESSED, tw);
            lv_obj_add_event_cb(tw->slider, slider_pressing_cb, LV_EVENT_PRESSING, tw);
            lv_obj_add_event_cb(tw->slider, slider_released_cb, LV_EVENT_RELEASED, tw);
            lv_obj_add_event_cb(tw->slider, slider_cancel_cb, LV_EVENT_PRESS_LOST, tw);
            lv_obj_add_event_cb(tw->slider, slider_clicked_cb, LV_EVENT_CLICKED, tw);
        }

        if ((cfg->domain == HA_DOMAIN_CLIMATE || cfg->domain == HA_DOMAIN_WATER_HEATER) &&
            cfg->w == 2 && cfg->h == 2) {
            tw->temp_row = lv_obj_create(body);
            lv_obj_remove_style_all(tw->temp_row);
            lv_obj_clear_flag(tw->temp_row, LV_OBJ_FLAG_SCROLLABLE |
                                             LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_width(tw->temp_row, LV_PCT(100));
            lv_obj_set_height(tw->temp_row, 54);
            lv_obj_set_style_margin_top(tw->temp_row, 10, 0);
            lv_obj_set_style_radius(tw->temp_row, 27, 0);
            lv_obj_set_style_bg_color(tw->temp_row, lv_color_hex(0x08101d), 0);
            lv_obj_set_style_bg_opa(tw->temp_row, 84, 0);
            lv_obj_set_style_border_width(tw->temp_row, 1, 0);
            lv_obj_set_style_border_color(tw->temp_row, lv_color_white(), 0);
            lv_obj_set_style_border_opa(tw->temp_row, 32, 0);
            lv_obj_set_style_pad_hor(tw->temp_row, 5, 0);
            lv_obj_set_flex_flow(tw->temp_row, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(tw->temp_row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                                  LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(tw->temp_row, 8, 0);

            (void)make_round_btn(tw->temp_row, LV_SYMBOL_MINUS, accent, temp_down_cb, tw);
            tw->temp_value = make_label(tw->temp_row, "--", &lv_font_montserrat_24,
                                        tile_title_color(gb));
            lv_obj_set_flex_grow(tw->temp_value, 1);
            lv_obj_set_style_text_align(tw->temp_value, LV_TEXT_ALIGN_CENTER, 0);
            (void)make_round_btn(tw->temp_row, LV_SYMBOL_PLUS, accent, temp_up_cb, tw);
        }
    }

    if (cfg->domain == HA_DOMAIN_ALARM) {
        tw->alarm_btn = lv_button_create(tw->tile);
        lv_obj_set_width(tw->alarm_btn, LV_PCT(100));
        lv_obj_set_height(tw->alarm_btn, 48);
        lv_obj_set_style_margin_top(tw->alarm_btn, 8, 0);
        lv_obj_set_style_radius(tw->alarm_btn, 16, 0);
        lv_obj_set_style_bg_color(tw->alarm_btn, lv_color_hex(0x08101d), 0);
        lv_obj_set_style_bg_opa(tw->alarm_btn, 86, 0);
        lv_obj_set_style_border_width(tw->alarm_btn, 1, 0);
        lv_obj_set_style_border_color(tw->alarm_btn, lv_color_white(), 0);
        lv_obj_set_style_border_opa(tw->alarm_btn, 36, 0);
        lv_obj_set_style_shadow_width(tw->alarm_btn, 0, 0);
        lv_obj_add_event_cb(tw->alarm_btn, alarm_btn_cb, LV_EVENT_CLICKED, tw);
        tw->alarm_lbl = make_label(tw->alarm_btn, "ARM AWAY", &lv_font_montserrat_16,
                                   tile_title_color(gb));
        lv_obj_center(tw->alarm_lbl);
        lv_obj_clear_flag(tw->alarm_btn, LV_OBJ_FLAG_GESTURE_BUBBLE);
    }

    bool tile_tap = actionable && !(cfg->domain == HA_DOMAIN_COVER && room);
    if (tile_tap) {
        lv_obj_add_flag(tw->tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tw->tile, tile_clicked_cb, LV_EVENT_CLICKED, tw);
    }
    if (cfg->domain == HA_DOMAIN_LIGHT) {
        lv_obj_clear_flag(tw->tile, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_event_cb(tw->tile, light_pressed_cb,  LV_EVENT_PRESSED,  tw);
        lv_obj_add_event_cb(tw->tile, light_pressing_cb, LV_EVENT_PRESSING, tw);
        lv_obj_add_event_cb(tw->tile, light_released_cb, LV_EVENT_RELEASED, tw);
    }
    (void)index;
}

/* ── Rendering ────────────────────────────────────────────────────────── */

static void apply_tile_accent(ha_tile_w_t *tw, uint32_t accent, int gb)
{
    (void)gb;
    if (!tw || tw->cached_accent == accent) return;
    tw->cached_accent = accent;
    if (tw->tile) {
        tile_apply_bg(tw, accent);
        lv_obj_set_style_border_color(tw->tile, lv_color_hex(accent), 0);
        lv_obj_set_style_border_opa(tw->tile, 70, 0);
    }
    if (tw->chip) lv_obj_set_style_bg_color(tw->chip, lv_color_hex(accent), 0);
    if (tw->icon) lv_obj_set_style_text_color(tw->icon, lv_color_hex(ink_for_accent(accent)), 0);
    if (tw->fill) {
        lv_obj_set_style_bg_color(tw->fill, lv_color_hex(tile_fill_bg(accent)), 0);
    }
    if (tw->slider) {
        lv_obj_invalidate(tw->slider);
    }
    if (tw->media_bar) {
        lv_obj_set_style_bg_color(tw->media_bar, lv_color_hex(lift_color(accent, 35)),
                                  LV_PART_INDICATOR);
    }
}

static void media_set_disabled(lv_obj_t *btn, bool disabled) {
    if (!btn) return;
    if (disabled) lv_obj_add_state(btn, LV_STATE_DISABLED);
    else          lv_obj_remove_state(btn, LV_STATE_DISABLED);
}

static void render_media_tile(ha_tile_w_t *tw, const ha_entity_view_t *view,
                              bool valid, int gb, uint32_t accent) {
    if (!tw) return;
    bool ok = view && valid && view->available;
    bool compact11 = (tw->cfg.w == 1 && tw->cfg.h == 1);
    bool hero = (tw->cfg.w == 4 && tw->cfg.h == 2);

    const char *title = ok ? (view->secondary[0] ? view->secondary : view->value)
                           : "Unavailable";
    const char *artist = ok ? view->media_artist : "";

    if (compact11) {
        if (tw->label) set_text_if_changed(tw->label, title);
        if (tw->pill) {
            const char *sub = ok ? (artist[0] ? artist : (view->media_source[0] ? view->media_source : "Media"))
                                 : "Offline";
            ha_set_fitted_text(tw->pill, sub, tw->text_w, &lv_font_montserrat_12);
        }
    } else if (hero) {
        if (tw->media_overline) {
            const char *ov = (tw->cfg.label[0] && ok) ? tw->cfg.label : "NOW PLAYING";
            set_text_if_changed(tw->media_overline, ov);
            lv_obj_set_style_text_color(tw->media_overline,
                lv_color_hex(tile_sub_color(gb)), 0);
        }
    } else {
        if (tw->label) {
            set_text_if_changed(tw->label, tw->cfg.label[0] ? tw->cfg.label : "Media");
        }
        if (tw->pill) {
            char sbuf[128];
            if (ok) {
                const char *state = view->value[0] ? view->value : "Playing";
                if (view->media_source[0]) {
                    snprintf(sbuf, sizeof(sbuf), "%s • %s", state, view->media_source);
                } else {
                    snprintf(sbuf, sizeof(sbuf), "%s", state);
                }
            } else {
                snprintf(sbuf, sizeof(sbuf), "Unavailable");
            }
            ha_set_fitted_text(tw->pill, sbuf, tw->text_w, &lv_font_montserrat_12);
        }
    }

    if (tw->media_title) {
        const char *mtitle = title;
        if (ok && strcasecmp(title, view->value) == 0 &&
            (strcasecmp(view->value, "Idle") == 0 ||
             strcasecmp(view->value, "Off") == 0)) {
            mtitle = "Nothing playing";
        }
        set_text_if_changed(tw->media_title, mtitle);
        lv_obj_set_style_text_color(tw->media_title,
            lv_color_hex(tile_title_color(gb)), 0);
    }
    if (tw->media_artist) {
        set_text_if_changed(tw->media_artist, artist);
        lv_obj_set_style_text_color(tw->media_artist,
            lv_color_hex(tile_sub_color(gb)), 0);
    }

    if (tw->media_play_lbl) {
        set_text_if_changed(tw->media_play_lbl,
                            (ok && view->on) ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }
    media_set_disabled(tw->media_prev, !ok);
    media_set_disabled(tw->media_play, !ok);
    media_set_disabled(tw->media_next, !ok);
    if (tw->media_controls) {
        lv_obj_set_style_opa(tw->media_controls, ok ? LV_OPA_COVER : LV_OPA_30, 0);
    }

    if (tw->media_picker) {
        if (ok) lv_obj_remove_flag(tw->media_picker, LV_OBJ_FLAG_HIDDEN);
        else {
            lv_obj_add_flag(tw->media_picker, LV_OBJ_FLAG_HIDDEN);
            media_sheet_close(tw);
        }
    }

    if (ok && tw->cast_wait[0]) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (now_ms - tw->cast_wait_ms > 90000) {
            tw->cast_wait[0] = '\0';
        } else {
            for (int i = 0; i < view->media_source_count; i++) {
                if (!media_name_match(tw->cast_wait, view->media_sources[i])) continue;
                if (strcmp(view->media_sources[i], view->media_source) != 0) {
                    tw->action_ms = now_ms;
                    queue_service_source(HA_DOMAIN_MEDIA_PLAYER, "select_source",
                                         tw->cfg.entity_id, view->media_sources[i]);
                }
                tw->cast_wait[0] = '\0';
                break;
            }
        }
    }

    int fill_pct = 0;
    bool show_progress = ok && view->media_duration_s > 0;
    if (show_progress) {
        int dur = view->media_duration_s;
        int pos = view->media_position_s;
        if (pos < 0) pos = 0;
        if (pos > dur) pos = dur;
        fill_pct = (pos * 100) / dur;
        if (tw->media_progress) {
            lv_bar_set_value(tw->media_bar, (pos * 1000) / dur, LV_ANIM_OFF);
            if (tw->media_elapsed) {
                char buf[12];
                media_fmt_time(pos, buf, sizeof(buf));
                set_text_if_changed(tw->media_elapsed, buf);
            }
            if (tw->media_total) {
                char buf[12];
                media_fmt_time(dur, buf, sizeof(buf));
                set_text_if_changed(tw->media_total, buf);
            }
            lv_obj_remove_flag(tw->media_progress, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (tw->media_progress && !show_progress) {
        lv_obj_add_flag(tw->media_progress, LV_OBJ_FLAG_HIDDEN);
    }
    if (tw->media_bar) {
        lv_obj_set_style_bg_color(tw->media_bar,
            lv_color_hex(lift_color(accent, 35)), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(tw->media_bar, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(tw->media_bar, LV_OPA_20, 0);
    }
    tile_update_fill(tw, fill_pct);

    bool show_art = ok && tw->has_pixels;
    if (tw->img) {
        if (show_art) lv_obj_remove_flag(tw->img, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(tw->img, LV_OBJ_FLAG_HIDDEN);
    }
    if (tw->media_ph) {
        if (show_art) lv_obj_add_flag(tw->media_ph, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(tw->media_ph, LV_OBJ_FLAG_HIDDEN);
    }
}

static uint32_t tile_render_accent(ha_tile_w_t *tw, const ha_entity_view_t *view,
                                   bool valid, int gb)
{
    uint32_t base = tw->cfg.has_accent
                        ? app_config_apply_brightness(tw->cfg.accent, gb)
                        : app_config_apply_brightness(domain_accent(tw->cfg.domain), gb);
    bool avail = valid && view && view->available;
    if (tw->cfg.domain == HA_DOMAIN_ALARM) {
        if (avail && view->on) {
            return theme_accent(app_config_apply_brightness(0xef4444, gb));
        }
        return theme_accent(app_config_apply_brightness(0x7ecca0, gb));
    }
    if (!avail) {
        return theme_accent(app_config_apply_brightness(0x7b8ba0, gb));
    }
    bool toggled_off = !view->on &&
        (tw->cfg.domain == HA_DOMAIN_LIGHT ||
         tw->cfg.domain == HA_DOMAIN_SWITCH ||
         tw->cfg.domain == HA_DOMAIN_INPUT_BOOLEAN ||
         tw->cfg.domain == HA_DOMAIN_FAN ||
         tw->cfg.domain == HA_DOMAIN_HUMIDIFIER ||
         tw->cfg.domain == HA_DOMAIN_VACUUM ||
         tw->cfg.domain == HA_DOMAIN_LAWN_MOWER);
    if (toggled_off) {
        return theme_accent(app_config_apply_brightness(0x7b8ba0, gb));
    }
    return theme_accent(base);
}

static void render_tile(ha_tile_w_t *tw, const ha_entity_view_t *view, bool valid, int gb) {
    if (!tw) return;
    int gb_now = gb;

    if (view) {
        tw->view = *view;
        tw->view_valid = valid;
    } else {
        memset(&tw->view, 0, sizeof(tw->view));
        tw->view_valid = false;
    }
    tw->has_rendered = true;

    uint32_t accent = tile_render_accent(tw, view, valid, gb_now);
    apply_tile_accent(tw, accent, gb_now);

    if (tw->cfg.domain == HA_DOMAIN_MEDIA_PLAYER) {
        render_media_tile(tw, view, valid, gb_now, accent);
        return;
    }

    bool ok = view && valid && view->available;

    if (tw->cfg.domain == HA_DOMAIN_CAMERA || tw->cfg.domain == HA_DOMAIN_IMAGE) {
        if (tw->cam_hint) {
            if (tw->has_pixels) {
                lv_obj_add_flag(tw->cam_hint, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(tw->cam_hint, LV_OBJ_FLAG_HIDDEN);
                set_text_if_changed(tw->cam_hint, valid ? "Waiting for snapshot" : "No snapshot");
            }
        }
        if (tw->pill) {
            set_text_if_changed(tw->pill, tw->has_pixels ? "LIVE" : (valid ? "Camera" : "Offline"));
        }
        if (tw->label) {
            lv_obj_set_style_text_color(tw->label, lv_color_hex(tile_title_color(gb_now)), 0);
        }
        return;
    }

    if (tw->cfg.domain == HA_DOMAIN_BUTTON) {
        char cap[64];
        if (!ok) {
            snprintf(cap, sizeof(cap), "Unavailable");
        } else {
            const char *raw = view->state[0] ? view->state : view->secondary;
            button_caption(raw, cap, sizeof(cap));
        }
        if (tw->secondary) set_text_if_changed(tw->secondary, cap);
        if (tw->secondary) lv_obj_set_style_text_color(tw->secondary,
            lv_color_hex(tile_sub_color(gb_now)), 0);
        if (tw->label) lv_obj_set_style_text_color(tw->label,
            lv_color_hex(tile_title_color(gb_now)), 0);
        return;
    }

    /* Common text fields. Domain-specific mapping to the V3 hierarchy:
     *   pill      = subtitle under the title (state / mode)
     *   value     = big value right-aligned at the bottom
     *   unit      = small unit beside the value
     *   secondary = small caption left of the value (or cover subline) */
    char sub_buf[128] = "";
    char val_buf[64] = "";
    char cap_buf[96] = "";
    char unit_buf[24] = "";
    uint32_t value_color = tile_title_color(gb_now);
    int fill_pct = 0;
    bool show_fill = false;

    if (!ok) {
        if (tw->pill) ha_set_fitted_text(tw->pill, "Unavailable", tw->text_w, &lv_font_montserrat_12);
        if (tw->cfg.domain == HA_DOMAIN_COVER) {
            if (tw->value) set_text_if_changed(tw->value, "--");
            if (tw->secondary) set_text_if_changed(tw->secondary, "");
            if (tw->cover_row) lv_obj_add_flag(tw->cover_row, LV_OBJ_FLAG_HIDDEN);
        } else {
            if (tw->value) set_text_if_changed(tw->value, "--");
            if (tw->unit) set_text_if_changed(tw->unit, "");
            if (tw->secondary) set_text_if_changed(tw->secondary, "");
        }
        if (tw->alarm_btn) lv_obj_add_flag(tw->alarm_btn, LV_OBJ_FLAG_HIDDEN);
        if (tw->slider) lv_obj_add_flag(tw->slider, LV_OBJ_FLAG_HIDDEN);
        if (tw->temp_row) lv_obj_add_flag(tw->temp_row, LV_OBJ_FLAG_HIDDEN);
        set_color_if_changed(tw->value, &tw->cached_value_color, tile_title_color(gb_now));
        tile_update_fill(tw, 0);
        return;
    }

    switch (tw->cfg.domain) {
    case HA_DOMAIN_LIGHT: {
        snprintf(sub_buf, sizeof(sub_buf), "%s", view->value);
        int pct = view->on ? view->percent : 0;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        if (view->supports_brightness) {
            snprintf(val_buf, sizeof(val_buf), "%d%%", pct);
            snprintf(cap_buf, sizeof(cap_buf), "Brightness");
            fill_pct = pct;
            show_fill = true;
        } else {
            snprintf(val_buf, sizeof(val_buf), "%s", view->value);
            show_fill = false;
            fill_pct = 0;
        }
        value_color = view->on ? accent : tile_title_color(gb_now);
        break;
    }
    case HA_DOMAIN_SWITCH:
        snprintf(sub_buf, sizeof(sub_buf), "Switch");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        value_color = view->on ? accent : tile_title_color(gb_now);
        break;
    case HA_DOMAIN_INPUT_BOOLEAN:
        snprintf(sub_buf, sizeof(sub_buf), "Toggle");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        value_color = view->on ? accent : tile_title_color(gb_now);
        break;
    case HA_DOMAIN_FAN: {
        snprintf(sub_buf, sizeof(sub_buf), "%s", view->value);
        int pct = view->on ? view->percent : 0;
        if (view->supports_speed) {
            snprintf(val_buf, sizeof(val_buf), "%d%%", pct);
            snprintf(cap_buf, sizeof(cap_buf), "Speed");
            show_fill = true;
            fill_pct = pct;
        } else {
            snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        }
        value_color = view->on ? accent : tile_title_color(gb_now);
        break;
    }
    case HA_DOMAIN_HUMIDIFIER: {
        snprintf(sub_buf, sizeof(sub_buf), "%s", view->value);
        int pct = view->percent;
        if (view->supports_humidity) {
            snprintf(val_buf, sizeof(val_buf), "%d%%", pct);
            snprintf(cap_buf, sizeof(cap_buf), "Target");
            show_fill = view->on;
            fill_pct = pct;
        } else {
            snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        }
        value_color = view->on ? accent : tile_title_color(gb_now);
        break;
    }
    case HA_DOMAIN_CLIMATE:
    case HA_DOMAIN_WATER_HEATER:
        snprintf(sub_buf, sizeof(sub_buf), "%s", view->secondary);
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        snprintf(unit_buf, sizeof(unit_buf), "%s", view->unit);
        snprintf(cap_buf, sizeof(cap_buf), "Current");
        value_color = tile_title_color(gb_now);
        break;
    case HA_DOMAIN_ALARM:
        snprintf(sub_buf, sizeof(sub_buf), "%s", view->secondary);
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        snprintf(cap_buf, sizeof(cap_buf), "Status");
        value_color = tile_title_color(gb_now);
        if (tw->alarm_btn && tw->alarm_lbl) {
            lv_obj_remove_flag(tw->alarm_btn, LV_OBJ_FLAG_HIDDEN);
            set_text_if_changed(tw->alarm_lbl, view->on ? "DISARM" : "ARM AWAY");
        }
        break;
    case HA_DOMAIN_BINARY_SENSOR:
        snprintf(sub_buf, sizeof(sub_buf), "%s",
                 view->secondary[0] ? view->secondary : "Binary sensor");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        value_color = view->on ? accent : tile_title_color(gb_now);
        break;
    case HA_DOMAIN_SENSOR:
    case HA_DOMAIN_WEATHER:
        snprintf(sub_buf, sizeof(sub_buf), "%s",
                 view->secondary[0] ? view->secondary : "Live");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        snprintf(unit_buf, sizeof(unit_buf), "%s", view->unit);
        value_color = accent;
        break;
    case HA_DOMAIN_VACUUM:
    case HA_DOMAIN_LAWN_MOWER:
        snprintf(sub_buf, sizeof(sub_buf), "%s", view->value);
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        snprintf(cap_buf, sizeof(cap_buf), "%s",
                 view->secondary[0] ? view->secondary : "State");
        value_color = view->on ? accent : tile_title_color(gb_now);
        break;
    default:
        snprintf(sub_buf, sizeof(sub_buf), "%s", view->secondary);
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        snprintf(unit_buf, sizeof(unit_buf), "%s", view->unit);
        value_color = tile_title_color(gb_now);
        break;
    }

    if (tw->cfg.domain == HA_DOMAIN_COVER) {
        if (view->supports_position) {
            snprintf(sub_buf, sizeof(sub_buf), "%s • %d%%", view->value, view->percent);
        } else {
            snprintf(sub_buf, sizeof(sub_buf), "%s", view->value);
        }
        if (tw->pill) ha_set_fitted_text(tw->pill, sub_buf, tw->text_w, &lv_font_montserrat_12);
        if (tw->value) set_text_if_changed(tw->value, view->value);
        if (tw->secondary) set_text_if_changed(tw->secondary, view->secondary);
        if (tw->cover_row) lv_obj_remove_flag(tw->cover_row, LV_OBJ_FLAG_HIDDEN);
        set_color_if_changed(tw->value, &tw->cached_value_color, tile_title_color(gb_now));
        if (tw->secondary) lv_obj_set_style_text_color(tw->secondary,
            lv_color_hex(tile_sub_color(gb_now)), 0);
        fill_pct = view->percent;
        show_fill = true;
    } else {
        if (tw->pill) ha_set_fitted_text(tw->pill, sub_buf, tw->text_w, &lv_font_montserrat_12);
        if (tw->value) set_text_if_changed(tw->value, val_buf);
        if (tw->unit) set_text_if_changed(tw->unit, unit_buf);
        if (tw->secondary) set_text_if_changed(tw->secondary, cap_buf);
        set_color_if_changed(tw->value, &tw->cached_value_color, value_color);
        if (tw->unit) lv_obj_set_style_text_color(tw->unit,
            lv_color_hex(tile_sub_color(gb_now)), 0);
        if (tw->secondary) lv_obj_set_style_text_color(tw->secondary,
            lv_color_hex(tile_sub_color(gb_now)), 0);
    }

    if (tw->fill) {
        if (show_fill) tile_update_fill(tw, fill_pct);
        else tile_update_fill(tw, 0);
    }

    if (tw->slider) {
        bool show = view->available;
        int pct = 0;
        switch (tw->cfg.domain) {
        case HA_DOMAIN_LIGHT:      pct = view->on ? view->percent : 0; show = show && view->supports_brightness; break;
        case HA_DOMAIN_FAN:        pct = view->on ? view->percent : 0; show = show && view->supports_speed; break;
        case HA_DOMAIN_HUMIDIFIER: pct = view->percent; show = show && view->supports_humidity; break;
        default: show = false; break;
        }
        if (show) {
            lv_obj_remove_flag(tw->slider, LV_OBJ_FLAG_HIDDEN);
            if (!tw->bar_dragging && tw->slider_pct != pct) {
                tw->slider_pct = pct;
                lv_obj_invalidate(tw->slider);
            }
        } else {
            lv_obj_add_flag(tw->slider, LV_OBJ_FLAG_HIDDEN);
            tw->slider_pct = pct;
        }
    }

    if (tw->temp_row) {
        if (view->available && view->supports_temperature) {
            lv_obj_remove_flag(tw->temp_row, LV_OBJ_FLAG_HIDDEN);
            char buf[16];
            snprintf(buf, sizeof(buf), "%.1f°", (double)view->target);
            set_text_if_changed(tw->temp_value, buf);
        } else {
            lv_obj_add_flag(tw->temp_row, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ── Overlay / stale ──────────────────────────────────────────────────── */

static void overlay_show(int page, const char *title) {
    if (page < 0 || page >= HA_DASH_MAX_PAGES || !s_overlays[page]) return;
    nina_empty_state_set_title(s_overlays[page], title);
    nina_empty_state_show(s_overlays[page]);
    lv_obj_move_foreground(s_overlays[page]);
}
static void overlay_hide(int page) {
    if (page >= 0 && page < HA_DASH_MAX_PAGES && s_overlays[page]) {
        nina_empty_state_hide(s_overlays[page]);
    }
}
static void overlay_busy(int page, bool busy) {
    if (page >= 0 && page < HA_DASH_MAX_PAGES && s_overlays[page]) {
        nina_empty_state_set_busy(s_overlays[page], busy);
    }
}

static lv_obj_t *stale_label_create(lv_obj_t *parent) {
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, "Reconnecting...");
    lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_FLOATING);
    lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -16);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    if (current_theme) {
        int gb = app_config_get()->color_brightness;
        lv_obj_set_style_text_color(l, lv_color_hex(tile_sub_color(gb)), 0);
    }
    return l;
}

static void set_stale(bool stale) {
    if (s_stale == stale) return;
    s_stale = stale;
    int gb = app_config_get()->color_brightness;
    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        if (s_grids[p]) {
            lv_obj_set_style_opa(s_grids[p], stale ? LV_OPA_60 : LV_OPA_COVER, 0);
        }
        if (s_stale_lbls[p]) {
            if (stale) {
                lv_obj_remove_flag(s_stale_lbls[p], LV_OBJ_FLAG_HIDDEN);
                lv_obj_move_foreground(s_stale_lbls[p]);
                if (current_theme) {
                    lv_obj_set_style_text_color(s_stale_lbls[p],
                        lv_color_hex(tile_sub_color(gb)), 0);
                }
            } else {
                lv_obj_add_flag(s_stale_lbls[p], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}

static void status_all(const char *title, bool busy) {
    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        if (p < s_page_count) overlay_show(p, title);
        else                overlay_hide(p);
        overlay_busy(p, busy);
    }
}
static void status_hide_all(void) {
    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        overlay_hide(p);
        overlay_busy(p, false);
    }
}

/* ── Rebuild ──────────────────────────────────────────────────────────── */

static void clear_tiles(void) {
    /* The widget tree is about to be rebuilt, so any cached artwork key must
     * be forgotten or the new media tiles would stay on the placeholder until
     * the track changes. */
    ha_client_invalidate_media_art_cache();
    for (int i = 0; i < s_tile_count; i++) {
        if (s_tiles[i].pixels) {
            heap_caps_free(s_tiles[i].pixels);
            s_tiles[i].pixels = NULL;
        }
        s_tiles[i].has_pixels = false;
    }
    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        if (s_grids[p]) {
            lv_anim_delete(s_grids[p], NULL);
            lv_obj_delete(s_grids[p]);
            s_grids[p] = NULL;
        }
    }
    memset(s_tiles, 0, sizeof(s_tiles));
    s_tile_count = 0;
    s_page_count = 1;
}

static void render_all_pages(void) {
    int gb = app_config_get()->color_brightness;
    for (int i = 0; i < s_tile_count; i++) {
        ha_tile_w_t *tw = &s_tiles[i];
        ha_entity_view_t v = tw->view;
        bool valid = tw->view_valid;
        render_tile(tw, valid ? &v : NULL, valid, gb);
    }
}

static void build_all(const ha_dashboard_t *layout) {
    s_layout = *layout;
    s_tile_count = layout->count;
    if (s_tile_count > HA_DASH_MAX_TILES) s_tile_count = HA_DASH_MAX_TILES;

    s_page_count = layout->page_count;
    if (s_page_count < 1) s_page_count = 1;
    if (s_page_count > HA_DASH_MAX_PAGES) s_page_count = HA_DASH_MAX_PAGES;

    for (int p = 0; p < s_page_count; p++) {
        s_grids[p] = lv_obj_create(s_roots[p]);
        lv_obj_remove_style_all(s_grids[p]);
        lv_obj_clear_flag(s_grids[p], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(s_grids[p], ui_page_root_size(), ui_page_root_size());
        lv_obj_set_pos(s_grids[p], ui_page_inset(), ui_page_inset());
        if (s_overlays[p]) lv_obj_move_foreground(s_overlays[p]);
        if (s_stale_lbls[p]) lv_obj_move_foreground(s_stale_lbls[p]);
    }

    for (int i = 0; i < s_tile_count; i++) {
        build_tile(&s_tiles[i], &layout->tiles[i], i);
    }

    render_all_pages();

    if (s_stale) {
        for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
            if (s_grids[p]) lv_obj_set_style_opa(s_grids[p], LV_OPA_60, 0);
            if (s_stale_lbls[p]) lv_obj_remove_flag(s_stale_lbls[p], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ── Legacy default-page migration ───────────────────────────────────── */

void ha_page_migrate_legacy_default(void) {
    ha_dashboard_t d;
    char err[96];
    if (ha_dashboard_parse(app_config_get_ha_tiles(), &d, err, sizeof(err)) != 0) return;
    if (d.default_page == 0 || d.page_count <= 1) return;

    int sub = d.default_page;
    if (sub > 2) sub = 2;
    if (sub >= d.page_count) return;
    page_ref_t new_id = (sub == 1) ? PAGE_REF_HA2 : PAGE_REF_HA3;

    app_config_t *snap = heap_caps_malloc(sizeof(app_config_t), MALLOC_CAP_SPIRAM);
    if (snap) {
        memcpy(snap, app_config_get(), sizeof(app_config_t));
        bool changed = false;
        if (snap->active_page_override == PAGE_REF_HA) {
            snap->active_page_override = (int8_t)new_id; changed = true;
        }
        if (snap->idle_page_override_target == PAGE_REF_HA) {
            snap->idle_page_override_target = (int8_t)new_id; changed = true;
        }
        if (snap->default_tap_target_page == PAGE_REF_HA) {
            snap->default_tap_target_page = (uint8_t)new_id; changed = true;
        }
        for (int i = 0; i < ARP_ORDER_CAPACITY; i++) {
            if (snap->auto_rotate_order2[i] == PAGE_REF_HA) {
                snap->auto_rotate_order2[i] = (uint8_t)new_id;
                changed = true;
            }
        }
        if (changed) app_config_save(snap);
        heap_caps_free(snap);
    }

    /* Clear the obsolete field so this migration runs once. */
    d.default_page = 0;
    char *buf = heap_caps_malloc(HA_TILES_CONFIG_MAX, MALLOC_CAP_SPIRAM);
    if (buf && ha_dashboard_serialize(&d, buf, HA_TILES_CONFIG_MAX)) {
        app_config_set_ha_tiles(buf);
    }
    if (buf) heap_caps_free(buf);
    ESP_LOGI(TAG, "Migrated HA default page %d → device page id %d",
             sub, (int)new_id);
}

/* ── Tree creation / public API ──────────────────────────────────────── */

static void ha_style_backgrounds(void)
{
    bool red = current_theme && theme_is_red_night(current_theme);
    lv_color_t bg = lv_color_hex(red ? 0x120202 : 0x0c1728);

    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        if (s_roots[p]) {
            lv_obj_set_style_bg_color(s_roots[p], bg, 0);
            lv_obj_set_style_bg_grad_dir(s_roots[p], LV_GRAD_DIR_NONE, 0);
            lv_obj_set_style_bg_opa(s_roots[p], LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(s_roots[p], 0, 0);
        }
    }
}

static void ha_ensure_tree(lv_obj_t *parent) {
    if (s_parent) return;
    s_parent = parent;

    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        s_roots[p] = lv_obj_create(parent);
        lv_obj_remove_style_all(s_roots[p]);
        lv_obj_set_size(s_roots[p], screen_size(), screen_size());
        lv_obj_center(s_roots[p]);
        lv_obj_clear_flag(s_roots[p], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_roots[p], LV_OBJ_FLAG_HIDDEN);
    }
    ha_style_backgrounds();

    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        s_overlays[p] = nina_empty_state_create(s_roots[p], ICON_CLOUD_OFF,
                                                "Not Connected",
                                                "Enter your Home Assistant address and token.",
                                                0);
        if (s_overlays[p]) {
            lv_obj_move_foreground(s_overlays[p]);
            lv_obj_add_flag(s_overlays[p], LV_OBJ_FLAG_FLOATING);
            lv_obj_set_size(s_overlays[p], LV_PCT(100), LV_PCT(100));
            lv_obj_set_pos(s_overlays[p], 0, 0);
            lv_obj_set_style_bg_color(s_overlays[p], lv_color_hex(0x000000), 0);
            lv_obj_set_style_bg_opa(s_overlays[p], LV_OPA_COVER, 0);
            nina_empty_state_hide(s_overlays[p]);
        }
        s_stale_lbls[p] = stale_label_create(s_roots[p]);
        if (s_stale_lbls[p]) lv_obj_move_foreground(s_stale_lbls[p]);
    }

    ha_dashboard_t layout;
    char err[96];
    if (ha_dashboard_parse(app_config_get_ha_tiles(), &layout, err, sizeof(err)) != 0) {
        ESP_LOGW(TAG, "HA layout parse failed: %s", err);
        memset(&layout, 0, sizeof(layout));
        layout.version = HA_DASH_SCHEMA_VERSION;
        layout.cols = HA_DASH_GRID_COLS;
        layout.rows = HA_DASH_GRID_ROWS;
    }
    build_all(&layout);
}

int ha_page_preview_get(int subpage, ha_preview_tile_t *out, int max_count) {
    if (!out || max_count <= 0 || subpage < 0 || subpage >= HA_DASH_MAX_PAGES) return 0;
    const int gb = app_config_get()->color_brightness;
    const bool rnight = current_theme && theme_is_red_night(current_theme);
    int n = 0;
    const int limit = s_tile_count < HA_DASH_MAX_TILES ? s_tile_count : HA_DASH_MAX_TILES;
    for (int i = 0; i < limit && n < max_count; i++) {
        const ha_tile_cfg_t *cfg = &s_layout.tiles[i];
        if (cfg->page != subpage) continue;
        uint32_t base_accent = cfg->has_accent
            ? app_config_apply_brightness(cfg->accent, gb)
            : app_config_apply_brightness(domain_accent(cfg->domain), gb);
        uint32_t accent = theme_accent(base_accent);
        uint32_t card;
        if (cfg->has_bg) {
            card = app_config_apply_brightness(cfg->bg, gb);
            if (rnight) card = theme_red_luma(card);
        } else {
            card = tile_card_bg(accent);
        }
        out[n].x = cfg->x;
        out[n].y = cfg->y;
        out[n].w = cfg->w;
        out[n].h = cfg->h;
        out[n].color = card;
        n++;
    }
    return n;
}

void ha_page_reset_tree(void) {
    ha_client_invalidate_media_art_cache();
    for (int i = 0; i < s_tile_count; i++) {
        if (s_tiles[i].pixels) {
            heap_caps_free(s_tiles[i].pixels);
            s_tiles[i].pixels = NULL;
        }
        s_tiles[i].has_pixels = false;
    }
    memset(s_tiles, 0, sizeof(s_tiles));
    memset(s_roots, 0, sizeof(s_roots));
    memset(s_grids, 0, sizeof(s_grids));
    memset(s_overlays, 0, sizeof(s_overlays));
    memset(s_stale_lbls, 0, sizeof(s_stale_lbls));
    s_parent = NULL;
    s_tile_count = 0;
    s_page_count = 1;
    s_stale = false;
    s_refresh_applied = false;
}

lv_obj_t *ha_page_create(lv_obj_t *parent, int page) {    if (!parent || page < 0 || page >= HA_DASH_MAX_PAGES) return NULL;
    ha_ensure_tree(parent);
    return s_roots[page];
}

lv_obj_t *ha_page_get_root(int page) {
    if (page < 0 || page >= HA_DASH_MAX_PAGES) return NULL;
    return s_roots[page];
}

void ha_page_update(const ha_data_t *data) {
    if (!s_parent || !data) return;

    /* Local cast list for the media device sheet. The poll task publishes it
     * under the same data mutex the caller holds. Refill any sheet that is
     * currently open so the rows appear as soon as the fetch lands. */
    if (data->local_media_gen != s_local_media_gen) {
        s_local_media_gen = data->local_media_gen;
        s_local_media_loaded = data->local_media_loaded;
        s_local_media_count = data->local_media_count;
        if (s_local_media_count > HA_LOCAL_MEDIA_MAX) {
            s_local_media_count = HA_LOCAL_MEDIA_MAX;
        }
        memcpy(s_local_media, data->local_media, sizeof(s_local_media));
        for (int i = 0; i < s_tile_count; i++) {
            ha_tile_w_t *tw = &s_tiles[i];
            if (tw->media_sheet &&
                !lv_obj_has_flag(tw->media_sheet, LV_OBJ_FLAG_HIDDEN)) {
                media_sheet_fill(tw);
            }
        }
    }

    const app_config_t *cfg = app_config_get();

    /* Warm the local-device list the first time a media card is on screen, so
     * the sheet opens with rows instead of "Searching for devices...". The
     * poll task coalesces the request and publishes it under the data mutex. */
    if (!s_local_media_requested && !data->local_media_loaded) {
        int act = ha_page_abs_to_subpage(nina_dashboard_get_active_page());
        for (int i = 0; i < s_tile_count; i++) {
            if (s_tiles[i].cfg.domain == HA_DOMAIN_MEDIA_PLAYER &&
                (act < 0 || s_tiles[i].cfg.page == act)) {
                s_local_media_requested = true;
                ha_client_request_local_media();
                ha_kick_poll();
                break;
            }
        }
    }


    bool gen_changed = (data->layout_gen != s_seen_gen);
    if (gen_changed) {
        s_seen_gen = data->layout_gen;
        s_refresh_applied = false;
    }
    bool layout_changed = (data->tile_count != s_tile_count) ||
                          (data->tile_count > 0 &&
                           memcmp(&data->layout, &s_layout, sizeof(s_layout)) != 0);
    if (layout_changed && (gen_changed || !s_refresh_applied)) {
        clear_tiles();
        build_all(&data->layout);
    }

    if (cfg->ha_base_url[0] == '\0') {
        set_stale(false);
        status_all("Not Connected", false);
        return;
    }

    page_conn_t st = page_conn_eval(data->ever_ok, data->connected,
                                    (int)data->fail_count);
    if (st == PAGE_CONN_CONNECTING) {
        set_stale(false);
        status_all(nina_empty_state_wait_title("Connecting to Home Assistant..."), true);
        return;
    }

    if (st == PAGE_CONN_DOWN) {
        set_stale(false);
        status_all("Cannot Reach Home Assistant", false);
        return;
    }

    set_stale(st == PAGE_CONN_STALE);

    if (data->tile_count == 0) {
        status_all("No Tiles Configured", false);
        return;
    }
    status_hide_all();

    int gb = cfg->color_brightness;
    int64_t now_ms = esp_timer_get_time() / 1000;
    int n = data->tile_count < s_tile_count ? data->tile_count : s_tile_count;
    int rendered = 0;
    for (int i = 0; i < n; i++) {
        ha_tile_w_t *tw = &s_tiles[i];
        bool valid = data->view_valid[i];
        const ha_entity_view_t *nv = valid ? &data->views[i] : NULL;

        if (tw->dragging) continue;

        if (tw->pending) {
            bool confirmed = ha_action_confirmed(nv, &tw->pre_view);
            if (!confirmed && (now_ms - tw->action_ms) < 15000) continue;
            tw->pending = false;
        }

        bool changed = !tw->has_rendered || (valid != tw->view_valid);
        if (!changed && nv) {
            changed = memcmp(nv, &tw->view, sizeof(*nv)) != 0;
        }
        if (changed) {
            render_tile(tw, nv, valid, gb);
            rendered++;
        }
    }
    { static int64_t dbg_last = 0;
      if (rendered && now_ms - dbg_last > 4000) {
          dbg_last = now_ms;
          ESP_LOGI(TAG, "HA update: rendered %d/%d tiles", rendered, n);
      } }
}

void ha_page_apply_theme(void) {
    if (!s_parent) return;
    int gb = app_config_get()->color_brightness;
    uint32_t title_c = tile_title_color(gb);
    uint32_t sub_c = tile_sub_color(gb);

    ha_style_backgrounds();

    for (int i = 0; i < s_tile_count; i++) {
        ha_tile_w_t *tw = &s_tiles[i];
        if (tw->label) lv_obj_set_style_text_color(tw->label, lv_color_hex(title_c), 0);
        if (tw->pill)  lv_obj_set_style_text_color(tw->pill, lv_color_hex(sub_c), 0);
        if (tw->unit)  lv_obj_set_style_text_color(tw->unit, lv_color_hex(sub_c), 0);
        if (tw->secondary) lv_obj_set_style_text_color(tw->secondary, lv_color_hex(sub_c), 0);
        if (tw->cam_hint) lv_obj_set_style_text_color(tw->cam_hint, lv_color_hex(sub_c), 0);
        if (tw->value) {
            lv_obj_set_style_text_color(tw->value, lv_color_hex(title_c), 0);
            tw->cached_value_color = UINT32_MAX;
        }
        if (tw->media_title) {
            lv_obj_set_style_text_color(tw->media_title, lv_color_hex(title_c), 0);
        }
        if (tw->media_artist) {
            lv_obj_set_style_text_color(tw->media_artist, lv_color_hex(sub_c), 0);
        }
        if (tw->media_overline) {
            lv_obj_set_style_text_color(tw->media_overline, lv_color_hex(sub_c), 0);
        }
        tw->cached_accent = UINT32_MAX;
    }

    /* Rebuild tile chrome/colors immediately from the cached views so a theme
     * switch updates cards, icon chips, fills and value colors right away. */
    render_all_pages();

    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        if (s_overlays[p]) nina_empty_state_apply_theme(s_overlays[p], current_theme, gb);
        if (s_stale_lbls[p]) {
            lv_obj_set_style_text_color(s_stale_lbls[p], lv_color_hex(sub_c), 0);
        }
        if (s_roots[p]) lv_obj_invalidate(s_roots[p]);
    }
}

void ha_page_refresh_config(void) {
    if (!s_parent) return;

    ha_dashboard_t layout;
    char err[96];
    if (ha_dashboard_parse(app_config_get_ha_tiles(), &layout, err, sizeof(err)) != 0) {
        ESP_LOGW(TAG, "HA layout parse failed on refresh: %s", err);
        memset(&layout, 0, sizeof(layout));
        layout.version = HA_DASH_SCHEMA_VERSION;
        layout.cols = HA_DASH_GRID_COLS;
        layout.rows = HA_DASH_GRID_ROWS;
    }

    clear_tiles();
    build_all(&layout);
    status_hide_all();

    s_refresh_applied = true;
    int gb = app_config_get()->color_brightness;
    for (int i = 0; i < s_tile_count; i++) {
        render_tile(&s_tiles[i], NULL, false, gb);
    }
}

void ha_page_camera_offer(const char *entity_id, const uint8_t *jpg, size_t len,
                          void *ctx) {
    (void)ctx;
    if (!entity_id || !jpg || len == 0) return;

    uint8_t *px = NULL;
    uint32_t w = 0, h = 0;
    size_t sz = 0;
    if (!jpeg_decode_rgb565(jpg, len, &px, &w, &h, &sz) || !px) {
        if (px) heap_caps_free(px);
        return;
    }

    if (!bsp_display_lock(LVGL_LOCK_TIMEOUT_MS)) {
        heap_caps_free(px);
        return;
    }

    ha_tile_w_t *tw = NULL;
    for (int i = 0; i < s_tile_count; i++) {
        if (strcmp(s_tiles[i].cfg.entity_id, entity_id) == 0) {
            tw = &s_tiles[i];
            break;
        }
    }

    if (!tw || !tw->img) {
        bsp_display_unlock();
        heap_caps_free(px);
        return;
    }

    lv_image_set_src(tw->img, NULL);
    if (tw->pixels) {
        heap_caps_free(tw->pixels);
    }

    memset(&tw->dsc, 0, sizeof(tw->dsc));
    tw->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    tw->dsc.header.cf    = LV_COLOR_FORMAT_RGB565;
    tw->dsc.header.w     = (uint32_t)w;
    tw->dsc.header.h     = (uint32_t)h;
    tw->dsc.header.stride = (uint32_t)w * 2;
    tw->dsc.data         = px;
    tw->dsc.data_size    = sz;

    tw->pixels = px;
    tw->has_pixels = true;
    lv_image_set_src(tw->img, &tw->dsc);
    if (tw->cam_hint) lv_obj_add_flag(tw->cam_hint, LV_OBJ_FLAG_HIDDEN);

    bsp_display_unlock();
}

/* Collect the visible media tiles showing @p entity_id. A layout can place the
 * same entity twice (for example the 4x2 hero and a 2x2 corner card, as on the
 * default dashboard) and both need the cover; the old single-tile lookup left
 * the second card stuck on its placeholder. Called with the display lock
 * held. */
static int media_tiles_for_entity(const char *entity_id, int active_sub,
                                  ha_tile_w_t **out, int max) {
    int n = 0;
    for (int i = 0; i < s_tile_count && n < max; i++) {
        ha_tile_w_t *cand = &s_tiles[i];
        if (cand->cfg.domain != HA_DOMAIN_MEDIA_PLAYER) continue;
        if (!cand->img) continue;
        if (active_sub >= 0 && cand->cfg.page != active_sub) continue;
        if (strcmp(cand->cfg.entity_id, entity_id) != 0) continue;
        out[n++] = cand;
    }
    return n;
}

bool ha_page_media_art_offer(const char *entity_id, const uint8_t *jpg, size_t len,
                             void *ctx) {
    (void)ctx;
    if (!entity_id || !jpg || len == 0) return false;

    uint8_t *px = NULL;
    uint32_t w = 0, h = 0;
    size_t sz = 0;
    if (!jpeg_decode_rgb565(jpg, len, &px, &w, &h, &sz) || !px || !w || !h) {
        if (px) heap_caps_free(px);
        return false;
    }

    int active_sub = ha_page_abs_to_subpage(nina_dashboard_get_active_page());

    /* Phase 1: collect every visible card for this entity and its art box,
     * holding the display lock only long enough to read them. The PPA rescale
     * below can take a few milliseconds and must not stall the UI task. */
    ha_tile_w_t *targets[HA_DASH_MAX_TILES];
    int boxes[HA_DASH_MAX_TILES];
    int n = 0;
    if (!bsp_display_lock(LVGL_LOCK_TIMEOUT_MS)) {
        heap_caps_free(px);
        return false;
    }
    n = media_tiles_for_entity(entity_id, active_sub, targets, HA_DASH_MAX_TILES);
    for (int i = 0; i < n; i++) boxes[i] = targets[i]->media_art_px;
    bsp_display_unlock();
    if (n == 0) {
        heap_caps_free(px);
        return false;
    }

    /* Album covers are square: PPA-scale each to its exact art box so LVGL
     * blits 1:1 instead of rescaling the full cover on every redraw. Non-square
     * art (some TV stills) is published at native size with ALIGN_COVER. */
    uint32_t mx = (w > h) ? w : h;
    uint32_t mn = (w < h) ? w : h;
    bool square = (mx - mn) * 10 <= mx;

    uint8_t *prep[HA_DASH_MAX_TILES] = {0};
    uint32_t prep_w[HA_DASH_MAX_TILES] = {0};
    uint32_t prep_h[HA_DASH_MAX_TILES] = {0};
    size_t   prep_sz[HA_DASH_MAX_TILES] = {0};
    for (int i = 0; i < n; i++) {
        if (square && boxes[i] > 0) {
            prep[i] = ppa_scale_rgb565(px, w, h, 0, (uint32_t)boxes[i],
                                       (uint32_t)boxes[i], &prep_sz[i]);
            prep_w[i] = prep_h[i] = (uint32_t)boxes[i];
        } else {
            uint8_t *copy = heap_caps_malloc(sz,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (copy) {
                memcpy(copy, px, sz);
                prep[i] = copy;
                prep_sz[i] = sz;
                prep_w[i] = w;
                prep_h[i] = h;
            }
        }
    }
    heap_caps_free(px);

    /* Phase 2: publish. Re-resolve the tiles: a config rebuild may have
     * replaced them while the scale ran, in which case the cover is dropped and
     * the client retries on its next poll. */
    if (!bsp_display_lock(LVGL_LOCK_TIMEOUT_MS)) {
        for (int i = 0; i < n; i++) if (prep[i]) heap_caps_free(prep[i]);
        return false;
    }
    ha_tile_w_t *now[HA_DASH_MAX_TILES];
    int n2 = media_tiles_for_entity(entity_id, active_sub, now, HA_DASH_MAX_TILES);
    int applied = 0;
    for (int i = 0; i < n && i < n2; i++) {
        ha_tile_w_t *tw = now[i];
        if (tw != targets[i] || !tw->img || !prep[i]) continue;
        if (tw->media_art_px != boxes[i]) continue;

        lv_image_set_src(tw->img, NULL);
        if (tw->pixels) {
            heap_caps_free(tw->pixels);
        }

        memset(&tw->dsc, 0, sizeof(tw->dsc));
        tw->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        tw->dsc.header.cf    = LV_COLOR_FORMAT_RGB565;
        tw->dsc.header.w     = prep_w[i];
        tw->dsc.header.h     = prep_h[i];
        tw->dsc.header.stride = prep_w[i] * 2;
        tw->dsc.data         = prep[i];
        tw->dsc.data_size    = prep_sz[i];

        tw->pixels = prep[i];
        prep[i] = NULL;
        tw->has_pixels = true;
        lv_image_set_src(tw->img, &tw->dsc);
        if (tw->media_ph) lv_obj_add_flag(tw->media_ph, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(tw->img, LV_OBJ_FLAG_HIDDEN);
        applied++;
    }
    bsp_display_unlock();

    for (int i = 0; i < n; i++) {
        if (prep[i]) heap_caps_free(prep[i]);
    }
    return applied > 0;
}

int ha_page_abs_to_subpage(int abs_page_idx) {
    if (abs_page_idx == PAGE_IDX_HA)  return 0;
    if (abs_page_idx == PAGE_IDX_HA2) return 1;
    if (abs_page_idx == PAGE_IDX_HA3) return 2;
    return -1;
}

bool ha_page_media_card_visible(void) {
    if (!bsp_display_lock(LVGL_LOCK_TIMEOUT_MS)) return false;
    int sub = ha_page_abs_to_subpage(nina_dashboard_get_active_page());
    bool found = false;
    if (sub >= 0) {
        for (int i = 0; i < s_tile_count; i++) {
            if (s_tiles[i].cfg.page == sub &&
                s_tiles[i].cfg.domain == HA_DOMAIN_MEDIA_PLAYER) {
                found = true;
                break;
            }
        }
    }
    bsp_display_unlock();
    return found;
}

int ha_page_get_count(void) {
    return s_page_count > 0 ? s_page_count : 1;
}

int ha_page_local_media_copy(ha_local_media_t *out, int max_count) {
    return ha_client_copy_local_media(out, max_count);
}

uint32_t ha_page_local_media_gen(void) {
    return ha_client_local_media_gen();
}

void ha_page_request_local_media(void) {
    const app_config_t *cfg = app_config_get();
    if (!cfg->ha_enabled || cfg->ha_base_url[0] == '\0') {
        return;
    }
    ha_client_request_local_media();
    /* The poller parks while a non-HA page is visible; a short burst lets it
     * service the request, then it parks again. */
    ha_poll_burst(10000);
}

void ha_page_play_spotify_local(const char *entity_id, const char *platform) {
    if (!entity_id || entity_id[0] == '\0') {
        return;
    }
    const char *type = "app";
    const char *app_id = "com.spotify.tv.android";
    if (platform && strcmp(platform, "cast") == 0) {
        /* HA's cast integration launches an arbitrary receiver from JSON. */
        type = "cast";
        app_id = "{\"app_id\":\"CC32E753\"}";
    } else if (platform && strcmp(platform, "appletv") == 0) {
        app_id = "com.spotify.client";
    }
    queue_service_media_app(entity_id, type, app_id);
}
