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
#include <math.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_attr.h"      /* EXT_RAM_BSS_ATTR: keep large UI state in PSRAM */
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
#include "nina_nav_arbiter.h"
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
#define HA_ICON_LOCK    "\xee\xa2\x99"  /* U+E899 lock */
#define HA_ICON_LIST    "\xee\xa2\x96"  /* U+E896 list */
#define HA_ICON_CALENDAR "\xee\xaf\x8c" /* U+EBCC calendar_month */
#define HA_ICON_BOLT    "\xee\xa8\x8b"  /* U+EA0B bolt */
#define HA_ICON_FLOW    "\xee\xa8\x98"  /* U+EA18 sync_alt */
#define HA_ICON_FOLDER  "\xee\x8b\x87"  /* U+E2C7 folder */
#define HA_ICON_TUNE    "\xee\x90\xa9"  /* U+E429 tune */
#define HA_ICON_TIMER   "\xee\x90\xa5"  /* U+E425 timer */
#define HA_ICON_BELL    "\xee\x9f\xb5"  /* U+E7F5 notifications */
#define HA_ICON_SETTINGS "\xee\xa2\xb8" /* U+E8B8 settings */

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
    case HA_DOMAIN_NUMBER:       return 0x7fa8f0;  /* blue    */
    case HA_DOMAIN_SELECT:       return 0xb69df5;  /* lilac   */
    case HA_DOMAIN_DATETIME:     return 0xe0a09a;  /* rose    */
    case HA_DOMAIN_LOCK:         return 0xe0b05a;  /* amber   */
    case HA_DOMAIN_CALENDAR:     return 0x7ca8e8;  /* sky     */
    case HA_DOMAIN_ENERGY:       return 0xecc45a;  /* yellow  */
    case HA_DOMAIN_POWER_FLOW:   return 0x6fd3a4;  /* green   */
    case HA_DOMAIN_FOLDER:       return 0xc8a6ff;  /* purple  */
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
    if (strcmp(k, "lock") == 0) return HA_ICON_LOCK;
    if (strcmp(k, "list") == 0) return HA_ICON_LIST;
    if (strcmp(k, "calendar") == 0) return HA_ICON_CALENDAR;
    if (strcmp(k, "bolt") == 0) return HA_ICON_BOLT;
    if (strcmp(k, "flow") == 0) return HA_ICON_FLOW;
    if (strcmp(k, "folder") == 0) return HA_ICON_FOLDER;
    if (strcmp(k, "tune") == 0) return HA_ICON_TUNE;
    if (strcmp(k, "timer") == 0) return HA_ICON_TIMER;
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
    case HA_DOMAIN_NUMBER: return HA_ICON_TUNE;
    case HA_DOMAIN_SELECT: return HA_ICON_LIST;
    case HA_DOMAIN_DATETIME: return HA_ICON_CALENDAR;
    case HA_DOMAIN_LOCK: return HA_ICON_LOCK;
    case HA_DOMAIN_CALENDAR: return HA_ICON_CALENDAR;
    case HA_DOMAIN_ENERGY: return HA_ICON_BOLT;
    case HA_DOMAIN_POWER_FLOW: return HA_ICON_FLOW;
    case HA_DOMAIN_FOLDER: return HA_ICON_FOLDER;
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
static inline bool ha_light(void) {
    return current_theme && current_theme->is_light;
}

static uint32_t ha_surface_bg(void) {
    if (ha_light()) return 0xe8edf4;
    return 0x08101d;
}

static uint32_t ha_track_bg(void) {
    bool rnight = current_theme && theme_is_red_night(current_theme);
    if (rnight) return 0x2a0c0c;
    if (ha_light()) return 0xd7dfe9;
    return 0x1c2c42;
}

static uint32_t tile_card_bg(uint32_t accent)
{
    bool rnight = current_theme && theme_is_red_night(current_theme);
    if (ha_light()) return mix_color(0xf1f4f8, accent, 18);
    uint32_t base = rnight ? 0x0b0000 : 0x102033;
    uint32_t card = mix_color(base, accent, 32);
    if (rnight) card = theme_red_luma(card);
    return card;
}

static uint32_t tile_fill_bg(uint32_t accent)
{
    bool rnight = current_theme && theme_is_red_night(current_theme);
    if (ha_light()) return mix_color(0xe5ebf3, accent, 38);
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
    if (ha_light()) return app_config_apply_brightness(0x111827, gb);
    if (current_theme && theme_is_red_night(current_theme)) {
        return theme_text(gb);
    }
    return app_config_apply_brightness(0xffffff, gb);
}

static uint32_t tile_sub_color(int gb)
{
    if (ha_light()) return app_config_apply_brightness(0x566274, gb);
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

    /* Custom-drawn visual (history graph, gauge, energy bars, binary timeline,
     * power-flow diagram) shown between the header and the value footer. */
    lv_obj_t *viz;
    int       viz_mode;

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
static lv_obj_t *s_headbars[HA_DASH_MAX_PAGES];
static lv_obj_t *s_head_dots[HA_DASH_MAX_PAGES];
static lv_obj_t *s_head_notes[HA_DASH_MAX_PAGES];
static lv_obj_t *s_head_notes_lbl[HA_DASH_MAX_PAGES];
static lv_obj_t *s_head_timers[HA_DASH_MAX_PAGES];
static lv_obj_t *s_head_timers_lbl[HA_DASH_MAX_PAGES];
static lv_obj_t *s_head_gear[HA_DASH_MAX_PAGES];
static int       s_page_count = 1;
static bool      s_stale = false;

static EXT_RAM_BSS_ATTR ha_dashboard_t s_layout;
static EXT_RAM_BSS_ATTR ha_dashboard_t s_parse_scratch;   /* UI-task parse scratch (keeps ~4 KB off the stack) */
static EXT_RAM_BSS_ATTR ha_tile_w_t    s_tiles[HA_DASH_MAX_TILES];
static int            s_tile_count = 0;

/* Home-wide status snapshot copied from ha_data_t in ha_page_update. */
static ha_status_t s_status;
static uint32_t    s_status_gen = 0;
static bool        s_status_loaded = false;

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

/* Service domain comes from the entity_id prefix, which is authoritative for
 * the input_* helper domains (input_number.set_value, input_select..., etc.). */
static void call_domain_for(const char *entity_id, ha_domain_t domain,
                            char *out, size_t out_len) {
    const char *dot = entity_id ? strchr(entity_id, '.') : NULL;
    size_t n = dot ? (size_t)(dot - entity_id) : 0;
    if (n > 0 && n < out_len) {
        memcpy(out, entity_id, n);
        out[n] = '\0';
    } else {
        snprintf(out, out_len, "%s", ha_domain_name(domain));
    }
}

static void queue_call(ha_service_call_t *call) {
    ha_client_request_service(call);
    ha_kick_poll();
}

static void queue_service(ha_domain_t domain, const char *service,
                          const char *entity_id) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    call_domain_for(entity_id, domain, call.domain, sizeof(call.domain));
    snprintf(call.service, sizeof(call.service), "%s", service);
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    queue_call(&call);
}

/* Same as queue_service() plus a string argument (media_player.select_source). */
static void queue_service_source(ha_domain_t domain, const char *service,
                                 const char *entity_id, const char *source) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    call_domain_for(entity_id, domain, call.domain, sizeof(call.domain));
    snprintf(call.service, sizeof(call.service), "%s", service);
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_source = true;
    snprintf(call.source, sizeof(call.source), "%s", source ? source : "");
    queue_call(&call);
}

static void queue_service_value(ha_domain_t domain, const char *service,
                                const char *entity_id, float value) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    call_domain_for(entity_id, domain, call.domain, sizeof(call.domain));
    snprintf(call.service, sizeof(call.service), "%s", service);
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_value = true;
    call.value = value;
    queue_call(&call);
}

static void queue_service_option(ha_domain_t domain, const char *service,
                                 const char *entity_id, const char *option) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    call_domain_for(entity_id, domain, call.domain, sizeof(call.domain));
    snprintf(call.service, sizeof(call.service), "%s", service);
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_option = true;
    snprintf(call.option, sizeof(call.option), "%s", option ? option : "");
    queue_call(&call);
}

static void queue_service_volume(const char *entity_id, float level) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    call_domain_for(entity_id, HA_DOMAIN_MEDIA_PLAYER, call.domain, sizeof(call.domain));
    snprintf(call.service, sizeof(call.service), "volume_set");
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_volume_level = true;
    call.volume_level = level;
    queue_call(&call);
}

static void queue_service_tilt(const char *entity_id, int tilt) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    call_domain_for(entity_id, HA_DOMAIN_COVER, call.domain, sizeof(call.domain));
    snprintf(call.service, sizeof(call.service), "set_cover_tilt_position");
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_tilt = true;
    call.tilt_position = tilt;
    queue_call(&call);
}

static void queue_service_datetime(ha_domain_t domain, const char *entity_id,
                                   const char *date, const char *time_s) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    call_domain_for(entity_id, domain, call.domain, sizeof(call.domain));
    bool set_value = (strcmp(call.domain, "time") == 0 ||
                      strcmp(call.domain, "date") == 0);
    snprintf(call.service, sizeof(call.service), "%s",
             set_value ? "set_value" : "set_datetime");
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_datetime = true;
    if (date) snprintf(call.dt_date, sizeof(call.dt_date), "%s", date);
    if (time_s) snprintf(call.dt_time, sizeof(call.dt_time), "%s", time_s);
    queue_call(&call);
}

static void queue_service_color_temp(const char *entity_id, int kelvin) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    call_domain_for(entity_id, HA_DOMAIN_LIGHT, call.domain, sizeof(call.domain));
    snprintf(call.service, sizeof(call.service), "turn_on");
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    call.has_color_temp = true;
    call.color_temp_kelvin = kelvin;
    queue_call(&call);
}

static void queue_timer_op(const char *entity_id, const char *service,
                           const char *duration) {
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.domain, sizeof(call.domain), "timer");
    snprintf(call.service, sizeof(call.service), "%s", service);
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", entity_id);
    if (duration) {
        call.has_duration = true;
        snprintf(call.duration, sizeof(call.duration), "%s", duration);
    }
    queue_call(&call);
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
    queue_call(&call);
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
    render_tile(tw, &tw->view, true, app_config_get()->color_brightness);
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

static int  tile_index_of(ha_tile_w_t *tw);
static bool tile_tap_opens_popup(const ha_tile_w_t *tw);
static bool tile_long_opens_popup(const ha_tile_w_t *tw);
static void tile_popup_show(int tile_idx);

/* Execute the tile's primary tap action (toggle / open-close / play-pause /
 * press / lock toggle). Shared by the tile tap handler and folder rows. */
static bool tile_do_primary(ha_tile_w_t *tw) {
    if (!tw || !tw->view.available || tw->cfg.entity_id[0] == '\0') return false;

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
    case HA_DOMAIN_LOCK:
        service = tw->view.on ? "unlock" : "lock";
        break;
    case HA_DOMAIN_ALARM:
        return false;   /* never disarm on a stray tap */
    case HA_DOMAIN_LIGHT:
    case HA_DOMAIN_SWITCH:
    case HA_DOMAIN_INPUT_BOOLEAN:
    case HA_DOMAIN_FAN:
    case HA_DOMAIN_HUMIDIFIER:
        service = tw->view.on ? info->off_service : info->on_service;
        if (!service || !service[0]) service = info->primary_service;
        break;
    default:
        if (info->primary_service[0] != '\0') service = info->primary_service;
        break;
    }
    if (!service || !service[0]) return false;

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
    case HA_DOMAIN_LOCK:
        tw->view.on = (strcmp(service, "lock") == 0);
        snprintf(tw->view.value, sizeof(tw->view.value), "%s",
                 tw->view.on ? "Locked" : "Unlocked");
        break;
    case HA_DOMAIN_ALARM:
        break;
    default:
        tw->view.on = !tw->view.on;
        snprintf(tw->view.value, sizeof(tw->view.value), "%s",
                 tw->view.on ? "On" : "Off");
        if (tw->cfg.domain == HA_DOMAIN_LIGHT && !tw->view.on) tw->view.percent = 0;
        break;
    }
    queue_service(tw->cfg.domain, service, tw->cfg.entity_id);
    ha_optimistic_apply(tw);
    return true;
}

static void tile_clicked_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    /* A drag just set the level (light); don't also toggle on the click that
     * LVGL emits after the release. */
    if (tw->dragged) { tw->dragged = false; return; }
    if (tw->cfg.domain == HA_DOMAIN_FOLDER) {
        tile_popup_show(tile_index_of(tw));
        return;
    }
    if (tile_tap_opens_popup(tw)) {
        tile_popup_show(tile_index_of(tw));
        return;
    }
    (void)tile_do_primary(tw);
}

static void tile_long_pressed_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    if (tw->cfg.domain == HA_DOMAIN_FOLDER || tile_long_opens_popup(tw)) {
        tile_popup_show(tile_index_of(tw));
    }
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
        call.has_humidity = true;
        call.humidity = pct;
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
    tw->pre_view = tw->view;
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
    ha_optimistic_apply(tw);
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


/* Build helpers defined further below (used by popup widgets). */
static lv_obj_t *make_label(lv_obj_t *parent, const char *text,
                            const lv_font_t *font, uint32_t color);
static lv_obj_t *make_chip(lv_obj_t *parent, const char *symbol, uint32_t accent,
                           int size, lv_obj_t **icon_out);
static lv_obj_t *make_round_btn(lv_obj_t *parent, const char *symbol,
                                uint32_t accent, lv_event_cb_t cb, ha_tile_w_t *tw);

/* ── HA detail popups + custom-drawn tile visuals ─────────────────────── */

#define HA_HEAD_H      40
#define HA_HEAD_GAP     8
#define HA_POPUP_MAX_W 640

static int  s_popup_tile = -1;
static lv_obj_t *s_popup = NULL;
static bool s_popup_modal = false;
static lv_timer_t *s_pf_timer = NULL;

static int tile_index_of(ha_tile_w_t *tw) {
    if (!tw) return -1;
    int idx = (int)(tw - s_tiles);
    if (idx < 0 || idx >= s_tile_count) return -1;
    return idx;
}

