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

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "display_defs.h"
#include "jpeg_utils.h"
#include "nina_dashboard_internal.h"  /* current_theme, OUTER_PADDING, screen_size() */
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

#define HA_COLS       4
#define HA_ROWS       4
#define HA_GAP        12

#define HA_TILE_PAD   12
#define HA_CHIP_SIZE  30

/* Per-domain accent used by the icon chip and the value when the tile has no
 * explicit colour. Matches the design's coloured chips on a dark bento. */
static uint32_t domain_accent(ha_domain_t domain) {
    switch (domain) {
    case HA_DOMAIN_LIGHT:        return 0xf59e0b;  /* amber   */
    case HA_DOMAIN_SWITCH:
    case HA_DOMAIN_INPUT_BOOLEAN:return 0x10b981;  /* emerald */
    case HA_DOMAIN_BUTTON:       return 0x22c55e;  /* green   */
    case HA_DOMAIN_CLIMATE:
    case HA_DOMAIN_WATER_HEATER: return 0xf97316;  /* orange  */
    case HA_DOMAIN_FAN:          return 0x06b6d4;  /* cyan    */
    case HA_DOMAIN_HUMIDIFIER:   return 0x38bdf8;  /* sky     */
    case HA_DOMAIN_COVER:        return 0x8b5cf6;  /* violet  */
    case HA_DOMAIN_ALARM:        return 0xef4444;  /* red     */
    case HA_DOMAIN_MEDIA_PLAYER: return 0xec4899;  /* pink    */
    case HA_DOMAIN_VACUUM:
    case HA_DOMAIN_LAWN_MOWER:   return 0x14b8a6;  /* teal    */
    case HA_DOMAIN_WEATHER:      return 0x60a5fa;  /* blue    */
    case HA_DOMAIN_CAMERA:
    case HA_DOMAIN_IMAGE:        return 0x3b82f6;  /* blue    */
    case HA_DOMAIN_BINARY_SENSOR:return 0xa78bfa;  /* lilac   */
    case HA_DOMAIN_SENSOR:
    case HA_DOMAIN_UNKNOWN:
    default:                     return 0x94a3b8;  /* slate   */
    }
}

/* Map the schema's icon key (which defaults to the domain name) onto a built-in
 * LVGL symbol. The firmware's generated Material font only covers the idle
 * state glyphs, so the built-in Montserrat symbol set is the safe choice. */
static const char *symbol_for_icon(const char *icon, ha_domain_t domain) {
    const char *k = (icon && icon[0]) ? icon : ha_icon_for_domain(domain);
    if (strcmp(k, "light") == 0 || strcmp(k, "switch") == 0) return LV_SYMBOL_POWER;
    if (strcmp(k, "button") == 0) return LV_SYMBOL_OK;
    if (strcmp(k, "thermostat") == 0) return LV_SYMBOL_SETTINGS;
    if (strcmp(k, "fan") == 0) return LV_SYMBOL_REFRESH;
    if (strcmp(k, "droplet") == 0) return LV_SYMBOL_TINT;
    if (strcmp(k, "blinds") == 0) return LV_SYMBOL_DIRECTORY;
    if (strcmp(k, "shield") == 0) return LV_SYMBOL_WARNING;
    if (strcmp(k, "music") == 0) return LV_SYMBOL_AUDIO;
    if (strcmp(k, "robot") == 0 || strcmp(k, "mower") == 0) return LV_SYMBOL_REFRESH;
    if (strcmp(k, "weather") == 0) return LV_SYMBOL_TINT;
    if (strcmp(k, "camera") == 0) return LV_SYMBOL_IMAGE;
    if (strcmp(k, "gauge") == 0) return LV_SYMBOL_LIST;
    return LV_SYMBOL_LIST;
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

/* A card background that separates a tile from the global background: lift the
 * theme base, then tint it with the tile accent. Red Night is luminance-mapped
 * so the panel stays monochrome red. */
static uint32_t tile_card_bg(uint32_t accent)
{
    uint32_t base = current_theme ? current_theme->bg_main : 0x050505;
    uint32_t card = mix_color(lift_color(base, 12), accent, 16);
    if (current_theme && theme_is_red_night(current_theme)) {
        card = theme_red_luma(card);
    }
    return card;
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
} ha_tile_w_t;

static lv_obj_t *s_root = NULL;
/* One absolutely-positioned container per dashboard sub-page. Only the active
 * page is visible; hidden pages keep their rendered/cached widgets so a swipe
 * is instant. s_grids[0] is always created (single-page configs never allocate
 * more). */
static lv_obj_t *s_grids[HA_DASH_MAX_PAGES];
static lv_obj_t *s_page_dots[HA_DASH_MAX_PAGES];
static lv_obj_t *s_page_dots_cont = NULL;
static int       s_page_count = 1;
static int       s_active_page = 0;
static int       s_default_page = 0;
static bool      s_page_anim = false;
static int       s_page_anim_from = -1;
static lv_obj_t *s_overlay = NULL;
static lv_obj_t *s_stale_lbl = NULL;
static bool      s_stale = false;

static ha_dashboard_t s_layout;
static ha_tile_w_t    s_tiles[HA_DASH_MAX_TILES];
static int            s_tile_count = 0;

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

/* ── Tile callbacks ───────────────────────────────────────────────────── */

static void render_tile(ha_tile_w_t *tw, const ha_entity_view_t *view,
                        bool valid, int gb);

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

static void slider_released_cb(lv_event_t *e) {
    ha_tile_w_t *tw = (ha_tile_w_t *)lv_event_get_user_data(e);
    lv_obj_t *slider = lv_event_get_target(e);
    if (!tw || !slider || !tw->view.available || tw->cfg.entity_id[0] == '\0') return;

    int pct = (int)lv_slider_get_value(slider);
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
    if (tw->fill) lv_obj_set_width(tw->fill, (w * np) / 100);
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

/* Round tinted action button with a centred symbol. LVGL gives every child
 * the GESTURE_BUBBLE flag by default (lv_obj.c), so a horizontal drag on a
 * control bubbles up to the screen and flips the page. Clearing it here keeps
 * button/slider interaction inside the tile. */
static lv_obj_t *make_round_btn(lv_obj_t *parent, const char *symbol,
                                uint32_t accent, lv_event_cb_t cb, ha_tile_w_t *tw) {
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 40, 40);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(accent), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, tw);
    lv_obj_t *l = make_label(btn, symbol, &lv_font_montserrat_20, accent);
    lv_obj_center(l);
    return btn;
}