static bool tile_tap_opens_popup(const ha_tile_w_t *tw) {
    if (!tw) return false;
    if (tw->cfg.popup_mode == 3) return false;
    if (tw->cfg.popup_mode == 2) return true;
    switch (tw->cfg.domain) {
    case HA_DOMAIN_SENSOR:
    case HA_DOMAIN_BINARY_SENSOR:
    case HA_DOMAIN_CAMERA:
    case HA_DOMAIN_IMAGE:
    case HA_DOMAIN_NUMBER:
    case HA_DOMAIN_SELECT:
    case HA_DOMAIN_DATETIME:
    case HA_DOMAIN_CALENDAR:
    case HA_DOMAIN_WEATHER:
    case HA_DOMAIN_ENERGY:
    case HA_DOMAIN_POWER_FLOW:
    case HA_DOMAIN_FOLDER:
        return true;
    default:
        return false;
    }
}

static bool tile_long_opens_popup(const ha_tile_w_t *tw) {
    if (!tw) return false;
    if (tw->cfg.popup_mode == 3 || tw->cfg.popup_mode == 2) return false;
    return true;
}

static void popup_close(void);

static int popup_panel_size(void) {
    int s = screen_size() - 80;
    if (s > HA_POPUP_MAX_W) s = HA_POPUP_MAX_W;
    if (s < 360) s = 360;
    return s;
}

static uint32_t popup_surface_bg(void) {
    bool rnight = current_theme && theme_is_red_night(current_theme);
    if (rnight) return 0x140303;
    if (ha_light()) return 0xffffff;
    if (current_theme) {
        uint32_t base = current_theme->bento_bg;
        if (base == 0x000000) base = 0x0c1626;
        return base;
    }
    return 0x0c1626;
}

static void ha_draw_text(lv_layer_t *layer, int x, int y, int w, int h,
                         const char *text, const lv_font_t *font,
                         uint32_t color, lv_text_align_t align) {
    if (!layer || !text || !text[0]) return;
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.color = lv_color_hex(color);
    ld.font = font ? font : &lv_font_montserrat_12;
    ld.text = text;
    ld.align = align;
    ld.text_local = 1;   /* stack buffers are read by the deferred draw task */
    lv_area_t a = { x, y, x + w, y + h };
    lv_draw_label(layer, &ld, &a);
}

static void ha_draw_segment(lv_layer_t *layer, int x1, int y1, int x2, int y2,
                            uint32_t color, int width) {
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = lv_color_hex(color);
    d.width = width;
    d.opa = LV_OPA_COVER;
    d.p1 = (lv_point_precise_t){ x1, y1 };
    d.p2 = (lv_point_precise_t){ x2, y2 };
    lv_draw_line(layer, &d);
}

static void ha_draw_circle(lv_layer_t *layer, int cx, int cy, int r, uint32_t color) {
    lv_area_t a = { cx - r, cy - r, cx + r, cy + r };
    ha_draw_flat_rect(layer, &a, lv_color_hex(color), r);
}

static float ha_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float history_min(const ha_entity_view_t *v, float fallback) {
    float mn = fallback;
    bool any = false;
    for (int i = 0; i < v->history_count; i++) {
        if (!isfinite(v->history[i])) continue;
        if (!any || v->history[i] < mn) { mn = v->history[i]; any = true; }
    }
    return mn;
}

static float history_max(const ha_entity_view_t *v, float fallback) {
    float mx = fallback;
    bool any = false;
    for (int i = 0; i < v->history_count; i++) {
        if (!isfinite(v->history[i])) continue;
        if (!any || v->history[i] > mx) { mx = v->history[i]; any = true; }
    }
    return mx;
}

static float ha_view_fraction(const ha_entity_view_t *v) {
    if (!v) return 0.0f;
    if (v->has_range && v->max_val > v->min_val) {
        return ha_clampf((v->number - v->min_val) / (v->max_val - v->min_val), 0.0f, 1.0f);
    }
    if (v->history_valid && v->history_count >= 2) {
        float mn = history_min(v, v->number);
        float mx = history_max(v, v->number);
        if (mx > mn) return ha_clampf((v->number - mn) / (mx - mn), 0.0f, 1.0f);
    }
    if (v->unit[0] == '%') return ha_clampf(v->number / 100.0f, 0.0f, 1.0f);
    if (v->number <= 0.0f) return 0.0f;
    if (v->number > 100.0f) return 1.0f;
    return ha_clampf(v->number / 100.0f, 0.0f, 1.0f);
}

static void draw_metric_bar(lv_layer_t *layer, const lv_area_t *area,
                            float frac, uint32_t accent, uint32_t track) {
    int w = lv_area_get_width(area);
    int h = lv_area_get_height(area);
    if (w < 16 || h < 8) return;
    int bar_h = h > 26 ? 14 : h;
    int y = area->y1 + (h - bar_h) / 2;
    lv_area_t tr = { area->x1, y, area->x2, y + bar_h - 1 };
    ha_draw_flat_rect(layer, &tr, lv_color_hex(track), bar_h / 2);
    int fill_w = (int)((float)w * ha_clampf(frac, 0.0f, 1.0f) + 0.5f);
    if (fill_w < 2) return;
    lv_area_t fl = { area->x1, y, area->x1 + fill_w - 1, y + bar_h - 1 };
    ha_draw_flat_rect(layer, &fl, lv_color_hex(accent), bar_h / 2);
}

static void draw_gauge_ring(lv_layer_t *layer, const lv_area_t *area,
                            float frac, uint32_t accent, uint32_t track) {
    int w = lv_area_get_width(area);
    int h = lv_area_get_height(area);
    int side = w < h ? w : h;
    int width = side / 12;
    if (width < 5) width = 5;
    if (width > 12) width = 12;
    int r = side / 2 - width - 2;
    if (r < 8) return;
    int cx = area->x1 + w / 2;
    int cy = area->y1 + h / 2;
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.width = (uint16_t)width;
    d.radius = (uint16_t)r;
    d.center.x = cx;
    d.center.y = cy;
    d.opa = LV_OPA_COVER;
    d.color = lv_color_hex(track);
    d.start_angle = 0;
    d.end_angle = 360;
    lv_draw_arc(layer, &d);
    int end = (int)(360.0f * ha_clampf(frac, 0.0f, 1.0f) + 0.5f);
    if (end <= 0) return;
    if (end > 360) end = 360;
    d.color = lv_color_hex(accent);
    d.start_angle = 270;
    int e2 = 270 + end;
    if (e2 <= 360) {
        d.end_angle = e2;
        lv_draw_arc(layer, &d);
    } else {
        d.end_angle = 360;
        lv_draw_arc(layer, &d);
        lv_draw_arc_dsc_t d2;
        lv_draw_arc_dsc_init(&d2);
        d2.width = d.width; d2.radius = d.radius; d2.center = d.center;
        d2.opa = LV_OPA_COVER; d2.color = lv_color_hex(accent);
        d2.start_angle = 0; d2.end_angle = e2 - 360;
        lv_draw_arc(layer, &d2);
    }
}

static void draw_history_graph(lv_layer_t *layer, const lv_area_t *area,
                               const ha_entity_view_t *v, uint32_t accent,
                               uint32_t dim) {
    if (!v || !v->history_valid || v->history_count < 2) {
        ha_draw_text(layer, area->x1, area->y1, lv_area_get_width(area),
                     lv_area_get_height(area), "No history yet",
                     &lv_font_montserrat_14, dim, LV_TEXT_ALIGN_CENTER);
        return;
    }
    int n = v->history_count;
    if (n > HA_VIEW_HISTORY_POINTS) n = HA_VIEW_HISTORY_POINTS;
    int w = lv_area_get_width(area);
    int h = lv_area_get_height(area);
    if (w < 12 || h < 12) return;
    float mn = v->history[0], mx = v->history[0];
    for (int i = 1; i < n; i++) {
        if (!isfinite(v->history[i])) continue;
        if (v->history[i] < mn) mn = v->history[i];
        if (v->history[i] > mx) mx = v->history[i];
    }
    float span = mx - mn;
    if (span < 0.0001f) span = 1.0f;
    int pad = 4;
    int x0 = area->x1 + pad;
    int y0 = area->y1 + pad;
    int gw = w - 2 * pad;
    int gh = h - 2 * pad;
    if (gw < 2 || gh < 2) return;
    /* faint baseline and top guide */
    ha_draw_segment(layer, x0, area->y2 - pad, x0 + gw, area->y2 - pad, dim, 1);
    int px = x0, py = 0;
    for (int i = 0; i < n; i++) {
        float val = v->history[i];
        if (!isfinite(val)) val = mn;
        int x = x0 + (gw * i) / (n - 1);
        int y = y0 + gh - (int)(((val - mn) / span) * gh + 0.5f);
        if (i > 0) ha_draw_segment(layer, px, py, x, y, accent, 2);
        px = x;
        py = y;
    }
    ha_draw_circle(layer, px, py, 3, accent);
}

static void draw_binary_timeline(lv_layer_t *layer, const lv_area_t *area,
                                 const ha_entity_view_t *v, uint32_t accent,
                                 uint32_t track, uint32_t dim) {
    int w = lv_area_get_width(area);
    int h = lv_area_get_height(area);
    if (w < 12 || h < 8) return;
    int bar_h = h > 28 ? 18 : h;
    int y = area->y1 + (h - bar_h) / 2;
    lv_area_t tr = { area->x1, y, area->x2, y + bar_h - 1 };
    ha_draw_flat_rect(layer, &tr, lv_color_hex(track), bar_h / 2);
    if (!v || !v->history_valid || v->history_count == 0) {
        ha_draw_text(layer, area->x1, area->y1, w, h, "Activity",
                     &lv_font_montserrat_12, dim, LV_TEXT_ALIGN_CENTER);
        return;
    }
    int n = v->history_count;
    if (n > HA_VIEW_HISTORY_POINTS) n = HA_VIEW_HISTORY_POINTS;
    int seg_w = w / n;
    if (seg_w < 2) seg_w = 2;
    for (int i = 0; i < n; i++) {
        if (v->history[i] <= 0.5f) continue;
        int sx = area->x1 + (w * i) / n;
        int ex = area->x1 + (w * (i + 1)) / n - 1;
        if (ex <= sx) ex = sx + 1;
        if (ex > area->x2) ex = area->x2;
        lv_area_t seg = { sx, y + 2, ex, y + bar_h - 3 };
        ha_draw_flat_rect(layer, &seg, lv_color_hex(accent), 2);
    }
}

static void draw_energy_bars(lv_layer_t *layer, const lv_area_t *area,
                             const ha_entity_view_t *v, uint32_t accent,
                             uint32_t track, uint32_t dim) {
    int w = lv_area_get_width(area);
    int h = lv_area_get_height(area);
    if (w < 12 || h < 10) return;
    if (!v || !v->history_valid || v->history_count < 2) {
        ha_draw_text(layer, area->x1, area->y1, w, h, "Collecting history",
                     &lv_font_montserrat_12, dim, LV_TEXT_ALIGN_CENTER);
        return;
    }
    int n = v->history_count;
    if (n > 12) n = 12;
    float mx = 0.0f;
    for (int i = 0; i < n; i++) {
        float val = v->history[v->history_count - n + i];
        if (isfinite(val) && val > mx) mx = val;
    }
    if (mx <= 0.0f) mx = 1.0f;
    int gap = 3;
    int bw = (w - gap * (n - 1)) / n;
    if (bw < 3) { bw = 3; gap = 1; }
    int base = area->y2 - 2;
    ha_draw_segment(layer, area->x1, base, area->x2, base, dim, 1);
    for (int i = 0; i < n; i++) {
        float val = v->history[v->history_count - n + i];
        if (!isfinite(val) || val < 0) val = 0;
        int bh = (int)((float)(h - 4) * (val / mx) + 0.5f);
        if (bh < 2) bh = 2;
        int x = area->x1 + i * (bw + gap);
        int y = base - bh;
        lv_area_t bar = { x, y, x + bw - 1, base - 1 };
        uint32_t col = (i == n - 1) ? accent : mix_color(accent, track, 45);
        ha_draw_flat_rect(layer, &bar, lv_color_hex(col), 2);
    }
}

static void draw_power_flow(lv_layer_t *layer, const lv_area_t *area,
                            const ha_tile_w_t *tw, int gb) {
    const ha_entity_view_t *v = tw ? &tw->view : NULL;
    int w = lv_area_get_width(area);
    int h = lv_area_get_height(area);
    uint32_t hi = tile_title_color(gb);
    uint32_t sub = tile_sub_color(gb);
    if (!v || !tw->view_valid || !v->available) {
        ha_draw_text(layer, area->x1, area->y1, w, h, "Unavailable",
                     &lv_font_montserrat_14, sub, LV_TEXT_ALIGN_CENTER);
        return;
    }
    float solar = v->number;
    bool has_grid = v->aux_valid[0];
    bool has_batt = v->aux_valid[1];
    float grid = has_grid ? v->aux_values[0] : 0.0f;
    float batt = has_batt ? v->aux_values[1] : 0.0f;
    bool has_home = v->aux_valid[2];
    float home = has_home ? v->aux_values[2] : (solar + grid + batt);

    char s_solar[24], s_grid[24], s_batt[24], s_home[24];
    snprintf(s_solar, sizeof(s_solar), "%.2f kW", (double)(solar / 1000.0f));
    snprintf(s_home, sizeof(s_home), "%.2f kW", (double)(home / 1000.0f));
    snprintf(s_grid, sizeof(s_grid), "%.2f kW", (double)(grid / 1000.0f));
    snprintf(s_batt, sizeof(s_batt), "%.2f kW", (double)(batt / 1000.0f));
    if (fabsf(solar) < 1000.0f) snprintf(s_solar, sizeof(s_solar), "%.0f W", (double)solar);
    if (fabsf(home) < 1000.0f) snprintf(s_home, sizeof(s_home), "%.0f W", (double)home);
    if (fabsf(grid) < 1000.0f) snprintf(s_grid, sizeof(s_grid), "%.0f W", (double)grid);
    if (fabsf(batt) < 1000.0f) snprintf(s_batt, sizeof(s_batt), "%.0f W", (double)batt);

    if (w < 180 || h < 130) {
        char line[40];
        ha_draw_text(layer, area->x1, area->y1, w, 18, "Solar", &lv_font_montserrat_12, sub, LV_TEXT_ALIGN_LEFT);
        ha_draw_text(layer, area->x1, area->y1, w, 18, s_solar, &lv_font_montserrat_12, hi, LV_TEXT_ALIGN_RIGHT);
        snprintf(line, sizeof(line), "%.10s %.12s", "Grid", has_grid ? s_grid : "--");
        ha_draw_text(layer, area->x1, area->y1 + 20, w, 18, line, &lv_font_montserrat_12, sub, LV_TEXT_ALIGN_LEFT);
        snprintf(line, sizeof(line), "%.10s %.12s", "Battery", has_batt ? s_batt : "--");
        ha_draw_text(layer, area->x1, area->y1 + 40, w, 18, line, &lv_font_montserrat_12, sub, LV_TEXT_ALIGN_LEFT);
        snprintf(line, sizeof(line), "%.10s %.12s", "Home", s_home);
        ha_draw_text(layer, area->x1, area->y1 + 60, w, 18, line, &lv_font_montserrat_12, hi, LV_TEXT_ALIGN_LEFT);
        return;
    }

    int cx = area->x1 + w / 2;
    int cy = area->y1 + h / 2 + 12;
    int sxp = cx;
    int syp = area->y1 + 26;
    int gxp = area->x1 + 38;
    int gyp = area->y2 - 28;
    int bxp = area->x2 - 38;
    int byp = area->y2 - 28;
    uint32_t c_solar = 0xecc45a;
    uint32_t c_grid  = 0x71a9f4;
    uint32_t c_batt  = 0x74ccb5;
    uint32_t c_home  = mix_color(hi, 0xffffff, 28);
    if (current_theme && theme_is_red_night(current_theme)) {
        c_solar = theme_red_luma(c_solar);
        c_grid = theme_red_luma(c_grid);
        c_batt = theme_red_luma(c_batt);
        c_home = theme_red_luma(c_home);
    }

    int64_t ms = esp_timer_get_time() / 1000;
    float phase = (float)(ms % 1800) / 1800.0f;

    const struct { int x, y; float val; bool present; uint32_t col; bool outbound; } links[3] = {
        { sxp, syp, solar, true, c_solar, solar >= 0 },
        { gxp, gyp, grid, has_grid, c_grid, grid < 0 },
        { bxp, byp, batt, has_batt, c_batt, batt < 0 },
    };
    for (int i = 0; i < 3; i++) {
        if (!links[i].present) continue;
        ha_draw_segment(layer, links[i].x, links[i].y, cx, cy,
                        mix_color(links[i].col, sub, 45), 2);
        float t = links[i].outbound ? phase : 1.0f - phase;
        int dx = links[i].x + (int)((cx - links[i].x) * t);
        int dy = links[i].y + (int)((cy - links[i].y) * t);
        int speed_skip = fabsf(links[i].val) < 1.0f ? 1 : 0;
        if (!speed_skip) ha_draw_circle(layer, dx, dy, 3, links[i].col);
    }

    ha_draw_circle(layer, sxp, syp, 16, c_solar);
    if (has_grid) ha_draw_circle(layer, gxp, gyp, 16, c_grid);
    if (has_batt) ha_draw_circle(layer, bxp, byp, 16, c_batt);
    ha_draw_circle(layer, cx, cy, 22, c_home);
    /* Draw labels after the circles so the text stays readable. */
    ha_draw_text(layer, sxp - 46, syp - 34, 92, 16, "Solar",
                 &lv_font_montserrat_12, sub, LV_TEXT_ALIGN_CENTER);
    ha_draw_text(layer, sxp - 46, syp + 18, 92, 16, s_solar,
                 &lv_font_montserrat_12, hi, LV_TEXT_ALIGN_CENTER);
    if (has_grid) {
        ha_draw_text(layer, gxp - 46, gyp + 18, 92, 16, s_grid,
                     &lv_font_montserrat_12, hi, LV_TEXT_ALIGN_CENTER);
    }
    if (has_batt) {
        ha_draw_text(layer, bxp - 46, byp + 18, 92, 16, s_batt,
                     &lv_font_montserrat_12, hi, LV_TEXT_ALIGN_CENTER);
    }
    ha_draw_text(layer, cx - 50, cy + 24, 100, 16, "Home",
                 &lv_font_montserrat_12, sub, LV_TEXT_ALIGN_CENTER);
    ha_draw_text(layer, cx + 28, cy - 8, 100, 16, s_home,
                 &lv_font_montserrat_12, hi, LV_TEXT_ALIGN_LEFT);
}

static void ha_viz_draw_cb(lv_event_t *e) {
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_obj_t *obj = lv_event_get_current_target(e);
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!layer || !obj || !tw) return;
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    int gb = app_config_get()->color_brightness;
    uint32_t accent = tw->cached_accent;
    uint32_t dim = tile_sub_color(gb);
    bool rnight = current_theme && theme_is_red_night(current_theme);
    uint32_t track = ha_track_bg();
    (void)rnight;
    switch (tw->viz_mode) {
    case 1:
        draw_history_graph(layer, &area, &tw->view, accent, dim);
        break;
    case 2:
        draw_metric_bar(layer, &area, ha_view_fraction(&tw->view), accent, track);
        break;
    case 3: {
        draw_gauge_ring(layer, &area, ha_view_fraction(&tw->view), accent, track);
        if (tw->view_valid && tw->view.available) {
            char vbuf[80];
            snprintf(vbuf, sizeof(vbuf), "%s", tw->view.value);
            int aw = lv_area_get_width(&area);
            int ah = lv_area_get_height(&area);
            const lv_font_t *gf = (strlen(vbuf) > 5) ? &lv_font_montserrat_16
                                                      : &lv_font_montserrat_20;
            int glh = lv_font_get_line_height(gf);
            int cy = area.y1 + ah / 2;
            int val_y = tw->view.unit[0] ? cy - glh : cy - glh / 2;
            ha_draw_text(layer, area.x1, val_y, aw, glh, vbuf,
                         gf, tile_title_color(gb), LV_TEXT_ALIGN_CENTER);
            if (tw->view.unit[0]) {
                int ulh = lv_font_get_line_height(&lv_font_montserrat_12);
                ha_draw_text(layer, area.x1, val_y + glh - 1, aw, ulh,
                             tw->view.unit, &lv_font_montserrat_12, dim,
                             LV_TEXT_ALIGN_CENTER);
            }
        }
        break;
    }
    case 4:
        draw_binary_timeline(layer, &area, &tw->view, accent, track, dim);
        break;
    case 5:
        draw_energy_bars(layer, &area, &tw->view, accent, track, dim);
        break;
    case 6:
        draw_power_flow(layer, &area, tw, gb);
        break;
    default:
        break;
    }
}

static void ha_pf_tick_cb(lv_timer_t *t) {
    (void)t;
    for (int i = 0; i < s_tile_count; i++) {
        ha_tile_w_t *tw = &s_tiles[i];
        if (tw->viz && tw->viz_mode == 6 && lv_obj_is_visible(tw->viz)) {
            lv_obj_invalidate(tw->viz);
        }
    }
}

static void ha_pf_timer_ensure(void) {
    if (s_pf_timer) return;
    s_pf_timer = lv_timer_create(ha_pf_tick_cb, 450, NULL);
}

/* ── Action helpers shared by popup controls ───────────────────────────── */

static void tw_send_percent(ha_tile_w_t *tw, int pct) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    tw->pre_view = tw->view;
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", tw->cfg.entity_id);
    switch (tw->cfg.domain) {
    case HA_DOMAIN_LIGHT:
        snprintf(call.domain, sizeof(call.domain), "light");
        if (pct <= 0) {
            snprintf(call.service, sizeof(call.service), "turn_off");
            tw->view.on = false;
            snprintf(tw->view.value, sizeof(tw->view.value), "Off");
        } else {
            snprintf(call.service, sizeof(call.service), "turn_on");
            call.has_brightness = true;
            call.brightness = (pct * 255) / 100;
            if (call.brightness < 1) call.brightness = 1;
            tw->view.on = true;
            snprintf(tw->view.value, sizeof(tw->view.value), "On");
        }
        tw->view.percent = pct;
        tw->slider_pct = pct;
        snprintf(tw->view.secondary, sizeof(tw->view.secondary), "Brightness %d%%", pct);
        break;
    case HA_DOMAIN_FAN:
        snprintf(call.domain, sizeof(call.domain), "fan");
        if (pct <= 0) {
            snprintf(call.service, sizeof(call.service), "turn_off");
            tw->view.on = false;
            snprintf(tw->view.value, sizeof(tw->view.value), "Off");
        } else {
            snprintf(call.service, sizeof(call.service), "set_percentage");
            call.has_percentage = true;
            call.percentage = pct;
            tw->view.on = true;
            snprintf(tw->view.value, sizeof(tw->view.value), "On");
        }
        tw->view.percent = pct;
        tw->slider_pct = pct;
        snprintf(tw->view.secondary, sizeof(tw->view.secondary), "Speed %d%%", pct);
        break;
    case HA_DOMAIN_HUMIDIFIER:
        snprintf(call.domain, sizeof(call.domain), "humidifier");
        snprintf(call.service, sizeof(call.service), "set_humidity");
        call.has_humidity = true;
        call.humidity = pct;
        tw->view.percent = pct;
        tw->view.target = (float)pct;
        tw->slider_pct = pct;
        snprintf(tw->view.secondary, sizeof(tw->view.secondary), "Target %d%%", pct);
        break;
    case HA_DOMAIN_COVER:
        snprintf(call.domain, sizeof(call.domain), "cover");
        snprintf(call.service, sizeof(call.service), "set_cover_position");
        call.has_position = true;
        call.position = pct;
        tw->view.percent = pct;
        tw->view.on = pct > 0;
        snprintf(tw->view.secondary, sizeof(tw->view.secondary), "%d%% open", pct);
        break;
    case HA_DOMAIN_MEDIA_PLAYER:
        call_domain_for(tw->cfg.entity_id, HA_DOMAIN_MEDIA_PLAYER, call.domain, sizeof(call.domain));
        snprintf(call.service, sizeof(call.service), "volume_set");
        call.has_volume_level = true;
        call.volume_level = (float)pct / 100.0f;
        tw->view.volume = call.volume_level;
        tw->view.percent = pct;
        break;
    default:
        return;
    }
    queue_call(&call);
    ha_optimistic_apply(tw);
}

static void tw_send_number(ha_tile_w_t *tw, float val) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    if (tw->view.has_range) {
        if (val < tw->view.min_val) val = tw->view.min_val;
        if (val > tw->view.max_val) val = tw->view.max_val;
    }
    tw->pre_view = tw->view;
    tw->view.number = val;
    if (tw->view.has_range && tw->view.max_val > tw->view.min_val) {
        tw->view.percent = (int)lroundf((val - tw->view.min_val) * 100.0f /
                                        (tw->view.max_val - tw->view.min_val));
    }
    snprintf(tw->view.value, sizeof(tw->view.value), "%.5g", (double)val);
    queue_service_value(HA_DOMAIN_NUMBER, "set_value", tw->cfg.entity_id, val);
    ha_optimistic_apply(tw);
}

static void tw_send_select(ha_tile_w_t *tw, const char *opt) {
    if (!tw || !opt || tw->cfg.entity_id[0] == '\0') return;
    tw->pre_view = tw->view;
    snprintf(tw->view.state, sizeof(tw->view.state), "%s", opt);
    ha_humanize_state(opt, tw->view.value, sizeof(tw->view.value));
    queue_service_option(HA_DOMAIN_SELECT, "select_option", tw->cfg.entity_id, opt);
    ha_optimistic_apply(tw);
}

static void tw_send_lock(ha_tile_w_t *tw, bool want_locked) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    tw->pre_view = tw->view;
    tw->view.on = want_locked;
    snprintf(tw->view.value, sizeof(tw->view.value), "%s",
             want_locked ? "Locked" : "Unlocked");
    queue_service(HA_DOMAIN_LOCK, want_locked ? "lock" : "unlock", tw->cfg.entity_id);
    ha_optimistic_apply(tw);
}

static void tw_send_cover_pos(ha_tile_w_t *tw, int pos) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    if (pos < 0) pos = 0;
    if (pos > 100) pos = 100;
    tw->pre_view = tw->view;
    tw->view.percent = pos;
    tw->view.on = pos > 0;
    snprintf(tw->view.secondary, sizeof(tw->view.secondary), "%d%% open", pos);
    ha_service_call_t call;
    memset(&call, 0, sizeof(call));
    snprintf(call.domain, sizeof(call.domain), "cover");
    snprintf(call.service, sizeof(call.service), "set_cover_position");
    snprintf(call.entity_id, sizeof(call.entity_id), "%s", tw->cfg.entity_id);
    call.has_position = true;
    call.position = pos;
    queue_call(&call);
    ha_optimistic_apply(tw);
}

static void tw_send_cover_tilt(ha_tile_w_t *tw, int pos) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    if (pos < 0) pos = 0;
    if (pos > 100) pos = 100;
    tw->pre_view = tw->view;
    tw->view.tilt = (float)pos;
    queue_service_tilt(tw->cfg.entity_id, pos);
    ha_optimistic_apply(tw);
}

static void tw_send_volume(ha_tile_w_t *tw, int pct) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    tw->pre_view = tw->view;
    tw->view.volume = (float)pct / 100.0f;
    tw->view.percent = pct;
    tw->view.supports_volume = true;
    queue_service_volume(tw->cfg.entity_id, tw->view.volume);
    ha_optimistic_apply(tw);
}

static void tw_send_color_temp(ha_tile_w_t *tw, int kelvin) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    if (tw->view.min_color_temp > 0 && kelvin < (int)tw->view.min_color_temp)
        kelvin = (int)tw->view.min_color_temp;
    if (tw->view.max_color_temp > 0 && kelvin > (int)tw->view.max_color_temp)
        kelvin = (int)tw->view.max_color_temp;
    tw->pre_view = tw->view;
    tw->view.color_temp = (float)kelvin;
    tw->view.on = true;
    snprintf(tw->view.value, sizeof(tw->view.value), "On");
    queue_service_color_temp(tw->cfg.entity_id, kelvin);
    ha_optimistic_apply(tw);
}