static const lv_font_t *value_font_for(const ha_tile_cfg_t *cfg) {
    int area = cfg->w * cfg->h;
    if (area >= 4) return &lv_font_montserrat_40;
    if (area >= 2) return &lv_font_montserrat_32;
    return &lv_font_montserrat_24;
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
    uint32_t accent = cfg->has_accent ? app_config_apply_brightness(cfg->accent, gb)
                                      : app_config_apply_brightness(domain_accent(cfg->domain), gb);

    tw->tile = create_bento_box(s_grids[cfg->page < HA_DASH_MAX_PAGES ? cfg->page : 0]);
    lv_obj_set_pos(tw->tile, x, y);
    lv_obj_set_size(tw->tile, w, h);
    lv_obj_clear_flag(tw->tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(tw->tile, HA_TILE_PAD, 0);
    lv_obj_set_style_pad_row(tw->tile, 4, 0);
    lv_obj_set_flex_flow(tw->tile, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(tw->tile, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    /* Card contrast: a custom background overrides, otherwise an accent-tinted
     * card is lifted off the global background so tiles read as distinct
     * panels instead of blending into it. */
    uint32_t card = cfg->has_bg ? app_config_apply_brightness(cfg->bg, gb)
                                : tile_card_bg(accent);
    lv_obj_set_style_bg_color(tw->tile, lv_color_hex(card), 0);
    lv_obj_set_style_bg_opa(tw->tile, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tw->tile, 1, 0);
    lv_obj_set_style_border_color(tw->tile, lv_color_hex(accent), 0);
    lv_obj_set_style_border_opa(tw->tile, LV_OPA_30, 0);

    /* Light tiles: a full-bleed accent fill behind the card shows brightness;
     * the card is dragged to dim/brighten (light_*_cb) and tapped to toggle. */
    if (cfg->domain == HA_DOMAIN_LIGHT) {
        lv_obj_set_style_clip_corner(tw->tile, true, 0);
        tw->fill = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(tw->fill);
        lv_obj_add_flag(tw->fill, LV_OBJ_FLAG_FLOATING);
        lv_obj_clear_flag(tw->fill, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(tw->fill, LV_OBJ_FLAG_SCROLLABLE);
        /* Children sit inside the tile padding; shift by the pad so the fill
         * spans the whole card instead of an inset block. */
        lv_obj_set_pos(tw->fill, -HA_TILE_PAD, -HA_TILE_PAD);
        lv_obj_set_size(tw->fill, w, h);
        lv_obj_set_style_radius(tw->fill, lv_obj_get_style_radius(tw->tile, 0), 0);
        lv_obj_set_style_bg_color(tw->fill, lv_color_hex(accent), 0);
        lv_obj_set_style_bg_opa(tw->fill, LV_OPA_40, 0);
    }

    bool camera = (cfg->domain == HA_DOMAIN_CAMERA || cfg->domain == HA_DOMAIN_IMAGE);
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

    if (camera) {
        tw->img = lv_image_create(tw->tile);
        lv_obj_set_size(tw->img, LV_PCT(100), LV_PCT(100));
        lv_obj_center(tw->img);
        lv_image_set_inner_align(tw->img, LV_IMAGE_ALIGN_CONTAIN);
        lv_obj_set_style_radius(tw->img, 16, 0);
        lv_obj_clear_flag(tw->img, LV_OBJ_FLAG_CLICKABLE);

        tw->label = make_label(tw->tile, cfg->label, &lv_font_montserrat_14,
                               theme_label(gb));
        lv_obj_set_style_text_letter_space(tw->label, 1, 0);
        lv_obj_set_width(tw->label, LV_PCT(100));
        lv_label_set_long_mode(tw->label, LV_LABEL_LONG_DOT);
        lv_obj_add_flag(tw->label, LV_OBJ_FLAG_FLOATING);
        lv_obj_align(tw->label, LV_ALIGN_TOP_LEFT, 2, 0);

        tw->cam_hint = make_label(tw->tile, "No snapshot", &lv_font_montserrat_14,
                                  theme_label(gb));
        lv_obj_add_flag(tw->cam_hint, LV_OBJ_FLAG_FLOATING);
        lv_obj_center(tw->cam_hint);
        return;
    }

    /* Header: icon chip + label + state pill. */
    lv_obj_t *header = lv_obj_create(tw->tile);
    lv_obj_remove_style_all(header);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);
    /* Pure layout: let taps fall through to the tile so tile_clicked_cb runs
     * wherever the user presses inside the card. */
    lv_obj_clear_flag(header, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(header, LV_PCT(100));
    lv_obj_set_height(header, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(header, 8, 0);

    tw->chip = lv_obj_create(header);
    lv_obj_remove_style_all(tw->chip);
    lv_obj_clear_flag(tw->chip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(tw->chip, HA_CHIP_SIZE, HA_CHIP_SIZE);
    lv_obj_set_style_radius(tw->chip, 10, 0);
    lv_obj_set_style_bg_color(tw->chip, lv_color_hex(accent), 0);
    lv_obj_set_style_bg_opa(tw->chip, LV_OPA_20, 0);
    lv_obj_set_style_border_width(tw->chip, 0, 0);
    lv_obj_clear_flag(tw->chip, LV_OBJ_FLAG_SCROLLABLE);

    tw->icon = make_label(tw->chip, symbol_for_icon(cfg->icon, cfg->domain),
                          &lv_font_montserrat_16, accent);
    lv_obj_center(tw->icon);

    tw->label = make_label(header, cfg->label, &lv_font_montserrat_14, theme_label(gb));
    lv_obj_set_style_text_letter_space(tw->label, 1, 0);
    lv_obj_set_flex_grow(tw->label, 1);
    lv_obj_set_width(tw->label, LV_PCT(100));
    lv_label_set_long_mode(tw->label, LV_LABEL_LONG_DOT);

    tw->pill = make_label(header, "", &lv_font_montserrat_14, theme_label(gb));
    lv_obj_set_style_text_letter_space(tw->pill, 1, 0);

    bool room = (cfg->w * cfg->h) >= 2;
    bool is_cover = (cfg->domain == HA_DOMAIN_COVER);
    lv_obj_t *body = NULL;

    if (is_cover) {
        /* Bottom block: state + position on the left, open/stop/close on the
         * right for wide tiles or beneath for narrow (1x2) tiles. ASCII only:
         * the device font has no "·" glyph, so no dot separators here. */
        lv_obj_t *crow = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(crow);
        lv_obj_clear_flag(crow, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(crow, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(crow, LV_PCT(100));
        lv_obj_set_height(crow, 0);
        lv_obj_set_flex_grow(crow, 1);
        lv_obj_set_flex_flow(crow, (cfg->w >= 2) ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(crow,
                              (cfg->w >= 2) ? LV_FLEX_ALIGN_SPACE_BETWEEN : LV_FLEX_ALIGN_END,
                              LV_FLEX_ALIGN_CENTER,
                              (cfg->w >= 2) ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(crow, 8, 0);
        lv_obj_set_style_pad_row(crow, 6, 0);

        lv_obj_t *text = lv_obj_create(crow);
        lv_obj_remove_style_all(text);
        lv_obj_clear_flag(text, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(text, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_flex_grow(text, 1);
        if (cfg->w >= 2) {
            /* Row flow: shrink-to-grow horizontally, content height. */
            lv_obj_set_width(text, 0);
            lv_obj_set_height(text, LV_SIZE_CONTENT);
        } else {
            /* Column flow: full width, grow vertically. */
            lv_obj_set_width(text, LV_PCT(100));
            lv_obj_set_height(text, 0);
        }
        lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(text, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_row(text, 2, 0);

        tw->value = make_label(text, "--", &lv_font_montserrat_20, theme_text(gb));
        lv_obj_set_width(tw->value, LV_PCT(100));
        lv_label_set_long_mode(tw->value, LV_LABEL_LONG_DOT);

        tw->secondary = make_label(text, "", &lv_font_montserrat_14, theme_label(gb));
        lv_obj_set_width(tw->secondary, LV_PCT(100));
        lv_label_set_long_mode(tw->secondary, LV_LABEL_LONG_DOT);

        if (room) {
            lv_obj_t *btns = lv_obj_create(crow);
            lv_obj_remove_style_all(btns);
            lv_obj_clear_flag(btns, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_clear_flag(btns, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_size(btns, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(btns, 8, 0);

            tw->cover_open  = make_round_btn(btns, LV_SYMBOL_UP,   accent, cover_open_cb,  tw);
            tw->cover_stop  = make_round_btn(btns, LV_SYMBOL_STOP, accent, cover_stop_cb,  tw);
            tw->cover_close = make_round_btn(btns, LV_SYMBOL_DOWN, accent, cover_close_cb, tw);
        }
        tw->cover_row = crow;
    } else {
        /* Body pins value/secondary/slider to the bottom so every size aligns
         * the same way; the header stays anchored at the top. */
        body = lv_obj_create(tw->tile);
        lv_obj_remove_style_all(body);
        lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(body, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(body, LV_PCT(100));
        lv_obj_set_height(body, 0);
        lv_obj_set_flex_grow(body, 1);
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(body, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_row(body, 4, 0);

        /* Value row. */
        lv_obj_t *vrow = lv_obj_create(body);
        lv_obj_remove_style_all(vrow);
        lv_obj_clear_flag(vrow, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(vrow, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(vrow, LV_PCT(100));
        lv_obj_set_height(vrow, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(vrow, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(vrow, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
        lv_obj_set_style_pad_column(vrow, 4, 0);

        tw->value = make_label(vrow, "--", value_font_for(cfg), theme_text(gb));
        lv_obj_set_style_text_letter_space(tw->value, 0, 0);
        lv_obj_set_width(tw->value, LV_PCT(100));
        lv_label_set_long_mode(tw->value, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(tw->value, 1);

        tw->unit = make_label(vrow, "", &lv_font_montserrat_16, theme_label(gb));
        lv_label_set_long_mode(tw->unit, LV_LABEL_LONG_DOT);

        tw->secondary = make_label(body, "", &lv_font_montserrat_14, theme_label(gb));
        lv_obj_set_width(tw->secondary, LV_PCT(100));
        lv_label_set_long_mode(tw->secondary, LV_LABEL_LONG_DOT);
    }

    /* Alarm: explicit arm/disarm button (see alarm_btn_cb). */
    if (cfg->domain == HA_DOMAIN_ALARM) {
        tw->alarm_btn = lv_button_create(tw->tile);
        lv_obj_set_width(tw->alarm_btn, LV_PCT(100));
        lv_obj_set_height(tw->alarm_btn, 34);
        lv_obj_set_style_radius(tw->alarm_btn, 10, 0);
        lv_obj_set_style_bg_color(tw->alarm_btn, lv_color_hex(accent), 0);
        lv_obj_set_style_bg_opa(tw->alarm_btn, LV_OPA_20, 0);
        lv_obj_set_style_shadow_width(tw->alarm_btn, 0, 0);
        lv_obj_add_event_cb(tw->alarm_btn, alarm_btn_cb, LV_EVENT_CLICKED, tw);
        tw->alarm_lbl = make_label(tw->alarm_btn, "ARM", &lv_font_montserrat_16, accent);
        lv_obj_center(tw->alarm_lbl);
        lv_obj_clear_flag(tw->alarm_btn, LV_OBJ_FLAG_GESTURE_BUBBLE);
    }

    /* Optional slider (room permitting). Covers are excluded: they use the
     * button row above, and a slider drag reads like a scrollbar and fights
     * the page-swipe gesture. */
    bool slider_domain = (cfg->domain == HA_DOMAIN_FAN ||
                          cfg->domain == HA_DOMAIN_HUMIDIFIER);
    if (room && slider_domain) {
        tw->slider = lv_slider_create(body ? body : tw->tile);
        lv_obj_set_width(tw->slider, LV_PCT(100));
        lv_obj_set_height(tw->slider, 10);
        lv_slider_set_range(tw->slider, 0, 100);
        lv_slider_set_value(tw->slider, 0, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(tw->slider, lv_color_hex(accent), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(tw->slider, LV_OPA_COVER, LV_PART_INDICATOR);
        /* Keep a horizontal drag inside the slider instead of flipping the
         * page (children inherit GESTURE_BUBBLE by default). */
        lv_obj_clear_flag(tw->slider, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_event_cb(tw->slider, slider_released_cb, LV_EVENT_RELEASED, tw);
    }

    /* Optional temperature stepper for climate/water_heater on 2x2. */
    if ((cfg->domain == HA_DOMAIN_CLIMATE || cfg->domain == HA_DOMAIN_WATER_HEATER) &&
        cfg->w == 2 && cfg->h == 2) {
        tw->temp_row = lv_obj_create(body ? body : tw->tile);
        lv_obj_remove_style_all(tw->temp_row);
        lv_obj_clear_flag(tw->temp_row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(tw->temp_row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(tw->temp_row, LV_PCT(100));
        lv_obj_set_height(tw->temp_row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(tw->temp_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(tw->temp_row, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(tw->temp_row, 10, 0);

        lv_obj_t *down = make_round_btn(tw->temp_row, LV_SYMBOL_MINUS, accent, temp_down_cb, tw);
        (void)down;
        tw->temp_value = make_label(tw->temp_row, "--", &lv_font_montserrat_24,
                                    theme_text(gb));
        lv_obj_set_flex_grow(tw->temp_value, 1);
        lv_obj_set_style_text_align(tw->temp_value, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *up = make_round_btn(tw->temp_row, LV_SYMBOL_PLUS, accent, temp_up_cb, tw);
        (void)up;
    }

    /* Tile tap: explicit buttons already cover roomy cover tiles, so only make
     * the card itself tappable when it has no dedicated controls (1x1 covers
     * and the tap-only domains). */
    bool tile_tap = actionable && !(cfg->domain == HA_DOMAIN_COVER && room);
    if (tile_tap) {
        lv_obj_add_flag(tw->tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tw->tile, tile_clicked_cb, LV_EVENT_CLICKED, tw);
    }

    /* Lights: drag anywhere on the card to dim/brighten; taps still toggle.
     * Keep the gesture inside the tile so a drag doesn't flip the page. */
    if (cfg->domain == HA_DOMAIN_LIGHT) {
        lv_obj_clear_flag(tw->tile, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_event_cb(tw->tile, light_pressed_cb,  LV_EVENT_PRESSED,  tw);
        lv_obj_add_event_cb(tw->tile, light_pressing_cb, LV_EVENT_PRESSING, tw);
        lv_obj_add_event_cb(tw->tile, light_released_cb, LV_EVENT_RELEASED, tw);
    }

    (void)index;
}

/* ── Rendering ────────────────────────────────────────────────────────── */

static void render_tile(ha_tile_w_t *tw, const ha_entity_view_t *view, bool valid, int gb) {
    if (!tw) return;
    int gb_now = gb;

    /* Cache this tile's latest view for the input callbacks. Without this the
     * tap/slider/stepper handlers saw a zeroed tw->view (available == false)
     * and dropped every control action, so tiles looked dead. valid also
     * gates on the poll snapshot being fresh, so a stale view cannot drive a
     * service call. */
    if (view) {
        tw->view = *view;
        tw->view_valid = valid;
    } else {
        memset(&tw->view, 0, sizeof(tw->view));
        tw->view_valid = false;
    }
    tw->has_rendered = true;

    if (tw->cfg.domain == HA_DOMAIN_CAMERA || tw->cfg.domain == HA_DOMAIN_IMAGE) {
        if (tw->cam_hint) {
            if (tw->has_pixels) {
                lv_obj_add_flag(tw->cam_hint, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(tw->cam_hint, LV_OBJ_FLAG_HIDDEN);
                set_text_if_changed(tw->cam_hint, valid ? "Waiting for snapshot" : "No snapshot");
            }
        }
        if (tw->label) {
            lv_obj_set_style_text_color(tw->label, lv_color_hex(theme_label(gb_now)), 0);
        }
        return;
    }

    if (!view) {
        set_text_if_changed(tw->value, "--");
        set_text_if_changed(tw->secondary, "Unavailable");
        set_text_if_changed(tw->unit, "");
        set_text_if_changed(tw->pill, "");
        if (tw->slider) lv_obj_add_flag(tw->slider, LV_OBJ_FLAG_HIDDEN);
        if (tw->temp_row) lv_obj_add_flag(tw->temp_row, LV_OBJ_FLAG_HIDDEN);
        if (tw->alarm_btn) lv_obj_add_flag(tw->alarm_btn, LV_OBJ_FLAG_HIDDEN);
        if (tw->cover_row) lv_obj_add_flag(tw->cover_row, LV_OBJ_FLAG_HIDDEN);
        set_color_if_changed(tw->value, &tw->cached_value_color, theme_text(gb_now));
        return;
    }

    uint32_t accent = tw->cfg.has_accent ? app_config_apply_brightness(tw->cfg.accent, gb_now)
                                         : app_config_apply_brightness(domain_accent(tw->cfg.domain), gb_now);
    if (tw->chip && tw->cached_accent != accent) {
        tw->cached_accent = accent;
        lv_obj_set_style_bg_color(tw->chip, lv_color_hex(accent), 0);
        if (tw->icon) lv_obj_set_style_text_color(tw->icon, lv_color_hex(accent), 0);
        /* Re-derive the card when the accent (theme) changes, unless the tile
         * carries an explicit background. */
        if (!tw->cfg.has_bg) {
            lv_obj_set_style_bg_color(tw->tile, lv_color_hex(tile_card_bg(accent)), 0);
            lv_obj_set_style_bg_opa(tw->tile, LV_OPA_COVER, 0);
        }
        lv_obj_set_style_border_color(tw->tile, lv_color_hex(accent), 0);
        lv_obj_set_style_border_opa(tw->tile, LV_OPA_30, 0);
    }

    if (tw->cfg.domain == HA_DOMAIN_COVER) {
        /* Two compact lines: state, then position ("Open" / "100% open"). */
        set_text_if_changed(tw->value, view->value);
        set_text_if_changed(tw->secondary, view->secondary);
    } else {
        set_text_if_changed(tw->value, view->value);
        set_text_if_changed(tw->unit, view->unit);
        set_text_if_changed(tw->secondary, view->secondary);
    }

    /* State pill / value colour. */
    uint32_t value_color = theme_text(gb_now);
    const char *pill = "";
    if (!valid || !view->available) {
        pill = "";
        value_color = theme_text(gb_now);
        if (tw->cover_row) lv_obj_add_flag(tw->cover_row, LV_OBJ_FLAG_HIDDEN);
    } else if (tw->cfg.domain == HA_DOMAIN_LIGHT ||
               tw->cfg.domain == HA_DOMAIN_SWITCH ||
               tw->cfg.domain == HA_DOMAIN_INPUT_BOOLEAN ||
               tw->cfg.domain == HA_DOMAIN_FAN ||
               tw->cfg.domain == HA_DOMAIN_HUMIDIFIER ||
               tw->cfg.domain == HA_DOMAIN_CLIMATE ||
               tw->cfg.domain == HA_DOMAIN_WATER_HEATER ||
               tw->cfg.domain == HA_DOMAIN_VACUUM ||
               tw->cfg.domain == HA_DOMAIN_LAWN_MOWER) {
        pill = view->on ? "ON" : "OFF";
        value_color = view->on ? accent : theme_text(gb_now);
    } else if (tw->cfg.domain == HA_DOMAIN_MEDIA_PLAYER) {
        pill = view->on ? "PLAY" : "PAUSE";
        value_color = view->on ? accent : theme_text(gb_now);
    } else if (tw->cfg.domain == HA_DOMAIN_COVER) {
        value_color = accent;
        /* Explicit open/stop/close row — shown only when the entity is usable. */
        if (tw->cover_row) {
            if (view->available) lv_obj_remove_flag(tw->cover_row, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(tw->cover_row, LV_OBJ_FLAG_HIDDEN);
        }
    } else if (tw->cfg.domain == HA_DOMAIN_ALARM) {
        value_color = accent;
        if (tw->alarm_btn) {
            if (view->available) {
                lv_obj_remove_flag(tw->alarm_btn, LV_OBJ_FLAG_HIDDEN);
                set_text_if_changed(tw->alarm_lbl, view->on ? "DISARM" : "ARM");
            } else {
                lv_obj_add_flag(tw->alarm_btn, LV_OBJ_FLAG_HIDDEN);
            }
        }
    } else if (tw->cfg.domain == HA_DOMAIN_BINARY_SENSOR) {
        value_color = view->on ? accent : theme_text(gb_now);
    } else if (tw->cfg.domain == HA_DOMAIN_SENSOR ||
               tw->cfg.domain == HA_DOMAIN_WEATHER) {
        value_color = accent;
    }

    set_text_if_changed(tw->pill, pill);
    if (tw->pill) lv_obj_set_style_text_color(tw->pill, lv_color_hex(value_color), 0);
    set_color_if_changed(tw->value, &tw->cached_value_color, value_color);

    /* Light brightness fill: full-height, edge-to-edge from the left. */
    if (tw->fill) {
        int tw_w = lv_obj_get_width(tw->tile);
        int tw_h = lv_obj_get_height(tw->tile);
        int pct = view->available ? view->percent : 0;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        int fw = (tw_w * pct) / 100;
        if (fw < 0) fw = 0;
        lv_obj_set_size(tw->fill, fw, tw_h);
        lv_obj_set_style_bg_color(tw->fill, lv_color_hex(accent), 0);
    }

    /* Slider reflects the current value; do not fight a user drag. */
    if (tw->slider) {
        bool show = view->available;
        int pct = 0;
        switch (tw->cfg.domain) {
        case HA_DOMAIN_LIGHT:      pct = view->percent; show = show && view->supports_brightness; break;
        case HA_DOMAIN_FAN:        pct = view->percent; show = show && view->supports_speed; break;
        case HA_DOMAIN_COVER:      pct = view->percent; show = show && view->supports_position; break;
        case HA_DOMAIN_HUMIDIFIER: pct = view->percent; show = show && view->supports_humidity; break;
        default: show = false; break;
        }
        if (show) {
            lv_obj_remove_flag(tw->slider, LV_OBJ_FLAG_HIDDEN);
            if (!lv_obj_has_state(tw->slider, LV_STATE_PRESSED)) {
                lv_slider_set_value(tw->slider, pct, LV_ANIM_OFF);
            }
        } else {
            lv_obj_add_flag(tw->slider, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (tw->temp_row) {
        if (view->available && view->supports_temperature) {
            lv_obj_remove_flag(tw->temp_row, LV_OBJ_FLAG_HIDDEN);
            char buf[16];
            snprintf(buf, sizeof(buf), "%.1f", (double)view->target);
            set_text_if_changed(tw->temp_value, buf);
        } else {
            lv_obj_add_flag(tw->temp_row, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ── Overlay / stale ──────────────────────────────────────────────────── */

static void overlay_show(const char *title) {
    if (!s_overlay) return;
    nina_empty_state_set_title(s_overlay, title);
    nina_empty_state_show(s_overlay);
}
static void overlay_hide(void) {
    if (s_overlay) nina_empty_state_hide(s_overlay);
}
static void overlay_busy(bool busy) {
    if (s_overlay) nina_empty_state_set_busy(s_overlay, busy);
}

static void set_stale(bool stale) {
    if (s_stale == stale) return;
    s_stale = stale;
    if (s_page_count > 0 && s_active_page < s_page_count && s_grids[s_active_page]) {
        lv_obj_set_style_opa(s_grids[s_active_page], stale ? LV_OPA_60 : LV_OPA_COVER, 0);
    }
    if (stale && !s_stale_lbl && s_root) {
        s_stale_lbl = lv_label_create(s_root);
        lv_label_set_text(s_stale_lbl, "Reconnecting...");
        lv_obj_set_style_text_font(s_stale_lbl, &lv_font_montserrat_16, 0);
        lv_obj_add_flag(s_stale_lbl, LV_OBJ_FLAG_FLOATING);
        lv_obj_align(s_stale_lbl, LV_ALIGN_BOTTOM_MID, 0, 0);
        if (current_theme) {
            int gb = app_config_get()->color_brightness;
            lv_obj_set_style_text_color(s_stale_lbl, lv_color_hex(theme_label(gb)), 0);
        }
        if (s_overlay) lv_obj_move_foreground(s_overlay);
    }
    if (s_stale_lbl) {
        if (stale) lv_obj_remove_flag(s_stale_lbl, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_stale_lbl, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ── Rebuild ──────────────────────────────────────────────────────────── */

static void clear_tiles(void) {
    for (int i = 0; i < s_tile_count; i++) {
        if (s_tiles[i].pixels) {
            heap_caps_free(s_tiles[i].pixels);
            s_tiles[i].pixels = NULL;
        }
        s_tiles[i].has_pixels = false;
    }
    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        if (s_grids[p]) {
            /* A sub-page cross-fade may still be running; cancel it before the
             * object is freed so no animation callback touches a dangling
             * widget. */
            lv_anim_delete(s_grids[p], NULL);
            lv_obj_delete(s_grids[p]);
            s_grids[p] = NULL;
        }
        s_page_dots[p] = NULL;
    }
    if (s_page_dots_cont) {
        lv_obj_delete(s_page_dots_cont);
        s_page_dots_cont = NULL;
    }
    memset(s_tiles, 0, sizeof(s_tiles));
    s_tile_count = 0;
    s_page_count = 1;
    s_active_page = 0;
    s_default_page = 0;
    s_page_anim = false;
    s_page_anim_from = -1;
}

/* ── Sub-page pager ──────────────────────────────────────────────────── */

static void page_dots_update(void) {
    if (!s_page_dots_cont) return;
    int gb = app_config_get()->color_brightness;
    bool red = theme_is_red_night(current_theme);
    for (int p = 0; p < s_page_count; p++) {
        if (!s_page_dots[p]) continue;
        uint32_t c;
        if (p == s_active_page) {
            c = red ? current_theme->text_color
                    : (current_theme ? current_theme->progress_color : 0x3b82f6);
        } else {
            c = red ? current_theme->bento_border
                    : 0x4b5563;
        }
        lv_obj_set_style_bg_color(s_page_dots[p],
            lv_color_hex(app_config_apply_brightness(c, gb)), 0);
    }
}

static void render_active_page(void) {
    int gb = app_config_get()->color_brightness;
    for (int i = 0; i < s_tile_count; i++) {
        ha_tile_w_t *tw = &s_tiles[i];
        if (tw->cfg.page != s_active_page) continue;
        ha_entity_view_t v = tw->view;
        bool valid = tw->view_valid;
        render_tile(tw, valid ? &v : NULL, valid, gb);
    }
}

static void page_fade_cb(void *var, int32_t v) {
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void page_fade_in_done_cb(lv_anim_t *a) {
    (void)a;
    s_page_anim = false;
    s_page_anim_from = -1;
    if (s_active_page >= 0 && s_active_page < s_page_count && s_grids[s_active_page]) {
        lv_obj_set_style_opa(s_grids[s_active_page],
                             s_stale ? LV_OPA_60 : LV_OPA_COVER, 0);
    }
    /* Camera/image tiles on the newly-visible page were skipped while hidden;
     * fetch them now instead of waiting a full poll interval. */
    ha_kick_poll();
}

static void page_fade_old_done_cb(lv_anim_t *a) {
    (void)a;
    int old = s_page_anim_from;
    s_page_anim_from = -1;
    if (old < 0 || old >= s_page_count || old == s_active_page || !s_grids[old]) {
        return;
    }
    /* The incoming page is now fully opaque and on top; detach the outgoing
     * one. Reset its opacity so it is ready for the next cross-fade. */
    lv_obj_set_style_opa(s_grids[old], LV_OPA_COVER, 0);
    lv_obj_add_flag(s_grids[old], LV_OBJ_FLAG_HIDDEN);
}

static void ha_switch_page(int target) {
    if (!s_root || s_page_count <= 1) return;
    if (s_page_anim) return;
    if (target < 0 || target >= s_page_count || target == s_active_page) return;
    if (!s_grids[target] || !s_grids[s_active_page]) return;

    s_page_anim = true;
    s_page_anim_from = s_active_page;
    int from = s_active_page;

    /* Cross-fade instead of sequential fade-out then fade-in: the new page is
     * shown transparent on top and both fade together. This halves the time to
     * first paint (180 ms total instead of 400 ms) and, because the old page is
     * still drawn throughout, the panel never flashes blank/white. */
    s_active_page = target;
    render_active_page();
    lv_obj_set_style_opa(s_grids[target], LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(s_grids[target], LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_grids[target]);

    lv_anim_t out;
    lv_anim_init(&out);
    lv_anim_set_var(&out, s_grids[from]);
    lv_anim_set_exec_cb(&out, page_fade_cb);
    lv_anim_set_values(&out, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_duration(&out, 180);
    lv_anim_set_ready_cb(&out, page_fade_old_done_cb);
    lv_anim_start(&out);

    lv_anim_t in;
    lv_anim_init(&in);
    lv_anim_set_var(&in, s_grids[target]);
    lv_anim_set_exec_cb(&in, page_fade_cb);
    lv_anim_set_values(&in, LV_OPA_TRANSP, s_stale ? LV_OPA_60 : LV_OPA_COVER);
    lv_anim_set_duration(&in, 180);
    lv_anim_set_ready_cb(&in, page_fade_in_done_cb);
    lv_anim_start(&in);

    page_dots_update();
}

static void ha_gesture_cb(lv_event_t *e) {
    if (s_page_anim || s_page_count <= 1) return;
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_get_act());
    int target = s_active_page;
    if (dir == LV_DIR_LEFT)       target = s_active_page + 1;
    else if (dir == LV_DIR_RIGHT) target = s_active_page - 1;
    else return;
    if (target < 0 || target >= s_page_count) return;
    /* Consume the gesture so the top-level page swipe does not also fire. */
    lv_event_stop_bubbling(e);
    ha_switch_page(target);
}

static void build_page_dots(void) {
    if (s_page_count <= 1 || !s_root) return;

    s_page_dots_cont = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_page_dots_cont);
    lv_obj_set_size(s_page_dots_cont, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(s_page_dots_cont, LV_ALIGN_BOTTOM_MID, 0,
                 -(10 + screen_safe_inset() / 2));
    lv_obj_set_flex_flow(s_page_dots_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_page_dots_cont, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_page_dots_cont, 8, 0);
    lv_obj_remove_flag(s_page_dots_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_page_dots_cont, LV_OBJ_FLAG_CLICKABLE);

    for (int p = 0; p < s_page_count; p++) {
        s_page_dots[p] = lv_obj_create(s_page_dots_cont);
        lv_obj_remove_style_all(s_page_dots[p]);
        lv_obj_set_size(s_page_dots[p], 8, 8);
        lv_obj_set_style_radius(s_page_dots[p], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_page_dots[p], LV_OPA_COVER, 0);
    }
    page_dots_update();
}

static void build_all(const ha_dashboard_t *layout, bool reset_page) {
    s_layout = *layout;
    s_tile_count = layout->count;
    if (s_tile_count > HA_DASH_MAX_TILES) s_tile_count = HA_DASH_MAX_TILES;

    s_page_count = layout->page_count;
    if (s_page_count < 1) s_page_count = 1;
    if (s_page_count > HA_DASH_MAX_PAGES) s_page_count = HA_DASH_MAX_PAGES;
    s_default_page = layout->default_page;
    if (s_default_page >= s_page_count) s_default_page = 0;
    if (reset_page) s_active_page = s_default_page;
    if (s_active_page >= s_page_count) s_active_page = s_default_page;

    for (int p = 0; p < s_page_count; p++) {
        s_grids[p] = lv_obj_create(s_root);
        lv_obj_remove_style_all(s_grids[p]);
        lv_obj_clear_flag(s_grids[p], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(s_grids[p], LV_PCT(100), LV_PCT(100));
        lv_obj_set_pos(s_grids[p], 0, 0);
        if (p != s_active_page) lv_obj_add_flag(s_grids[p], LV_OBJ_FLAG_HIDDEN);
    }

    for (int i = 0; i < s_tile_count; i++) {
        build_tile(&s_tiles[i], &layout->tiles[i], i);
    }

    build_page_dots();
    render_active_page();

    if (s_stale && s_grids[s_active_page]) {
        lv_obj_set_style_opa(s_grids[s_active_page], LV_OPA_60, 0);
    }
    if (s_stale_lbl) lv_obj_move_foreground(s_stale_lbl);
    if (s_page_dots_cont) lv_obj_move_foreground(s_page_dots_cont);
    if (s_overlay) lv_obj_move_foreground(s_overlay);
}

/* ── Public API ───────────────────────────────────────────────────────── */

lv_obj_t *ha_page_create(lv_obj_t *parent) {
    if (!parent) return NULL;

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, ui_page_root_size(), ui_page_root_size());
    lv_obj_center(s_root);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    /* Internal sub-page swipe: consumed here so the top-level pager does not
     * also flip pages. */
    lv_obj_add_event_cb(s_root, ha_gesture_cb, LV_EVENT_GESTURE, NULL);

    ha_dashboard_t layout;
    char err[96];
    if (ha_dashboard_parse(app_config_get_ha_tiles(), &layout, err, sizeof(err)) != 0) {
        ESP_LOGW(TAG, "HA layout parse failed: %s", err);
        memset(&layout, 0, sizeof(layout));
        layout.version = HA_DASH_SCHEMA_VERSION;
        layout.cols = HA_DASH_GRID_COLS;
        layout.rows = HA_DASH_GRID_ROWS;
    }
    build_all(&layout, true);

    s_overlay = nina_empty_state_create(s_root, ICON_CLOUD_OFF,
                                        "Not Connected",
                                        "Enter your Home Assistant address and token.",
                                        0);
    if (s_overlay) {
        lv_obj_move_foreground(s_overlay);
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_FLOATING);
        lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
        lv_obj_set_pos(s_overlay, 0, 0);
        lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    }

    return s_root;
}

void ha_page_update(const ha_data_t *data) {
    if (!s_root || !data) return;

    const app_config_t *cfg = app_config_get();

    /* Safety net: the poller may see a layout the page has not rebuilt (e.g. a
     * config POST that could not take the display lock, or a preview applied
     * while the page was hidden). Compare the whole layout, not just the tile
     * count: a move or resize keeps the count but changes x/y/w/h.
     *
     * A generation change means this snapshot came from a fresh poll. When the
     * page already rebuilt from the same config (s_refresh_applied), a snapshot
     * that has not bumped layout_gen is the old layout and must be ignored --
     * otherwise it would undo the preview until the next successful poll. */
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
        build_all(&data->layout, false);
    }

    if (cfg->ha_base_url[0] == '\0') {
        overlay_busy(false);
        set_stale(false);
        overlay_show("Not Connected");
        return;
    }

    page_conn_t st = page_conn_eval(data->ever_ok, data->connected,
                                    (int)data->fail_count);
    if (st == PAGE_CONN_CONNECTING) {
        set_stale(false);
        overlay_show(nina_empty_state_wait_title("Connecting to Home Assistant..."));
        overlay_busy(true);
        return;
    }
    overlay_busy(false);

    if (st == PAGE_CONN_DOWN) {
        set_stale(false);
        overlay_show("Cannot Reach Home Assistant");
        return;
    }

    set_stale(st == PAGE_CONN_STALE);

    if (data->tile_count == 0) {
        overlay_show("No Tiles Configured");
        return;
    }
    overlay_hide();

    int gb = cfg->color_brightness;
    int64_t now_ms = esp_timer_get_time() / 1000;
    int n = data->tile_count < s_tile_count ? data->tile_count : s_tile_count;
    int rendered = 0;
    for (int i = 0; i < n; i++) {
        ha_tile_w_t *tw = &s_tiles[i];
        bool valid = data->view_valid[i];
        const ha_entity_view_t *nv = valid ? &data->views[i] : NULL;

        /* Hidden sub-pages only cache the latest view: rendering them costs CPU
         * and row updates for pixels nobody sees, so paint happens when the page
         * is swiped in (render_active_page). */
        if (tw->cfg.page != s_active_page) {
            if (nv) {
                tw->view = *nv;
                tw->view_valid = true;
            } else {
                memset(&tw->view, 0, sizeof(tw->view));
                tw->view_valid = false;
            }
            tw->has_rendered = false;
            continue;
        }

        /* Don't repaint over a live drag; the filling bar is being driven by
         * the press handlers and the poll must not fight it. */
        if (tw->dragging) continue;

        /* A control was just sent: keep the optimistic value until the poll
         * reflects a change from the pre-action snapshot. A stale poll (still
         * carrying the pre-action value) must not flash the old state back.
         * Give up after 15 s in case the entity never changes. */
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
    if (!s_root) return;
    int gb = app_config_get()->color_brightness;

    for (int i = 0; i < s_tile_count; i++) {
        ha_tile_w_t *tw = &s_tiles[i];
        if (tw->label) lv_obj_set_style_text_color(tw->label, lv_color_hex(theme_label(gb)), 0);
        if (tw->unit)  lv_obj_set_style_text_color(tw->unit, lv_color_hex(theme_label(gb)), 0);
        if (tw->secondary) lv_obj_set_style_text_color(tw->secondary, lv_color_hex(theme_label(gb)), 0);
        if (tw->pill)  lv_obj_set_style_text_color(tw->pill, lv_color_hex(theme_label(gb)), 0);
        if (tw->value) {
            lv_obj_set_style_text_color(tw->value, lv_color_hex(theme_text(gb)), 0);
            tw->cached_value_color = UINT32_MAX;
        }
        tw->cached_accent = UINT32_MAX;   /* force chip recolour on next render */
    }

    if (s_overlay) {
        nina_empty_state_apply_theme(s_overlay, current_theme, gb);
    }
    if (s_stale_lbl) {
        lv_obj_set_style_text_color(s_stale_lbl, lv_color_hex(theme_label(gb)), 0);
    }
    page_dots_update();
    lv_obj_invalidate(s_root);
}

void ha_page_refresh_config(void) {
    if (!s_root) return;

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
    build_all(&layout, true);
    overlay_hide();

    /* The published snapshot still belongs to the layout we just replaced.
     * Don't let the periodic update compare against it (see s_seen_gen), and
     * blank the fresh tiles so they cannot show values from the old entities
     * for the moment before the next poll lands. */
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

/* ── Sub-page hooks for the nav dispatcher / web ─────────────────────── */

void ha_page_on_show(void) {
    if (!s_root) return;
    int target = s_default_page;
    if (target < 0 || target >= s_page_count) target = 0;
    if (target == s_active_page || !s_grids[target]) return;
    if (s_grids[s_active_page]) {
        lv_obj_add_flag(s_grids[s_active_page], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_opa(s_grids[s_active_page], LV_OPA_COVER, 0);
    }
    s_active_page = target;
    render_active_page();
    lv_obj_remove_flag(s_grids[s_active_page], LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_opa(s_grids[s_active_page],
                         s_stale ? LV_OPA_60 : LV_OPA_COVER, 0);
    page_dots_update();
}

int ha_page_get_count(void) {
    return s_page_count > 0 ? s_page_count : 1;
}

int ha_page_get_default(void) {
    return s_default_page;
}

int ha_page_get_active(void) {
    return s_active_page;
}