static int tw_adjust_datetime_fields(ha_tile_w_t *tw, int delta_min) {
    ha_entity_view_t *v = &tw->view;
    if (v->has_date || v->has_time) {
        struct tm tmv;
        memset(&tmv, 0, sizeof(tmv));
        int y = v->has_date ? v->year : 2000;
        int mo = v->has_date ? v->month : 1;
        int d = v->has_date ? v->day : 1;
        int hh = v->has_time ? v->hour : 0;
        int mi = v->has_time ? v->minute : 0;
        int ss = v->has_time ? v->second : 0;
        tmv.tm_year = y - 1900;
        tmv.tm_mon = mo - 1;
        tmv.tm_mday = d;
        tmv.tm_hour = hh;
        tmv.tm_min = mi;
        tmv.tm_sec = ss;
        tmv.tm_isdst = -1;
        time_t t = mktime(&tmv);
        if (t != (time_t)-1) {
            t += (time_t)delta_min * 60;
            struct tm out;
            localtime_r(&t, &out);
            if (v->has_date) {
                v->year = out.tm_year + 1900;
                v->month = out.tm_mon + 1;
                v->day = out.tm_mday;
            }
            if (v->has_time) {
                v->hour = out.tm_hour;
                v->minute = out.tm_min;
                v->second = 0;
            }
        }
        char date_s[16] = {0}, time_s[16] = {0};
        if (v->has_date) {
            snprintf(date_s, sizeof(date_s), "%04d-%02d-%02d",
                     v->year, v->month, v->day);
        }
        if (v->has_time) {
            snprintf(time_s, sizeof(time_s), "%02d:%02d:00", v->hour, v->minute);
        }
        if (v->has_date && v->has_time) {
            snprintf(v->value, sizeof(v->value), "%04d-%02d-%02d %02d:%02d",
                     v->year, v->month, v->day, v->hour, v->minute);
        } else if (v->has_date) {
            snprintf(v->value, sizeof(v->value), "%s", date_s);
        } else if (v->has_time) {
            snprintf(v->value, sizeof(v->value), "%02d:%02d", v->hour, v->minute);
        }
        queue_service_datetime(HA_DOMAIN_DATETIME, tw->cfg.entity_id,
                               v->has_date ? date_s : NULL,
                               v->has_time ? time_s : NULL);
        ha_optimistic_apply(tw);
        return 1;
    }
    return 0;
}

static void tw_send_alarm(ha_tile_w_t *tw, const char *service) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    tw->pre_view = tw->view;
    tw->view.on = (strcmp(service, "alarm_arm_away") == 0 ||
                   strcmp(service, "alarm_arm_home") == 0);
    queue_service(HA_DOMAIN_ALARM, service, tw->cfg.entity_id);
    ha_optimistic_apply(tw);
}

static void tw_send_cover_cmd(ha_tile_w_t *tw, const char *service) {
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    tw->pre_view = tw->view;
    if (strcmp(service, "open_cover") == 0) {
        tw->view.on = true;
        snprintf(tw->view.value, sizeof(tw->view.value), "Opening");
    } else if (strcmp(service, "close_cover") == 0) {
        tw->view.on = false;
        snprintf(tw->view.value, sizeof(tw->view.value), "Closing");
    } else {
        snprintf(tw->view.value, sizeof(tw->view.value), "Stopped");
    }
    queue_service(HA_DOMAIN_COVER, service, tw->cfg.entity_id);
    ha_optimistic_apply(tw);
}

/* ── Popup shell ──────────────────────────────────────────────────────── */

static void popup_stop_bubble_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
}

static void popup_close_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    popup_close();
}

static void popup_schedule_refresh(int tile_idx);

static void popup_close(void) {
    s_popup_tile = -1;
    if (s_popup) {
        lv_obj_t *p = s_popup;
        s_popup = NULL;
        lv_obj_add_flag(p, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(p);
    }
    if (s_popup_modal) {
        s_popup_modal = false;
        nav_arbiter_notify_modal_close(esp_timer_get_time() / 1000);
    }
}

static lv_obj_t *popup_open_shell(const char *title, const char *symbol,
                                  uint32_t accent, lv_obj_t **body_out) {
    if (s_popup) popup_close();
    if (!current_theme) return NULL;
    int gb = app_config_get()->color_brightness;
    int ps = popup_panel_size();
    /* Parent on the active screen (sibling of the dashboard root) rather than
     * lv_layer_top(): this keeps the modal above every page object and also
     * makes it visible to the web screenshot path, which snapshots the active
     * screen tree. */
    lv_obj_t *layer = lv_scr_act();
    if (!layer) return NULL;

    s_popup = lv_obj_create(layer);
    lv_obj_remove_style_all(s_popup);
    lv_obj_set_size(s_popup, screen_size(), screen_size());
    lv_obj_set_pos(s_popup, 0, 0);
    lv_obj_set_style_bg_color(s_popup, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_popup, 150, 0);
    lv_obj_add_flag(s_popup, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_popup, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_popup, popup_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *panel = lv_obj_create(s_popup);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, ps, ps);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(popup_surface_bg()), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 24, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(accent), 0);
    lv_obj_set_style_border_opa(panel, 80, 0);
    lv_obj_set_style_pad_all(panel, 20, 0);
    lv_obj_set_style_pad_row(panel, 12, 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(panel, popup_stop_bubble_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *head = lv_obj_create(panel);
    lv_obj_remove_style_all(head);
    lv_obj_set_size(head, LV_PCT(100), 52);
    lv_obj_clear_flag(head, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(head, 12, 0);

    make_chip(head, symbol ? symbol : HA_ICON_SENSOR, accent, 42, NULL);
    lv_obj_t *tl = make_label(head, title ? title : "", &lv_font_montserrat_24,
                              tile_title_color(gb));
    lv_obj_set_width(tl, 10);
    lv_obj_set_flex_grow(tl, 1);
    lv_obj_set_height(tl, lv_font_get_line_height(&lv_font_montserrat_24));
    lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);

    lv_obj_t *close = lv_button_create(head);
    lv_obj_set_size(close, 44, 44);
    lv_obj_set_style_radius(close, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(close, 0, 0);
    lv_obj_set_style_pad_all(close, 0, 0);
    lv_obj_set_style_bg_color(close, lv_color_hex(ha_surface_bg()), 0);
    lv_obj_set_style_bg_opa(close, 90, 0);
    lv_obj_set_style_border_width(close, 1, 0);
    lv_obj_set_style_border_color(close, lv_color_white(), 0);
    lv_obj_set_style_border_opa(close, 38, 0);
    lv_obj_clear_flag(close, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(close, popup_close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = make_label(close, LV_SYMBOL_CLOSE, &lv_font_montserrat_18,
                              tile_title_color(gb));
    lv_obj_center(cl);

    lv_obj_t *body = lv_obj_create(panel);
    lv_obj_remove_style_all(body);
    lv_obj_set_width(body, LV_PCT(100));
    lv_obj_set_height(body, 0);
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_style_pad_all(body, 0, 0);
    lv_obj_set_style_pad_row(body, 10, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(body, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(body, popup_stop_bubble_cb, LV_EVENT_CLICKED, NULL);

    if (!s_popup_modal) {
        s_popup_modal = true;
        nav_arbiter_notify_modal_open();
    }
    if (body_out) *body_out = body;
    /* Resolve the layer-top geometry before invalidating: until the layout
     * pass runs its coords are 0x0, so a plain invalidate marks nothing and
     * the modal would stay invisible. */
    lv_obj_update_layout(s_popup);
    lv_obj_move_foreground(s_popup);
    lv_obj_invalidate(s_popup);
    lv_obj_invalidate(layer);
    {
        lv_display_t *disp = lv_display_get_default();
        if (disp) {
            lv_timer_t *rt = lv_display_get_refr_timer(disp);
            if (rt) lv_timer_resume(rt);
        }
    }
    return body;
}

/* Small popup widget factories. */

static lv_obj_t *popup_label(lv_obj_t *parent, const char *text,
                             const lv_font_t *font, uint32_t color) {
    lv_obj_t *l = make_label(parent, text ? text : "", font, color);
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    return l;
}

static lv_obj_t *popup_button(lv_obj_t *parent, const char *text,
                              uint32_t accent, lv_event_cb_t cb, void *user_data,
                              bool filled) {
    int gb = app_config_get()->color_brightness;
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_height(b, 46);
    lv_obj_set_width(b, LV_PCT(100));
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(accent), 0);
    lv_obj_set_style_border_opa(b, filled ? 255 : 110, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(filled ? accent : ha_surface_bg()), 0);
    lv_obj_set_style_bg_opa(b, filled ? LV_OPA_COVER : 110, 0);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user_data);
    lv_obj_t *l = make_label(b, text, &lv_font_montserrat_16,
                             filled ? ink_for_accent(accent) : tile_title_color(gb));
    lv_obj_center(l);
    return b;
}

static lv_obj_t *popup_btn_row(lv_obj_t *parent) {
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);
    return row;
}

static lv_obj_t *popup_slider(lv_obj_t *parent, int min, int max, int value,
                              uint32_t accent) {
    lv_obj_t *s = lv_slider_create(parent);
    lv_obj_set_width(s, LV_PCT(100));
    lv_obj_set_height(s, 28);
    lv_slider_set_range(s, min, max);
    lv_slider_set_value(s, value, LV_ANIM_OFF);
    lv_obj_set_style_radius(s, 10, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, lv_color_hex(ha_track_bg()), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s, 10, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, lv_color_hex(accent), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s, 3, LV_PART_KNOB);
    lv_obj_set_style_width(s, 6, LV_PART_KNOB);
    lv_obj_set_style_height(s, 26, LV_PART_KNOB);
    lv_obj_set_style_bg_color(s, lv_color_hex(popup_surface_bg()), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_border_width(s, 0, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(s, 0, LV_PART_KNOB);
    lv_obj_clear_flag(s, LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLLABLE);
    return s;
}

static lv_obj_t *popup_graph(lv_obj_t *parent, int height, lv_event_cb_t draw_cb,
                             ha_tile_w_t *tw) {
    lv_obj_t *g = lv_obj_create(parent);
    lv_obj_remove_style_all(g);
    lv_obj_set_width(g, LV_PCT(100));
    lv_obj_set_height(g, height);
    lv_obj_clear_flag(g, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(g, draw_cb, LV_EVENT_DRAW_MAIN_END, tw);
    return g;
}

static void popup_graph_draw_cb(lv_event_t *e) {
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_obj_t *obj = lv_event_get_current_target(e);
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!layer || !obj || !tw) return;
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    int gb = app_config_get()->color_brightness;
    uint32_t accent = tw->cached_accent;
    bool rnight = current_theme && theme_is_red_night(current_theme);
    uint32_t track = ha_track_bg();
    (void)rnight;
    if (tw->cfg.domain == HA_DOMAIN_BINARY_SENSOR) {
        draw_binary_timeline(layer, &area, &tw->view, accent, track,
                             tile_sub_color(gb));
    } else if (tw->cfg.domain == HA_DOMAIN_ENERGY) {
        draw_energy_bars(layer, &area, &tw->view, accent, track,
                         tile_sub_color(gb));
    } else if (tw->cfg.domain == HA_DOMAIN_POWER_FLOW) {
        draw_power_flow(layer, &area, tw, gb);
    } else {
        draw_history_graph(layer, &area, &tw->view, accent, tile_sub_color(gb));
    }
}

/* Forward declarations for popup controls defined below. */
static void popup_climate_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_cover_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_media_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_number_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_select_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_datetime_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_weather_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_calendar_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_sensor_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_folder_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent);
static void popup_status_build(lv_obj_t *body, uint32_t accent);


/* ── Popup control callbacks ─────────────────────────────────────────── */

static void ha_status_popup_show(void);
static void popup_toggle_refresh_cb(lv_event_t *e);
static void popup_mode_cb(lv_event_t *e);
static void popup_folder_row_cb(lv_event_t *e);

static void popup_async_refresh_cb(void *p) {
    int idx = (int)(intptr_t)p;
    if (idx >= 0) {
        if (s_popup && s_popup_tile == idx && idx < s_tile_count) {
            tile_popup_show(idx);
        }
    } else if (idx == -1) {
        if (s_popup && s_popup_tile < 0) ha_status_popup_show();
    }
}

static void popup_schedule_refresh(int tile_idx) {
    if (tile_idx >= 0 && (s_popup_tile != tile_idx || !s_popup)) return;
    if (tile_idx < 0 && (s_popup_tile >= 0 || !s_popup)) return;
    lv_async_call(popup_async_refresh_cb, (void *)(intptr_t)tile_idx);
}

static void popup_toggle_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    if (!tile_do_primary(tw)) return;
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_alarm_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    const char *svc = (const char *)lv_obj_get_user_data(btn);
    if (!tw || !svc) return;
    lv_event_stop_bubbling(e);
    tw_send_alarm(tw, svc);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_lock_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    bool want = lv_obj_get_user_data(btn) != NULL;
    if (!tw) return;
    lv_event_stop_bubbling(e);
    tw_send_lock(tw, want);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_cover_cmd_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    const char *svc = (const char *)lv_obj_get_user_data(btn);
    if (!tw || !svc) return;
    lv_event_stop_bubbling(e);
    tw_send_cover_cmd(tw, svc);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_media_play_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    tile_do_primary(tw);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_media_prev_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    queue_service(HA_DOMAIN_MEDIA_PLAYER, "media_previous_track", tw->cfg.entity_id);
}

static void popup_media_next_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    queue_service(HA_DOMAIN_MEDIA_PLAYER, "media_next_track", tw->cfg.entity_id);
}

static void popup_media_source_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (!tw || idx < 0 || idx >= tw->view.media_source_count) return;
    lv_event_stop_bubbling(e);
    tw->pre_view = tw->view;
    snprintf(tw->view.media_source, sizeof(tw->view.media_source), "%s",
             tw->view.media_sources[idx]);
    queue_service_source(HA_DOMAIN_MEDIA_PLAYER, "select_source", tw->cfg.entity_id,
                         tw->view.media_sources[idx]);
    ha_optimistic_apply(tw);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_select_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (!tw || idx < 0 || idx >= tw->view.option_count) return;
    lv_event_stop_bubbling(e);
    tw_send_select(tw, tw->view.options[idx]);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_number_step_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    int dir = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    lv_event_stop_bubbling(e);
    float step = tw->view.step > 0 ? tw->view.step : 1.0f;
    tw_send_number(tw, tw->view.number + step * (float)dir);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_datetime_step_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    int mins = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (!tw || tw->cfg.entity_id[0] == '\0') return;
    lv_event_stop_bubbling(e);
    if (tw_adjust_datetime_fields(tw, mins)) {
        popup_schedule_refresh(tile_index_of(tw));
    }
}

static void popup_slider_value_cb(lv_event_t *e) {
    lv_obj_t *slider = lv_event_get_current_target(e);
    lv_obj_t *lbl = (lv_obj_t *)lv_obj_get_user_data(slider);
    if (!lbl) return;
    int val = lv_slider_get_value(slider);
    char buf[48];
    /* The label's current format tells us what unit it wants. */
    const char *prefix = lv_label_get_text(lbl);
    if (prefix && strstr(prefix, " K")) {
        snprintf(buf, sizeof(buf), "Color temp %d K", val);
    } else if (prefix && strstr(prefix, "open")) {
        snprintf(buf, sizeof(buf), "Position %d%%", val);
    } else if (prefix && strstr(prefix, "Tilt")) {
        snprintf(buf, sizeof(buf), "Tilt %d%%", val);
    } else if (prefix && strstr(prefix, "Volume")) {
        snprintf(buf, sizeof(buf), "Volume %d%%", val);
    } else if (prefix && strstr(prefix, "Speed")) {
        snprintf(buf, sizeof(buf), "Speed %d%%", val);
    } else if (prefix && strstr(prefix, "Humidity")) {
        snprintf(buf, sizeof(buf), "Humidity %d%%", val);
    } else if (prefix && strstr(prefix, "Value")) {
        snprintf(buf, sizeof(buf), "Value %d", val);
    } else {
        snprintf(buf, sizeof(buf), "Brightness %d%%", val);
    }
    lv_label_set_text(lbl, buf);
}

static void popup_slider_light_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_current_target(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    tw_send_percent(tw, lv_slider_get_value(slider));
}

static void popup_slider_fan_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_current_target(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    tw_send_percent(tw, lv_slider_get_value(slider));
}

static void popup_slider_volume_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_current_target(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    tw_send_volume(tw, lv_slider_get_value(slider));
}

static void popup_slider_cover_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_current_target(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    tw_send_cover_pos(tw, lv_slider_get_value(slider));
}

static void popup_slider_tilt_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_current_target(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    tw_send_cover_tilt(tw, lv_slider_get_value(slider));
}

static void popup_slider_color_temp_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_current_target(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    tw_send_color_temp(tw, lv_slider_get_value(slider));
}

/* Number slider works in integer steps between min and max. */
static void popup_slider_number_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_current_target(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    float val = (float)lv_slider_get_value(slider);
    tw_send_number(tw, val);
}

/* Status-card timer actions. */
static void popup_timer_cb(lv_event_t *e) {
    lv_obj_t *btn = lv_event_get_current_target(e);
    const char *spec = (const char *)lv_obj_get_user_data(btn);
    if (!spec || !*spec) return;
    lv_event_stop_bubbling(e);
    /* spec: "<op>|<entity_id>" where op is pause/resume/add1/cancel. */
    const char *bar = strchr(spec, '|');
    if (!bar) return;
    char op[16] = {0};
    size_t ol = (size_t)(bar - spec);
    if (ol >= sizeof(op)) ol = sizeof(op) - 1;
    memcpy(op, spec, ol);
    const char *entity = bar + 1;
    if (strcmp(op, "pause") == 0) queue_timer_op(entity, "pause", NULL);
    else if (strcmp(op, "resume") == 0) queue_timer_op(entity, "start", NULL);
    else if (strcmp(op, "add1") == 0) queue_timer_op(entity, "change", "+00:01:00");
    else if (strcmp(op, "cancel") == 0) queue_timer_op(entity, "cancel", NULL);
    popup_schedule_refresh(-1);
}

/* One compact callback allocation for timer specs would leak; instead use
 * fixed static strings per slot below. */

/* ── Popup content builders ──────────────────────────────────────────── */

static void popup_dim_value(lv_obj_t *body, const ha_tile_w_t *tw, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    char buf[96];
    if (!tw || !tw->view_valid || !tw->view.available) {
        popup_label(body, "Unavailable", &lv_font_montserrat_24, tile_sub_color(gb));
        return;
    }
    if (tw->view.unit[0]) snprintf(buf, sizeof(buf), "%s %s", tw->view.value, tw->view.unit);
    else snprintf(buf, sizeof(buf), "%s", tw->view.value);
    lv_obj_t *v = popup_label(body, buf, &lv_font_montserrat_36, accent);
    lv_obj_set_style_text_color(v, lv_color_hex(tile_title_color(gb)), 0);
    if (tw->view.secondary[0]) {
        popup_label(body, tw->view.secondary, &lv_font_montserrat_16,
                    tile_sub_color(gb));
    }
}

static lv_obj_t *popup_add_slider_row(lv_obj_t *body, ha_tile_w_t *tw,
                                      const char *label, int min, int max,
                                      int value, uint32_t accent,
                                      lv_event_cb_t release_cb) {
    int gb = app_config_get()->color_brightness;
    lv_obj_t *l = popup_label(body, label, &lv_font_montserrat_16,
                              tile_sub_color(gb));
    lv_obj_t *s = popup_slider(body, min, max, value, accent);
    lv_obj_set_user_data(s, l);
    lv_obj_add_event_cb(s, popup_slider_value_cb, LV_EVENT_VALUE_CHANGED, tw);
    lv_obj_add_event_cb(s, release_cb, LV_EVENT_RELEASED, tw);
    lv_obj_add_event_cb(s, release_cb, LV_EVENT_PRESS_LOST, tw);
    return s;
}

static void popup_light_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    if (tw->view.supports_brightness) {
        char lbl[48];
        int pct = tw->view.on ? tw->view.percent : 0;
        snprintf(lbl, sizeof(lbl), "Brightness %d%%", pct);
        popup_add_slider_row(body, tw, lbl, 0, 100, pct, accent,
                             popup_slider_light_cb);
    }
    if (tw->view.supports_color_temp) {
        int mn = (int)tw->view.min_color_temp;
        int mx = (int)tw->view.max_color_temp;
        if (mx <= mn + 100) mx = mn + 100;
        int cur = (int)tw->view.color_temp;
        if (cur < mn) cur = mn;
        if (cur > mx) cur = mx;
        char lbl[48];
        snprintf(lbl, sizeof(lbl), "Color temp %d K", cur);
        popup_add_slider_row(body, tw, lbl, mn, mx, cur, accent,
                             popup_slider_color_temp_cb);
    }
    popup_button(body, tw->view.on ? "Turn off" : "Turn on", accent,
                 popup_toggle_cb, tw, false);
}

static void popup_climate_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    if (tw->view.supports_temperature) {
        lv_obj_t *row = popup_btn_row(body);
        lv_obj_t *minus = popup_button(row, "− 0.5", accent, NULL, NULL, false);
        lv_obj_set_width(minus, 120);
        lv_obj_add_event_cb(minus, temp_down_cb, LV_EVENT_CLICKED, tw);
        lv_obj_t *lbl = make_label(row, "", &lv_font_montserrat_24,
                                   tile_title_color(gb));
        char tbuf[24];
        snprintf(tbuf, sizeof(tbuf), "%.1f°", (double)tw->view.target);
        lv_label_set_text(lbl, tbuf);
        lv_obj_set_flex_grow(lbl, 1);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_t *plus = popup_button(row, "+ 0.5", accent, NULL, NULL, false);
        lv_obj_set_width(plus, 120);
        lv_obj_add_event_cb(plus, temp_up_cb, LV_EVENT_CLICKED, tw);
        lv_obj_add_event_cb(minus, popup_toggle_refresh_cb, LV_EVENT_CLICKED, tw);
        lv_obj_add_event_cb(plus, popup_toggle_refresh_cb, LV_EVENT_CLICKED, tw);
    }
    if (tw->view.mode_count > 0) {
        lv_obj_t *mrow = lv_obj_create(body);
        lv_obj_remove_style_all(mrow);
        lv_obj_set_size(mrow, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_clear_flag(mrow, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_flex_flow(mrow, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_style_pad_column(mrow, 8, 0);
        lv_obj_set_style_pad_row(mrow, 8, 0);
        for (int i = 0; i < tw->view.mode_count; i++) {
            char human[32];
            ha_humanize_state(tw->view.modes[i], human, sizeof(human));
            bool active = strcasecmp(tw->view.state, tw->view.modes[i]) == 0;
            lv_obj_t *b = lv_button_create(mrow);
            lv_obj_set_height(b, 40);
            lv_obj_set_style_radius(b, 12, 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_set_style_pad_hor(b, 14, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(active ? accent : ha_surface_bg()), 0);
            lv_obj_set_style_bg_opa(b, active ? LV_OPA_COVER : 120, 0);
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_set_style_border_color(b, lv_color_hex(accent), 0);
            lv_obj_set_style_border_opa(b, active ? 255 : 90, 0);
            lv_obj_clear_flag(b, LV_OBJ_FLAG_GESTURE_BUBBLE);
            lv_obj_t *bl = make_label(b, human, &lv_font_montserrat_14,
                                      active ? ink_for_accent(accent) : tile_title_color(gb));
            lv_obj_center(bl);
            lv_obj_set_user_data(b, (void *)(intptr_t)i);
            lv_obj_add_event_cb(b, popup_mode_cb, LV_EVENT_CLICKED, tw);
        }
    }
    popup_button(body, tw->view.on ? "Turn off" : "Turn on", accent,
                 popup_toggle_cb, tw, false);
}

static void popup_mode_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (!tw || idx < 0 || idx >= tw->view.mode_count) return;
    lv_event_stop_bubbling(e);
    tw->pre_view = tw->view;
    snprintf(tw->view.state, sizeof(tw->view.state), "%s", tw->view.modes[idx]);
    ha_humanize_state(tw->view.modes[idx], tw->view.value, sizeof(tw->view.value));
    queue_service_option(tw->cfg.domain, "set_hvac_mode", tw->cfg.entity_id,
                         tw->view.modes[idx]);
    ha_optimistic_apply(tw);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_toggle_refresh_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!tw) return;
    lv_event_stop_bubbling(e);
    popup_schedule_refresh(tile_index_of(tw));
}

static void popup_cover_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    if (tw->view.supports_position) {
        char lbl[48];
        snprintf(lbl, sizeof(lbl), "Position %d%%", tw->view.percent);
        popup_add_slider_row(body, tw, lbl, 0, 100, tw->view.percent, accent,
                             popup_slider_cover_cb);
    }
    if (tw->view.supports_tilt) {
        char lbl[48];
        snprintf(lbl, sizeof(lbl), "Tilt %d%%", (int)tw->view.tilt);
        popup_add_slider_row(body, tw, lbl, 0, 100, (int)tw->view.tilt, accent,
                             popup_slider_tilt_cb);
    }
    lv_obj_t *row = popup_btn_row(body);
    lv_obj_t *ob = popup_button(row, "Open", accent, popup_cover_cmd_cb, tw, false);
    lv_obj_set_user_data(ob, (void *)"open_cover");
    lv_obj_t *sb = popup_button(row, "Stop", accent, popup_cover_cmd_cb, tw, false);
    lv_obj_set_user_data(sb, (void *)"stop_cover");
    lv_obj_t *cb = popup_button(row, "Close", accent, popup_cover_cmd_cb, tw, false);
    lv_obj_set_user_data(cb, (void *)"close_cover");
    lv_obj_set_flex_grow(ob, 1);
    lv_obj_set_flex_grow(sb, 1);
    lv_obj_set_flex_grow(cb, 1);
}

static void popup_media_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    if (!tw->view_valid || !tw->view.available) {
        popup_label(body, "Unavailable", &lv_font_montserrat_24, tile_sub_color(gb));
        return;
    }
    if (tw->has_pixels && tw->img) {
        lv_obj_t *art = lv_image_create(body);
        lv_obj_set_size(art, 180, 180);
        lv_obj_set_style_radius(art, 18, 0);
        lv_obj_set_style_clip_corner(art, true, 0);
        lv_image_set_src(art, &tw->dsc);
        lv_image_set_inner_align(art, LV_IMAGE_ALIGN_COVER);
        lv_obj_clear_flag(art, LV_OBJ_FLAG_CLICKABLE);
    }
    popup_label(body, tw->view.secondary[0] ? tw->view.secondary : "Media",
                &lv_font_montserrat_24, tile_title_color(gb));
    if (tw->view.media_artist[0]) {
        popup_label(body, tw->view.media_artist, &lv_font_montserrat_16,
                    tile_sub_color(gb));
    }
    lv_obj_t *row = popup_btn_row(body);
    lv_obj_t *prev = popup_button(row, LV_SYMBOL_PREV, accent, popup_media_prev_cb, tw, false);
    lv_obj_t *play = popup_button(row, tw->view.on ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY,
                                  accent, popup_media_play_cb, tw, true);
    lv_obj_t *next = popup_button(row, LV_SYMBOL_NEXT, accent, popup_media_next_cb, tw, false);
    lv_obj_set_flex_grow(prev, 1);
    lv_obj_set_flex_grow(play, 1);
    lv_obj_set_flex_grow(next, 1);

    if (tw->view.supports_volume) {
        char lbl[48];
        int pct = (int)lroundf(tw->view.volume * 100.0f);
        snprintf(lbl, sizeof(lbl), "Volume %d%%", pct);
        popup_add_slider_row(body, tw, lbl, 0, 100, pct, accent,
                             popup_slider_volume_cb);
    }
    if (tw->view.media_source_count > 0) {
        popup_label(body, "Source", &lv_font_montserrat_14, tile_sub_color(gb));
        lv_obj_t *srow = lv_obj_create(body);
        lv_obj_remove_style_all(srow);
        lv_obj_set_size(srow, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_clear_flag(srow, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_flex_flow(srow, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_style_pad_column(srow, 8, 0);
        lv_obj_set_style_pad_row(srow, 8, 0);
        for (int i = 0; i < tw->view.media_source_count; i++) {
            const char *src = tw->view.media_sources[i];
            bool active = (strcmp(src, tw->view.media_source) == 0);
            lv_obj_t *b = lv_button_create(srow);
            lv_obj_set_height(b, 40);
            lv_obj_set_style_radius(b, 12, 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_set_style_pad_hor(b, 14, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(active ? accent : ha_surface_bg()), 0);
            lv_obj_set_style_bg_opa(b, active ? LV_OPA_COVER : 120, 0);
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_set_style_border_color(b, lv_color_hex(accent), 0);
            lv_obj_set_style_border_opa(b, active ? 255 : 90, 0);
            lv_obj_clear_flag(b, LV_OBJ_FLAG_GESTURE_BUBBLE);
            lv_obj_t *bl = make_label(b, src, &lv_font_montserrat_14,
                                      active ? ink_for_accent(accent) : tile_title_color(gb));
            lv_obj_center(bl);
            lv_obj_set_user_data(b, (void *)(intptr_t)i);
            lv_obj_add_event_cb(b, popup_media_source_cb, LV_EVENT_CLICKED, tw);
        }
    }
}

static void popup_number_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    float mn = tw->view.has_range ? tw->view.min_val : 0.0f;
    float mx = tw->view.has_range ? tw->view.max_val : 100.0f;
    if (mx <= mn) mx = mn + 1.0f;
    int imn = (int)lroundf(mn), imx = (int)lroundf(mx);
    if (imx <= imn) imx = imn + 1;
    int ival = (int)lroundf(tw->view.number);
    if (ival < imn) ival = imn;
    if (ival > imx) ival = imx;
    char lbl[48];
    snprintf(lbl, sizeof(lbl), "Value %d", ival);
    popup_add_slider_row(body, tw, lbl, imn, imx, ival, accent,
                         popup_slider_number_cb);
    lv_obj_t *row = popup_btn_row(body);
    lv_obj_t *minus = popup_button(row, LV_SYMBOL_MINUS, accent,
                                   popup_number_step_cb, tw, false);
    lv_obj_t *plus = popup_button(row, LV_SYMBOL_PLUS, accent,
                                  popup_number_step_cb, tw, false);
    lv_obj_set_user_data(minus, (void *)(intptr_t)-1);
    lv_obj_set_user_data(plus, (void *)(intptr_t)1);
    lv_obj_set_flex_grow(minus, 1);
    lv_obj_set_flex_grow(plus, 1);
}

static void popup_select_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    popup_label(body, "Choose option", &lv_font_montserrat_14, tile_sub_color(gb));
    if (tw->view.option_count == 0) {
        popup_label(body, "No options reported", &lv_font_montserrat_16,
                    tile_sub_color(gb));
        return;
    }
    for (int i = 0; i < tw->view.option_count; i++) {
        const char *opt = tw->view.options[i];
        bool active = (strcasecmp(tw->view.state, opt) == 0) ||
                      (strcasecmp(tw->view.value, opt) == 0);
        lv_obj_t *b = popup_button(body, opt, accent, popup_select_cb, tw, active);
        lv_obj_set_user_data(b, (void *)(intptr_t)i);
    }
}

static void popup_datetime_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    lv_obj_t *row = popup_btn_row(body);
    struct { const char *label; int mins; } acts[4];
    int n = 0;
    if (tw->view.has_date) {
        acts[n].label = "-1 day";  acts[n].mins = -1440; n++;
        acts[n].label = "+1 day";  acts[n].mins = 1440;  n++;
    }
    if (tw->view.has_time) {
        acts[n].label = "-1 hour"; acts[n].mins = -60; n++;
        acts[n].label = "+1 hour"; acts[n].mins = 60;  n++;
    }
    for (int i = 0; i < n; i++) {
        lv_obj_t *b = popup_button(row, acts[i].label, accent,
                                   popup_datetime_step_cb, tw, false);
        lv_obj_set_user_data(b, (void *)(intptr_t)acts[i].mins);
        lv_obj_set_flex_grow(b, 1);
    }
    (void)gb;
}

static void popup_weather_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    char buf[64];
    if (tw->view.has_humidity) {
        snprintf(buf, sizeof(buf), "Humidity  %d%%", (int)lroundf(tw->view.humidity));
        popup_label(body, buf, &lv_font_montserrat_16, tile_title_color(gb));
    }
    if (tw->view.has_wind) {
        snprintf(buf, sizeof(buf), "Wind  %.1f", (double)tw->view.wind_speed);
        popup_label(body, buf, &lv_font_montserrat_16, tile_title_color(gb));
    }
    if (tw->view.has_pressure) {
        snprintf(buf, sizeof(buf), "Pressure  %.0f", (double)tw->view.pressure);
        popup_label(body, buf, &lv_font_montserrat_16, tile_title_color(gb));
    }
    if (tw->view.history_valid) {
        popup_graph(body, 160, popup_graph_draw_cb, tw);
    }
}

static void popup_calendar_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    if (!tw->view_valid || !tw->view.available) {
        popup_label(body, "Unavailable", &lv_font_montserrat_24, tile_sub_color(gb));
        return;
    }
    popup_label(body, "Upcoming events", &lv_font_montserrat_14, tile_sub_color(gb));
    if (tw->view.calendar_count == 0) {
        popup_label(body, "No upcoming events in the next 7 days",
                    &lv_font_montserrat_16, tile_title_color(gb));
        return;
    }
    for (int i = 0; i < tw->view.calendar_count; i++) {
        lv_obj_t *row = lv_obj_create(body);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 12, 0);
        lv_obj_t *when = make_label(row, tw->view.calendar_when[i],
                                    &lv_font_montserrat_14, accent);
        lv_obj_set_width(when, 78);
        lv_obj_t *title = make_label(row, tw->view.calendar_titles[i],
                                     &lv_font_montserrat_16, tile_title_color(gb));
        lv_obj_set_width(title, 10);
        lv_obj_set_flex_grow(title, 1);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    }
}

static void popup_sensor_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    if (tw->cfg.domain == HA_DOMAIN_BINARY_SENSOR) {
        popup_label(body, tw->view.history_valid ? "Activity (24h)" : "Activity",
                    &lv_font_montserrat_14, tile_sub_color(gb));
    } else if (tw->cfg.domain == HA_DOMAIN_ENERGY) {
        popup_label(body, "Recent usage", &lv_font_montserrat_14, tile_sub_color(gb));
    } else {
        popup_label(body, "History (24h)", &lv_font_montserrat_14, tile_sub_color(gb));
    }
    popup_graph(body, 220, popup_graph_draw_cb, tw);
    if (tw->view.history_valid && tw->view.history_count >= 2 &&
        tw->cfg.domain != HA_DOMAIN_BINARY_SENSOR) {
        float mn = history_min(&tw->view, tw->view.number);
        float mx = history_max(&tw->view, tw->view.number);
        char buf[80];
        snprintf(buf, sizeof(buf), "Low %.5g   High %.5g %s",
                 (double)mn, (double)mx, tw->view.unit);
        popup_label(body, buf, &lv_font_montserrat_14, tile_sub_color(gb));
    }
    if (tw->cfg.domain == HA_DOMAIN_POWER_FLOW) {
        char buf[96];
        const char *names[4] = { "Solar", "Grid", "Battery", "Home" };
        float vals[4] = { tw->view.number,
                          tw->view.aux_valid[0] ? tw->view.aux_values[0] : 0.0f,
                          tw->view.aux_valid[1] ? tw->view.aux_values[1] : 0.0f,
                          tw->view.aux_valid[2] ? tw->view.aux_values[2] :
                              (tw->view.number + (tw->view.aux_valid[0] ? tw->view.aux_values[0] : 0.0f) +
                               (tw->view.aux_valid[1] ? tw->view.aux_values[1] : 0.0f)) };
        bool have[4] = { true, tw->view.aux_valid[0], tw->view.aux_valid[1],
                         tw->view.aux_valid[2] || tw->view.aux_valid[0] || tw->view.aux_valid[1] };
        for (int i = 0; i < 4; i++) {
            if (!have[i]) continue;
            snprintf(buf, sizeof(buf), "%s  %.1f W", names[i], (double)vals[i]);
            popup_label(body, buf, &lv_font_montserrat_16, tile_title_color(gb));
        }
    }
}

static void popup_lock_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_dim_value(body, tw, accent);
    if (!tw->view_valid || !tw->view.available) return;
    /* Extra-guard on the lock/unlock buttons: two distinct buttons make the
     * action deliberate rather than a single ambiguous tap. */
    lv_obj_t *row = popup_btn_row(body);
    lv_obj_t *lb = popup_button(row, "Lock", accent, popup_lock_cb, tw,
                                tw->view.on);
    lv_obj_set_user_data(lb, (void *)(intptr_t)1);
    lv_obj_t *ub = popup_button(row, "Unlock", accent, popup_lock_cb, tw,
                                !tw->view.on);
    lv_obj_set_user_data(ub, NULL);
    lv_obj_set_flex_grow(lb, 1);
    lv_obj_set_flex_grow(ub, 1);
    (void)gb;
}

static void popup_folder_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    popup_label(body, "Grouped tiles", &lv_font_montserrat_14, tile_sub_color(gb));
    int found = 0;
    for (int a = 0; a < 3; a++) {
        const char *ent = tw->cfg.aux[a];
        if (!ent[0]) continue;
        ha_tile_w_t *member = NULL;
        for (int i = 0; i < s_tile_count; i++) {
            if (strcmp(s_tiles[i].cfg.entity_id, ent) == 0 &&
                s_tiles[i].cfg.domain != HA_DOMAIN_FOLDER) {
                member = &s_tiles[i];
                break;
            }
        }
        if (!member) continue;
        found++;
        lv_obj_t *row = lv_button_create(body);
        lv_obj_set_size(row, LV_PCT(100), 56);
        lv_obj_set_style_radius(row, 14, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(ha_surface_bg()), 0);
        lv_obj_set_style_bg_opa(row, 130, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(accent), 0);
        lv_obj_set_style_border_opa(row, 70, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_t *ic = make_label(row, symbol_for_icon(member->cfg.icon, member->cfg.domain),
                                  &lv_font_material_ha_24, accent);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 14, 0);
        lv_obj_t *lbl = make_label(row, member->cfg.label, &lv_font_montserrat_16,
                                   tile_title_color(gb));
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 52, -8);
        lv_obj_t *vl = make_label(row, member->view.value, &lv_font_montserrat_14,
                                  tile_sub_color(gb));
        lv_obj_align(vl, LV_ALIGN_LEFT_MID, 52, 12);
        lv_obj_set_user_data(row, member);
        lv_obj_add_event_cb(row, popup_folder_row_cb, LV_EVENT_CLICKED, tw);
    }
    if (!found) {
        popup_label(body, "None of the folder's entities are on this dashboard yet. "
                    "Add them as tiles and list their entity IDs in the folder.",
                    &lv_font_montserrat_16, tile_sub_color(gb));
    }
}

static void popup_folder_row_cb(lv_event_t *e) {
    lv_obj_t *row = lv_event_get_current_target(e);
    ha_tile_w_t *member = (ha_tile_w_t *)lv_obj_get_user_data(row);
    ha_tile_w_t *folder = (ha_tile_w_t *)lv_event_get_user_data(e);
    if (!member || !folder) return;
    lv_event_stop_bubbling(e);
    (void)tile_do_primary(member);
    popup_schedule_refresh(tile_index_of(folder));
}

static void popup_camera_build(ha_tile_w_t *tw, lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    if (!tw->view_valid || !tw->view.available) {
        popup_label(body, "Unavailable", &lv_font_montserrat_24, tile_sub_color(gb));
        return;
    }
    if (tw->has_pixels && tw->img) {
        lv_obj_t *img = lv_image_create(body);
        lv_obj_set_width(img, LV_PCT(100));
        lv_obj_set_height(img, 0);
        lv_obj_set_flex_grow(img, 1);
        lv_image_set_src(img, &tw->dsc);
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_COVER);
        lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_radius(img, 16, 0);
        lv_obj_set_style_clip_corner(img, true, 0);
    } else {
        popup_label(body, "Waiting for the next snapshot…", &lv_font_montserrat_18,
                    tile_sub_color(gb));
    }
    (void)accent;
}

/* Timer action specs (static storage; one per slot/action). */
static char s_timer_specs[HA_STATUS_MAX_TIMERS][4][HA_DASH_ENTITY_LEN + 12];

static void ha_status_popup_show(void) {
    if (!current_theme) return;
    int gb = app_config_get()->color_brightness;
    uint32_t accent = theme_accent(app_config_apply_brightness(0x71a9f4, gb));
    lv_obj_t *body = NULL;
    popup_open_shell("Status", HA_ICON_POWER, accent, &body);
    if (!body) return;
    s_popup_tile = -1;
    popup_status_build(body, accent);
}

static void popup_status_build(lv_obj_t *body, uint32_t accent) {
    int gb = app_config_get()->color_brightness;
    if (s_status.note_count == 0 && s_status.timer_count == 0) {
        popup_label(body, s_status_loaded ? "No new notifications or running timers."
                                          : "Waiting for Home Assistant status…",
                    &lv_font_montserrat_18, tile_sub_color(gb));
    }
    if (s_status.note_count > 0) {
        popup_label(body, "NOTIFICATIONS", &lv_font_montserrat_12, tile_sub_color(gb));
        for (int i = 0; i < s_status.note_count; i++) {
            lv_obj_t *row = lv_obj_create(body);
            lv_obj_remove_style_all(row);
            lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
            lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(row, 2, 0);
            popup_label(row, s_status.notes[i].title, &lv_font_montserrat_16,
                        tile_title_color(gb));
            if (s_status.notes[i].message[0]) {
                popup_label(row, s_status.notes[i].message, &lv_font_montserrat_14,
                            tile_sub_color(gb));
            }
        }
    }
    if (s_status.timer_count > 0) {
        popup_label(body, "TIMERS", &lv_font_montserrat_12, tile_sub_color(gb));
        for (int i = 0; i < s_status.timer_count; i++) {
            const ha_timer_t *t = &s_status.timers[i];
            lv_obj_t *row = lv_obj_create(body);
            lv_obj_remove_style_all(row);
            lv_obj_set_size(row, LV_PCT(100), 54);
            lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(row, 8, 0);
            lv_obj_t *nl = make_label(row, t->name, &lv_font_montserrat_16,
                                      tile_title_color(gb));
            lv_obj_set_width(nl, 10);
            lv_obj_set_flex_grow(nl, 1);
            lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
            const char *ops[3] = {
                strcmp(t->state, "paused") == 0 ? "resume" : "pause",
                "add1", "cancel"
            };
            const char *labels[3] = {
                strcmp(t->state, "paused") == 0 ? "Play" : "Pause",
                "+1m", "X"
            };
            for (int k = 0; k < 3; k++) {
                snprintf(s_timer_specs[i][k], sizeof(s_timer_specs[i][k]),
                         "%s|%s", ops[k], t->entity_id);
                lv_obj_t *b = lv_button_create(row);
                lv_obj_set_size(b, k == 2 ? 42 : 58, 40);
                lv_obj_set_style_radius(b, 12, 0);
                lv_obj_set_style_shadow_width(b, 0, 0);
                lv_obj_set_style_pad_all(b, 0, 0);
                lv_obj_set_style_bg_color(b, lv_color_hex(ha_surface_bg()), 0);
                lv_obj_set_style_bg_opa(b, 130, 0);
                lv_obj_set_style_border_width(b, 1, 0);
                lv_obj_set_style_border_color(b, lv_color_hex(accent), 0);
                lv_obj_set_style_border_opa(b, 90, 0);
                lv_obj_clear_flag(b, LV_OBJ_FLAG_GESTURE_BUBBLE);
                lv_obj_set_user_data(b, s_timer_specs[i][k]);
                lv_obj_add_event_cb(b, popup_timer_cb, LV_EVENT_CLICKED, NULL);
                lv_obj_t *bl = make_label(b, labels[k], &lv_font_montserrat_14,
                                          tile_title_color(gb));
                lv_obj_center(bl);
            }
        }
    }
}

/* ── Tile popup dispatch ─────────────────────────────────────────────── */

static void tile_popup_show(int tile_idx) {
    if (tile_idx < 0 || tile_idx >= s_tile_count) return;
    ha_tile_w_t *tw = &s_tiles[tile_idx];
    if (!current_theme) return;
    int gb = app_config_get()->color_brightness;
    uint32_t accent = tw->cached_accent;
    if (accent == UINT32_MAX || accent == 0) {
        accent = tw->cfg.has_accent ? tw->cfg.accent : domain_accent(tw->cfg.domain);
        accent = theme_accent(app_config_apply_brightness(accent, gb));
    }
    const char *symbol = symbol_for_icon(tw->cfg.icon, tw->cfg.domain);
    const char *title = tw->cfg.label[0] ? tw->cfg.label : "Details";
    lv_obj_t *body = NULL;
    popup_open_shell(title, symbol, accent, &body);
    if (!body) return;
    s_popup_tile = tile_idx;
    switch (tw->cfg.domain) {
    case HA_DOMAIN_LIGHT:        popup_light_build(tw, body, accent); break;
    case HA_DOMAIN_CLIMATE:
    case HA_DOMAIN_WATER_HEATER: popup_climate_build(tw, body, accent); break;
    case HA_DOMAIN_COVER:        popup_cover_build(tw, body, accent); break;
    case HA_DOMAIN_MEDIA_PLAYER: popup_media_build(tw, body, accent); break;
    case HA_DOMAIN_NUMBER:       popup_number_build(tw, body, accent); break;
    case HA_DOMAIN_SELECT:       popup_select_build(tw, body, accent); break;
    case HA_DOMAIN_DATETIME:     popup_datetime_build(tw, body, accent); break;
    case HA_DOMAIN_LOCK:         popup_lock_build(tw, body, accent); break;
    case HA_DOMAIN_WEATHER:      popup_weather_build(tw, body, accent); break;
    case HA_DOMAIN_CALENDAR:     popup_calendar_build(tw, body, accent); break;
    case HA_DOMAIN_FOLDER:       popup_folder_build(tw, body, accent); break;
    case HA_DOMAIN_CAMERA:
    case HA_DOMAIN_IMAGE:        popup_camera_build(tw, body, accent); break;
    case HA_DOMAIN_ALARM: {
        popup_dim_value(body, tw, accent);
        if (tw->view_valid && tw->view.available) {
            lv_obj_t *row = popup_btn_row(body);
            lv_obj_t *arm = popup_button(row, "Arm away", accent,
                                         popup_alarm_cb, tw, false);
            lv_obj_set_user_data(arm, (void *)"alarm_arm_away");
            lv_obj_t *dis = popup_button(row, "Disarm", accent,
                                         popup_alarm_cb, tw, false);
            lv_obj_set_user_data(dis, (void *)"alarm_disarm");
            lv_obj_set_flex_grow(arm, 1);
            lv_obj_set_flex_grow(dis, 1);
        }
        break;
    }
    case HA_DOMAIN_FAN:
    case HA_DOMAIN_HUMIDIFIER:
        popup_dim_value(body, tw, accent);
        if (tw->view_valid && tw->view.available) {
            if ((tw->cfg.domain == HA_DOMAIN_FAN && tw->view.supports_speed) ||
                (tw->cfg.domain == HA_DOMAIN_HUMIDIFIER && tw->view.supports_humidity)) {
                int pct = tw->view.percent;
                char lbl[48];
                if (tw->cfg.domain == HA_DOMAIN_FAN)
                    snprintf(lbl, sizeof(lbl), "Speed %d%%", pct);
                else
                    snprintf(lbl, sizeof(lbl), "Humidity %d%%", pct);
                popup_add_slider_row(body, tw, lbl, 0, 100, pct, accent,
                                     popup_slider_fan_cb);
            }
            popup_button(body, tw->view.on ? "Turn off" : "Turn on", accent,
                         popup_toggle_cb, tw, false);
        }
        break;
    case HA_DOMAIN_VACUUM:
    case HA_DOMAIN_LAWN_MOWER:
    case HA_DOMAIN_BUTTON:
    case HA_DOMAIN_SWITCH:
    case HA_DOMAIN_INPUT_BOOLEAN:
        popup_dim_value(body, tw, accent);
        if (tw->view_valid && tw->view.available) {
            popup_button(body, tw->view.on ? "Pause / Off" : "Start / On", accent,
                         popup_toggle_cb, tw, false);
        }
        break;
    case HA_DOMAIN_SENSOR:
    case HA_DOMAIN_BINARY_SENSOR:
    case HA_DOMAIN_ENERGY:
    case HA_DOMAIN_POWER_FLOW:
    case HA_DOMAIN_UNKNOWN:
    default:
        popup_sensor_build(tw, body, accent);
        break;
    }
}

/* ── Build helpers ────────────────────────────────────────────────────── */

static void grid_metrics(int *cell_w, int *cell_h) {
    int w = ui_page_root_size();
    int gh = w - HA_HEAD_H - HA_HEAD_GAP;
    *cell_w = (w - (HA_COLS - 1) * HA_GAP) / HA_COLS;
    *cell_h = (gh - (HA_ROWS - 1) * HA_GAP) / HA_ROWS;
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
    lv_obj_set_style_bg_color(btn, lv_color_hex(ha_surface_bg()), 0);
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
    lv_obj_set_style_bg_color(btn, lv_color_hex(ha_surface_bg()), 0);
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
        primary ? lv_color_hex(0xf7f9fd) : lv_color_hex(ha_surface_bg()), 0);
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
    lv_obj_set_style_bg_color(btn, lv_color_hex(ha_surface_bg()), 0);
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
    lv_obj_set_style_bg_color(sheet, lv_color_hex(ha_surface_bg()), 0);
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
    lv_obj_add_event_cb(tw->tile, tile_long_pressed_cb, LV_EVENT_LONG_PRESSED, tw);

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

static int tile_viz_mode_for(const ha_tile_cfg_t *cfg, int w, int h) {
    switch (cfg->domain) {
    case HA_DOMAIN_SENSOR:
    case HA_DOMAIN_UNKNOWN:
    case HA_DOMAIN_WEATHER:
        switch (cfg->display_mode) {
        case 1: return 0;
        case 2: return 2;
        case 3: return 3;
        case 4: return 1;
        default:
            if (cfg->domain == HA_DOMAIN_WEATHER) return 0;
            if (w >= 2 && h >= 2) return 1;
            if (w >= 2) return 2;
            return 0;
        }
    case HA_DOMAIN_BINARY_SENSOR:
        return 4;
    case HA_DOMAIN_ENERGY:
        return cfg->display_mode == 1 ? 0 : 5;
    case HA_DOMAIN_POWER_FLOW:
        return 6;
    default:
        return 0;
    }
}

static lv_obj_t *tile_viz_create(ha_tile_w_t *tw, int mode) {
    tw->viz_mode = mode;
    lv_obj_t *v = lv_obj_create(tw->tile);
    lv_obj_remove_style_all(v);
    lv_obj_clear_flag(v, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_width(v, LV_PCT(100));
    lv_obj_set_height(v, 0);
    lv_obj_set_flex_grow(v, 1);
    lv_obj_set_style_margin_top(v, 6, 0);
    lv_obj_add_event_cb(v, ha_viz_draw_cb, LV_EVENT_DRAW_MAIN_END, tw);
    tw->viz = v;
    if (mode == 6) ha_pf_timer_ensure();
    return v;
}

static void tile_attach_tap_handlers(ha_tile_w_t *tw) {
    lv_obj_add_flag(tw->tile, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tw->tile, tile_clicked_cb, LV_EVENT_CLICKED, tw);
    lv_obj_add_event_cb(tw->tile, tile_long_pressed_cb, LV_EVENT_LONG_PRESSED, tw);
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
        lv_obj_set_style_bg_color(shot, lv_color_hex(ha_light() ? 0xdfe6ef : 0x0a1220), 0);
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
        tile_attach_tap_handlers(tw);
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

    if (cfg->domain == HA_DOMAIN_POWER_FLOW) {
        build_header(tw, cfg, accent, gb, chip_size, large_title);
        tile_viz_create(tw, 6);
        tile_attach_tap_handlers(tw);
        return;
    }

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
        lv_obj_set_style_bg_color(b, lv_color_hex(ha_surface_bg()), 0);
        lv_obj_set_style_bg_opa(b, 92, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_border_color(b, lv_color_white(), 0);
        lv_obj_set_style_border_opa(b, 36, 0);
        lv_obj_t *bi = make_label(b, LV_SYMBOL_PLAY,
                                  &lv_font_montserrat_16, tile_title_color(gb));
        lv_obj_center(bi);

        tile_attach_tap_handlers(tw);
        return;
    }

    /* Accent fill strip for brightness / position / speed domains. */
    if (cfg->domain == HA_DOMAIN_LIGHT || cfg->domain == HA_DOMAIN_COVER ||
        cfg->domain == HA_DOMAIN_FAN || cfg->domain == HA_DOMAIN_HUMIDIFIER) {
        tile_add_fill(tw, accent, w, h, pad);
    }

    build_header(tw, cfg, accent, gb, chip_size, large_title);

    int vmode = tile_viz_mode_for(cfg, cfg->w, cfg->h);
    if (vmode) {
        tile_viz_create(tw, vmode);
    }
    if (vmode == 3) {
        tile_attach_tap_handlers(tw);
        return;
    }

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
                lv_obj_set_style_bg_color(btns, lv_color_hex(ha_surface_bg()), 0);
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
        if (tw->viz) {
            lv_obj_set_height(body, LV_SIZE_CONTENT);
        } else {
            lv_obj_set_height(body, 0);
            lv_obj_set_flex_grow(body, 1);
        }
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
                lv_color_hex(ha_track_bg()), 0);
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
            lv_obj_set_style_bg_color(tw->temp_row, lv_color_hex(ha_surface_bg()), 0);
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
        lv_obj_set_style_bg_color(tw->alarm_btn, lv_color_hex(ha_surface_bg()), 0);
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

    tile_attach_tap_handlers(tw);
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
         tw->cfg.domain == HA_DOMAIN_LAWN_MOWER ||
         tw->cfg.domain == HA_DOMAIN_LOCK);
    if (toggled_off) {
        return theme_accent(app_config_apply_brightness(0x7b8ba0, gb));
    }
    return theme_accent(base);
}

static void render_tile(ha_tile_w_t *tw, const ha_entity_view_t *view, bool valid, int gb) {
    if (!tw) return;
    int gb_now = gb;

    if (view) {
        if (view != &tw->view) tw->view = *view;
        tw->view_valid = valid;
    } else {
        memset(&tw->view, 0, sizeof(tw->view));
        tw->view_valid = false;
    }
    tw->has_rendered = true;

    bool rule_color = false;
    uint32_t rule_accent = 0;
    char rule_icon[HA_DASH_ICON_LEN] = {0};
    bool rule_match = (view && valid) &&
        ha_tile_rules_apply(&tw->cfg, view, &rule_color, &rule_accent,
                            rule_icon, sizeof(rule_icon));
    uint32_t accent = tile_render_accent(tw, view, valid, gb_now);
    if (rule_match && rule_color) {
        accent = theme_accent(app_config_apply_brightness(rule_accent, gb_now));
    }
    apply_tile_accent(tw, accent, gb_now);
    if (tw->icon) {
        const char *symbol = symbol_for_icon(
            (rule_match && rule_icon[0]) ? rule_icon : tw->cfg.icon,
            tw->cfg.domain);
        set_text_if_changed(tw->icon, symbol);
        lv_obj_set_style_text_color(tw->icon, lv_color_hex(ink_for_accent(accent)), 0);
    }

    if (tw->cfg.domain == HA_DOMAIN_MEDIA_PLAYER) {
        render_media_tile(tw, view, valid, gb_now, accent);
        return;
    }

    if (tw->cfg.domain == HA_DOMAIN_POWER_FLOW) {
        if (tw->pill) ha_set_fitted_text(tw->pill, "Power flow", tw->text_w,
                                         &lv_font_montserrat_12);
        if (tw->viz) lv_obj_invalidate(tw->viz);
        return;
    }

    bool ok = (tw->cfg.domain == HA_DOMAIN_FOLDER) ||
              (view && valid && view->available);
    if (tw->viz) lv_obj_invalidate(tw->viz);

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
        if (tw->viz) lv_obj_invalidate(tw->viz);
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
    case HA_DOMAIN_NUMBER:
        snprintf(sub_buf, sizeof(sub_buf), "%s",
                 view->secondary[0] ? view->secondary : "Number");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        snprintf(unit_buf, sizeof(unit_buf), "%s", view->unit);
        snprintf(cap_buf, sizeof(cap_buf), "Set");
        value_color = accent;
        break;
    case HA_DOMAIN_SELECT:
        snprintf(sub_buf, sizeof(sub_buf), "Select");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        value_color = accent;
        break;
    case HA_DOMAIN_DATETIME:
        snprintf(sub_buf, sizeof(sub_buf), "Schedule");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        value_color = accent;
        break;
    case HA_DOMAIN_LOCK:
        snprintf(sub_buf, sizeof(sub_buf), "%s",
                 view->secondary[0] ? view->secondary : "Lock");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        value_color = view->on ? accent : tile_title_color(gb_now);
        break;
    case HA_DOMAIN_CALENDAR:
        snprintf(sub_buf, sizeof(sub_buf), "Next event");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        snprintf(cap_buf, sizeof(cap_buf), "%s",
                 view->calendar_count > 0 ? view->calendar_titles[0] : "Calendar");
        value_color = view->calendar_count > 0 ? accent : tile_title_color(gb_now);
        break;
    case HA_DOMAIN_ENERGY:
        snprintf(sub_buf, sizeof(sub_buf), "Energy");
        snprintf(val_buf, sizeof(val_buf), "%s", view->value);
        snprintf(unit_buf, sizeof(unit_buf), "%s", view->unit);
        snprintf(cap_buf, sizeof(cap_buf), "Total");
        value_color = accent;
        break;
    case HA_DOMAIN_FOLDER:
        snprintf(sub_buf, sizeof(sub_buf), "Folder");
        snprintf(val_buf, sizeof(val_buf), "Open");
        snprintf(cap_buf, sizeof(cap_buf), "Group");
        value_color = accent;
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
    popup_close();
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
        bool valid = tw->view_valid;
        render_tile(tw, valid ? &tw->view : NULL, valid, gb);
    }
}

/* ── Head bar (notifications / timers / quick settings) ─────────────── */

static void headbar_status_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ha_status_popup_show();
}

static void headbar_gear_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    nina_dashboard_open_settings_user();
}

static void headbar_pill_style(lv_obj_t *b, uint32_t accent, int gb) {
    lv_obj_set_style_bg_color(b, lv_color_hex(ha_surface_bg()), 0);
    lv_obj_set_style_bg_opa(b, 140, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(accent), 0);
    lv_obj_set_style_border_opa(b, 90, 0);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_hor(b, 12, 0);
    lv_obj_set_style_pad_ver(b, 0, 0);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLLABLE);
    (void)gb;
}

static void headbar_build(lv_obj_t *root, int page) {
    if (!root || page < 0 || page >= HA_DASH_MAX_PAGES) return;
    int gb = app_config_get()->color_brightness;
    lv_obj_t *bar = lv_obj_create(root);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, ui_page_inset(), ui_page_inset());
    lv_obj_set_size(bar, ui_page_root_size(), HA_HEAD_H);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    lv_obj_t *left = lv_obj_create(bar);
    lv_obj_remove_style_all(left);
    lv_obj_set_size(left, LV_SIZE_CONTENT, HA_HEAD_H);
    lv_obj_clear_flag(left, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(left, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(left, 8, 0);
    lv_obj_t *dot = lv_obj_create(left);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 8, 8);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(0x7ecca0), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *brand = make_label(left, "HOME ASSISTANT", &lv_font_montserrat_12,
                                 tile_sub_color(gb));
    lv_obj_set_style_text_letter_space(brand, 1, 0);
    s_head_dots[page] = dot;

    lv_obj_t *right = lv_obj_create(bar);
    lv_obj_remove_style_all(right);
    lv_obj_set_size(right, LV_SIZE_CONTENT, HA_HEAD_H);
    lv_obj_clear_flag(right, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(right, 8, 0);

    uint32_t pill_accent = theme_accent(app_config_apply_brightness(0x71a9f4, gb));
    lv_obj_t *notes = lv_button_create(right);
    lv_obj_set_height(notes, 34);
    lv_obj_set_width(notes, LV_SIZE_CONTENT);
    headbar_pill_style(notes, pill_accent, gb);
    lv_obj_add_event_cb(notes, headbar_status_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *nl = make_label(notes, "NOTES", &lv_font_montserrat_12,
                              tile_title_color(gb));
    lv_obj_center(nl);
    s_head_notes[page] = notes;
    s_head_notes_lbl[page] = nl;
    lv_obj_add_flag(notes, LV_OBJ_FLAG_HIDDEN);

    uint32_t timer_accent = theme_accent(app_config_apply_brightness(0xecc45a, gb));
    lv_obj_t *timers = lv_button_create(right);
    lv_obj_set_height(timers, 34);
    lv_obj_set_width(timers, LV_SIZE_CONTENT);
    headbar_pill_style(timers, timer_accent, gb);
    lv_obj_add_event_cb(timers, headbar_status_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *tl = make_label(timers, "TIMER", &lv_font_montserrat_12,
                              tile_title_color(gb));
    lv_obj_center(tl);
    s_head_timers[page] = timers;
    s_head_timers_lbl[page] = tl;
    lv_obj_add_flag(timers, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *gear = lv_button_create(right);
    lv_obj_set_size(gear, 36, 34);
    lv_obj_set_style_radius(gear, 12, 0);
    lv_obj_set_style_shadow_width(gear, 0, 0);
    lv_obj_set_style_pad_all(gear, 0, 0);
    lv_obj_set_style_bg_color(gear, lv_color_hex(ha_surface_bg()), 0);
    lv_obj_set_style_bg_opa(gear, 140, 0);
    lv_obj_set_style_border_width(gear, 1, 0);
    lv_obj_set_style_border_color(gear, lv_color_hex(theme_accent(app_config_apply_brightness(0x7b8ba0, gb))), 0);
    lv_obj_set_style_border_opa(gear, 80, 0);
    lv_obj_clear_flag(gear, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(gear, headbar_gear_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *gl = make_label(gear, HA_ICON_SETTINGS, &lv_font_material_ha_24,
                              tile_title_color(gb));
    lv_obj_center(gl);
    s_head_gear[page] = gear;
    s_headbars[page] = bar;
}

static void headbar_update(const ha_data_t *data) {
    int gb = app_config_get()->color_brightness;
    uint32_t ok_c = theme_accent(app_config_apply_brightness(0x7ecca0, gb));
    uint32_t wait_c = theme_accent(app_config_apply_brightness(0xecc45a, gb));
    uint32_t bad_c = theme_accent(app_config_apply_brightness(0xe8786a, gb));
    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        if (!s_headbars[p]) continue;
        if (s_head_dots[p]) {
            uint32_t dc = ok_c;
            if (!data) dc = wait_c;
            else if (!data->ever_ok) dc = wait_c;
            else if (!data->connected) dc = bad_c;
            lv_obj_set_style_bg_color(s_head_dots[p], lv_color_hex(dc), 0);
        }
        if (s_head_notes[p]) {
            bool show = s_status_loaded && s_status.note_count > 0;
            if (show) {
                char buf[32];
                snprintf(buf, sizeof(buf), "NOTES %d", s_status.note_count);
                set_text_if_changed(s_head_notes_lbl[p], buf);
                lv_obj_remove_flag(s_head_notes[p], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_head_notes[p], LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (s_head_timers[p]) {
            bool show = s_status_loaded && s_status.timer_count > 0;
            if (show) {
                char buf[32];
                snprintf(buf, sizeof(buf), "TIMER %d", s_status.timer_count);
                set_text_if_changed(s_head_timers_lbl[p], buf);
                lv_obj_remove_flag(s_head_timers[p], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_head_timers[p], LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (s_headbars[p]) {
            int gb2 = gb;
            if (s_head_notes_lbl[p]) lv_obj_set_style_text_color(s_head_notes_lbl[p], lv_color_hex(tile_title_color(gb2)), 0);
            if (s_head_timers_lbl[p]) lv_obj_set_style_text_color(s_head_timers_lbl[p], lv_color_hex(tile_title_color(gb2)), 0);
        }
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
        lv_obj_set_size(s_grids[p], ui_page_root_size(),
                        ui_page_root_size() - HA_HEAD_H - HA_HEAD_GAP);
        lv_obj_set_pos(s_grids[p], ui_page_inset(),
                       ui_page_inset() + HA_HEAD_H + HA_HEAD_GAP);
        if (s_overlays[p]) lv_obj_move_foreground(s_overlays[p]);
        if (s_stale_lbls[p]) lv_obj_move_foreground(s_stale_lbls[p]);
        if (s_headbars[p]) lv_obj_move_foreground(s_headbars[p]);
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
    ha_dashboard_t *d = &s_parse_scratch;
    char err[96];
    if (ha_dashboard_parse(app_config_get_ha_tiles(), d, err, sizeof(err)) != 0) return;
    if (d->default_page == 0 || d->page_count <= 1) return;

    int sub = d->default_page;
    if (sub > 2) sub = 2;
    if (sub >= d->page_count) return;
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
    d->default_page = 0;
    char *buf = heap_caps_malloc(HA_TILES_CONFIG_MAX, MALLOC_CAP_SPIRAM);
    if (buf && ha_dashboard_serialize(d, buf, HA_TILES_CONFIG_MAX)) {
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
    lv_color_t bg = lv_color_hex(red ? 0x120202 : (ha_light() ? 0xf2f4f7 : 0x0c1728));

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
            lv_obj_set_style_bg_color(s_overlays[p],
                lv_color_hex(ha_light() ? 0xf2f4f7 : 0x000000), 0);
            lv_obj_set_style_bg_opa(s_overlays[p], LV_OPA_COVER, 0);
            nina_empty_state_hide(s_overlays[p]);
        }
        s_stale_lbls[p] = stale_label_create(s_roots[p]);
        if (s_stale_lbls[p]) lv_obj_move_foreground(s_stale_lbls[p]);
        headbar_build(s_roots[p], p);
    }

    ha_dashboard_t *layout = &s_parse_scratch;
    char err[96];
    if (ha_dashboard_parse(app_config_get_ha_tiles(), layout, err, sizeof(err)) != 0) {
        ESP_LOGW(TAG, "HA layout parse failed: %s", err);
        memset(layout, 0, sizeof(*layout));
        layout->version = HA_DASH_SCHEMA_VERSION;
        layout->cols = HA_DASH_GRID_COLS;
        layout->rows = HA_DASH_GRID_ROWS;
    }
    build_all(layout);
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
    popup_close();
    if (s_pf_timer) {
        lv_timer_delete(s_pf_timer);
        s_pf_timer = NULL;
    }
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
    memset(s_headbars, 0, sizeof(s_headbars));
    memset(s_head_dots, 0, sizeof(s_head_dots));
    memset(s_head_notes, 0, sizeof(s_head_notes));
    memset(s_head_notes_lbl, 0, sizeof(s_head_notes_lbl));
    memset(s_head_timers, 0, sizeof(s_head_timers));
    memset(s_head_timers_lbl, 0, sizeof(s_head_timers_lbl));
    memset(s_head_gear, 0, sizeof(s_head_gear));
    memset(&s_status, 0, sizeof(s_status));
    s_status_loaded = false;
    s_status_gen = 0;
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

    if (data->status_gen != s_status_gen) {
        s_status_gen = data->status_gen;
        s_status = data->status;
        s_status_loaded = data->status_loaded;
        if (s_popup && s_popup_tile < 0) {
            ha_status_popup_show();
        }
    }
    headbar_update(data);
    if (s_popup && s_popup_tile >= 0 && s_popup_tile < s_tile_count) {
        ha_tile_w_t *ptw = &s_tiles[s_popup_tile];
        const ha_entity_view_t *pv = data->view_valid[s_popup_tile]
                                         ? &data->views[s_popup_tile] : NULL;
        if (pv && memcmp(pv, &ptw->view, sizeof(*pv)) != 0 && !ptw->pending) {
            popup_schedule_refresh(s_popup_tile);
        }
    }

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
    if (s_popup) popup_close();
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
        if (s_overlays[p]) {
            lv_obj_set_style_bg_color(s_overlays[p],
                lv_color_hex(ha_light() ? 0xf2f4f7 : 0x000000), 0);
            nina_empty_state_apply_theme(s_overlays[p], current_theme, gb);
        }
        if (s_stale_lbls[p]) {
            lv_obj_set_style_text_color(s_stale_lbls[p], lv_color_hex(sub_c), 0);
        }
        if (s_headbars[p]) {
            lv_obj_t *left = lv_obj_get_child(s_headbars[p], 0);
            if (left && lv_obj_get_child_count(left) > 1) {
                lv_obj_t *brand = lv_obj_get_child(left, 1);
                lv_obj_set_style_text_color(brand, lv_color_hex(sub_c), 0);
            }
            if (s_head_notes[p]) {
                lv_obj_set_style_bg_color(s_head_notes[p], lv_color_hex(ha_surface_bg()), 0);
                lv_obj_set_style_border_color(s_head_notes[p],
                    lv_color_hex(theme_accent(app_config_apply_brightness(0x71a9f4, gb))), 0);
            }
            if (s_head_timers[p]) {
                lv_obj_set_style_bg_color(s_head_timers[p], lv_color_hex(ha_surface_bg()), 0);
                lv_obj_set_style_border_color(s_head_timers[p],
                    lv_color_hex(theme_accent(app_config_apply_brightness(0xecc45a, gb))), 0);
            }
            if (s_head_gear[p]) {
                lv_obj_set_style_bg_color(s_head_gear[p], lv_color_hex(ha_surface_bg()), 0);
                lv_obj_t *gl = lv_obj_get_child(s_head_gear[p], 0);
                if (gl) lv_obj_set_style_text_color(gl, lv_color_hex(title_c), 0);
            }
            if (s_head_notes_lbl[p]) {
                lv_obj_set_style_text_color(s_head_notes_lbl[p], lv_color_hex(title_c), 0);
            }
            if (s_head_timers_lbl[p]) {
                lv_obj_set_style_text_color(s_head_timers_lbl[p], lv_color_hex(title_c), 0);
            }
        }
        if (s_roots[p]) lv_obj_invalidate(s_roots[p]);
    }
}

void ha_page_refresh_config(void) {
    if (!s_parent) return;

    ha_dashboard_t *layout = &s_parse_scratch;
    char err[96];
    if (ha_dashboard_parse(app_config_get_ha_tiles(), layout, err, sizeof(err)) != 0) {
        ESP_LOGW(TAG, "HA layout parse failed on refresh: %s", err);
        memset(layout, 0, sizeof(*layout));
        layout->version = HA_DASH_SCHEMA_VERSION;
        layout->cols = HA_DASH_GRID_COLS;
        layout->rows = HA_DASH_GRID_ROWS;
    }

    clear_tiles();
    build_all(layout);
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
    if (s_popup && s_popup_tile == tile_index_of(tw)) {
        popup_schedule_refresh(tile_index_of(tw));
    }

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
        if (s_popup && s_popup_tile == tile_index_of(tw)) {
            popup_schedule_refresh(tile_index_of(tw));
        }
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

void ha_page_show(void) {
    if (s_pf_timer) lv_timer_resume(s_pf_timer);
}

void ha_page_hide(void) {
    popup_close();
    if (s_pf_timer) lv_timer_pause(s_pf_timer);
}

bool ha_page_popup_open(void) {
    return s_popup != NULL;
}
