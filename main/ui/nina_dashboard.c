/**
 * @file nina_dashboard.c
 * @brief NINA dashboard UI - grid layout, page creation, theme application, gestures
 *
 * Each NINA instance gets its own page. Swipe left/right to switch pages.
 * Data updates and thumbnail overlay are in separate files.
 */

#include "nina_dashboard.h"
#include "nina_dashboard_internal.h"
#include "nina_layout_alt.h"
#if CONFIG_NINA_FAMILY_ROUND
#include "nina_round_overlay.h"
#endif
#include "nina_empty_state.h"
#include "nina_thumbnail.h"
#include "nina_graph_overlay.h"
#include "nina_info_overlay.h"
#include "nina_net_debug.h"
#include "nina_sysinfo.h"
#include "nina_summary.h"
#include "nina_allsky.h"
#include "nina_json.h"
#include "nina_ha.h"
#include "nina_octoprint.h"
#include "nina_adsb.h"
#include "nina_spotify.h"
#include "nina_clock.h"
#include "page_registry.h"
#include "page_order.h"
#include "nina_image_page.h"
#include "moon_interaction.h"
#include "settings_hub.h"
#include "nina_toast.h"
#include "nina_alerts.h"
#include "nina_safety.h"
#include "nina_idle_indicator.h"
#include "nina_nav_arbiter.h"
#include "nina_ota_prompt.h"
#include "nina_wait_overlay.h"
#include "ui_styles.h"
#include "ui_round.h"
#include "app_config.h"
#include "themes.h"
#include "tasks.h"
#include "lvgl.h"
#include "esp_timer.h"
#include <time.h>
#include <stdio.h>
#include <string.h>

/* Shared state — accessed by nina_dashboard_update.c and nina_thumbnail.c */
dashboard_page_t pages[MAX_NINA_INSTANCES];
int page_count = 0;
int active_page = 0;
const theme_t *current_theme = NULL;
bool nina_slot_available[MAX_NINA_INSTANCES] = { false, false, false };
int  nina_available_count = 0;

/* AllSky page — always at PAGE_IDX_ALLSKY (0), excluded from indicators */
lv_obj_t *allsky_obj = NULL;
static lv_obj_t *allsky_page_created = NULL;  /* NULL until the feature is first enabled */

/* ── AllSky page registry ops (Task 4.7 wave P7b) ──
 * get_obj reads allsky_obj (NOT allsky_page_created): allsky_obj is NULL
 * whenever the page is disabled, so is_available=NULL (derive from
 * get_obj()!=NULL) reproduces the enabled-AND-created guard used throughout
 * this file without a separate availability check. The page is created lazily
 * on first enable and never destroyed afterwards (only hidden/tracked — see
 * optional_page_set_enabled), so destroy stays NULL. */
static lv_obj_t *allsky_ops_get_obj(void) { return allsky_obj; }

static const page_ops_t s_allsky_page_ops = {
    .create       = allsky_page_create,
    .destroy      = NULL,
    .get_obj      = allsky_ops_get_obj,
    .show         = NULL,
    .hide         = NULL,
    .apply_theme  = allsky_page_apply_theme,
    .is_available = NULL,
};

/* JSON Display page — always at PAGE_IDX_JSON (4), excluded from indicators.
 * json_obj is NULL when disabled (same NULL-when-disabled pattern as AllSky). */
static lv_obj_t *json_obj = NULL;
static lv_obj_t *json_page_created = NULL;  /* NULL until the feature is first enabled */

static lv_obj_t *json_ops_get_obj(void) { return json_obj; }

static const page_ops_t s_json_page_ops = {
    .create       = json_page_create,
    .destroy      = NULL,
    .get_obj      = json_ops_get_obj,
    .show         = NULL,
    .hide         = NULL,
    .apply_theme  = json_page_apply_theme,
    .is_available = NULL,
};

/* Home Assistant pages — PAGE_IDX_HA (10), PAGE_IDX_HA2 (19), PAGE_IDX_HA3
 * (20). They are real device pages so the Behavior lists can pin each one.
 * Each root is NULL when disabled (same NULL-when-disabled pattern as JSON). */
static lv_obj_t *ha_obj[HA_DASH_MAX_PAGES] = { NULL, NULL, NULL };
static lv_obj_t *ha_page_created[HA_DASH_MAX_PAGES] = { NULL, NULL, NULL };
static const int ha_page_idx[HA_DASH_MAX_PAGES] = {
    PAGE_IDX_HA, PAGE_IDX_HA2, PAGE_IDX_HA3
};

static lv_obj_t *ha_ops_get_obj0(void) { return ha_obj[0]; }
static lv_obj_t *ha_ops_get_obj1(void) { return ha_obj[1]; }
static lv_obj_t *ha_ops_get_obj2(void) { return ha_obj[2]; }
static lv_obj_t *ha_create0(lv_obj_t *parent) { return ha_page_create(parent, 0); }
static lv_obj_t *ha_create1(lv_obj_t *parent) { return ha_page_create(parent, 1); }
static lv_obj_t *ha_create2(lv_obj_t *parent) { return ha_page_create(parent, 2); }
static bool ha_avail0(void) { return app_config_get()->ha_enabled && ha_obj[0] != NULL; }
static bool ha_avail1(void) { return app_config_get()->ha_enabled && ha_page_get_count() >= 2 && ha_obj[1] != NULL; }
static bool ha_avail2(void) { return app_config_get()->ha_enabled && ha_page_get_count() >= 3 && ha_obj[2] != NULL; }

static const page_ops_t s_ha_page_ops[HA_DASH_MAX_PAGES] = {
    { .create = ha_create0, .destroy = NULL, .get_obj = ha_ops_get_obj0,
      .show = ha_page_show, .hide = ha_page_hide, .apply_theme = ha_page_apply_theme,
      .is_available = ha_avail0 },
    { .create = ha_create1, .destroy = NULL, .get_obj = ha_ops_get_obj1,
      .show = ha_page_show, .hide = ha_page_hide, .apply_theme = ha_page_apply_theme,
      .is_available = ha_avail1 },
    { .create = ha_create2, .destroy = NULL, .get_obj = ha_ops_get_obj2,
      .show = ha_page_show, .hide = ha_page_hide, .apply_theme = ha_page_apply_theme,
      .is_available = ha_avail2 },
};

/* OctoPrint 3D Printer page — always at PAGE_IDX_OCTOPRINT (6), excluded from
 * indicators. octoprint_obj is NULL when disabled (same NULL-when-disabled
 * pattern as JSON). */
static lv_obj_t *octoprint_obj = NULL;
static lv_obj_t *octoprint_page_created = NULL;  /* NULL until the feature is first enabled */

static lv_obj_t *octoprint_ops_get_obj(void) { return octoprint_obj; }

static const page_ops_t s_octoprint_page_ops = {
    .create       = octoprint_page_create,
    .destroy      = NULL,
    .get_obj      = octoprint_ops_get_obj,
    .show         = NULL,
    .hide         = NULL,
    .apply_theme  = octoprint_page_apply_theme,
    .is_available = NULL,
};

/* ADS-B page — always at PAGE_IDX_ADSB, excluded from indicators. The page
 * module owns its own root pointer and its own is_available (root exists AND
 * flights_enabled), so adsb_obj here is only the optional_page_set_enabled
 * bookkeeping slot; every dispatcher reads the ops instead. */
static lv_obj_t *adsb_obj = NULL;
static lv_obj_t *adsb_page_created = NULL;  /* NULL until the feature is first enabled */

/* Spotify page — always at PAGE_IDX_SPOTIFY (1), excluded from indicators */
lv_obj_t *spotify_obj = NULL;
static lv_obj_t *spotify_page_created = NULL;  /* NULL until the feature is first enabled */

/* ── Spotify page registry ops (Task 4.7 wave P7b) ──
 * Same NULL-when-disabled pattern as AllSky above; show/hide route to the
 * existing idle-timer lifecycle callbacks. */
static lv_obj_t *spotify_ops_get_obj(void) { return spotify_obj; }

static const page_ops_t s_spotify_page_ops = {
    .create       = spotify_page_create,
    .destroy      = NULL,
    .get_obj      = spotify_ops_get_obj,
    .show         = nina_spotify_on_show,
    .hide         = nina_spotify_on_hide,
    .apply_theme  = spotify_page_apply_theme,
    .is_available = NULL,
};

/* Clock page — always at PAGE_IDX_CLOCK (2), always present */
lv_obj_t *clock_obj = NULL;

/* ── Clock page registry ops (Task 4.7 / retro 4.7, wave P7a proof) ──
 * Thunks over the existing clock_page_* functions; get_obj reads the
 * clock_obj global above (clock_obj lives here, not in nina_clock.c). */
static lv_obj_t *clock_ops_get_obj(void) { return clock_obj; }

static const page_ops_t s_clock_page_ops = {
    .create       = clock_page_create,
    .destroy      = NULL,   /* clock page is never destroyed, always present */
    .get_obj      = clock_ops_get_obj,
    .show         = clock_page_on_show,
    .hide         = clock_page_on_hide,
    .apply_theme  = clock_page_apply_theme,
    .is_available = NULL,   /* NULL = derive from get_obj() != NULL (always available) */
};

/* ── Image pages — PAGE_IDX_IMG_GOES..PAGE_IDX_IMG_CLOUDS, one spine, six
 * instances (ui/nina_image_page.h). Same NULL-when-disabled pattern as the
 * other optional pages: img_obj[s] is NULL while the source is disabled,
 * img_created[s] is NULL until its first enable. The registry ops show/hide
 * hooks are the page-gate for that instance's poller (image_page_set_active). */
static lv_obj_t *img_obj[IMG_SRC_COUNT];
static lv_obj_t *img_created[IMG_SRC_COUNT];

/* Custom Image is navigable only with a URL configured: the registry says so
 * (page_ref_is_available) and the dashboard/swipe/BOOT/arbiter must agree, or
 * a swipe lands on a page that toasts "Failed to load image" every interval. */
static bool img_custom_available(void) {
    return img_obj[IMG_SRC_CUSTOM] != NULL && app_config_get()->custom_image_url[0] != '\0';
}

#define IMG_PAGE_OPS(fn, SRC, AVAIL) \
    static lv_obj_t *fn##_create(lv_obj_t *parent) { return image_page_create(image_page_get(SRC), parent); } \
    static lv_obj_t *fn##_get_obj(void) { return img_obj[SRC]; } \
    static void fn##_show(void) { image_page_set_active(image_page_get(SRC), true); } \
    static void fn##_hide(void) { image_page_set_active(image_page_get(SRC), false); } \
    static void fn##_theme(void) { image_page_apply_theme(image_page_get(SRC)); } \
    static const page_ops_t fn##_ops = { fn##_create, NULL, fn##_get_obj, fn##_show, fn##_hide, fn##_theme, AVAIL };
IMG_PAGE_OPS(img_goes,   IMG_SRC_GOES,   NULL)
IMG_PAGE_OPS(img_moon,   IMG_SRC_MOON,   NULL)
IMG_PAGE_OPS(img_solar,  IMG_SRC_SOLAR,  NULL)
IMG_PAGE_OPS(img_custom, IMG_SRC_CUSTOM, img_custom_available)
IMG_PAGE_OPS(img_radar,  IMG_SRC_RADAR,  NULL)
IMG_PAGE_OPS(img_clouds, IMG_SRC_CLOUDS, NULL)
#undef IMG_PAGE_OPS

static const page_ops_t *const s_img_ops[IMG_SRC_COUNT] = {
    &img_goes_ops, &img_moon_ops, &img_solar_ops, &img_custom_ops, &img_radar_ops,
    &img_clouds_ops
};
static const page_ref_t s_img_ref[IMG_SRC_COUNT] = {
    PAGE_REF_IMG_GOES, PAGE_REF_IMG_MOON, PAGE_REF_IMG_SOLAR, PAGE_REF_IMG_CUSTOM,
    PAGE_REF_RADAR, PAGE_REF_CLOUDS
};

/* Summary page — at PAGE_IDX_SUMMARY, excluded from indicators */
static lv_obj_t *summary_obj = NULL;

/* ── Summary page registry ops (Task 4.7 wave P7b) ──
 * Summary is always present (never disabled/NULL'd), so get_obj simply
 * returns summary_obj and is_available derives to "always true" once created.
 * show/hide route to the bar-interpolation timer lifecycle (the 200 ms timer
 * must not run off-screen); summary_page_update() still runs from
 * data_update_task on its own poll cadence, not on page-show.
 * Declared here rather than in nina_summary.h: this file is the only caller. */
void summary_page_on_show(void);
void summary_page_on_hide(void);

static lv_obj_t *summary_ops_get_obj(void) { return summary_obj; }

static const page_ops_t s_summary_page_ops = {
    .create       = summary_page_create,
    .destroy      = NULL,
    .get_obj      = summary_ops_get_obj,
    .show         = summary_page_on_show,
    .hide         = summary_page_on_hide,
    .apply_theme  = summary_page_apply_theme,
    .is_available = NULL,
};

/* Settings page — at SETTINGS_PAGE_IDX(page_count), excluded from indicators */
static lv_obj_t *settings_obj = NULL;

/* System info page — at SYSINFO_PAGE_IDX(page_count), excluded from indicators */
static lv_obj_t *sysinfo_obj = NULL;

/* ── System info page registry ops (Task 4.7 wave P7b) ──
 * The pre-ops show_page_at() branch refreshed stats every time the page
 * became visible (sysinfo_page_refresh()); fold that into the show thunk so
 * ops-driven show reproduces the exact same on-show behavior. */
static lv_obj_t *sysinfo_ops_get_obj(void) { return sysinfo_obj; }
static void sysinfo_ops_show(void) { sysinfo_page_refresh(); }

static const page_ops_t s_sysinfo_page_ops = {
    .create       = sysinfo_page_create,
    .destroy      = NULL,
    .get_obj      = sysinfo_ops_get_obj,
    .show         = sysinfo_ops_show,
    .hide         = NULL,
    .apply_theme  = sysinfo_page_apply_theme,
    .is_available = NULL,
};
int total_page_count = 0;   /* page_count + EXTRA_PAGES (allsky + spotify + clock + 6 image pages + json + ha + octoprint + adsb + summary + settings + sysinfo) */

/* Private state */
static lv_obj_t *scr_dashboard = NULL;
static lv_obj_t *main_cont = NULL;

/* ── Swipe preview + global screen indicator ──────────────────────────
 * The bottom indicator shows every navigable page in swipe order (tiny dots,
 * the current page elongated like HomeTiles). A short floating preview panel
 * appears during a swipe gesture, showing the page order around the new page
 * with a small stylized thumbnail for each screen. */
#define DASH_NAV_MAX            PAGE_REF_ID_MAX
#define SWIPE_PREVIEW_MAX_CARDS 5
#define SWIPE_PREVIEW_CARD_SEL_W 134
#define SWIPE_PREVIEW_CARD_SEL_H 128
#define SWIPE_PREVIEW_CARD_NEI_W 110
#define SWIPE_PREVIEW_CARD_NEI_H 114
#define SWIPE_PREVIEW_CARD_OUT_W 96
#define SWIPE_PREVIEW_CARD_OUT_H 100
#define SWIPE_PREVIEW_GAP       10
#define SWIPE_PREVIEW_DOCK_PAD_X 16
#define SWIPE_PREVIEW_DOCK_PAD_T 14
#define SWIPE_PREVIEW_DOCK_GAP 8
#define SWIPE_PREVIEW_FOOTER_H 22
/* 1 px top border + pad_t + cards + gap + footer + 8 px visible bottom. */
#define SWIPE_PREVIEW_DOCK_VIS_H 181
/* Extend below the screen edge so the bottom corners stay clipped flat. */
#define SWIPE_PREVIEW_DOCK_EXTRA_B 24
#define SWIPE_PREVIEW_DOCK_H (SWIPE_PREVIEW_DOCK_VIS_H + SWIPE_PREVIEW_DOCK_EXTRA_B)
#define SWIPE_PREVIEW_MIN_W     440
#define SWIPE_PREVIEW_HOLD_MS   650
#define SWIPE_PREVIEW_IN_MS     130
#define SWIPE_PREVIEW_OUT_MS    150
#define SWIPE_PREVIEW_RISE_PX   26
/* Force prompt frames while the dock animates (the project default cadence). */
#define SWIPE_PREVIEW_REFR_PERIOD_MS 16

typedef struct {
    page_ref_t ref;
    int page_idx;
    const char *label;
} nav_page_item_t;

// Page dots (global swipe-order indicator + dock footer rail)
typedef struct {
    lv_obj_t *dots[DASH_NAV_MAX];
    lv_obj_t *pill;
    int count;
} dot_rail_t;

typedef struct {
    dot_rail_t *rail;
    int from;
    int to;
    float p0;
    float p1;
} dot_rail_motion_t;

static lv_obj_t *indicator_cont = NULL;
static lv_timer_t *auto_theme_timer = NULL;
static bool s_auto_theme_light = false;
static void auto_theme_tick_cb(lv_timer_t *t) {
    (void)t;
    const app_config_t *cfg = app_config_get();
    if (!cfg || cfg->theme_index != 10) return;
    bool now_light = themes_get(10)->is_light;
    if (now_light != s_auto_theme_light) {
        s_auto_theme_light = now_light;
        nina_dashboard_apply_theme(10);
    }
}
static dot_rail_t indicator_rail;
static int indicator_active_pos = -1;
static page_ref_t indicator_refs[DASH_NAV_MAX];
static int indicator_count = 0;
static dot_rail_t preview_rail;
static dot_rail_motion_t s_rail_motion;

// Swipe preview overlay
static lv_obj_t *swipe_preview_layer = NULL;
static lv_obj_t *swipe_preview_panel = NULL;
static lv_timer_t *swipe_preview_timer = NULL;
static bool swipe_preview_visible = false;
static int swipe_preview_last_active = -1;

// Swipe callback
static nina_page_change_cb_t page_change_cb = NULL;

/* Defined in nina_dashboard_update.c (no shared header for it; this file is
 * the only caller). Clears that file's disconnect-repaint edge gate for a slot
 * whose widgets were just recreated. */
void nina_dashboard_invalidate_disconnect_gate(int instance);

static void update_indicators(void);
static void swipe_preview_show(void);
static void swipe_preview_dismiss(void);
static void swipe_preview_gesture_cb(lv_event_t *e);
static void layout_cycle_tick_cb(lv_timer_t *t);
static void fade_anim_cb(void *obj, int32_t v);
static bool layout_uses_round_overlay(uint8_t layout);
static void rms_click_cb(lv_event_t *e);
static void hfr_click_cb(lv_event_t *e);
static void exposure_arc_click_cb(lv_event_t *e);
static void flip_click_cb(lv_event_t *e);
static void stars_click_cb(lv_event_t *e);   /* square bento grid + NINA_TAP_STARS seam */
static void sequence_click_cb(lv_event_t *e);
static void filter_click_cb(lv_event_t *e);
static void autofocus_long_press_cb(lv_event_t *e);
static void session_stats_click_cb(lv_event_t *e);

/* Strip http(s)://, path, and domain from URL, then sentence case */
void extract_host_from_url(const char *url, char *out, size_t out_size) {
    if (out_size == 0) return;

    const char *start = url;
    if (strncmp(start, "https://", 8) == 0) start += 8;
    else if (strncmp(start, "http://", 7) == 0) start += 7;

    const char *end = start;
    while (*end && *end != '/' && *end != ':' && *end != '.') end++;

    int len = (int)(end - start);
    if (len <= 0) { out[0] = '\0'; return; }
    if ((size_t)len >= out_size) len = (int)(out_size - 1);

    memcpy(out, start, (size_t)len);
    out[len] = '\0';

    if (out[0] >= 'a' && out[0] <= 'z') out[0] -= 32;
    for (int i = 1; i < len; i++) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] += 32;
    }
}

/* (Re)init styles from the active theme */
static void update_styles(void) {
    ui_styles_update(current_theme);
}

lv_obj_t *create_bento_box(lv_obj_t *parent) {
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_add_style(box, &style_bento_box, 0);
    ui_styles_set_widget_draw_cbs(box);
    return box;
}

lv_obj_t *create_small_label(lv_obj_t *parent, const char *text) {
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_add_style(label, &style_label_small, 0);
    lv_label_set_text(label, text);
    return label;
}

lv_obj_t *create_value_label(lv_obj_t *parent) {
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_add_style(label, &style_value_large, 0);
    lv_label_set_text(label, "--");
    return label;
}

/*
 * Page index convention (see PAGE_IDX_* / NINA_PAGE_OFFSET / EXTRA_PAGES in nina_dashboard_internal.h):
 *   PAGE_IDX_ALLSKY        (0)                  = AllSky page
 *   PAGE_IDX_SPOTIFY       (1)                  = Spotify page
 *   PAGE_IDX_CLOCK         (2)                  = Clock page (always present)
 *   PAGE_IDX_IMG_GOES      (3)                  = Image page: GOES
 *   PAGE_IDX_IMG_MOON      (4)                  = Image page: Moon
 *   PAGE_IDX_IMG_SOLAR     (5)                  = Image page: Solar
 *   PAGE_IDX_IMG_CUSTOM    (6)                  = Image page: Custom Image
 *   PAGE_IDX_IMG_RADAR     (7)                  = Image page: Weather Radar
 *   PAGE_IDX_IMG_CLOUDS    (8)                  = Image page: Clouds (GOES GeoColor)
 *   PAGE_IDX_JSON          (9)                  = JSON Display page
 *   PAGE_IDX_HA            (10)                 = Home Assistant page 1
 *   PAGE_IDX_OCTOPRINT     (11)                 = OctoPrint 3D Printer page
 *   PAGE_IDX_ADSB          (12)                 = ADS-B aircraft page
 *   PAGE_IDX_SUMMARY       (13)                 = summary page
 *   NINA_PAGE_OFFSET .. NINA_PAGE_OFFSET+pc-1   = NINA instance pages  (pages[idx - NINA_PAGE_OFFSET])
 *   SETTINGS_PAGE_IDX(pc)                       = settings page
 *   SYSINFO_PAGE_IDX(pc)                        = sysinfo page
 *   PAGE_IDX_HA2           (19)                 = Home Assistant page 2
 *   PAGE_IDX_HA3           (20)                 = Home Assistant page 3
 *   total_page_count                            = page_count + EXTRA_PAGES
 */

/* Absolute page index -> NINA instance index, or -1 if not a NINA page.
 * Fixed identity: page NINA_PAGE_OFFSET + i is always instance i. */
static int abs_page_to_instance(int idx) {
    int inst = idx - NINA_PAGE_OFFSET;
    if (inst < 0 || inst >= MAX_NINA_INSTANCES) return -1;
    return inst;
}

/* Absolute page index -> registry page_ref id, or PAGE_REF_ID_MAX if the page
 * has not (yet) opted into ops-based dispatch. Only pages registered via
 * page_registry_set_ops() need an entry here; unmapped indices fall through
 * to the hardcoded branches below unchanged. */
static page_ref_t page_idx_to_ref_id(int idx) {
    if (idx == PAGE_IDX_CLOCK) return PAGE_REF_CLOCK;
    if (idx == PAGE_IDX_SUMMARY) return PAGE_REF_SUMMARY;
    if (idx == PAGE_IDX_ALLSKY) return PAGE_REF_ALLSKY;
    if (idx == PAGE_IDX_SPOTIFY) return PAGE_REF_SPOTIFY;
    if (idx == PAGE_IDX_JSON) return PAGE_REF_JSON;
    if (idx == PAGE_IDX_HA) return PAGE_REF_HA;
    if (idx == PAGE_IDX_HA2) return PAGE_REF_HA2;
    if (idx == PAGE_IDX_HA3) return PAGE_REF_HA3;
    if (idx == PAGE_IDX_OCTOPRINT) return PAGE_REF_OCTOPRINT;
    if (idx == PAGE_IDX_ADSB) return PAGE_REF_ADSB;
    if (PAGE_IDX_IS_IMAGE(idx)) return s_img_ref[PAGE_IDX_TO_IMG_SRC(idx)];
    if (idx == SYSINFO_PAGE_IDX(page_count)) return PAGE_REF_SYSINFO;
    return PAGE_REF_ID_MAX;
}

/* Registry id for HA sub-page p (0..2). HA1 keeps the legacy id. */
static page_ref_t page_ref_ha_for_subpage(int p) {
    if (p == 1) return PAGE_REF_HA2;
    if (p == 2) return PAGE_REF_HA3;
    return PAGE_REF_HA;
}

/* Ops-driven variants of the get_obj/hide/show dispatchers. Returns true if
 * the page at idx has registered ops and was handled; false to fall back to
 * the hardcoded branches. */
static bool ops_get_obj(int idx, lv_obj_t **obj_out) {
    page_ref_t rid = page_idx_to_ref_id(idx);
    if (rid >= PAGE_REF_ID_MAX) return false;
    const page_ops_t *ops = page_registry_get_ops(rid);
    if (!ops) return false;
    /* Optional availability veto (page_registry.h): a page may exist but be
     * un-navigable right now (Custom Image with no URL configured). */
    if (ops->is_available && !ops->is_available()) {
        *obj_out = NULL;
        return true;
    }
    *obj_out = ops->get_obj();
    return true;
}

static bool ops_hide(int idx) {
    page_ref_t rid = page_idx_to_ref_id(idx);
    if (rid >= PAGE_REF_ID_MAX) return false;
    const page_ops_t *ops = page_registry_get_ops(rid);
    if (!ops) return false;
    /* Matches the pre-ops branch shape exactly: both the hide flag and the
     * on-hide callback are gated on the object actually existing. */
    lv_obj_t *obj = ops->get_obj();
    if (obj) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        if (ops->hide) ops->hide();
    }
    return true;
}

static bool ops_show(int idx) {
    page_ref_t rid = page_idx_to_ref_id(idx);
    if (rid >= PAGE_REF_ID_MAX) return false;
    const page_ops_t *ops = page_registry_get_ops(rid);
    if (!ops) return false;
    /* Matches the pre-ops branch shape exactly: both the clear-hidden flag
     * and the on-show callback are gated on the object actually existing. */
    lv_obj_t *obj = ops->get_obj();
    if (obj) {
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
        if (ops->show) ops->show();
    }
    return true;
}

/* Ops-driven apply_theme dispatcher helper. Returns true (handled) if @p idx
 * has registered ops, calling ops->apply_theme() unconditionally — the
 * per-page apply_theme functions already NULL-guard their own module-level
 * page pointer internally, so re-theming a currently-disabled/hidden page is
 * a safe no-op, matching how summary/sysinfo already re-theme unconditionally
 * today. Returns false (not handled) if @p idx has no registered ops, so the
 * caller can fall back to its hardcoded branch. */
static bool ops_apply_theme(int idx) {
    page_ref_t rid = page_idx_to_ref_id(idx);
    if (rid >= PAGE_REF_ID_MAX) return false;
    const page_ops_t *ops = page_registry_get_ops(rid);
    if (!ops) return false;
    if (ops->apply_theme) ops->apply_theme();
    return true;
}

/* Hide the page object at the given index */
static void hide_page_at(int idx) {
    /* Ported pages (AllSky, Spotify, Clock, Image Display, Summary, Sysinfo)
     * are handled entirely by their registered ops. Only the NINA instance
     * band and the Settings modal remain as hardcoded fallback branches. */
    if (ops_hide(idx)) return;
    if (abs_page_to_instance(idx) >= 0) {
        int inst = abs_page_to_instance(idx);
        if (nina_slot_available[inst] && pages[inst].page) {
            lv_obj_add_flag(pages[inst].page, LV_OBJ_FLAG_HIDDEN);
            /* Stop the 200 ms arc interpolation while the page is off-screen
             * (same rule as the clock/spotify/summary timers). */
            if (pages[inst].arc_timer) lv_timer_pause(pages[inst].arc_timer);
            /* A capture layout keeps its decoded picture alive only while
             * visible. */
            if (nina_layout_uses_capture(pages[inst].layout)) {
                nina_layout_image_release_capture(inst);
            }
        }
    }
    else if (idx == SETTINGS_PAGE_IDX(page_count) && settings_obj) {
        settings_hub_destroy();
        settings_obj = NULL;
        /* Settings is a modal surface — unfreeze the arbiter on destroy. */
        nav_arbiter_notify_modal_close(esp_timer_get_time() / 1000);
    }
}

/* Show the page object at the given index */
static void show_page_at(int idx) {
    /* Ported pages route through ops (see hide_page_at note above). */
    if (ops_show(idx)) return;
    if (abs_page_to_instance(idx) >= 0) {
        int inst = abs_page_to_instance(idx);
        if (nina_slot_available[inst] && pages[inst].page) {
            lv_obj_clear_flag(pages[inst].page, LV_OBJ_FLAG_HIDDEN);
            /* Resume + fire now: an exposure that advanced while the page was
             * hidden re-anchors on this tick instead of after up to 200 ms. */
            if (pages[inst].arc_timer) {
                lv_timer_resume(pages[inst].arc_timer);
                lv_timer_ready(pages[inst].arc_timer);
            }
        }
    }
    else if (idx == SETTINGS_PAGE_IDX(page_count)) {
        if (!settings_obj) {
            settings_obj = settings_hub_create(main_cont);
            /* Settings is a modal surface — freeze the arbiter on create.
             * Paired with the close in hide_page_at()'s destroy branch. */
            nav_arbiter_notify_modal_open();
        }
        lv_obj_clear_flag(settings_obj, LV_OBJ_FLAG_HIDDEN);
        settings_hub_refresh();
    }
}

static lv_obj_t *get_page_obj(int idx) {
    /* Ported pages route through ops (see hide_page_at note above); the ops
     * get_obj itself returns NULL when an optional page is disabled. */
    lv_obj_t *ops_obj = NULL;
    if (ops_get_obj(idx, &ops_obj)) return ops_obj;
    if (abs_page_to_instance(idx) >= 0) {
        int inst = abs_page_to_instance(idx);
        return (nina_slot_available[inst] && pages[inst].page) ? pages[inst].page : NULL;
    }
    if (idx == SETTINGS_PAGE_IDX(page_count) && settings_obj) return settings_obj;
    return NULL;
}

/* True if @p idx can be navigated to right now, i.e. its backing LVGL object
 * exists. Covers every unavailable case with one test: an optional feature page
 * that is disabled (or not yet created), an unavailable NINA slot, and any index
 * with no object at all. Settings is the sole exception — it is created on
 * demand by show_page_at(), so it is always navigable. */
static bool page_is_navigable(int idx) {
    if (idx == SETTINGS_PAGE_IDX(page_count)) return true;
    /* Summary is only reachable while at least one NINA rig is usable. */
    if (idx == PAGE_IDX_SUMMARY && nina_available_count == 0) return false;
    if (idx == PAGE_IDX_HA2 && ha_page_get_count() < 2) return false;
    if (idx == PAGE_IDX_HA3 && ha_page_get_count() < 3) return false;
    return get_page_obj(idx) != NULL;
}

bool nina_dashboard_page_is_available(int page_idx) {
    /* A page is available iff its backing object exists. Optional pages
     * (AllSky/Spotify/image pages) have NULL objects when disabled, and NINA
     * indices beyond page_count resolve to NULL as well. HA2/HA3 additionally
     * need the configured HA sub-page count. */
    if (page_idx == PAGE_IDX_HA2 && ha_page_get_count() < 2) return false;
    if (page_idx == PAGE_IDX_HA3 && ha_page_get_count() < 3) return false;
    return get_page_obj(page_idx) != NULL;
}

/* Set theme colors on all widgets in a page */
static void apply_theme_to_page(dashboard_page_t *p) {
    if (!p->page || !current_theme) return;

    int gb = app_config_get()->color_brightness;

    /* Layout 1 has none of the arc-path widgets below. Re-theme the
     * layout body plus the shared empty state, then stop. */
    if (p->layout != 0) {
        nina_layout_alt_apply_theme(p);
        nina_subbar_apply_theme(&p->subbar);
        if (p->empty_state_cont) {
            nina_empty_state_apply_theme(p->empty_state_cont, current_theme, gb);
        }
        return;
    }

#if CONFIG_NINA_FAMILY_ROUND
    /* Round layout 0 keeps every classic widget below AND carries the shared
     * picture overlay, so it needs both re-toned. The square bento grid never
     * reaches this call: layout_uses_round_overlay() is false on that family. */
    if (layout_uses_round_overlay(p->layout)) nina_round_overlay_apply_theme(p);
#endif

    if (p->lbl_instance_name) {
        uint32_t glow_color;
        if (theme_is_red_night(current_theme)) {
            glow_color = app_config_apply_brightness(
                p->nina_connected ? current_theme->text_color : current_theme->label_color, gb);
        } else {
            glow_color = app_config_apply_brightness(
                p->nina_connected ? 0x4ade80 : 0xf87171, gb);
        }
        lv_obj_set_style_text_color(p->lbl_instance_name, lv_color_hex(glow_color), 0);
    }

    if (p->lbl_target_name) lv_obj_set_style_text_color(p->lbl_target_name, lv_color_hex(app_config_apply_brightness(current_theme->target_name_color, gb)), 0);

    if (p->lbl_seq_container) lv_obj_set_style_text_color(p->lbl_seq_container, lv_color_hex(app_config_apply_brightness(current_theme->header_text_color, gb)), 0);
    /* The radial board draws the step in the header colour (mockup); the bento
     * grid draws it in the text colour. ring_exposure is the round marker. */
    if (p->lbl_seq_step) lv_obj_set_style_text_color(p->lbl_seq_step, lv_color_hex(app_config_apply_brightness(p->ring_exposure ? current_theme->header_text_color : current_theme->text_color, gb)), 0);

    if (p->arc_exposure) {
        /* The bento arc hides its track against the card; the rim ring shows
         * one, so it keeps the flat dark track the board draws. */
        uint32_t track = p->ring_exposure ? 0x161616 : current_theme->bg_main;
        lv_obj_set_style_arc_color(p->arc_exposure, lv_color_hex(track), LV_PART_MAIN);
        lv_obj_set_style_arc_opa(p->arc_exposure, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_shadow_width(p->arc_exposure, 0, LV_PART_INDICATOR);
    }

    if (p->lbl_loop_count) lv_obj_set_style_text_color(p->lbl_loop_count, lv_color_hex(app_config_apply_brightness(current_theme->label_color, gb)), 0);
    if (p->lbl_filter_done_header) lv_obj_set_style_text_color(p->lbl_filter_done_header, lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), 0);

    if (p->lbl_rms_title) lv_obj_set_style_text_color(p->lbl_rms_title, lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), 0);
    if (p->lbl_hfr_title) lv_obj_set_style_text_color(p->lbl_hfr_title, lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), 0);
    if (p->lbl_flip_title) lv_obj_set_style_text_color(p->lbl_flip_title, lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), 0);
    if (p->lbl_stars_header) lv_obj_set_style_text_color(p->lbl_stars_header, lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), 0);
    if (p->lbl_target_time_header) lv_obj_set_style_text_color(p->lbl_target_time_header, lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), 0);

    if (p->lbl_rms_value) lv_obj_set_style_text_color(p->lbl_rms_value, lv_color_hex(app_config_apply_brightness(current_theme->rms_color, gb)), 0);
    if (p->lbl_hfr_value) lv_obj_set_style_text_color(p->lbl_hfr_value, lv_color_hex(app_config_apply_brightness(current_theme->hfr_color, gb)), 0);

    for (int i = 0; i < MAX_POWER_WIDGETS; i++) {
        if (p->lbl_pwr_title[i]) lv_obj_set_style_text_color(p->lbl_pwr_title[i], lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), 0);
    }

    /* Round shape handles (radial board 1). All NULL on square. */
    if (p->subbar.cont) nina_subbar_apply_theme(&p->subbar);
    if (p->alt.lbl_target) {
        lv_obj_set_style_text_color(p->alt.lbl_target,
            lv_color_hex(app_config_apply_brightness(current_theme->target_name_color, gb)), 0);
    }
    if (p->alt.lbl_elapsed) {
        lv_obj_set_style_text_color(p->alt.lbl_elapsed,
            lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), 0);
    }
    if (p->alt.lbl_unit) {
        lv_obj_set_style_text_color(p->alt.lbl_unit,
            lv_color_hex(app_config_apply_brightness(current_theme->label_color, gb)), 0);
    }
    if (p->ring_flip_tick) {
        lv_obj_set_style_arc_color(p->ring_flip_tick,
            lv_color_hex(app_config_apply_brightness(current_theme->text_color, gb)), LV_PART_MAIN);
    }
    if (p->rms_chart && p->rms_ser) {
        lv_chart_set_series_color(p->rms_chart, p->rms_ser,
            lv_color_hex(app_config_apply_brightness(current_theme->rms_color, gb)));
    }
    if (p->hfr_chart && p->hfr_ser) {
        lv_chart_set_series_color(p->hfr_chart, p->hfr_ser,
            lv_color_hex(app_config_apply_brightness(current_theme->hfr_color, gb)));
    }

    if (p->empty_state_cont) {
        nina_empty_state_apply_theme(p->empty_state_cont, current_theme, gb);
    }
}

const theme_t *nina_dashboard_get_current_theme(void) {
    return current_theme;
}

const theme_t *nina_dashboard_get_theme(void) {
    return nina_dashboard_get_current_theme();
}

void nina_dashboard_apply_theme(int theme_index) {
    current_theme = themes_get(theme_index);
    update_styles();

    if (!scr_dashboard) return;

    if (main_cont) {
        lv_obj_set_style_bg_color(main_cont, lv_color_hex(current_theme->bg_main), 0);
    }

    lv_obj_report_style_change(&style_bento_box);
    lv_obj_report_style_change(&style_label_small);
    lv_obj_report_style_change(&style_value_large);
    lv_obj_report_style_change(&style_header_gradient);

    for (int i = 0; i < page_count; i++) {
        apply_theme_to_page(&pages[i]);
    }

    /* Ported pages re-theme through registry ops. Each page's apply_theme
     * NULL-guards its own module state internally, so re-theming a currently
     * disabled optional page (AllSky/Spotify/image pages) is safe — and
     * keeps the hidden-but-created page current so a later re-enable shows
     * the correct theme. Settings stays hand-dispatched (modal, lazy). */
    ops_apply_theme(PAGE_IDX_ALLSKY);
    ops_apply_theme(PAGE_IDX_JSON);
    ops_apply_theme(PAGE_IDX_HA);
    ops_apply_theme(PAGE_IDX_HA2);
    ops_apply_theme(PAGE_IDX_HA3);
    ops_apply_theme(PAGE_IDX_OCTOPRINT);
    ops_apply_theme(PAGE_IDX_ADSB);
    ops_apply_theme(PAGE_IDX_SPOTIFY);
    ops_apply_theme(PAGE_IDX_CLOCK);
    for (int s = 0; s < IMG_SRC_COUNT; s++) ops_apply_theme(PAGE_IDX_IMG_GOES + s);
    ops_apply_theme(PAGE_IDX_SUMMARY);
    if (settings_obj) settings_hub_apply_theme();
    ops_apply_theme(SYSINFO_PAGE_IDX(page_count));
    nina_graph_overlay_apply_theme();
    nina_info_overlay_apply_theme();
    nina_net_debug_apply_theme();
    nina_thumbnail_apply_theme();
    nina_toast_apply_theme();
    nina_alerts_apply_theme();
    nina_safety_apply_theme();
    nina_ota_prompt_apply_theme();
    nina_wait_overlay_apply_theme();

    update_indicators();

    lv_obj_invalidate(scr_dashboard);
}

/* Go back to summary page when bottom row is clicked. Bound directly on the
 * square power row and, via nina_dashboard_bind_tap(NINA_TAP_POWER), on any
 * other layout's own power/status row on either family. */
static void bottom_row_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    /* Task 4.1 / 6.1: route this USER tap through the arbiter like the other
     * USER-nav sites (swipe, button, /api/page, summary card). Commit
     * immediately for instant feedback AND record a USER claim so the grace
     * window protects it from being overridden by the next resolve(). */
    nina_dashboard_show_page_user(PAGE_IDX_SUMMARY);
    nav_arbiter_submit_user(PAGE_IDX_SUMMARY, esp_timer_get_time() / 1000);
}

/* Shared page furniture every layout gets: the amber "Last update" stale label,
 * the >2 min dim overlay and the branded disconnected empty state. Built after
 * the layout body so it floats above it. */
static void create_page_overlays(dashboard_page_t *p, int page_index);

/* Resolve a stored nina_layout to one this binary can actually draw.
 *
 * Layouts 2 to 4 exist only in the round build, so the square build resolves
 * them to the Dashboard HERE, at page-build time, and never rewrites the stored
 * value: a board moved back to a round panel gets the user's choice again.
 * Layouts 8 and 9 draw on both families. */
static uint8_t layout_for_family(uint8_t stored) {
#if CONFIG_NINA_FAMILY_ROUND
    /* Round draws 0, 2, 4, 5, 7, 8 and 9. Image-forward (1) is a square board
     * and 3 and 6 are retired ids, so all three fall back to the Dashboard here. */
    return (stored == 2 || stored == 4 || stored == 5 || stored == 7 ||
            stored == 8 || stored == 9) ? stored : 0;
#else
    /* Square draws 0, 1, 5, 7, 8 and 9. */
    return (stored == 1 || stored == 5 || stored == 7 ||
            stored == 8 || stored == 9) ? stored : 0;
#endif
}

/* Layout cycle: per-instance position in nina_layout_list[] and the seconds
 * that layout has been on screen. RAM only, 0 at boot, never saved. Touched
 * only under the LVGL lock (the cycle timer, rebuild_slot and the reset). */
static uint8_t  s_cycle_pos[MAX_NINA_INSTANCES];
static uint16_t s_cycle_elapsed_s[MAX_NINA_INSTANCES];
static lv_timer_t *s_cycle_timer = NULL;

/* Fill @p out with the list entries this family can draw, in list order, and
 * return how many there are. An entry is drawable when layout_for_family()
 * keeps it as is; 0xFF (empty) never is. */
static int layout_cycle_drawable(const app_config_t *cfg, int inst,
                                 uint8_t out[NINA_LAYOUT_LIST_MAX]) {
    int n = 0;
    for (int k = 0; k < NINA_LAYOUT_LIST_MAX; k++) {
        uint8_t e = cfg->nina_layout_list[inst][k];
        if (e == NINA_LAYOUT_LIST_EMPTY) continue;
        if (layout_for_family(e) == e) out[n++] = e;
    }
    return n;
}

/* The one place that decides which layout an instance page is built with. */
static uint8_t layout_for_instance(int inst) {
    const app_config_t *cfg = app_config_get();
    if (!cfg || inst < 0 || inst >= MAX_NINA_INSTANCES) return 0;
    uint8_t d[NINA_LAYOUT_LIST_MAX];
    int n = layout_cycle_drawable(cfg, inst, d);
    if (n == 0) return layout_for_family(cfg->nina_layout_list[inst][0]);
    return d[s_cycle_pos[inst] % n];
}

void nina_dashboard_layout_cycle_reset(int instance) {
    if (instance < 0 || instance >= MAX_NINA_INSTANCES) return;
    s_cycle_pos[instance] = 0;
    s_cycle_elapsed_s[instance] = 0;
}

/* True for a layout the shared round picture overlay is built for. Always false
 * on the square family, which has no overlay module. */
static bool layout_uses_round_overlay(uint8_t layout) {
#if CONFIG_NINA_FAMILY_ROUND
    /* Every round NINA board is a picture board, the Dashboard included. */
    return (layout == 0 || layout == 2 || layout == 4 || layout == 5 || layout == 7);
#else
    LV_UNUSED(layout);
    return false;
#endif
}

/* Build all widgets for one dashboard page.
 *
 * The per-instance layout (app_config_t::nina_layout[page_index]) decides what
 * goes inside the page root: 0 builds the arc bento grid below, 1 hands
 * the root to nina_layout_alt.h and returns. The arc-path widget pointers stay
 * NULL on layout 1 — every consumer must NULL-guard them. */
static void create_dashboard_page(dashboard_page_t *p, lv_obj_t *parent, int page_index) {
    memset(p, 0, sizeof(dashboard_page_t));

    p->layout = layout_for_instance(page_index);

    p->page = lv_obj_create(parent);
    lv_obj_remove_style_all(p->page);
    lv_obj_set_size(p->page, screen_size() - 2 * OUTER_PADDING, screen_size() - 2 * OUTER_PADDING);
    lv_obj_set_style_pad_gap(p->page, GRID_GAP, 0);

    /* A full-bleed layout negates the parent's padding, whatever it is (16 on
     * both families today). */
    const int parent_pad = lv_obj_get_style_pad_left(parent, 0);

    if (p->layout != 0) {
        /* Every capture layout is full-bleed: the picture reaches the screen
         * edge. Negate the parent main_cont's OUTER_PADDING, the same way the
         * six image pages do it (nina_image_page.c). Must happen before the
         * layout body so it builds against the real full-panel root. The
         * shared overlays created below inherit the full-screen size, which
         * is what a full-bleed page wants. */
        lv_obj_set_size(p->page, screen_size(), screen_size());
        lv_obj_set_pos(p->page, -parent_pad, -parent_pad);

        /* On a round capture layout the SPINE owns the picture: it has to exist
         * before the layout builds anything, so the layout's own objects and
         * the shared overlay both land on top of it, and it is the one object
         * that carries the view-cycle tap and the long-press preview. The
         * picture is never hidden, only made transparent, so the tap target
         * survives every view mode. */
        const bool round_ov = layout_uses_round_overlay(p->layout);
        if (round_ov) {
            p->alt.inst = page_index;
            p->alt.cap_img = lv_image_create(p->page);
            lv_obj_set_size(p->alt.cap_img, screen_size(), screen_size());
            lv_obj_center(p->alt.cap_img);
            lv_image_set_inner_align(p->alt.cap_img, LV_IMAGE_ALIGN_CENTER);
            lv_image_set_src(p->alt.cap_img, NULL);
            nina_dashboard_bind_tap(p->alt.cap_img, NINA_TAP_VIEW_CYCLE);
            nina_dashboard_bind_tap(p->alt.cap_img, NINA_TAP_CAPTURE_LONG);
        }

        switch (p->layout) {
            case 1: nina_layout_image_create(p, p->page, page_index); break;
#if CONFIG_NINA_FAMILY_ROUND
            case 2: nina_layout_halo_create(p, p->page, page_index); break;
            case 4: nina_layout_orbit_create(p, p->page, page_index); break;
#endif
            case 5: nina_layout_rail_create(p, p->page, page_index); break;
            case 7: nina_layout_rings_create(p, p->page, page_index); break;
            case 8: nina_layout_ground_create(p, p->page, page_index); break;
            case 9: nina_layout_skywords_create(p, p->page, page_index); break;
            default: break;   /* layout_for_family() cannot produce this */
        }

#if CONFIG_NINA_FAMILY_ROUND
        /* After the layout, so the crown, the rim arc and the readings plate
         * draw over the layout's readings-only page rather than under it. */
        if (round_ov) nina_round_overlay_create(p, p->page, page_index);
#endif
        create_page_overlays(p, page_index);
        /* A rebuild that kept the retained frame shows it again; the layouts
         * that own their own picture do this inside their create(). */
        if (round_ov) nina_layout_image_reattach_capture(page_index);
        /* A page with no picture yet opens on its readings composition. */
        nina_dashboard_refresh_view(page_index);
        return;
    }

#if CONFIG_NINA_FAMILY_ROUND
    /* Round Dashboard (radial board 1): full-bleed like every other round
     * board, because the rim rings reach past the inset square, and a picture
     * board like them since the user asked for one. Same sequencing as layouts
     * 2 and 4: the picture first so everything else lands on top of it, then
     * the board, then the shared overlay, then the shared furniture. The square
     * bento grid below is not compiled into the round binary. */
    lv_obj_set_size(p->page, screen_size(), screen_size());
    lv_obj_set_pos(p->page, -parent_pad, -parent_pad);
    p->alt.inst = page_index;
    p->alt.cap_img = lv_image_create(p->page);
    lv_obj_set_size(p->alt.cap_img, screen_size(), screen_size());
    lv_obj_center(p->alt.cap_img);
    lv_image_set_inner_align(p->alt.cap_img, LV_IMAGE_ALIGN_CENTER);
    lv_image_set_src(p->alt.cap_img, NULL);
    nina_dashboard_bind_tap(p->alt.cap_img, NINA_TAP_VIEW_CYCLE);
    nina_dashboard_bind_tap(p->alt.cap_img, NINA_TAP_CAPTURE_LONG);
    nina_layout_dashboard_round_create(p, p->page, page_index);
    nina_round_overlay_create(p, p->page, page_index);
    create_page_overlays(p, page_index);
    nina_layout_image_reattach_capture(page_index);
    nina_dashboard_refresh_view(page_index);
    return;
#else
    static lv_coord_t col_dsc[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    static lv_coord_t row_dsc[] = {
        LV_GRID_FR(2), LV_GRID_FR(1), LV_GRID_FR(2),
        LV_GRID_FR(2), LV_GRID_FR(2), LV_GRID_FR(2),
        LV_GRID_TEMPLATE_LAST
    };
    lv_obj_set_layout(p->page, LV_LAYOUT_GRID);
    lv_obj_set_grid_dsc_array(p->page, col_dsc, row_dsc);

    // Header (row 0, spans 2 cols)
    p->header_box = create_bento_box(p->page);
    lv_obj_set_grid_cell(p->header_box, LV_GRID_ALIGN_STRETCH, 0, 2, LV_GRID_ALIGN_STRETCH, 0, 1);
    lv_obj_set_flex_flow(p->header_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(p->header_box, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(p->header_box, 12, 0);

    lv_obj_t *top_row = lv_obj_create(p->header_box);
    lv_obj_remove_style_all(top_row);
    lv_obj_clear_flag(top_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(top_row, LV_PCT(100));
    lv_obj_set_height(top_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    p->instance_name_glow = NULL;
    p->lbl_instance_name = lv_label_create(top_row);
    {
        uint32_t glow_color = 0xf87171;
        if (theme_is_red_night(current_theme)) {
            glow_color = current_theme->label_color;
        }
        lv_obj_set_style_text_color(p->lbl_instance_name, lv_color_hex(glow_color), 0);
    }
    lv_obj_set_style_text_font(p->lbl_instance_name, &lv_font_montserrat_20, 0);
    {
        const char *init_url = app_config_get_instance_url(page_index);
        char host[64] = {0};
        extract_host_from_url(init_url, host, sizeof(host));
        if (host[0] != '\0') {
            char buf[96];
            snprintf(buf, sizeof(buf), "%s - Not Connected", host);
            lv_label_set_text(p->lbl_instance_name, buf);
        } else {
            lv_label_set_text(p->lbl_instance_name, "N.I.N.A.");
        }
    }

    p->lbl_target_name = lv_label_create(p->header_box);
    lv_obj_add_style(p->lbl_target_name, &style_value_large, 0);
    lv_obj_set_width(p->lbl_target_name, LV_PCT(100));
    lv_label_set_long_mode(p->lbl_target_name, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(p->lbl_target_name, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(p->lbl_target_name, "----");

    // Sequence info (row 1, spans 2 cols)
    lv_obj_t *box_seq = create_bento_box(p->page);
    lv_obj_set_grid_cell(box_seq, LV_GRID_ALIGN_STRETCH, 0, 2, LV_GRID_ALIGN_STRETCH, 1, 1);
    lv_obj_set_flex_flow(box_seq, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box_seq, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(box_seq, 12, 0);
    lv_obj_add_flag(box_seq, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box_seq, sequence_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *seq_left = lv_obj_create(box_seq);
    lv_obj_remove_style_all(seq_left);
    lv_obj_clear_flag(seq_left, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_height(seq_left, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(seq_left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_grow(seq_left, 1);

    lv_obj_t *lbl_seq_title = create_small_label(seq_left, "SEQUENCE");
    lv_obj_set_style_text_font(lbl_seq_title, &lv_font_montserrat_14, 0);

    p->lbl_seq_container = lv_label_create(seq_left);
    lv_obj_set_style_text_color(p->lbl_seq_container, lv_color_hex(theme_is_red_night(current_theme) ? current_theme->header_text_color : 0x4FC3F7), 0);
    lv_obj_set_style_text_font(p->lbl_seq_container, &lv_font_montserrat_24, 0);
    lv_label_set_text(p->lbl_seq_container, "----");

    // Safety monitor icon (centered in sequence row)
    extern const lv_font_t lv_font_material_safety;
    p->safety_icon = lv_label_create(box_seq);
    lv_obj_set_style_text_font(p->safety_icon, &lv_font_material_safety, 0);
    lv_obj_set_style_text_color(p->safety_icon, lv_color_hex(theme_is_red_night(current_theme) ? current_theme->label_color : 0x999999), 0);
    lv_label_set_text(p->safety_icon, "");
    lv_obj_clear_flag(p->safety_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(p->safety_icon, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p->safety_icon, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *seq_right = lv_obj_create(box_seq);
    lv_obj_remove_style_all(seq_right);
    lv_obj_clear_flag(seq_right, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_height(seq_right, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(seq_right, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_grow(seq_right, 1);
    lv_obj_set_flex_align(seq_right, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);

    lv_obj_t *lbl_step_title = create_small_label(seq_right, "STEP");
    lv_obj_set_style_text_font(lbl_step_title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(lbl_step_title, LV_TEXT_ALIGN_RIGHT, 0);

    p->lbl_seq_step = lv_label_create(seq_right);
    lv_obj_set_style_text_color(p->lbl_seq_step, lv_color_hex(current_theme->text_color), 0);
    lv_obj_set_style_text_font(p->lbl_seq_step, &lv_font_montserrat_24, 0);
    lv_label_set_text(p->lbl_seq_step, "----");

    // Exposure arc (col 0, rows 2-4)
    lv_obj_t *box_exposure = create_bento_box(p->page);
    lv_obj_set_grid_cell(box_exposure, LV_GRID_ALIGN_STRETCH, 0, 1, LV_GRID_ALIGN_STRETCH, 2, 3);
    lv_obj_set_flex_flow(box_exposure, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box_exposure, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(box_exposure, 0, 0);
    lv_obj_add_flag(box_exposure, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box_exposure, exposure_arc_click_cb, LV_EVENT_CLICKED, NULL);

    p->arc_exposure = lv_arc_create(box_exposure);
    lv_obj_set_size(p->arc_exposure, 300, 300);
    lv_arc_set_rotation(p->arc_exposure, 270);
    lv_arc_set_bg_angles(p->arc_exposure, 0, 360);
    lv_arc_set_value(p->arc_exposure, 0);
    lv_arc_set_range(p->arc_exposure, 0, ARC_RANGE);
    lv_obj_remove_style(p->arc_exposure, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_color(p->arc_exposure, lv_color_hex(current_theme->bg_main), LV_PART_MAIN);
    lv_obj_set_style_arc_width(p->arc_exposure, 12, LV_PART_MAIN);
    lv_obj_set_style_arc_color(p->arc_exposure, lv_color_hex(current_theme->progress_color), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(p->arc_exposure, 12, LV_PART_INDICATOR);
    lv_obj_set_style_shadow_color(p->arc_exposure, lv_color_hex(current_theme->progress_color), LV_PART_INDICATOR);
    lv_obj_set_style_shadow_width(p->arc_exposure, 16, LV_PART_INDICATOR);
    lv_obj_set_style_shadow_spread(p->arc_exposure, 10, LV_PART_INDICATOR);
    lv_obj_set_style_shadow_opa(p->arc_exposure, LV_OPA_30, LV_PART_INDICATOR);
    lv_obj_clear_flag(p->arc_exposure, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *arc_center = lv_obj_create(p->arc_exposure);
    lv_obj_remove_style_all(arc_center);
    lv_obj_clear_flag(arc_center, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(arc_center, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_center(arc_center);
    lv_obj_set_flex_flow(arc_center, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(arc_center, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(arc_center, 10, 0);

    // Line 1: Filter name × cycle progress (horizontal row)
    lv_obj_t *row_filter_cycle = lv_obj_create(arc_center);
    lv_obj_remove_style_all(row_filter_cycle);
    lv_obj_set_size(row_filter_cycle, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row_filter_cycle, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row_filter_cycle, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row_filter_cycle, 6, 0);
    lv_obj_set_style_margin_bottom(row_filter_cycle, -4, 0);

    p->lbl_exposure_total = lv_label_create(row_filter_cycle);
    lv_obj_set_style_text_color(p->lbl_exposure_total, lv_color_hex(current_theme->filter_text_color), 0);
    lv_obj_set_style_text_font(p->lbl_exposure_total, &lv_font_montserrat_32, 0);
    lv_label_set_text(p->lbl_exposure_total, "");
    lv_obj_add_flag(p->lbl_exposure_total, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(p->lbl_exposure_total, filter_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_clear_flag(p->lbl_exposure_total, LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_EVENT_BUBBLE);

    p->lbl_loop_count = lv_label_create(row_filter_cycle);
    lv_obj_set_style_text_color(p->lbl_loop_count, lv_color_hex(current_theme->label_color), 0);
    lv_obj_set_style_text_font(p->lbl_loop_count, &lv_font_montserrat_28, 0);
    lv_label_set_text(p->lbl_loop_count, "-- / --");

    // Line 2: Exposure duration
    p->lbl_exposure_current = lv_label_create(arc_center);
    lv_obj_add_style(p->lbl_exposure_current, &style_value_large, 0);
    lv_label_set_text(p->lbl_exposure_current, "----s");

    // Lines 3-4: Completed header + count/integration time
    p->row_filter_total = lv_obj_create(arc_center);
    lv_obj_remove_style_all(p->row_filter_total);
    lv_obj_set_size(p->row_filter_total, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(p->row_filter_total, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(p->row_filter_total, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(p->row_filter_total, 0, 0);
    lv_obj_set_style_margin_top(p->row_filter_total, 4, 0);
    lv_obj_add_flag(p->row_filter_total, LV_OBJ_FLAG_HIDDEN);

    p->lbl_filter_done_header = lv_label_create(p->row_filter_total);
    lv_obj_set_style_text_color(p->lbl_filter_done_header, lv_color_hex(current_theme->text_color), 0);
    lv_obj_set_style_text_font(p->lbl_filter_done_header, &lv_font_montserrat_16, 0);
    lv_label_set_text(p->lbl_filter_done_header, "COMPLETED");

    p->lbl_filter_done_value = lv_label_create(p->row_filter_total);
    lv_obj_set_style_text_color(p->lbl_filter_done_value, lv_color_hex(current_theme->filter_text_color), 0);
    lv_obj_set_style_text_font(p->lbl_filter_done_value, &lv_font_montserrat_32, 0);
    lv_label_set_text(p->lbl_filter_done_value, "");

    // RMS + HFR (col 1, row 2)
    lv_obj_t *box_rms_hfr = create_bento_box(p->page);
    lv_obj_set_grid_cell(box_rms_hfr, LV_GRID_ALIGN_STRETCH, 1, 1, LV_GRID_ALIGN_STRETCH, 2, 1);
    lv_obj_set_flex_flow(box_rms_hfr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box_rms_hfr, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(box_rms_hfr, 8, 0);

    lv_obj_t *box_rms = lv_obj_create(box_rms_hfr);
    lv_obj_remove_style_all(box_rms);
    lv_obj_set_size(box_rms, LV_PCT(50), LV_PCT(100));
    lv_obj_set_flex_flow(box_rms, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box_rms, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(box_rms, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box_rms, rms_click_cb, LV_EVENT_CLICKED, NULL);

    p->lbl_rms_title = create_small_label(box_rms, "RMS");
    lv_obj_set_width(p->lbl_rms_title, LV_PCT(100));
    lv_obj_set_style_text_align(p->lbl_rms_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(p->lbl_rms_title, lv_color_hex(current_theme->text_color), 0);

    p->lbl_rms_value = create_value_label(box_rms);
    lv_obj_set_style_text_color(p->lbl_rms_value, lv_color_hex(current_theme->rms_color), 0);
    lv_label_set_text(p->lbl_rms_value, "--");

    lv_obj_t *box_hfr = lv_obj_create(box_rms_hfr);
    lv_obj_remove_style_all(box_hfr);
    lv_obj_set_size(box_hfr, LV_PCT(50), LV_PCT(100));
    lv_obj_set_flex_flow(box_hfr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box_hfr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(box_hfr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box_hfr, hfr_click_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(box_hfr, autofocus_long_press_cb, LV_EVENT_LONG_PRESSED, NULL);

    p->lbl_hfr_title = create_small_label(box_hfr, "HFR");
    lv_obj_set_width(p->lbl_hfr_title, LV_PCT(100));
    lv_obj_set_style_text_align(p->lbl_hfr_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(p->lbl_hfr_title, lv_color_hex(current_theme->text_color), 0);

    p->lbl_hfr_value = create_value_label(box_hfr);
    lv_obj_set_style_text_color(p->lbl_hfr_value, lv_color_hex(current_theme->hfr_color), 0);
    lv_label_set_text(p->lbl_hfr_value, "--");

    // Time to flip (col 1, row 3)
    lv_obj_t *box_flip = create_bento_box(p->page);
    lv_obj_set_grid_cell(box_flip, LV_GRID_ALIGN_STRETCH, 1, 1, LV_GRID_ALIGN_STRETCH, 3, 1);
    lv_obj_set_flex_flow(box_flip, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box_flip, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(box_flip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box_flip, flip_click_cb, LV_EVENT_CLICKED, NULL);

    p->lbl_flip_title = create_small_label(box_flip, "TIME UNTIL FLIP");
    lv_obj_set_width(p->lbl_flip_title, LV_PCT(100));
    lv_obj_set_style_text_align(p->lbl_flip_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(p->lbl_flip_title, lv_color_hex(current_theme->text_color), 0);

    p->lbl_flip_value = create_value_label(box_flip);
    lv_label_set_text(p->lbl_flip_value, "--");

    // Target time + stars (col 1, row 4)
    lv_obj_t *box_sat_stars = create_bento_box(p->page);
    lv_obj_set_grid_cell(box_sat_stars, LV_GRID_ALIGN_STRETCH, 1, 1, LV_GRID_ALIGN_STRETCH, 4, 1);
    lv_obj_set_flex_flow(box_sat_stars, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box_sat_stars, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(box_sat_stars, 8, 0);
    lv_obj_set_style_pad_all(box_sat_stars, 10, 0);

    lv_obj_t *box_target_time = lv_obj_create(box_sat_stars);
    lv_obj_remove_style_all(box_target_time);
    lv_obj_set_size(box_target_time, LV_PCT(50), LV_PCT(100));
    lv_obj_set_flex_flow(box_target_time, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box_target_time, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(box_target_time, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box_target_time, session_stats_click_cb, LV_EVENT_CLICKED, NULL);

    p->lbl_target_time_header = create_small_label(box_target_time, "TIME LIMIT");
    lv_obj_set_width(p->lbl_target_time_header, LV_PCT(100));
    lv_obj_set_style_text_align(p->lbl_target_time_header, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(p->lbl_target_time_header, lv_color_hex(current_theme->text_color), 0);

    p->lbl_target_time_value = create_value_label(box_target_time);
    lv_label_set_text(p->lbl_target_time_value, "--");

    lv_obj_t *box_stars = lv_obj_create(box_sat_stars);
    lv_obj_remove_style_all(box_stars);
    lv_obj_set_size(box_stars, LV_PCT(50), LV_PCT(100));
    lv_obj_set_flex_flow(box_stars, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box_stars, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(box_stars, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box_stars, stars_click_cb, LV_EVENT_CLICKED, NULL);

    p->lbl_stars_header = create_small_label(box_stars, "STARS");
    lv_obj_set_width(p->lbl_stars_header, LV_PCT(100));
    lv_obj_set_style_text_align(p->lbl_stars_header, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(p->lbl_stars_header, lv_color_hex(current_theme->text_color), 0);

    p->lbl_stars_value = create_value_label(box_stars);
    lv_label_set_text(p->lbl_stars_value, "--");

    // Power row (row 5, spans 2 cols)
    lv_obj_t *box_power = create_bento_box(p->page);
    lv_obj_set_grid_cell(box_power, LV_GRID_ALIGN_STRETCH, 0, 2, LV_GRID_ALIGN_STRETCH, 5, 1);
    lv_obj_add_flag(box_power, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box_power, bottom_row_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_flex_flow(box_power, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box_power, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(box_power, 8, 0);

    for (int i = 0; i < MAX_POWER_WIDGETS; i++) {
        p->box_pwr[i] = lv_obj_create(box_power);
        lv_obj_remove_style_all(p->box_pwr[i]);
        lv_obj_clear_flag(p->box_pwr[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_flex_grow(p->box_pwr[i], 1);
        lv_obj_set_height(p->box_pwr[i], LV_PCT(100));
        lv_obj_set_flex_flow(p->box_pwr[i], LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(p->box_pwr[i], LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        p->lbl_pwr_title[i] = create_small_label(p->box_pwr[i], "--");
        lv_obj_set_width(p->lbl_pwr_title[i], LV_PCT(100));
        lv_obj_set_style_text_align(p->lbl_pwr_title[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(p->lbl_pwr_title[i], lv_color_hex(current_theme->text_color), 0);

        p->lbl_pwr_value[i] = create_value_label(p->box_pwr[i]);
        lv_label_set_text(p->lbl_pwr_value[i], "--");
#ifdef LV_FONT_MONTSERRAT_36
        lv_obj_set_style_text_font(p->lbl_pwr_value[i], &lv_font_montserrat_36, 0);
#elif defined(LV_FONT_MONTSERRAT_28)
        lv_obj_set_style_text_font(p->lbl_pwr_value[i], &lv_font_montserrat_28, 0);
#elif defined(LV_FONT_MONTSERRAT_24)
        lv_obj_set_style_text_font(p->lbl_pwr_value[i], &lv_font_montserrat_24, 0);
#endif

        lv_obj_add_flag(p->box_pwr[i], LV_OBJ_FLAG_HIDDEN);
    }

    create_page_overlays(p, page_index);
#endif
}

static void create_page_overlays(dashboard_page_t *p, int page_index) {
    /* Stale data indicator — floating label in upper-right corner */
    p->lbl_stale = lv_label_create(p->page);
    lv_obj_add_flag(p->lbl_stale, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_style_text_color(p->lbl_stale, lv_color_hex(theme_is_red_night(current_theme) ? current_theme->text_color : 0xfbbf24), 0);  /* amber; bright red under Red Night */
    lv_obj_set_style_text_font(p->lbl_stale, &lv_font_montserrat_14, 0);
    lv_obj_set_style_bg_color(p->lbl_stale, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(p->lbl_stale, LV_OPA_70, 0);
    lv_obj_set_style_pad_hor(p->lbl_stale, 8, 0);
    lv_obj_set_style_pad_ver(p->lbl_stale, 4, 0);
    lv_obj_set_style_radius(p->lbl_stale, 6, 0);
    /* The page root is the whole square panel, so a top-right corner badge
     * lands outside the glass on a round panel. Put it under the top of the
     * disc instead, where it is readable on both shapes.
     *
     * A capture layout puts the safety shield at twelve, top of the glyph on
     * the rim inset, so it fills roughly the first 44 px of that axis. The
     * badge has to clear it: stale is exactly when the user looks, and the
     * shield is the one glyph that must never be covered. This runs after the
     * layout and the overlay have been built, so p->layout is final here. */
    if (SCREEN_ROUND) {
        const int drop = layout_uses_round_overlay(p->layout) ? 64 : 34;
        lv_obj_align(p->lbl_stale, LV_ALIGN_TOP_MID, 0,
                     screen_center() - ui_rim_radius() + drop);
    } else {
        lv_obj_align(p->lbl_stale, LV_ALIGN_TOP_RIGHT, -4, 4);
    }
    lv_obj_add_flag(p->lbl_stale, LV_OBJ_FLAG_HIDDEN);

    /* Stale overlay — semi-transparent dim for heavily stale data (> 2 min) */
    p->stale_overlay = lv_obj_create(p->page);
    lv_obj_remove_style_all(p->stale_overlay);
    lv_obj_add_flag(p->stale_overlay, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(p->stale_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(p->stale_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(p->stale_overlay, LV_OPA_40, 0);
    lv_obj_add_flag(p->stale_overlay, LV_OBJ_FLAG_HIDDEN);

    /* Disconnected full-screen branded overlay (IDLE-04, Plan 02).
     * Floats over the bento grid; hidden initially; shown by update_disconnected_state.
     * Title includes the configured hostname so the user knows which node is offline. */
    {
        char host[64] = {0};
        extract_host_from_url(app_config_get_instance_url(page_index), host, sizeof(host));
        char offline_title[96];
        if (host[0]) {
            snprintf(offline_title, sizeof(offline_title), "%s Offline", host);
        } else {
            snprintf(offline_title, sizeof(offline_title), "Node %d Offline", page_index + 1);
        }
        p->empty_state_cont = nina_empty_state_create(p->page,
                                                       ICON_CLOUD_OFF,
                                                       offline_title,
                                                       "Verify NINA is running on host",
                                                       0);
        if (p->empty_state_cont) {
            /* Make it a full-coverage floating sibling (mirrors stale_overlay pattern). */
            lv_obj_add_flag(p->empty_state_cont, LV_OBJ_FLAG_FLOATING);
            lv_obj_set_size(p->empty_state_cont, LV_PCT(100), LV_PCT(100));
            lv_obj_set_pos(p->empty_state_cont, 0, 0);
            /* Opaque black backdrop so the bento grid does not bleed through
             * (BUG-1 fix: mirrors stale_overlay bg_color/bg_opa pattern). */
            lv_obj_set_style_bg_color(p->empty_state_cont, lv_color_hex(0x000000), 0);
            lv_obj_set_style_bg_opa(p->empty_state_cont, LV_OPA_COVER, 0);
            /* Must not consume bento-grid info-overlay taps on reconnect. */
            lv_obj_remove_flag(p->empty_state_cont, LV_OBJ_FLAG_CLICKABLE);
        }
    }

}

/* ── Swipe order helpers ─────────────────────────────────────────────── */

/* Return the navigable pages in saved swipe order. Mirrors page_order_step()
 * (settings excluded, unavailable pages skipped, pages must be navigable). */
static int nav_collect_items(nav_page_item_t *out, int max_items)
{
    int total = 0;
    int n = page_order_count();
    for (int i = 0; i < n; i++) {
        page_ref_t id = page_order_get(i);
        const page_ref_entry_t *e = page_ref_by_id(id);
        if (!e || !e->targetable) continue;
        int idx = -1;
        if (!page_ref_resolve(id, &idx)) continue;
        if (idx == SETTINGS_PAGE_IDX(page_count)) continue;
        if (!page_is_navigable(idx)) continue;
        if (out && total < max_items) {
            out[total].ref = id;
            out[total].page_idx = idx;
            out[total].label = (e->label && e->label[0]) ? e->label : e->slug;
        }
        total++;
    }
    return total;
}

static uint32_t dash_bright(uint32_t color)
{
    return app_config_apply_brightness(color, app_config_get()->color_brightness);
}

/* ── Shared dot rail (HomeTiles-style fixed dots + gliding active pill) ──
 * Geometry: 5 px dots, 5 px gaps, 16×5 active pill; the extra pill width is
 * inserted after the active slot, matching HomeTiles home_bar.cpp rest_x(). */
#define RAIL_DOT        5
#define RAIL_ACTIVE_W   16
#define RAIL_GAP        5
#define RAIL_CONTENT_W(n) ((n) * (RAIL_DOT + RAIL_GAP) + (RAIL_ACTIVE_W - RAIL_DOT) - RAIL_GAP)

static float rail_clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
static float rail_ease_in(float t) { return t * t; }
static float rail_ease_out(float t) { return 1.0f - (1.0f - t) * (1.0f - t); }
static int rail_rest_x(int k, int active) {
    return k * (RAIL_DOT + RAIL_GAP) + (k > active ? (RAIL_ACTIVE_W - RAIL_DOT) : 0);
}

static void rail_lay_out(dot_rail_t *r, int from, int to, float p) {
    if (!r || !r->pill || r->count <= 0) return;
    if (from < 0 || from >= r->count) from = 0;
    if (to < 0 || to >= r->count) to = 0;
    if (r->count == 1) {
        lv_obj_set_x(r->dots[0], 0);
        lv_obj_set_style_bg_opa(r->dots[0], 0, 0);
        lv_obj_set_x(r->pill, 0);
        lv_obj_set_width(r->pill, RAIL_ACTIVE_W);
        return;
    }
    const float l0 = (float)rail_rest_x(from, from);
    const float l1 = (float)rail_rest_x(to, to);
    float left = l0, right = l0 + RAIL_ACTIVE_W;
    if (to > from) {
        left = l0 + (l1 - l0) * rail_ease_in(p);
        right = l0 + RAIL_ACTIVE_W + (l1 - l0) * rail_ease_out(p);
    } else if (to < from) {
        left = l0 + (l1 - l0) * rail_ease_out(p);
        right = l0 + RAIL_ACTIVE_W + (l1 - l0) * rail_ease_in(p);
    }
    for (int k = 0; k < r->count; k++) {
        lv_obj_t *dot = r->dots[k];
        if (!dot) continue;
        const float fx = (float)rail_rest_x(k, from);
        const float tx = (float)rail_rest_x(k, to);
        const float x = (k == from) ? tx : (k == to) ? fx : fx + (tx - fx) * p;
        float shown = 1.0f;
        if (k == from && to == from) shown = 0.0f;
        else if (k == from) {
            shown = to > from ? rail_clamp01((left - x) / RAIL_DOT)
                              : rail_clamp01((x + RAIL_DOT - right) / RAIL_DOT);
        } else if (k == to) {
            shown = to > from ? rail_clamp01((x + RAIL_DOT - right) / RAIL_DOT)
                              : rail_clamp01((left - x) / RAIL_DOT);
        }
        lv_obj_set_x(dot, (int32_t)lroundf(x));
        lv_obj_set_style_bg_opa(dot, (lv_opa_t)lroundf(shown * 200.0f), 0);
    }
    const int32_t l = (int32_t)lroundf(left);
    const int32_t rr = (int32_t)lroundf(right);
    lv_obj_set_x(r->pill, l);
    lv_obj_set_width(r->pill, rr - l);
}

static void rail_motion_step(void *var, int32_t value) {
    (void)var;
    const float t = (float)value / 1024.0f;
    rail_lay_out(s_rail_motion.rail, s_rail_motion.from, s_rail_motion.to,
                 s_rail_motion.p0 + (s_rail_motion.p1 - s_rail_motion.p0) * t);
}

static void rail_motion_done(lv_anim_t *a) {
    (void)a;
    dot_rail_t *r = s_rail_motion.rail;
    const int page = s_rail_motion.p1 >= 1.0f ? s_rail_motion.to : s_rail_motion.from;
    if (r) rail_lay_out(r, page, page, 0.0f);
    memset(&s_rail_motion, 0, sizeof(s_rail_motion));
}

static void rail_motion_stop(void) {
    lv_anim_delete(&s_rail_motion, rail_motion_step);
    memset(&s_rail_motion, 0, sizeof(s_rail_motion));
}

static void rail_glide(dot_rail_t *r, int from, int to, uint32_t duration) {
    if (!r || !r->pill || from < 0 || to < 0 || from >= r->count || to >= r->count) return;
    if (from == to || duration == 0) {
        if (s_rail_motion.rail == r) rail_motion_stop();
        rail_lay_out(r, to, to, 0.0f);
        return;
    }
    rail_motion_stop();
    s_rail_motion.rail = r;
    s_rail_motion.from = from;
    s_rail_motion.to = to;
    s_rail_motion.p0 = 0.0f;
    s_rail_motion.p1 = 1.0f;
    rail_lay_out(r, from, to, 0.0f);
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, &s_rail_motion);
    lv_anim_set_exec_cb(&anim, rail_motion_step);
    lv_anim_set_values(&anim, 0, 1024);
    lv_anim_set_duration(&anim, duration);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_ready_cb(&anim, rail_motion_done);
    lv_anim_start(&anim);
}

/* Build the fixed grey dots and one trailing active pill inside @p parent
 * (which must already have its content box and size set). */
static void rail_populate(dot_rail_t *r, lv_obj_t *parent, int total,
                          uint32_t inactive_col, uint32_t active_col) {
    if (s_rail_motion.rail == r) rail_motion_stop();
    memset(r, 0, sizeof(*r));
    r->count = total;
    for (int i = 0; i < total && i < DASH_NAV_MAX; i++) {
        lv_obj_t *dot = lv_obj_create(parent);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, RAIL_DOT, RAIL_DOT);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(inactive_col), 0);
        lv_obj_set_style_bg_opa(dot, 200, 0);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_pos(dot, 0, 7);
        r->dots[i] = dot;
    }
    lv_obj_t *pill = lv_obj_create(parent);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, RAIL_ACTIVE_W, RAIL_DOT);
    lv_obj_set_style_radius(pill, 3, 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(active_col), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(pill, 0, 7);
    r->pill = pill;
}

/* ── Global page indicator (tiny dots, current page as a short pill) ─── */

static void indicator_click_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    if (swipe_preview_visible) swipe_preview_dismiss();
    else swipe_preview_show();
}

static void create_page_indicator(lv_obj_t *parent) {
    /* Idempotent on re-call: tear down any prior strip first so repeated
     * enable/disable cycles do not leak internal heap. Deleting indicator_cont
     * deletes its child dots in one call. */
    if (indicator_cont) {
        if (s_rail_motion.rail == &indicator_rail) rail_motion_stop();
        memset(&indicator_rail, 0, sizeof(indicator_rail));
        lv_obj_delete(indicator_cont);
        indicator_cont = NULL;
    }
    indicator_count = 0;
    indicator_active_pos = -1;
    for (int i = 0; i < DASH_NAV_MAX; i++) {
        indicator_refs[i] = PAGE_REF_ID_MAX;
    }
    memset(&indicator_rail, 0, sizeof(indicator_rail));

    indicator_cont = lv_obj_create(parent);
    lv_obj_remove_style_all(indicator_cont);
    lv_obj_set_size(indicator_cont, RAIL_CONTENT_W(4) + 18, 22);
    /* Square: dot capsule just above the bottom edge. Round: keep the old
     * radial placement inside the lower rim gap. */
    if (SCREEN_ROUND) {
        lv_obj_align(indicator_cont, LV_ALIGN_CENTER, 0, ui_rim_radius() - 26);
    } else {
        lv_obj_align(indicator_cont, LV_ALIGN_BOTTOM_MID, 0, -8);
    }
    lv_obj_set_style_pad_hor(indicator_cont, 8, 0);
    lv_obj_set_style_pad_ver(indicator_cont, 0, 0);
    lv_obj_set_style_radius(indicator_cont, LV_RADIUS_CIRCLE, 0);
    uint32_t ind_bg = current_theme ? dash_bright(current_theme->bg_main) : 0x050505;
    uint32_t ind_bd = current_theme ? dash_bright(current_theme->bento_border) : 0x222222;
    lv_obj_set_style_bg_color(indicator_cont, lv_color_hex(ind_bg), 0);
    lv_obj_set_style_bg_opa(indicator_cont, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(indicator_cont, 1, 0);
    lv_obj_set_style_border_color(indicator_cont, lv_color_hex(ind_bd), 0);
    lv_obj_set_style_border_opa(indicator_cont, LV_OPA_COVER, 0);
    lv_obj_add_flag(indicator_cont, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(indicator_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(indicator_cont, LV_LAYOUT_NONE);
    lv_obj_add_flag(indicator_cont, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(indicator_cont, indicator_click_cb, LV_EVENT_CLICKED, NULL);
}

/* ── Swipe preview overlay ───────────────────────────────────────────── */

/* Keep the display refresh timer at the active cadence during the brief
 * preview animation. Some screens may otherwise leave it on a slow idle
 * period, which makes the dock and its fade/rise animation appear frozen. */
static void swipe_preview_boost_refresh(void)
{
    lv_display_t *disp = lv_display_get_default();
    if (!disp) return;
    lv_timer_t *rt = lv_display_get_refr_timer(disp);
    if (!rt) return;
    lv_timer_set_period(rt, SWIPE_PREVIEW_REFR_PERIOD_MS);
    lv_timer_resume(rt);
}

static void swipe_preview_opa_cb(void *var, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void swipe_preview_y_cb(void *var, int32_t v)
{
    lv_obj_set_style_translate_y((lv_obj_t *)var, v, 0);
}

static void swipe_preview_hide_done_cb(lv_anim_t *a)
{
    (void)a;
    if (s_rail_motion.rail == &preview_rail) rail_motion_stop();
    if (swipe_preview_layer) lv_obj_add_flag(swipe_preview_layer, LV_OBJ_FLAG_HIDDEN);
    if (swipe_preview_panel) {
        lv_obj_set_style_opa(swipe_preview_panel, LV_OPA_COVER, 0);
        lv_obj_set_style_translate_y(swipe_preview_panel, 0, 0);
    }
    if (swipe_preview_visible) {
        swipe_preview_visible = false;
        update_indicators();
    }
}

static void swipe_preview_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (swipe_preview_timer) lv_timer_pause(swipe_preview_timer);
    if (!swipe_preview_panel || !swipe_preview_layer) return;
    if (lv_obj_has_flag(swipe_preview_layer, LV_OBJ_FLAG_HIDDEN)) return;

    swipe_preview_boost_refresh();
    lv_anim_delete(swipe_preview_panel, NULL);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, swipe_preview_panel);
    lv_anim_set_exec_cb(&a, swipe_preview_opa_cb);
    lv_anim_set_values(&a, (int32_t)lv_obj_get_style_opa(swipe_preview_panel, 0), 0);
    lv_anim_set_duration(&a, SWIPE_PREVIEW_OUT_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_ready_cb(&a, swipe_preview_hide_done_cb);
    lv_anim_start(&a);

    lv_anim_init(&a);
    lv_anim_set_var(&a, swipe_preview_panel);
    lv_anim_set_exec_cb(&a, swipe_preview_y_cb);
    lv_anim_set_values(&a, (int32_t)lv_obj_get_style_translate_y(swipe_preview_panel, 0),
                       SWIPE_PREVIEW_RISE_PX);
    lv_anim_set_duration(&a, SWIPE_PREVIEW_OUT_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_start(&a);
}

static uint32_t dash_mix_color(uint32_t a, uint32_t b, int pct_b)
{
    int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
    int r = (ar * (100 - pct_b) + br * pct_b) / 100;
    int g = (ag * (100 - pct_b) + bg * pct_b) / 100;
    int bl = (ab * (100 - pct_b) + bb * pct_b) / 100;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

static uint32_t dash_ink_on(uint32_t c)
{
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    int lum = (r * 299 + g * 587 + b * 114) / 1000;
    return lum >= 140 ? 0x111827 : 0xF7F9FD;
}

/* ── Thumbnail drawing ─────────────────────────────────────────────────
 * Each miniature is painted in one custom-draw pass from the 102 x 78 design
 * grid. Using a single widget per thumbnail (plus the live clock label) keeps
 * the dock rebuild fast and avoids dozens of child objects per swipe. */

/* Clock palette mapped through Red Night luminance before brightness. */
static uint32_t swipe_preview_clock_col(uint32_t c)
{
    if (theme_is_red_night(current_theme)) c = theme_red_luma(c);
    return dash_bright(c);
}

/* Flat opaque screen tints for the thumbnail frames. */
static uint32_t swipe_preview_thumb_bg(page_ref_t ref)
{
    if (!current_theme) return 0x050505;
    uint32_t bg = dash_bright(current_theme->bg_main);
    if (ref == PAGE_REF_CLOCK) return swipe_preview_clock_col(0x121110);
    if (ref == PAGE_REF_SPOTIFY || ref == PAGE_REF_HA ||
        ref == PAGE_REF_HA2 || ref == PAGE_REF_HA3) {
        return dash_mix_color(bg, dash_bright(current_theme->hfr_color), 8);
    }
    return bg;
}

static uint32_t swipe_preview_thumb_border(page_ref_t ref, bool selected)
{
    if (!current_theme) return 0x222222;
    uint32_t dim = dash_bright(current_theme->bento_border);
    if (ref == PAGE_REF_SPOTIFY || ref == PAGE_REF_HA ||
        ref == PAGE_REF_HA2 || ref == PAGE_REF_HA3) {
        return dash_mix_color(dim, dash_bright(current_theme->hfr_color), 14);
    }
    if (selected) {
        return dash_mix_color(dim, dash_bright(current_theme->progress_color), 40);
    }
    return dim;
}

static void swipe_thumb_rect(lv_layer_t *layer, int ox, int oy, int iw, int ih,
                             int x, int y, int w, int h, int r, uint32_t color,
                             int border_w, uint32_t border_color)
{
    int sx = ox + (x * iw + 50) / 102;
    int sy = oy + (y * ih + 39) / 78;
    int sw = (w * iw + 51) / 102;
    int sh = (h * ih + 39) / 78;
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    int sr;
    if (r == LV_RADIUS_CIRCLE) {
        sr = LV_RADIUS_CIRCLE;
    } else {
        sr = (r * iw + 51) / 102;
        if (sr < 1) sr = 1;
    }
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(color);
    d.bg_opa = LV_OPA_COVER;
    d.radius = sr;
    if (border_w > 0) {
        d.border_width = border_w;
        d.border_color = lv_color_hex(border_color);
        d.border_opa = LV_OPA_COVER;
        d.border_side = LV_BORDER_SIDE_FULL;
    }
    lv_area_t a = { sx, sy, sx + sw - 1, sy + sh - 1 };
    lv_draw_rect(layer, &d, &a);
}

static void swipe_thumb_tile(lv_layer_t *layer, int ox, int oy, int iw, int ih,
                             int x, int y, int w, int h, int r,
                             uint32_t fill, uint32_t border)
{
    swipe_thumb_rect(layer, ox, oy, iw, ih, x, y, w, h, r, fill, 1, border);
}

/* Home Assistant emblem: flat house + antenna-node glyph (inspired by the
 * Home Assistant logomark), drawn with the hero tile's two opaque colours. */
static void swipe_thumb_ha_house(lv_layer_t *layer, int gx, int gy, int gw, int gh,
                                 uint32_t house, uint32_t cut)
{
    if (gw < 4 || gh < 4) return;
    int cx = gx + gw / 2;
    int body_x1 = gx + (gw * 4) / 100;
    int body_x2 = gx + gw - 1 - (gw * 4) / 100;
    int eave_y = gy + (gh * 52) / 100;
    int roof_y = gy + (gh * 6) / 100;
    int body_y1 = eave_y - 1;
    int body_y2 = gy + gh - 1 - (gh * 7) / 100;

    lv_draw_triangle_dsc_t tri;
    lv_draw_triangle_dsc_init(&tri);
    tri.color = lv_color_hex(house);
    tri.opa = LV_OPA_COVER;
    tri.p[0] = (lv_point_precise_t){ cx, roof_y };
    tri.p[1] = (lv_point_precise_t){ body_x1, eave_y };
    tri.p[2] = (lv_point_precise_t){ body_x2, eave_y };
    lv_draw_triangle(layer, &tri);

    lv_draw_rect_dsc_t body;
    lv_draw_rect_dsc_init(&body);
    body.bg_color = lv_color_hex(house);
    body.bg_opa = LV_OPA_COVER;
    int corner = (gh * 12) / 100;
    if (corner < 1) corner = 1;
    body.radius = corner;
    lv_area_t body_area = { body_x1, body_y1, body_x2, body_y2 };
    lv_draw_rect(layer, &body, &body_area);

    int node_r = (gw * 8) / 100;
    if (node_r < 2) node_r = 2;
    int stem_w = (gw * 7) / 100;
    if (stem_w < 1) stem_w = 1;
    int node_top_y = gy + (gh * 30) / 100;
    int left_x = gx + (gw * 32) / 100;
    int left_y = gy + (gh * 72) / 100;
    int right_x = gx + (gw * 68) / 100;
    int right_y = gy + (gh * 58) / 100;

    lv_draw_rect_dsc_t stem;
    lv_draw_rect_dsc_init(&stem);
    stem.bg_color = lv_color_hex(cut);
    stem.bg_opa = LV_OPA_COVER;
    stem.radius = 0;
    int stem_x1 = cx - stem_w / 2;
    lv_area_t stem_area = { stem_x1, node_top_y, stem_x1 + stem_w - 1, body_y2 };
    if (stem_area.x2 >= stem_area.x1 && stem_area.y2 >= stem_area.y1) {
        lv_draw_rect(layer, &stem, &stem_area);
    }

    lv_draw_line_dsc_t ln;
    lv_draw_line_dsc_init(&ln);
    ln.color = lv_color_hex(cut);
    ln.opa = LV_OPA_COVER;
    ln.width = stem_w;
    ln.round_start = 1;
    ln.round_end = 1;
    ln.p1 = (lv_point_precise_t){ cx, gy + (gh * 77) / 100 };
    ln.p2 = (lv_point_precise_t){ left_x, left_y };
    lv_draw_line(layer, &ln);
    ln.p1 = (lv_point_precise_t){ cx, gy + (gh * 69) / 100 };
    ln.p2 = (lv_point_precise_t){ right_x, right_y };
    lv_draw_line(layer, &ln);

    lv_draw_rect_dsc_t dot;
    lv_draw_rect_dsc_init(&dot);
    dot.bg_color = lv_color_hex(cut);
    dot.bg_opa = LV_OPA_COVER;
    dot.radius = LV_RADIUS_CIRCLE;
    const int nx[3] = { cx, left_x, right_x };
    const int ny[3] = { node_top_y, left_y, right_y };
    for (int i = 0; i < 3; i++) {
        lv_area_t da = { nx[i] - node_r, ny[i] - node_r,
                         nx[i] + node_r, ny[i] + node_r };
        lv_draw_rect(layer, &dot, &da);
    }
}

static void swipe_draw_flat_rect(lv_layer_t *layer, int x, int y, int w, int h,
                                 int radius, uint32_t color)
{
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(color);
    d.bg_opa = LV_OPA_COVER;
    d.radius = radius;
    lv_area_t a = { x, y, x + w - 1, y + h - 1 };
    lv_draw_rect(layer, &d, &a);
}

/* Dynamic HA preview: mini 4x4 map of the saved page tiles (HomeTiles
 * page_preview.cpp concept), falling back to the house emblem if empty. */
static bool swipe_draw_ha_preview(lv_layer_t *layer, int ox, int oy, int iw, int ih,
                                  int subpage, uint32_t house, uint32_t cutout)
{
    ha_preview_tile_t tiles[HA_PREVIEW_MAX_TILES];
    int n = ha_page_preview_get(subpage, tiles, HA_PREVIEW_MAX_TILES);
    if (n <= 0) return false;

    int gx = ox + (8 * iw + 50) / 102;
    int gy = oy + (7 * ih + 39) / 78;
    int gw = (86 * iw + 51) / 102;
    int gh = (64 * ih + 39) / 78;
    int gap = (3 * iw + 51) / 102;
    if (gap < 1) gap = 1;
    int cw = (gw - gap * 3) / 4;
    int ch = (gh - gap * 3) / 4;
    if (cw < 2) cw = 2;
    if (ch < 2) ch = 2;
    for (int i = 0; i < n; i++) {
        int x = gx + tiles[i].x * (cw + gap);
        int y = gy + tiles[i].y * (ch + gap);
        int w = tiles[i].w * cw + (tiles[i].w - 1) * gap;
        int h = tiles[i].h * ch + (tiles[i].h - 1) * gap;
        int rad = (tiles[i].w > 1 || tiles[i].h > 1) ? 4 : 3;
        swipe_draw_flat_rect(layer, x, y, w, h, rad, tiles[i].color);
    }
    return true;
}

static void swipe_preview_thumb_draw_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_obj_t *obj = lv_event_get_target_obj(e);
    page_ref_t ref = (page_ref_t)(intptr_t)lv_event_get_user_data(e);
    if (!layer || !obj || !current_theme) return;

    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int ox = (int)a.x1 + 1;
    int oy = (int)a.y1 + 1;
    int iw = (int)(a.x2 - a.x1 - 1);
    int ih = (int)(a.y2 - a.y1 - 1);
    if (iw < 4 || ih < 4) return;

    uint32_t c_bg  = dash_bright(current_theme->bg_main);
    uint32_t c_dim = dash_bright(current_theme->bento_border);
    uint32_t c_panel = dash_bright(current_theme->bento_bg);
    uint32_t c_mid = dash_bright(current_theme->label_color);
    uint32_t c_hi  = dash_bright(current_theme->text_color);
    uint32_t c_acc = dash_bright(current_theme->progress_color);
    uint32_t c_hdr = dash_bright(current_theme->header_text_color);
    uint32_t c_hfr = dash_bright(current_theme->hfr_color);
    uint32_t c_flt = dash_bright(current_theme->filter_text_color);
    uint32_t c_raised = dash_mix_color(c_bg, c_dim, 35);
    uint32_t c_accent_tint = dash_mix_color(c_bg, c_acc, 22);
    uint32_t c_green_bright = dash_mix_color(c_hfr, c_hi, 35);
    uint32_t c_green_deep = dash_mix_color(c_bg, c_hfr, 45);
    uint32_t c_green_tint = dash_mix_color(c_bg, c_hfr, 24);
    uint32_t c_green_tint_strong = dash_mix_color(c_bg, c_hfr, 32);

    switch (ref) {
        case PAGE_REF_SPOTIFY: {
            /* Green-tinted record tile + progress + one play control. */
            swipe_thumb_rect(layer, ox, oy, iw, ih, 10, 7, 82, 26, 7, c_green_tint, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 43, 12, 16, 16, LV_RADIUS_CIRCLE, c_green_deep, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 48, 17, 6, 6, LV_RADIUS_CIRCLE, c_green_bright, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 10, 42, 82, 2, 1, c_dim, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 10, 42, 30, 2, 1, c_hfr, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 10, 51, 46, 4, 2, c_hi, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 79, 49, 12, 12, LV_RADIUS_CIRCLE, c_hfr, 0, 0);
            break;
        }
        case PAGE_REF_CLOCK: {
            /* Warm Classic face: date/condition, rule and amber/cool/cold bars.
             * The live time is the single label child drawn over this pass. */
            uint32_t clk_primary = swipe_preview_clock_col(0xE8E2D4);
            uint32_t clk_tertiary = swipe_preview_clock_col(0xA39C8D);
            uint32_t clk_accent = swipe_preview_clock_col(0xC8824F);
            uint32_t clk_cool = swipe_preview_clock_col(0x5B7D6F);
            uint32_t clk_cold = swipe_preview_clock_col(0x4B6D7B);
            uint32_t clk_rule = swipe_preview_clock_col(0x2E2A25);

            swipe_thumb_rect(layer, ox, oy, iw, ih, 9, 6, 20, 3, 1, clk_tertiary, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 9, 11, 30, 4, 2, clk_primary, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 77, 7, 14, 3, 1, clk_tertiary, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 93, 7, 4, 4, LV_RADIUS_CIRCLE, clk_accent, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 9, 51, 84, 1, 1, clk_rule, 0, 0);
            static const int bar_h[10] = {12, 14, 13, 11, 10, 9, 8, 7, 6, 5};
            for (int i = 0; i < 10; i++) {
                uint32_t bc = (i == 0) ? clk_accent : (i < 5) ? clk_cool : clk_cold;
                swipe_thumb_rect(layer, ox, oy, iw, ih, 10 + i * 8, 72 - bar_h[i],
                                 5, bar_h[i], (i >= 8) ? 2 : 1, bc, 0, 0);
            }
            break;
        }
        case PAGE_REF_HA:
        case PAGE_REF_HA2:
        case PAGE_REF_HA3: {
            int sub = (ref == PAGE_REF_HA) ? 0 : (ref == PAGE_REF_HA2) ? 1 : 2;
            bool has_tiles = swipe_draw_ha_preview(layer, ox, oy, iw, ih, sub,
                                                   c_green_bright, c_green_tint_strong);
            if (!has_tiles) {
                int gx = ox + (30 * iw + 50) / 102;
                int gy = oy + (18 * ih + 39) / 78;
                int gw = (40 * iw + 51) / 102;
                int gh = (39 * ih + 39) / 78;
                swipe_thumb_ha_house(layer, gx, gy, gw, gh,
                                     c_green_bright, c_green_tint_strong);
            }
            break;
        }
        case PAGE_REF_SYSINFO: {
            /* Four calm info tiles: one solid metric bar each. */
            swipe_thumb_tile(layer, ox, oy, iw, ih, 6, 6, 43, 30, 5, c_panel, c_dim);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 53, 6, 43, 30, 5, c_panel, c_dim);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 6, 42, 43, 30, 5, c_panel, c_dim);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 53, 42, 43, 30, 5, c_panel, c_dim);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 17, 18, 22, 6, 3, c_hfr, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 61, 18, 28, 6, 3, c_acc, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 20, 54, 16, 6, 3, c_flt, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 63, 54, 24, 6, 3, c_mid, 0, 0);
            break;
        }
        case PAGE_REF_JSON: {
            /* Header chip + three quiet status rows. */
            swipe_thumb_rect(layer, ox, oy, iw, ih, 7, 6, 28, 4, 2, c_mid, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 78, 6, 17, 4, 2, c_acc, 0, 0);
            for (int r = 0; r < 3; r++) {
                int y = 19 + r * 17;
                swipe_thumb_rect(layer, ox, oy, iw, ih, 7, y, 4, 4, LV_RADIUS_CIRCLE,
                                 c_acc, 0, 0);
                swipe_thumb_rect(layer, ox, oy, iw, ih, 16, y,
                                 52 - (r == 1 ? 10 : 4), 4, 2,
                                 (r == 1) ? c_mid : c_hi, 0, 0);
            }
            break;
        }
        case PAGE_REF_SUMMARY:
        case PAGE_REF_NINA1:
        case PAGE_REF_NINA2:
        case PAGE_REF_NINA3: {
            /* Header + one accent hero tile + two quiet stacked tiles. */
            swipe_thumb_rect(layer, ox, oy, iw, ih, 7, 6, 30, 4, 2, c_mid, 0, 0);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 7, 16, 43, 50, 7,
                             c_accent_tint, c_dim);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 14, 28, 22, 6, 3, c_acc, 0, 0);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 54, 16, 41, 22, 6, c_raised, c_dim);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 61, 24, 20, 4, 2, c_mid, 0, 0);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 54, 44, 41, 22, 6, c_raised, c_dim);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 61, 52, 14, 4, 2, c_mid, 0, 0);
            break;
        }
        case PAGE_REF_IMG_GOES:
        case PAGE_REF_IMG_MOON:
        case PAGE_REF_IMG_SOLAR:
        case PAGE_REF_IMG_CUSTOM:
        case PAGE_REF_RADAR:
        case PAGE_REF_CLOUDS: {
            /* One image tile with sun, horizon band and a single caption line. */
            uint32_t c_hdr_tint = dash_mix_color(c_bg, c_hdr, 22);
            uint32_t c_hdr_band = dash_mix_color(c_bg, c_hdr, 8);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 6, 6, 90, 44, 8, c_hdr_tint, c_dim);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 73, 12, 8, 8, LV_RADIUS_CIRCLE,
                             c_hi, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 6, 32, 90, 18, 6,
                             c_hdr_band, 0, 0);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 10, 57, 48, 5, 2, c_hi, 0, 0);
            break;
        }
        default: {
            /* Generic page: same quiet three-tile layout as Summary/NINA. */
            swipe_thumb_rect(layer, ox, oy, iw, ih, 7, 6, 30, 4, 2, c_mid, 0, 0);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 7, 16, 43, 50, 7,
                             c_accent_tint, c_dim);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 14, 28, 22, 6, 3, c_acc, 0, 0);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 54, 16, 41, 22, 6, c_raised, c_dim);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 61, 24, 20, 4, 2, c_mid, 0, 0);
            swipe_thumb_tile(layer, ox, oy, iw, ih, 54, 44, 41, 22, 6, c_raised, c_dim);
            swipe_thumb_rect(layer, ox, oy, iw, ih, 61, 52, 14, 4, 2, c_mid, 0, 0);
            break;
        }
    }
}

/* Prime a thumbnail: background/border live on the widget itself; the custom
 * draw callback paints the miniature. Clock adds one child label for live time. */
static void swipe_preview_thumbnail(lv_obj_t *p, page_ref_t ref, int tw, int th)
{
    if (!current_theme) return;
    lv_obj_set_layout(p, LV_LAYOUT_NONE);
    lv_obj_add_event_cb(p, swipe_preview_thumb_draw_cb, LV_EVENT_DRAW_MAIN_END,
                        (void *)(intptr_t)ref);

    if (ref == PAGE_REF_CLOCK) {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        char tbuf[12];
        if (app_config_get()->weather_time_format == 1) {
            snprintf(tbuf, sizeof(tbuf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
        } else {
            int h = tmv.tm_hour % 12;
            if (h == 0) h = 12;
            snprintf(tbuf, sizeof(tbuf), "%d:%02d", h, tmv.tm_min);
        }
        lv_obj_t *tm = lv_label_create(p);
        lv_label_set_text(tm, tbuf);
        const lv_font_t *tmf = (tw >= 106) ? &lv_font_montserrat_24
                             : (tw >= 90)  ? &lv_font_montserrat_20
                                           : &lv_font_montserrat_16;
        lv_obj_set_style_text_font(tm, tmf, 0);
        lv_obj_set_style_text_color(tm,
            lv_color_hex(swipe_preview_clock_col(0xE8E2D4)), 0);
        lv_obj_set_style_text_align(tm, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(tm, tw);
        lv_obj_set_pos(tm, 0, (17 * th) / 78);
    }
}

static int swipe_preview_card_width(int dist)
{
    return (dist == 0) ? SWIPE_PREVIEW_CARD_SEL_W
         : (dist == 1) ? SWIPE_PREVIEW_CARD_NEI_W
                       : SWIPE_PREVIEW_CARD_OUT_W;
}

static int swipe_preview_card_height(int dist)
{
    return (dist == 0) ? SWIPE_PREVIEW_CARD_SEL_H
         : (dist == 1) ? SWIPE_PREVIEW_CARD_NEI_H
                       : SWIPE_PREVIEW_CARD_OUT_H;
}

static void swipe_preview_card_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= total_page_count) return;
    if (idx == active_page) {
        swipe_preview_dismiss();
        return;
    }
    nina_dashboard_show_page_user(idx);
    if (active_page == idx) {
        nav_arbiter_submit_user(idx, esp_timer_get_time() / 1000);
    }
}

static lv_obj_t *swipe_preview_card(lv_obj_t *parent, const nav_page_item_t *item,
                                    int dist, int x, int y)
{
    bool selected = (dist == 0);
    int cw = swipe_preview_card_width(dist);
    int ch = swipe_preview_card_height(dist);
    int thumb_w, thumb_h, gap, radius, thumb_radius;
    const lv_font_t *font;
    lv_opa_t thumb_opa;
    if (dist == 0) {
        thumb_w = 114; thumb_h = 84; gap = 5; radius = 18; thumb_radius = 11;
        font = &lv_font_montserrat_14; thumb_opa = 255;
    } else if (dist == 1) {
        thumb_w = 94; thumb_h = 70; gap = 4; radius = 16; thumb_radius = 10;
        font = &lv_font_montserrat_12; thumb_opa = 240;
    } else {
        thumb_w = 82; thumb_h = 60; gap = 4; radius = 14; thumb_radius = 9;
        font = &lv_font_montserrat_12; thumb_opa = 210;
    }

    int lbl_h = lv_font_get_line_height(font);
    int content_h = thumb_h + gap + lbl_h;
    int top = (ch - content_h) / 2;
    int left = (cw - thumb_w) / 2;

    uint32_t card_bg = dash_bright(current_theme->bento_bg);
    if (selected) {
        card_bg = dash_mix_color(card_bg, dash_bright(current_theme->progress_color), 14);
    }

    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, cw, ch);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_style_bg_color(card, lv_color_hex(card_bg), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, radius, 0);
    lv_obj_set_style_border_width(card, selected ? 2 : 1, 0);
    lv_obj_set_style_border_color(card,
        lv_color_hex(dash_bright(selected ? current_theme->progress_color
                                         : current_theme->bento_border)), 0);
    lv_obj_set_style_border_opa(card, LV_OPA_COVER, 0);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(card, LV_LAYOUT_NONE);
    lv_obj_add_event_cb(card, swipe_preview_card_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)item->page_idx);

    lv_obj_t *thumb = lv_obj_create(card);
    lv_obj_remove_style_all(thumb);
    lv_obj_set_size(thumb, thumb_w, thumb_h);
    lv_obj_set_pos(thumb, left, top);
    lv_obj_set_style_radius(thumb, thumb_radius, 0);
    lv_obj_set_style_bg_color(thumb,
        lv_color_hex(swipe_preview_thumb_bg(item->ref)), 0);
    lv_obj_set_style_bg_opa(thumb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(thumb, 1, 0);
    lv_obj_set_style_border_color(thumb,
        lv_color_hex(swipe_preview_thumb_border(item->ref, selected)), 0);
    lv_obj_set_style_border_opa(thumb, LV_OPA_COVER, 0);
    lv_obj_set_style_opa(thumb, thumb_opa, 0);
    lv_obj_clear_flag(thumb, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    swipe_preview_thumbnail(thumb, item->ref, thumb_w, thumb_h);

    lv_obj_t *lbl = lv_label_create(card);
    lv_obj_set_width(lbl, thumb_w);
    lv_obj_set_height(lbl, lbl_h);
    lv_obj_set_pos(lbl, left, top + thumb_h + gap);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl,
        lv_color_hex(dash_bright(selected ? current_theme->text_color
                                         : current_theme->label_color)), 0);
    lv_label_set_text(lbl, item->label ? item->label : "");
    return card;
}

/* Build the bottom dock: centred cover-flow row above a footer rail carrying
 * the current-page chip, the improved dot capsule and the page position. */
static void swipe_preview_build(const nav_page_item_t *items, int total, int active_idx)
{
    if (!swipe_preview_panel || !current_theme || total <= 1 || active_idx < 0) return;

    rail_motion_stop();
    memset(&preview_rail, 0, sizeof(preview_rail));
    lv_obj_clean(swipe_preview_panel);

    int start = active_idx - SWIPE_PREVIEW_MAX_CARDS / 2;
    if (start < 0) start = 0;
    int end = active_idx + SWIPE_PREVIEW_MAX_CARDS / 2;
    if (end >= total) end = total - 1;
    int vis = end - start + 1;

    int left_ext = 0, right_ext = 0;
    for (int i = start; i < active_idx; i++) {
        left_ext += swipe_preview_card_width(active_idx - i) + SWIPE_PREVIEW_GAP;
    }
    for (int i = active_idx + 1; i < start + vis; i++) {
        right_ext += swipe_preview_card_width(i - active_idx) + SWIPE_PREVIEW_GAP;
    }
    int half = SWIPE_PREVIEW_CARD_SEL_W / 2 + (left_ext > right_ext ? left_ext : right_ext);
    int panel_w = 2 * half + 2 * SWIPE_PREVIEW_DOCK_PAD_X + 2;
    if (panel_w < SWIPE_PREVIEW_MIN_W) panel_w = SWIPE_PREVIEW_MIN_W;

    uint32_t c_bg = dash_bright(current_theme->bg_main);
    uint32_t c_bento = dash_bright(current_theme->bento_bg);
    uint32_t c_dim = dash_bright(current_theme->bento_border);
    uint32_t c_mid = dash_bright(current_theme->label_color);
    uint32_t c_hi = dash_bright(current_theme->text_color);
    uint32_t c_acc = dash_bright(current_theme->progress_color);

    lv_obj_set_size(swipe_preview_panel, panel_w, SWIPE_PREVIEW_DOCK_H);
    lv_obj_align(swipe_preview_panel, LV_ALIGN_BOTTOM_MID, 0, SWIPE_PREVIEW_DOCK_EXTRA_B);
    lv_obj_set_style_pad_all(swipe_preview_panel, 0, 0);
    lv_obj_set_style_radius(swipe_preview_panel, 24, 0);
    lv_obj_set_style_bg_color(swipe_preview_panel, lv_color_hex(c_bento), 0);
    lv_obj_set_style_bg_opa(swipe_preview_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(swipe_preview_panel, 1, 0);
    lv_obj_set_style_border_color(swipe_preview_panel, lv_color_hex(c_dim), 0);
    lv_obj_set_style_border_opa(swipe_preview_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(swipe_preview_panel, 0, 0);
    lv_obj_set_style_outline_width(swipe_preview_panel, 0, 0);
    lv_obj_set_layout(swipe_preview_panel, LV_LAYOUT_NONE);

    int content_x = 1 + SWIPE_PREVIEW_DOCK_PAD_X;
    int content_w = panel_w - 2 * content_x;
    int row_y = 1 + SWIPE_PREVIEW_DOCK_PAD_T;

    lv_obj_t *row = lv_obj_create(swipe_preview_panel);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, content_w, SWIPE_PREVIEW_CARD_SEL_H);
    lv_obj_set_pos(row, content_x, row_y);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(row, LV_LAYOUT_NONE);

    int xpos[SWIPE_PREVIEW_MAX_CARDS];
    int active_left = (content_w - SWIPE_PREVIEW_CARD_SEL_W) / 2;
    xpos[active_idx - start] = active_left;
    int xcur = active_left;
    for (int i = active_idx - 1; i >= start; i--) {
        xcur -= swipe_preview_card_width(active_idx - i) + SWIPE_PREVIEW_GAP;
        xpos[i - start] = xcur;
    }
    xcur = active_left + SWIPE_PREVIEW_CARD_SEL_W;
    for (int i = active_idx + 1; i < start + vis; i++) {
        xcur += SWIPE_PREVIEW_GAP;
        xpos[i - start] = xcur;
        xcur += swipe_preview_card_width(i - active_idx);
    }
    for (int i = start; i < start + vis; i++) {
        int d = (i > active_idx) ? (i - active_idx) : (active_idx - i);
        int ch = swipe_preview_card_height(d);
        int cy = (SWIPE_PREVIEW_CARD_SEL_H - ch) / 2;
        swipe_preview_card(row, &items[i], d, xpos[i - start], cy);
    }

    /* Footer rail: current-page chip | dot capsule | position count. */
    int foot_y = row_y + SWIPE_PREVIEW_CARD_SEL_H + SWIPE_PREVIEW_DOCK_GAP;
    lv_obj_t *foot = lv_obj_create(swipe_preview_panel);
    lv_obj_remove_style_all(foot);
    lv_obj_set_size(foot, content_w, SWIPE_PREVIEW_FOOTER_H);
    lv_obj_set_pos(foot, content_x, foot_y);
    lv_obj_clear_flag(foot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(foot, LV_LAYOUT_NONE);

    const char *cur_label = items[active_idx].label ? items[active_idx].label : "";
    char initial[2] = { cur_label[0] ? cur_label[0] : '?', '\0' };
    if (initial[0] >= 'a' && initial[0] <= 'z') initial[0] -= 32;

    lv_obj_t *now = lv_obj_create(foot);
    lv_obj_remove_style_all(now);
    lv_obj_set_size(now, LV_SIZE_CONTENT, SWIPE_PREVIEW_FOOTER_H);
    lv_obj_set_flex_flow(now, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(now, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(now, 7, 0);
    lv_obj_clear_flag(now, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(now, LV_ALIGN_LEFT_MID, 2, 0);

    lv_obj_t *icon = lv_obj_create(now);
    lv_obj_remove_style_all(icon);
    lv_obj_set_size(icon, 22, 22);
    lv_obj_set_style_radius(icon, 7, 0);
    lv_obj_set_style_bg_color(icon, lv_color_hex(c_acc), 0);
    lv_obj_set_style_bg_opa(icon, LV_OPA_COVER, 0);
    lv_obj_clear_flag(icon, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *il = lv_label_create(icon);
    lv_label_set_text(il, initial);
    lv_obj_set_style_text_font(il, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(il, lv_color_hex(dash_ink_on(c_acc)), 0);
    lv_obj_center(il);

    lv_obj_t *cur = lv_label_create(now);
    lv_label_set_text(cur, cur_label);
    lv_obj_set_style_text_font(cur, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(cur, lv_color_hex(c_hi), 0);

    lv_obj_t *rail = lv_obj_create(foot);
    lv_obj_remove_style_all(rail);
    lv_obj_set_size(rail, RAIL_CONTENT_W(total) + 18, SWIPE_PREVIEW_FOOTER_H);
    lv_obj_set_style_pad_hor(rail, 8, 0);
    lv_obj_set_style_pad_ver(rail, 0, 0);
    lv_obj_set_style_radius(rail, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(rail, lv_color_hex(c_bg), 0);
    lv_obj_set_style_bg_opa(rail, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(rail, 1, 0);
    lv_obj_set_style_border_color(rail, lv_color_hex(c_dim), 0);
    lv_obj_set_style_border_opa(rail, LV_OPA_COVER, 0);
    lv_obj_clear_flag(rail, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(rail, LV_LAYOUT_NONE);
    lv_obj_align(rail, LV_ALIGN_CENTER, 0, 0);

    uint32_t active_dot = dash_mix_color(c_bg, c_hi, 92);
    rail_populate(&preview_rail, rail, total, c_mid, active_dot);
    const int prev_active = swipe_preview_last_active;
    swipe_preview_last_active = active_idx;
    if (prev_active >= 0 && prev_active < total && prev_active != active_idx) {
        rail_glide(&preview_rail, prev_active, active_idx, 180);
    } else {
        rail_lay_out(&preview_rail, active_idx, active_idx, 0.0f);
    }

    char pos_buf[16];
    snprintf(pos_buf, sizeof(pos_buf), "%d / %d", active_idx + 1, total);
    lv_obj_t *pos = lv_label_create(foot);
    lv_label_set_text(pos, pos_buf);
    lv_obj_set_style_text_font(pos, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(pos, lv_color_hex(c_mid), 0);
    lv_obj_set_style_text_letter_space(pos, 1, 0);
    lv_obj_align(pos, LV_ALIGN_RIGHT_MID, -2, 0);
}

static void swipe_preview_create(lv_obj_t *parent)
{
    if (swipe_preview_timer) {
        lv_timer_delete(swipe_preview_timer);
        swipe_preview_timer = NULL;
    }
    swipe_preview_layer = lv_obj_create(parent);
    lv_obj_remove_style_all(swipe_preview_layer);
    lv_obj_set_size(swipe_preview_layer, screen_size(), screen_size());
    lv_obj_set_pos(swipe_preview_layer, 0, 0);
    lv_obj_clear_flag(swipe_preview_layer, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(swipe_preview_layer, LV_OBJ_FLAG_HIDDEN);

    swipe_preview_panel = lv_obj_create(swipe_preview_layer);
    lv_obj_remove_style_all(swipe_preview_panel);
    lv_obj_set_style_opa(swipe_preview_panel, LV_OPA_COVER, 0);
    lv_obj_add_flag(swipe_preview_panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(swipe_preview_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(swipe_preview_panel, swipe_preview_gesture_cb,
                        LV_EVENT_GESTURE, NULL);
    lv_obj_align(swipe_preview_panel, LV_ALIGN_BOTTOM_MID, 0, SWIPE_PREVIEW_DOCK_EXTRA_B);
    lv_obj_set_style_opa(swipe_preview_panel, LV_OPA_COVER, 0);
    lv_obj_set_layout(swipe_preview_panel, LV_LAYOUT_NONE);

    swipe_preview_timer = lv_timer_create(swipe_preview_timer_cb,
                                          SWIPE_PREVIEW_HOLD_MS, NULL);
    lv_timer_set_repeat_count(swipe_preview_timer, -1);
    lv_timer_pause(swipe_preview_timer);
}

static void swipe_preview_dismiss(void)
{
    if (!swipe_preview_layer || !swipe_preview_panel) return;
    if (lv_obj_has_flag(swipe_preview_layer, LV_OBJ_FLAG_HIDDEN)) return;
    swipe_preview_timer_cb(swipe_preview_timer);
}

static void swipe_preview_gesture_cb(lv_event_t *e) {
    (void)e;
    if (!swipe_preview_visible) return;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir != LV_DIR_LEFT && dir != LV_DIR_RIGHT) return;
    nav_page_item_t items[DASH_NAV_MAX];
    int total = nav_collect_items(items, DASH_NAV_MAX);
    int cur = -1;
    for (int i = 0; i < total; i++) {
        if (items[i].page_idx == active_page) { cur = i; break; }
    }
    if (cur < 0 || total <= 1) return;
    int next = (cur + (dir == LV_DIR_LEFT ? 1 : total - 1)) % total;
    int idx = items[next].page_idx;
    nina_dashboard_show_page_user(idx);
    if (active_page == idx) {
        nav_arbiter_submit_user(idx, esp_timer_get_time() / 1000);
    }
    lv_indev_wait_release(indev);
}

static void swipe_preview_show(void)
{
    if (!swipe_preview_layer || !swipe_preview_panel || !current_theme) return;

    nav_page_item_t items[DASH_NAV_MAX];
    int total = nav_collect_items(items, DASH_NAV_MAX);
    int active_idx = -1;
    for (int i = 0; i < total; i++) {
        if (items[i].page_idx == active_page) { active_idx = i; break; }
    }
    if (total <= 1 || active_idx < 0) return;

    swipe_preview_build(items, total, active_idx);
    swipe_preview_visible = true;
    if (indicator_cont) lv_obj_add_flag(indicator_cont, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(swipe_preview_layer, LV_OBJ_FLAG_HIDDEN);
    swipe_preview_boost_refresh();
    lv_anim_delete(swipe_preview_panel, NULL);
    lv_obj_set_style_opa(swipe_preview_panel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_translate_y(swipe_preview_panel, SWIPE_PREVIEW_RISE_PX, 0);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, swipe_preview_panel);
    lv_anim_set_exec_cb(&a, swipe_preview_opa_cb);
    lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&a, SWIPE_PREVIEW_IN_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);

    lv_anim_init(&a);
    lv_anim_set_var(&a, swipe_preview_panel);
    lv_anim_set_exec_cb(&a, swipe_preview_y_cb);
    lv_anim_set_values(&a, SWIPE_PREVIEW_RISE_PX, 0);
    lv_anim_set_duration(&a, SWIPE_PREVIEW_IN_MS + 30);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);

    if (swipe_preview_timer) {
        lv_timer_set_period(swipe_preview_timer, SWIPE_PREVIEW_HOLD_MS);
        lv_timer_reset(swipe_preview_timer);
        lv_timer_resume(swipe_preview_timer);
    }
}

void nina_dashboard_set_page_change_cb(nina_page_change_cb_t cb) {
    page_change_cb = cb;
}

/* Any touch on the screen — sets flag to wake from screen sleep and records
 * the press position for the top/bottom edge-swipe shortcuts. */
static lv_coord_t screen_press_y = -1;
static lv_coord_t screen_press_x = -1;
static void screen_press_cb(lv_event_t *e) {
    LV_UNUSED(e);
    screen_touch_wake = true;
    /* LVGL is stopped during screen sleep; wake the data task NOW so the
     * backlight/LVGL resume does not wait for its multi-second sleep cycle. */
    if (data_task_handle) xTaskNotifyGive(data_task_handle);
    lv_indev_t *indev = lv_indev_active();
    if (indev) {
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        screen_press_x = p.x;
        screen_press_y = p.y;
    }
}

/* Walk the user-defined page order. Returns the next navigable absolute page
 * index in @p dir (+1 forward, -1 backward), or -1 when the current page is not
 * in the order / no other page is available. */
static int page_order_step(int current_page_idx, int dir) {
    int n = page_order_count();
    if (n <= 0) return -1;
    page_ref_t cur_id = page_idx_to_ref_id(current_page_idx);
    int cur = -1;
    for (int i = 0; i < n; i++) {
        if (page_order_get(i) == cur_id) { cur = i; break; }
    }
    if (cur < 0) return -1;
    for (int step = 1; step < n; step++) {
        int pos = (cur + dir * step + n) % n;
        int idx = -1;
        if (!page_ref_resolve(page_order_get(pos), &idx)) continue;
        if (idx == SETTINGS_PAGE_IDX(page_count)) continue;
        if (!page_is_navigable(idx)) continue;
        return idx;
    }
    return -1;
}

/* Swipe left/right to change pages (cycles through NINA + sysinfo) */
static void gesture_event_cb(lv_event_t *e) {
    if (total_page_count <= 1) return;
    /* If the wait/loading overlay is visible, a swipe cancels the load and
     * returns to the prior page via the arbiter.  Return immediately so the
     * normal page-swipe computation does not also run. */
    if (nina_wait_overlay_visible()) {
        nina_wait_overlay_cancel();
        return;
    }
    if (thumbnail_overlay && !lv_obj_has_flag(thumbnail_overlay, LV_OBJ_FLAG_HIDDEN)) return;
    if (nina_graph_visible()) return;
    if (nina_info_overlay_visible()) return;

    /* On the Moon page, a deliberate drag-to-rotate must not also flip pages.
     * The Moon touch handlers only exist on the Moon instance, so
     * moon_drag_was_rotate() can only be true there. A clean quick flick
     * (little finger travel) leaves was_rotate false and still navigates. */
    if (active_page == PAGE_IDX_IMG_MOON && moon_drag_was_rotate()) {
        return;
    }

    /* Block screen-level swipe on settings page — sliders need horizontal drag.
     * Only the header widget on the settings page handles page-switch gestures. */
    if (active_page == SETTINGS_PAGE_IDX(page_count)) return;

    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_get_act());
    /* Edge swipes: top edge down opens Settings; bottom edge up goes Home. */
    if (dir == LV_DIR_BOTTOM && screen_press_y >= 0 && screen_press_y < 56) {
        nina_dashboard_open_settings_user();
        lv_indev_wait_release(lv_indev_active());
        return;
    }
    if (dir == LV_DIR_TOP && screen_press_y >= screen_size() - 56) {
        nina_dashboard_go_home_user();
        lv_indev_wait_release(lv_indev_active());
        return;
    }
    int new_page = active_page;

    if (dir == LV_DIR_LEFT) {
        new_page = page_order_step(active_page, 1);
    } else if (dir == LV_DIR_RIGHT) {
        new_page = page_order_step(active_page, -1);
    } else {
        return;
    }
    if (new_page < 0) {
        /* Fallback for an unmapped page (e.g. a legacy path): retain the old
         * fixed-index walk so navigation can never go dead. */
        if (dir == LV_DIR_LEFT) {
            for (int step = 1; step < total_page_count; step++) {
                int candidate = (active_page + step) % total_page_count;
                if (candidate == SETTINGS_PAGE_IDX(page_count)) continue;
                if (!page_is_navigable(candidate)) continue;
                new_page = candidate;
                break;
            }
        } else {
            for (int step = 1; step < total_page_count; step++) {
                int candidate = (active_page - step + total_page_count) % total_page_count;
                if (candidate == SETTINGS_PAGE_IDX(page_count)) continue;
                if (!page_is_navigable(candidate)) continue;
                new_page = candidate;
                break;
            }
        }
    }

    /* Task 4.1: route USER nav through the arbiter. Commit immediately for
     * instant swipe feedback AND record a USER claim so the grace window
     * (nav_grace_s) protects this page from lower-priority sources until the
     * next resolve(). */
    /* Use the fade-out/fade-in transition (effect 1) for user swipes. The
     * previous instant cut read as a glitch; the 180 ms cross-fade is cheap
     * because only the two page roots are invalidated, and the idle refresh
     * throttle resumes as soon as it lands. */
    nina_dashboard_show_page_user(new_page);
    nav_arbiter_submit_user(new_page, esp_timer_get_time() / 1000);

    /* Swallow the rest of this press. LVGL raises one gesture per press, then
     * still delivers the release to whatever object sits under the finger,
     * which is now the DESTINATION page: on a capture layout that object is the
     * picture, whose short click cycles the view. Waiting for the release keeps
     * a swipe a swipe. The button and web navigation paths never come through
     * here, and a second swipe needs a new press anyway. */
    lv_indev_wait_release(lv_indev_active());
}

/* ── Default-screen tap shortcut (v83) ─────────────────────────────────
 * Tapping the Home (default) page jumps to a configured target page for a
 * user-set number of seconds, then returns to the Home page. The hold lives in
 * the nav arbiter, so an automatic rung cannot yank the page back early; a
 * manual swipe cancels it (nav_arbiter_submit_user clears a hold for a
 * different page). Taps on interactive controls are consumed by them and never
 * reach this handler. */
static lv_timer_t *s_tap_return_timer = NULL;
static int         s_tap_return_target = -1;
static int64_t     s_tap_return_deadline_ms = 0;

static void default_tap_return_cb(lv_timer_t *t) {
    LV_UNUSED(t);
    if (s_tap_return_target < 0) return;
    if (active_page != s_tap_return_target) {
        /* User navigated away; the arbiter already cleared the hold. */
        s_tap_return_target = -1;
        return;
    }
    if (!app_config_get()->default_tap_enabled) {
        s_tap_return_target = -1;
        return;
    }
    /* Only return once the configured stay time has actually elapsed. */
    if (esp_timer_get_time() / 1000 < s_tap_return_deadline_ms) return;
    int home = nav_arbiter_home_page();
    if (home >= 0 && home != active_page) {
        nina_dashboard_show_page_user(home);
        nav_arbiter_submit_user(home, esp_timer_get_time() / 1000);
    }
    s_tap_return_target = -1;
}

static void default_tap_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    const app_config_t *cfg = app_config_get();
    if (!cfg->default_tap_enabled) return;

    int home = nav_arbiter_home_page();
    if (home < 0 || active_page != home) return;

    int target = -1;
    if (!page_ref_resolve((page_ref_t)cfg->default_tap_target_page, &target)) return;
    if (target == home || target == SETTINGS_PAGE_IDX(page_count)) return;
    if (!nina_dashboard_page_is_available(target)) return;

    int64_t now_ms = esp_timer_get_time() / 1000;
    int64_t deadline_ms = now_ms + (int64_t)cfg->default_tap_return_s * 1000;
    /* Arm the hold BEFORE navigating: showing the target fires the page-change
     * callback, which wakes the data task; if the arbiter resolves in that
     * window before the hold exists it sees the default rung (Home) and yanks
     * the page straight back. */
    nav_arbiter_notify_tap_hold(target, deadline_ms);
    nina_dashboard_show_page_user(target);
    nav_arbiter_submit_user(target, now_ms);
    s_tap_return_target = target;
    s_tap_return_deadline_ms = deadline_ms;
    if (!s_tap_return_timer) {
        s_tap_return_timer = lv_timer_create(default_tap_return_cb, 1000, NULL);
    }
}

/* Target name: click to request thumbnail */
static void target_name_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_thumbnail_request();
}

/* RMS widget: click to open RMS graph overlay */
static void rms_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_graph_show(GRAPH_TYPE_RMS, active_page);
}

/* HFR widget: click to open HFR graph overlay */
static void hfr_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_graph_show(GRAPH_TYPE_HFR, active_page);
}

/* Exposure arc: click to open camera + weather info overlay */
static void exposure_arc_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_info_overlay_show(INFO_OVERLAY_CAMERA, active_page);
}

/* Flip time box: click to open mount position info overlay */
static void flip_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_info_overlay_show(INFO_OVERLAY_MOUNT, active_page);
}

/* Stars box: click to open image statistics info overlay. Bound directly on
 * the square STARS tile and, via nina_dashboard_bind_tap(NINA_TAP_STARS), on
 * any other layout's own stars tile on either family. */
static void stars_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_info_overlay_show(INFO_OVERLAY_IMAGESTATS, active_page);
}

/* Sequence box: click to open sequence details info overlay */
static void sequence_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_info_overlay_show(INFO_OVERLAY_SEQUENCE, active_page);
}

/* Filter label: click to open filter wheel info overlay */
static void filter_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_info_overlay_show(INFO_OVERLAY_FILTER, active_page);
}

/* HFR box: long-press to open autofocus V-curve overlay */
static void autofocus_long_press_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_info_overlay_show(INFO_OVERLAY_AUTOFOCUS, active_page);
}

/* Time remaining box: click to open session statistics overlay */
static void session_stats_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    nina_info_overlay_show(INFO_OVERLAY_SESSION_STATS, active_page);
}

/* ── Alternate-layout seam (nina_layout_alt.h) ──
 * The overlay callbacks above are static to this file; the layout modules live
 * in their own translation units. These two functions are the entire surface
 * they reach nina_dashboard.c through. */

/* Per-instance view mode, RAM only: it survives a slot rebuild, resets to FULL
 * on boot and is never written to NVS. The effective mode is computed in
 * nina_dashboard_refresh_view() so a page with no picture yet shows its
 * readings composition on its own. */
static uint8_t s_view_mode[MAX_NINA_INSTANCES];

/* Page background tap: step to the next composition. A page with no picture has
 * nothing to cycle, so the tap does nothing there. */
static void view_cycle_click_cb(lv_event_t *e) {
    LV_UNUSED(e);
    int inst = abs_page_to_instance(active_page);
    if (inst < 0) return;
    if (!nina_layout_image_has_capture(inst)) return;
    s_view_mode[inst] = (uint8_t)((s_view_mode[inst] + 1) % 4);
    nina_dashboard_refresh_view(inst);
}

/* What that instance is actually showing: the stored mode once it holds a
 * picture, the readings-only page until then and again after the picture is
 * released on leave. */
static nina_view_mode_t effective_view_mode(int instance) {
    if (instance < 0 || instance >= MAX_NINA_INSTANCES) return NINA_VIEW_NUMBERS;
    return nina_layout_image_has_capture(instance)
         ? (nina_view_mode_t)s_view_mode[instance]
         : NINA_VIEW_NUMBERS;
}

void nina_dashboard_refresh_view(int instance) {
    if (instance < 0 || instance >= MAX_NINA_INSTANCES) return;
    dashboard_page_t *p = &pages[instance];
    if (!p->page || !nina_layout_uses_capture(p->layout)) return;
    nina_layout_alt_set_view(p, effective_view_mode(instance));
    /* The dot strip is part of the composition on a round board, so it has to
     * be re-decided whenever the mode moves, not only on a page change. */
    update_indicators();
}

void nina_layout_alt_set_view(dashboard_page_t *p, nina_view_mode_t mode) {
    if (!p || !p->page) return;

    /* The picture itself, at the one choke point every view change goes
     * through. NUMBERS draws it fully transparent; every other mode draws it
     * solid. It is NEVER hidden: cap_img is what carries the view-cycle tap and
     * the long-press preview, LVGL's input search skips a hidden object, and a
     * hidden picture would strand the page in NUMBERS with no way back. A
     * transparent image is still hit-testable. Only the round boards get this:
     * the square Image-forward page keeps its text over the picture in every
     * mode. Set-if-changed, because a local style write invalidates the object
     * and every invalidation on this panel is a full-frame redraw. */
    if (layout_uses_round_overlay(p->layout) && p->alt.cap_img) {
        lv_opa_t want = (mode == NINA_VIEW_NUMBERS) ? LV_OPA_TRANSP : LV_OPA_COVER;
        if (lv_obj_get_style_image_opa(p->alt.cap_img, 0) != want) {
            lv_obj_set_style_image_opa(p->alt.cap_img, want, 0);
        }
    }

#if CONFIG_NINA_FAMILY_ROUND
    /* The overlay next: the layout's own set_view reads what the overlay is
     * showing (its readings-only ring replaces the rim arc, for one). */
    if (layout_uses_round_overlay(p->layout)) nina_round_overlay_set_view(p, mode);
#endif
    switch (p->layout) {
        case 1: nina_layout_image_set_view(p, mode); break;
#if CONFIG_NINA_FAMILY_ROUND
        case 0: nina_layout_dashboard_round_set_view(p, mode); break;
        case 2: nina_layout_halo_set_view(p, mode); break;
        case 4: nina_layout_orbit_set_view(p, mode); break;
#endif
        case 5: nina_layout_rail_set_view(p, mode); break;
        case 7: nina_layout_rings_set_view(p, mode); break;
        default: break;
    }
}

void nina_dashboard_bind_tap(lv_obj_t *obj, nina_tap_target_t which) {
    if (!obj) return;
    if (which == NINA_TAP_VIEW_CYCLE) {
        /* SHORT_CLICKED, not CLICKED: the same object also carries the long
         * press that opens the full-screen picture, and LVGL raises CLICKED on
         * the release of a long press too. */
        lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(obj, view_cycle_click_cb, LV_EVENT_SHORT_CLICKED, NULL);
        return;
    }
    if (which == NINA_TAP_CAPTURE_LONG) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(obj, target_name_click_cb, LV_EVENT_LONG_PRESSED, NULL);
        return;
    }
    if (which == NINA_TAP_HFR) {
        /* Same pair the square HFR box carries: short click opens the HFR
         * graph, long press opens the autofocus curve. */
        lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(obj, hfr_click_cb, LV_EVENT_SHORT_CLICKED, NULL);
        lv_obj_add_event_cb(obj, autofocus_long_press_cb, LV_EVENT_LONG_PRESSED, NULL);
        return;
    }
    lv_event_cb_t cb;
    switch (which) {
        case NINA_TAP_CAPTURE:  cb = target_name_click_cb;   break;
        case NINA_TAP_SEQUENCE: cb = sequence_click_cb;      break;
        case NINA_TAP_RMS:      cb = rms_click_cb;           break;
        case NINA_TAP_FLIP:     cb = flip_click_cb;          break;
        case NINA_TAP_SESSION:  cb = session_stats_click_cb; break;
        case NINA_TAP_FILTER:   cb = filter_click_cb;        break;
        case NINA_TAP_EXPOSURE: cb = exposure_arc_click_cb; break;
        case NINA_TAP_STARS:    cb = stars_click_cb;         break;
        case NINA_TAP_POWER:    cb = bottom_row_click_cb;    break;
        default:                return;
    }
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(obj, cb, LV_EVENT_CLICKED, NULL);
}

void nina_layout_alt_apply_theme(dashboard_page_t *p) {
    if (!p || !p->page) return;
    switch (p->layout) {
        case 1: nina_layout_image_apply_theme(p); break;
#if CONFIG_NINA_FAMILY_ROUND
        case 2: nina_layout_halo_apply_theme(p); break;
        case 4: nina_layout_orbit_apply_theme(p); break;
#endif
        case 5: nina_layout_rail_apply_theme(p); break;
        case 7: nina_layout_rings_apply_theme(p); break;
        case 8: nina_layout_ground_apply_theme(p); break;
        case 9: nina_layout_skywords_apply_theme(p); break;
        default: break;
    }
#if CONFIG_NINA_FAMILY_ROUND
    if (layout_uses_round_overlay(p->layout)) nina_round_overlay_apply_theme(p);
#endif
}

/* True iff NINA instance has a non-empty URL and is enabled in config */
static bool slot_is_available_cfg(int instance) {
    if (instance < 0 || instance >= MAX_NINA_INSTANCES) return false;
    const char *url = app_config_get_instance_url(instance);
    return (url[0] != '\0') && app_config_is_instance_enabled(instance);
}

/* ── Lazy optional-page lifecycle ──
 * The optional feature pages (AllSky, Spotify, Image Display, JSON, HA, OctoPrint)
 * are created on FIRST ENABLE, not at boot: a feature that is off costs no
 * PSRAM and no boot latency. Index positions stay reserved either way — the
 * nav pointer is NULL while the feature is off, and every consumer already
 * NULL-checks it, exactly like an unavailable NINA slot.
 *
 * Disable hides the tree and drops the nav pointer but does NOT destroy the
 * widgets: nina_idle_indicator holds raw child pointers into the AllSky and
 * Spotify pages with no removal API, and none of the page modules has a deinit
 * that would clear its own statics, so a delete would leave dangling pointers.
 * Re-enable reuses the existing tree.
 *
 * @param ops      Page ops (create + apply_theme are used here).
 * @param created  Storage for the created object; NULL until first enable.
 * @param nav      Navigation pointer; NULL whenever the feature is disabled.
 * @param page_idx Absolute page index, used to bail off a page being disabled.
 * @param enabled  Desired state.
 *
 * Caller must hold the LVGL display lock.
 */
static void optional_page_set_enabled(const page_ops_t *ops, lv_obj_t **created,
                                      lv_obj_t **nav, int page_idx, bool enabled) {
    /* The web server starts before create_nina_dashboard(), so an httpd worker
     * can reach this through a live config apply while main_cont is still NULL.
     * Without this guard the enable path would ops->create(NULL), which builds a
     * stray LVGL screen that create_nina_dashboard() then orphans when it clears
     * the *_created pointers. Boot reads the same config a moment later, so
     * dropping the call loses nothing. */
    if (!main_cont) return;
    if (enabled) {
        if (!*created) {
            *created = ops->create(main_cont);
            if (!*created) return;              /* create failed: stay disabled */
            lv_obj_add_flag(*created, LV_OBJ_FLAG_HIDDEN);
            /* v83: let a tap on this page root bubble to main_cont's
             * default-screen shortcut handler. */
            lv_obj_add_flag(*created, LV_OBJ_FLAG_EVENT_BUBBLE);
            /* Boot-created pages get themed by the apply_theme sweep at the end
             * of create_nina_dashboard(); a page created later needs it here. */
            if (ops->apply_theme) ops->apply_theme();
        }
        *nav = *created;
    } else {
        /* Currently viewing it: move to Summary before it leaves navigation. */
        if (active_page == page_idx && *nav) {
            nina_dashboard_show_page(PAGE_IDX_SUMMARY, total_page_count);
        }
        if (*created) lv_obj_add_flag(*created, LV_OBJ_FLAG_HIDDEN);
        *nav = NULL;
    }
}

/* Set up the dashboard with one page per NINA instance */
void create_nina_dashboard(lv_obj_t *parent, int instance_count) {
    app_config_t *cfg = app_config_get();
    /* v85: one-time move of the old global HA default sub-page to the new
     * HA2/HA3 device-page pins. Idempotent (clears the obsolete field). */
    ha_page_migrate_legacy_default();
    current_theme = themes_get(cfg->theme_index);
    update_styles();

    scr_dashboard = parent;

    /* Fresh screen: any indicator/preview objects from a previous build are
     * gone with the old parent; drop cached pointers and the preview timer. */
    indicator_cont = NULL;
    indicator_count = 0;
    swipe_preview_layer = NULL;
    swipe_preview_panel = NULL;
    swipe_preview_visible = false;
    swipe_preview_last_active = -1;
    rail_motion_stop();
    memset(&preview_rail, 0, sizeof(preview_rail));
    memset(&indicator_rail, 0, sizeof(indicator_rail));
    if (swipe_preview_timer) {
        lv_timer_delete(swipe_preview_timer);
        swipe_preview_timer = NULL;
    }

    /* Clear stale idle indicator pointers before creating new pages */
    nina_idle_indicator_reset();

    /* Same reason as the idle-indicator reset above: this function builds a
     * fresh screen, so any object a previous build recorded is gone. Clearing
     * the lazy-creation records keeps "created == non-NULL means live object"
     * true; without it a re-entry would hand out a dangling pointer instead of
     * creating the page again. */
    allsky_page_created = NULL;
    allsky_obj = NULL;
    json_page_created = NULL;
    json_obj = NULL;
    ha_page_reset_tree();
    octoprint_page_created = NULL;
    octoprint_obj = NULL;
    adsb_page_created = NULL;
    adsb_obj = NULL;
    spotify_page_created = NULL;
    spotify_obj = NULL;
    memset(img_created, 0, sizeof(img_created));
    memset(img_obj, 0, sizeof(img_obj));

    /* Reserved fixed NINA index band: the band is always MAX_NINA_INSTANCES wide.
     * Slot i always maps to instance i at absolute index NINA_PAGE_OFFSET + i.
     * page_count is the constant band width so SETTINGS_PAGE_IDX / SYSINFO_PAGE_IDX
     * never shift with the enabled count. There is NO floor to 1; a disabled or
     * URL-less instance simply has an unavailable (NULL) slot. */
    page_count = MAX_NINA_INSTANCES;        /* constant band width */
    nina_available_count = 0;
    for (int i = 0; i < MAX_NINA_INSTANCES; i++) {
        nina_slot_available[i] = slot_is_available_cfg(i);
        if (nina_slot_available[i]) nina_available_count++;
    }
    active_page = PAGE_IDX_SUMMARY;         /* Summary is the boot default */

    main_cont = lv_obj_create(scr_dashboard);
    lv_obj_remove_style_all(main_cont);
    lv_obj_set_size(main_cont, screen_size(), screen_size());
    lv_obj_set_style_bg_color(main_cont, lv_color_hex(current_theme->bg_main), 0);
    lv_obj_set_style_bg_opa(main_cont, LV_OPA_COVER, 0);
    /* Every page now carries its own round composition, so the universal page
     * parent keeps the historical 16 px pad on both families. Pages that want
     * the inscribed square ask ui_page_inset() for it; pages that want the whole
     * disc negate this pad the way the image page always has. */
    lv_obj_set_style_pad_all(main_cont, OUTER_PADDING, 0);
    /* Never a scroll host. A full-bleed page (image pages, Image-forward,
     * OctoPrint Immersive) negates that pad and overhangs the content box by
     * 16 px on the right and bottom; with the default SCROLLABLE flag a swipe
     * chains up here, drags the whole page by that overhang and the throw
     * settles at the limit, not at 0, so the page stays shifted after the
     * gesture (bench B10 on the 3.4C). Pages switch by HIDDEN + translate_x. */
    lv_obj_remove_flag(main_cont, LV_OBJ_FLAG_SCROLLABLE);

    /* Optional feature pages — created here ONLY if the feature is enabled in
     * config; otherwise on the first runtime enable (see
     * optional_page_set_enabled above). Ops are registered unconditionally and
     * BEFORE any create, so ops-based dispatch is live for every subsequent
     * reference to the page whether or not it exists yet. */

    /* AllSky page — PAGE_IDX_ALLSKY */
    page_registry_set_ops(PAGE_REF_ALLSKY, &s_allsky_page_ops);
    optional_page_set_enabled(&s_allsky_page_ops, &allsky_page_created,
                              &allsky_obj, PAGE_IDX_ALLSKY, cfg->allsky_enabled);

    /* JSON Display page — PAGE_IDX_JSON */
    page_registry_set_ops(PAGE_REF_JSON, &s_json_page_ops);
    optional_page_set_enabled(&s_json_page_ops, &json_page_created,
                              &json_obj, PAGE_IDX_JSON, cfg->json_enabled);

    /* Home Assistant pages — PAGE_IDX_HA, PAGE_IDX_HA2, PAGE_IDX_HA3. */
    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        page_registry_set_ops(page_ref_ha_for_subpage(p), &s_ha_page_ops[p]);
        optional_page_set_enabled(&s_ha_page_ops[p], &ha_page_created[p],
                                  &ha_obj[p], ha_page_idx[p], cfg->ha_enabled);
    }

    /* OctoPrint 3D Printer page — PAGE_IDX_OCTOPRINT */
    page_registry_set_ops(PAGE_REF_OCTOPRINT, &s_octoprint_page_ops);
    optional_page_set_enabled(&s_octoprint_page_ops, &octoprint_page_created,
                              &octoprint_obj, PAGE_IDX_OCTOPRINT, cfg->octoprint_enabled);

#if !NINA_LEAN_EXTERNAL
    /* ADS-B page — PAGE_IDX_ADSB */
    page_registry_set_ops(PAGE_REF_ADSB, nina_adsb_page_ops());
    optional_page_set_enabled(nina_adsb_page_ops(), &adsb_page_created,
                              &adsb_obj, PAGE_IDX_ADSB, cfg->flights_enabled);
#endif

    /* Spotify page — PAGE_IDX_SPOTIFY */
    page_registry_set_ops(PAGE_REF_SPOTIFY, &s_spotify_page_ops);
    optional_page_set_enabled(&s_spotify_page_ops, &spotify_page_created,
                              &spotify_obj, PAGE_IDX_SPOTIFY, cfg->spotify_enabled);

    /* Clock page — PAGE_IDX_CLOCK, always present, hidden initially. */
    page_registry_set_ops(PAGE_REF_CLOCK, &s_clock_page_ops);
    clock_obj = s_clock_page_ops.create(main_cont);
    lv_obj_add_flag(clock_obj, LV_OBJ_FLAG_HIDDEN);

    /* Image pages — PAGE_IDX_IMG_GOES..PAGE_IDX_IMG_CLOUDS. One ops table per
     * instance, registered under its own frozen id; created only if enabled. */
    for (int s = 0; s < IMG_SRC_COUNT; s++) {
        page_registry_set_ops(s_img_ref[s], s_img_ops[s]);
        optional_page_set_enabled(s_img_ops[s], &img_created[s], &img_obj[s],
                                  PAGE_IDX_IMG_GOES + s,
                                  image_page_config_enabled(cfg, (image_src_t)s));
    }

    /* Summary page — PAGE_IDX_SUMMARY, visible by default */
    page_registry_set_ops(PAGE_REF_SUMMARY, &s_summary_page_ops);
    summary_obj = s_summary_page_ops.create(main_cont);

    /* NINA instance pages — absolute index NINA_PAGE_OFFSET + i, hidden initially.
     * Slot i maps to instance i (fixed identity). Index positions are reserved,
     * but the LVGL page object is created ONLY for an available slot; an
     * unavailable slot is left NULL so the internal-heap footprint stays
     * proportional to enabled instances. The arc timer is created only when the
     * page exists. */
    for (int i = 0; i < MAX_NINA_INSTANCES; i++) {
        if (!nina_slot_available[i]) {
            pages[i].page = NULL;
            pages[i].arc_timer = NULL;
            continue;
        }
        create_dashboard_page(&pages[i], main_cont, i);
        lv_obj_add_flag(pages[i].page, LV_OBJ_FLAG_HIDDEN);
        pages[i].arc_timer = lv_timer_create(arc_interp_timer_cb, ARC_TIMER_MS, &pages[i]);
        /* Runs only while the page is visible; show_page_at() resumes it. */
        if (active_page != NINA_PAGE_OFFSET + i) lv_timer_pause(pages[i].arc_timer);
    }

    /* Settings page — lazy-loaded on demand (SETTINGS_PAGE_IDX).
     * NOT created at boot to save internal heap for OTA task. */
    settings_obj = NULL;

    /* System info page — always last (SYSINFO_PAGE_IDX), hidden initially */
    page_registry_set_ops(PAGE_REF_SYSINFO, &s_sysinfo_page_ops);
    sysinfo_obj = s_sysinfo_page_ops.create(main_cont);
    lv_obj_add_flag(sysinfo_obj, LV_OBJ_FLAG_HIDDEN);
    total_page_count = page_count + EXTRA_PAGES;  /* allsky + spotify + clock + 6 image pages + json + ha + octoprint + adsb + summary + NINA pages + settings + sysinfo */

    /* Swipe preview overlay + tiny global screen indicator (all navigable
     * pages in saved swipe order, settings excluded). */
    swipe_preview_create(scr_dashboard);
    create_page_indicator(scr_dashboard);

    /* v83: catch taps on the Home page. Page roots bubble their CLICKED here so
     * a tap anywhere on the currently-shown Home page triggers the shortcut;
     * taps on interactive widgets/tiles are consumed by them and do not bubble. */
    lv_obj_add_event_cb(main_cont, default_tap_click_cb, LV_EVENT_CLICKED, NULL);
    {
        uint32_t nchild = lv_obj_get_child_count(main_cont);
        for (uint32_t ci = 0; ci < nchild; ci++) {
            lv_obj_t *child = lv_obj_get_child(main_cont, (int32_t)ci);
            if (child) lv_obj_add_flag(child, LV_OBJ_FLAG_EVENT_BUBBLE);
        }
    }

    /* Always enable swipe gestures */
    lv_obj_add_event_cb(scr_dashboard, gesture_event_cb, LV_EVENT_GESTURE, NULL);
    lv_obj_add_event_cb(scr_dashboard, screen_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_clear_flag(scr_dashboard, LV_OBJ_FLAG_GESTURE_BUBBLE);

    // Graph overlay (on top of pages, below thumbnail)
    nina_graph_overlay_create(scr_dashboard);

    // Info overlay (on top of pages, below thumbnail)
    nina_info_overlay_create(scr_dashboard);

    // Thumbnail overlay (on top of pages)
    nina_thumbnail_create(scr_dashboard);

    // OTA update prompt overlay (on top of everything)
    nina_ota_prompt_create(scr_dashboard);

    // Generic wait/loading overlay (created last so it sits on top)
    nina_wait_overlay_create(scr_dashboard);

    // Make header box clickable on available pages to open thumbnail
    for (int i = 0; i < MAX_NINA_INSTANCES; i++) {
        if (pages[i].page && pages[i].header_box) {
            lv_obj_add_flag(pages[i].header_box, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(pages[i].header_box, target_name_click_cb, LV_EVENT_CLICKED, NULL);
        }
    }

    /* One layout-cycle timer for every instance page, created once: an LVGL
     * timer is not tied to any object, so a re-entry keeps the first one. */
    if (!s_cycle_timer) s_cycle_timer = lv_timer_create(layout_cycle_tick_cb, 1000, NULL);

    nina_dashboard_apply_theme(cfg->theme_index);
    s_auto_theme_light = themes_get(10)->is_light;
    if (!auto_theme_timer) {
        auto_theme_timer = lv_timer_create(auto_theme_tick_cb, 60000, NULL);
    }
}

bool nina_dashboard_slot_available(int instance) {
    if (instance < 0 || instance >= MAX_NINA_INSTANCES) return false;
    return nina_slot_available[instance];
}

void nina_dashboard_rebuild_slot(int instance) {
    if (instance < 0 || instance >= MAX_NINA_INSTANCES) return;
    bool want = slot_is_available_cfg(instance);
    bool have = nina_slot_available[instance];
    /* Layout change on the page being shown: rebuild in place and fade the new
     * layout in, with no detour through the Summary page. */
    bool swap_in_place = false;
    /* Layout swap on a slot that stays available: the dot count and the
     * Summary card set do not change. */
    bool layout_swap = false;

    /* A nina_layout change keeps the slot available but replaces the whole
     * widget tree, so it has to tear down and rebuild rather than no-op.
     * Recurse once through the destroy path, then fall through to create. */
    if (want && have) {
        const uint8_t old_layout = pages[instance].layout;
        uint8_t want_layout = layout_for_instance(instance);
        if (want_layout == old_layout) return;   /* nothing to do */
        have = false;
        layout_swap = true;
        swap_in_place = (active_page == NINA_PAGE_OFFSET + instance);
        /* Keep the retained picture when the new layout shows it with the same
         * fit, so it appears at once. The store owns only the buffer and its
         * descriptor, no widget pointer, and the new tree reattaches it inside
         * create_dashboard_page() (nina_layout_image_reattach_capture()). */
        if (nina_layout_uses_capture(old_layout) &&
            !(nina_layout_uses_capture(want_layout) &&
              nina_layout_capture_fit(old_layout) == nina_layout_capture_fit(want_layout))) {
            nina_layout_image_release_capture(instance);
        }
        if (pages[instance].arc_timer) {
            lv_timer_delete(pages[instance].arc_timer);
            pages[instance].arc_timer = NULL;
        }
        if (pages[instance].page) {
            lv_obj_delete(pages[instance].page);
            pages[instance].page = NULL;
        }
        /* Mirror the destroy branch: the create path below re-increments. */
        nina_slot_available[instance] = false;
        if (nina_available_count > 0) nina_available_count--;
    } else if (want == have) {
        return;                               /* nothing to do */
    }

    if (want && !have) {
        /* Create the slot's page + arc timer. The fresh widgets carry creation
         * defaults, so force the next poll to repaint the offline layout. */
        nina_dashboard_invalidate_disconnect_gate(instance);
        create_dashboard_page(&pages[instance], main_cont, instance);
        /* v83: keep taps on this page root bubbling to main_cont's shortcut
         * handler after a runtime rebuild. */
        if (pages[instance].page)
            lv_obj_add_flag(pages[instance].page, LV_OBJ_FLAG_EVENT_BUBBLE);
        pages[instance].arc_timer =
            lv_timer_create(arc_interp_timer_cb, ARC_TIMER_MS, &pages[instance]);
        if (swap_in_place) {
            /* Same frame as the old tree's delete, so nothing else is ever
             * drawn in between: the new layout fades in from black. */
            lv_obj_set_style_opa(pages[instance].page, LV_OPA_TRANSP, 0);
            lv_timer_ready(pages[instance].arc_timer);
            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_exec_cb(&a, fade_anim_cb);
            lv_anim_set_var(&a, pages[instance].page);
            lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
            lv_anim_set_duration(&a, 180);
            lv_anim_start(&a);
        } else {
            lv_obj_add_flag(pages[instance].page, LV_OBJ_FLAG_HIDDEN);
            /* Runs only while the page is visible; show_page_at() resumes it. */
            if (active_page != NINA_PAGE_OFFSET + instance)
                lv_timer_pause(pages[instance].arc_timer);
        }
        if (pages[instance].header_box) {
            lv_obj_add_flag(pages[instance].header_box, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(pages[instance].header_box,
                                target_name_click_cb, LV_EVENT_CLICKED, NULL);
        }
        nina_slot_available[instance] = true;
        nina_available_count++;
        apply_theme_to_page(&pages[instance]);
    } else {
        /* Destroy the slot's page + arc timer */
        if (nina_layout_uses_capture(pages[instance].layout)) {
            nina_layout_image_release_capture(instance);
        }
        if (active_page == NINA_PAGE_OFFSET + instance) {
            /* Pre-move off the dying page; the arbiter re-resolves next tick. */
            nina_dashboard_show_page(PAGE_IDX_SUMMARY, total_page_count);
        }
        if (pages[instance].arc_timer) {
            lv_timer_delete(pages[instance].arc_timer);
            pages[instance].arc_timer = NULL;
        }
        if (pages[instance].page) {
            lv_obj_delete(pages[instance].page);
            pages[instance].page = NULL;
        }
        nina_slot_available[instance] = false;
        if (nina_available_count > 0) nina_available_count--;
    }

    /* page_count (band width) and total_page_count are CONSTANT under the
     * reserved band, so SETTINGS/SYSINFO indices do not move. Only the dot
     * strip (sized to the available count) and the summary need a refresh.
     * A layout swap changes neither, only whether the dots show. */
    if (!layout_swap) {
        create_page_indicator(scr_dashboard);  /* rebuilds dots */
        summary_page_rebuild();                                      /* Task 1.3c */
    }
    update_indicators();
}

void nina_dashboard_show_page(int page_index, int instance_count) {
    if (page_index < 0 || page_index >= total_page_count) return;
    /* Reject navigation to a page with no backing object: a disabled optional
     * feature page or an unavailable NINA slot. */
    if (!page_is_navigable(page_index)) return;
    if (page_index == active_page) return;

    hide_page_at(active_page);
    active_page = page_index;
    show_page_at(active_page);

    update_indicators();

    if (page_change_cb) {
        page_change_cb(active_page);
    }
}

void nina_dashboard_show_page_user(int page_index)
{
    if (page_index < 0 || page_index >= total_page_count) return;
    if (!page_is_navigable(page_index) || page_index == active_page) return;
    const int prev = active_page;
    nina_dashboard_show_page_animated(page_index, 0, 1);
    if (active_page == page_index && prev != page_index) {
        swipe_preview_show();
    }
}

void nina_dashboard_open_settings_user(void) {
    int settings_idx = SETTINGS_PAGE_IDX(page_count);
    if (active_page == settings_idx) return;
    if (!page_is_navigable(settings_idx)) return;
    nina_dashboard_show_page_animated(settings_idx, 0, 1);
    nav_arbiter_submit_user(settings_idx, esp_timer_get_time() / 1000);
}

void nina_dashboard_go_home_user(void) {
    int home = nav_arbiter_home_page();
    if (home < 0 || home == SETTINGS_PAGE_IDX(page_count)) {
        home = PAGE_IDX_CLOCK;
        if (!page_is_navigable(home)) home = PAGE_IDX_SUMMARY;
    }
    if (home < 0 || home == active_page || !page_is_navigable(home)) return;
    nina_dashboard_show_page_user(home);
    nav_arbiter_submit_user(home, esp_timer_get_time() / 1000);
}

int nina_dashboard_get_active_page(void) {
    return active_page;
}

bool nina_dashboard_is_allsky_page(void) {
    return allsky_obj != NULL && active_page == PAGE_IDX_ALLSKY;
}

void nina_dashboard_set_allsky_enabled(bool enabled) {
    optional_page_set_enabled(&s_allsky_page_ops, &allsky_page_created,
                              &allsky_obj, PAGE_IDX_ALLSKY, enabled);
}

bool nina_dashboard_is_json_page(void) {
    return json_obj != NULL && active_page == PAGE_IDX_JSON;
}

void nina_dashboard_set_json_enabled(bool enabled) {
    optional_page_set_enabled(&s_json_page_ops, &json_page_created,
                              &json_obj, PAGE_IDX_JSON, enabled);
}

bool nina_dashboard_is_ha_page(void) {
    return (ha_obj[0] != NULL && active_page == PAGE_IDX_HA) ||
           (ha_obj[1] != NULL && active_page == PAGE_IDX_HA2) ||
           (ha_obj[2] != NULL && active_page == PAGE_IDX_HA3);
}

void nina_dashboard_set_ha_enabled(bool enabled) {
    for (int p = 0; p < HA_DASH_MAX_PAGES; p++) {
        optional_page_set_enabled(&s_ha_page_ops[p], &ha_page_created[p],
                                  &ha_obj[p], ha_page_idx[p], enabled);
    }
    /* If the config shrank below the page currently on screen, leave it. */
    if ((active_page == PAGE_IDX_HA2 && ha_page_get_count() < 2) ||
        (active_page == PAGE_IDX_HA3 && ha_page_get_count() < 3)) {
        if (nina_dashboard_page_is_available(PAGE_IDX_HA)) {
            nina_dashboard_show_page(PAGE_IDX_HA, total_page_count);
        } else {
            nina_dashboard_show_page(PAGE_IDX_SUMMARY, total_page_count);
        }
    }
}

bool nina_dashboard_is_octoprint_page(void) {
    return octoprint_obj != NULL && active_page == PAGE_IDX_OCTOPRINT;
}

void nina_dashboard_set_octoprint_enabled(bool enabled) {
    optional_page_set_enabled(&s_octoprint_page_ops, &octoprint_page_created,
                              &octoprint_obj, PAGE_IDX_OCTOPRINT, enabled);
}

bool nina_dashboard_is_adsb_page(void) {
    return active_page == PAGE_IDX_ADSB && get_page_obj(PAGE_IDX_ADSB) != NULL;
}

void nina_dashboard_set_adsb_enabled(bool enabled) {
#if !NINA_LEAN_EXTERNAL
    optional_page_set_enabled(nina_adsb_page_ops(), &adsb_page_created,
                              &adsb_obj, PAGE_IDX_ADSB, enabled);
#else
    (void)enabled;
#endif
}

bool nina_dashboard_is_spotify_page(void) {
    return spotify_obj != NULL && active_page == PAGE_IDX_SPOTIFY;
}

void nina_dashboard_set_spotify_enabled(bool enabled) {
    optional_page_set_enabled(&s_spotify_page_ops, &spotify_page_created,
                              &spotify_obj, PAGE_IDX_SPOTIFY, enabled);
}

void nina_dashboard_set_image_page_enabled(int src, bool enabled) {
    if (src < 0 || src >= IMG_SRC_COUNT) return;
    optional_page_set_enabled(s_img_ops[src], &img_created[src], &img_obj[src],
                              PAGE_IDX_IMG_GOES + src, enabled);
}

bool nina_dashboard_is_clock_page(void) {
    return active_page == PAGE_IDX_CLOCK;
}

bool nina_dashboard_is_settings_page(void) {
    return active_page == SETTINGS_PAGE_IDX(page_count);
}

bool nina_dashboard_is_sysinfo_page(void) {
    return active_page == SYSINFO_PAGE_IDX(page_count);
}

bool nina_dashboard_is_summary_page(void) {
    return active_page == PAGE_IDX_SUMMARY;
}

int nina_dashboard_get_total_page_count(void) {
    return total_page_count;
}

/* Pure-offset inverse of instance_to_page. Input is an ABSOLUTE page index.
 * Availability is a SEPARATE query (nina_slot_available[]); this maps the index
 * even for an unavailable slot so callers can map then test availability. */
int nina_dashboard_page_to_instance(int abs_page_idx) {
    int inst = abs_page_idx - NINA_PAGE_OFFSET;
    if (inst < 0 || inst >= MAX_NINA_INSTANCES) return -1;
    return inst;
}

/* True when this rig may notify you right now: always when notifications are
 * for every online rig, else only while its page or the Summary is on screen. */
bool nina_dashboard_instance_notifies(int instance) {
    if (app_config_get()->nina_notify_scope == 0) return true;
    return active_page == PAGE_IDX_SUMMARY ||
           nina_dashboard_page_to_instance(active_page) == instance;
}

/* Pure-offset inverse of page_to_instance. Returns the ABSOLUTE page index for
 * an instance, or -1 only for an out-of-range instance index. */
int nina_dashboard_instance_to_page(int instance_idx) {
    if (instance_idx < 0 || instance_idx >= MAX_NINA_INSTANCES) return -1;
    return NINA_PAGE_OFFSET + instance_idx;
}

static int slide_old_page_idx = -1;

static void fade_anim_cb(void *obj, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

static void slide_x_anim_cb(void *obj, int32_t v)
{
    lv_obj_set_style_translate_x((lv_obj_t *)obj, v, 0);
}

/* A touch this recent restarts the dwell of the layout on screen. */
#define LAYOUT_CYCLE_TOUCH_MS 1500

/* 1 s layout-cycle tick, LVGL lock held. Counts only while a NINA instance page
 * is the page on screen with no page transition and no modal surface open, so
 * the dwell pauses off screen and resumes with the time it had left. */
static void layout_cycle_tick_cb(lv_timer_t *t) {
    LV_UNUSED(t);
    int inst = abs_page_to_instance(active_page);
    if (inst < 0 || !nina_slot_available[inst] || !pages[inst].page) return;
    /* Never rebuild a page an in-flight transition is still animating. */
    if (slide_old_page_idx >= 0) return;
    if (nina_wait_overlay_visible()) return;
    if (thumbnail_overlay && !lv_obj_has_flag(thumbnail_overlay, LV_OBJ_FLAG_HIDDEN)) return;
    if (nina_graph_visible()) return;
    if (nina_info_overlay_visible()) return;
    if (nina_ota_prompt_visible()) return;

    const app_config_t *cfg = app_config_get();
    if (!cfg) return;
    uint8_t d[NINA_LAYOUT_LIST_MAX];
    int n = layout_cycle_drawable(cfg, inst, d);
    if (n < 2) return;

    if (lv_display_get_inactive_time(NULL) < LAYOUT_CYCLE_TOUCH_MS) {
        s_cycle_elapsed_s[inst] = 0;
        return;
    }
    uint16_t dwell = cfg->nina_layout_cycle_s[inst];
    if (dwell < 15) dwell = 15;
    if (++s_cycle_elapsed_s[inst] < dwell) return;

    s_cycle_elapsed_s[inst] = 0;
    s_cycle_pos[inst] = (uint8_t)((s_cycle_pos[inst] + 1) % n);
    nina_dashboard_rebuild_slot(inst);   /* rebuilds in place with a fade */
}

static void update_indicators(void)
{
    if (!indicator_cont || !current_theme) return;

    nav_page_item_t items[DASH_NAV_MAX];
    int total = nav_collect_items(items, DASH_NAV_MAX);

    bool changed = (total != indicator_count);
    if (!changed) {
        for (int i = 0; i < total; i++) {
            if (indicator_refs[i] != items[i].ref) { changed = true; break; }
        }
    }

    int gb = app_config_get()->color_brightness;
    uint32_t bg_col = app_config_apply_brightness(current_theme->bg_main, gb);
    uint32_t bd_col = app_config_apply_brightness(current_theme->bento_border, gb);
    uint32_t text_col = app_config_apply_brightness(current_theme->text_color, gb);
    uint32_t label_col = app_config_apply_brightness(current_theme->label_color, gb);
    uint32_t active_col = dash_mix_color(bg_col, text_col, 92);

    if (changed) {
        lv_obj_clean(indicator_cont);
        if (s_rail_motion.rail == &indicator_rail) rail_motion_stop();
        memset(&indicator_rail, 0, sizeof(indicator_rail));
        indicator_count = total;
        for (int i = 0; i < DASH_NAV_MAX; i++) indicator_refs[i] = PAGE_REF_ID_MAX;
        for (int i = 0; i < total && i < DASH_NAV_MAX; i++) indicator_refs[i] = items[i].ref;
        const int shown_count = total > 0 ? total : 1;
        lv_obj_set_size(indicator_cont, RAIL_CONTENT_W(shown_count) + 18, 22);
        if (total > 0) {
            rail_populate(&indicator_rail, indicator_cont, total, label_col, active_col);
        }
        indicator_active_pos = -1;
    }

    int active_pos = -1;
    for (int i = 0; i < total; i++) {
        if (items[i].page_idx == active_page) { active_pos = i; break; }
    }
    if (total <= 1 || active_pos < 0) {
        if (s_rail_motion.rail == &indicator_rail) rail_motion_stop();
        lv_obj_add_flag(indicator_cont, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_set_style_bg_color(indicator_cont, lv_color_hex(bg_col), 0);
    lv_obj_set_style_bg_opa(indicator_cont, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(indicator_cont, lv_color_hex(bd_col), 0);
    if (indicator_rail.count == total) {
        for (int i = 0; i < total; i++) {
            lv_obj_t *dot = indicator_rail.dots[i];
            if (dot) lv_obj_set_style_bg_color(dot, lv_color_hex(label_col), 0);
        }
        if (indicator_rail.pill) {
            lv_obj_set_style_bg_color(indicator_rail.pill, lv_color_hex(active_col), 0);
        }
    }

    const int prev = indicator_active_pos;
    indicator_active_pos = active_pos;
    if (prev != active_pos) {
        if (prev < 0 || swipe_preview_visible) {
            if (s_rail_motion.rail == &indicator_rail) rail_motion_stop();
            rail_lay_out(&indicator_rail, active_pos, active_pos, 0.0f);
        } else {
            rail_glide(&indicator_rail, prev, active_pos, 180);
        }
    } else if (s_rail_motion.rail != &indicator_rail) {
        rail_lay_out(&indicator_rail, active_pos, active_pos, 0.0f);
    }

    if (swipe_preview_visible) lv_obj_add_flag(indicator_cont, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(indicator_cont, LV_OBJ_FLAG_HIDDEN);
}

static void slide_new_ready_cb(lv_anim_t *a)
{
    /* New page has arrived at x=0 — clean up the old page.
     * Route through hide_page_at() (not a bare HIDDEN flag) so the leaving
     * page's on-hide hook runs on this path too: without it the slide
     * transition left the clock/summary/arc interpolation timers running on an
     * off-screen page, and left the Settings modal alive with the arbiter
     * frozen. */
    if (slide_old_page_idx >= 0) {
        /* Reset the transform BEFORE hiding: hide_page_at() destroys the
         * Settings page object, so touching old_obj afterwards would be a
         * use-after-free. */
        lv_obj_t *old_obj = get_page_obj(slide_old_page_idx);
        if (old_obj) {
            lv_obj_set_style_translate_x(old_obj, 0, 0);
            lv_obj_set_style_opa(old_obj, LV_OPA_COVER, 0);
        }
        hide_page_at(slide_old_page_idx);
        slide_old_page_idx = -1;
    }

    /* Ensure new page transform/opacity is fully reset */
    lv_obj_t *new_obj = (lv_obj_t *)a->var;
    if (new_obj) {
        lv_obj_set_style_translate_x(new_obj, 0, 0);
        lv_obj_set_style_opa(new_obj, LV_OPA_COVER, 0);
    }

    update_indicators();

    if (page_change_cb) page_change_cb(active_page);
}

void nina_dashboard_show_page_animated(int page_index, int instance_count, int effect)
{
    if (page_index < 0 || page_index >= total_page_count) return;
    /* Reject navigation to a page with no backing object (same condition as
     * nina_dashboard_show_page above). */
    if (!page_is_navigable(page_index)) return;
    if (page_index == active_page) return;

    lv_obj_t *old_obj = get_page_obj(active_page);
    lv_obj_t *upcoming_obj = get_page_obj(page_index);

    /* Cancel any in-progress animations on both pages to prevent stacking */
    if (old_obj) lv_anim_delete(old_obj, NULL);
    if (upcoming_obj) lv_anim_delete(upcoming_obj, NULL);

    /* Also cancel animation on a previously sliding-out page if still in flight */
    if (slide_old_page_idx >= 0 && slide_old_page_idx != active_page) {
        lv_obj_t *prev_old = get_page_obj(slide_old_page_idx);
        if (prev_old) {
            lv_anim_delete(prev_old, NULL);
            lv_obj_set_style_translate_x(prev_old, 0, 0);
        }
        /* Via hide_page_at() so the interrupted page's on-hide hook still runs
         * (pauses its timers). Must follow the transform reset: hide_page_at()
         * can destroy the object (Settings). */
        hide_page_at(slide_old_page_idx);
        slide_old_page_idx = -1;
    }

    /* Reset opacity/translate on both objects in case a prior animation was interrupted */
    if (old_obj) {
        lv_obj_set_style_opa(old_obj, LV_OPA_COVER, 0);
        lv_obj_set_style_translate_x(old_obj, 0, 0);
    }
    if (upcoming_obj) {
        lv_obj_set_style_opa(upcoming_obj, LV_OPA_COVER, 0);
        lv_obj_set_style_translate_x(upcoming_obj, 0, 0);
    }

    if (effect == 1 && old_obj) {
        lv_obj_t *new_obj = get_page_obj(page_index);
        if (!new_obj) {
            /* Fallback to instant if the page doesn't exist */
            goto instant;
        }
        /* Cross-fade: show the new page transparent UNDER the old one and fade
         * both together over 180 ms. The old sequential fade-out-then-in took
         * up to 1 s, delayed first paint and left a blank frame between the two;
         * this finishes in one duration and never blanks the screen. */
        slide_old_page_idx = active_page;
        active_page = page_index;

        lv_obj_set_style_opa(new_obj, LV_OPA_TRANSP, 0);
        lv_obj_set_style_translate_x(new_obj, 0, 0);
        show_page_at(page_index);
        update_indicators();

        lv_anim_t a_old;
        lv_anim_init(&a_old);
        lv_anim_set_exec_cb(&a_old, fade_anim_cb);
        lv_anim_set_var(&a_old, old_obj);
        lv_anim_set_values(&a_old, LV_OPA_COVER, LV_OPA_TRANSP);
        lv_anim_set_duration(&a_old, 180);
        lv_anim_start(&a_old);

        lv_anim_t a_in;
        lv_anim_init(&a_in);
        lv_anim_set_exec_cb(&a_in, fade_anim_cb);
        lv_anim_set_var(&a_in, new_obj);
        lv_anim_set_values(&a_in, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_duration(&a_in, 180);
        lv_anim_set_ready_cb(&a_in, slide_new_ready_cb);
        lv_anim_start(&a_in);
    } else if ((effect == 2 || effect == 3) && old_obj) {
        /* Slide left (2) or slide right (3) */
        int slide_dist = screen_size();
        /* effect 2 = slide-left: old goes left, new enters from right
         * effect 3 = slide-right: old goes right, new enters from left */
        int old_end_x   = (effect == 2) ? -slide_dist : slide_dist;
        int new_start_x = (effect == 2) ? slide_dist  : -slide_dist;

        lv_obj_t *new_obj = get_page_obj(page_index);
        if (!new_obj) {
            /* Fallback to instant if page doesn't exist */
            goto instant;
        }

        slide_old_page_idx = active_page;
        active_page = page_index;

        /* Position new page off-screen BEFORE showing it (avoids flash) */
        lv_obj_set_style_translate_x(new_obj, new_start_x, 0);
        show_page_at(page_index);
        update_indicators();

        /* Animate old page out */
        lv_anim_t a_old;
        lv_anim_init(&a_old);
        lv_anim_set_var(&a_old, old_obj);
        lv_anim_set_exec_cb(&a_old, slide_x_anim_cb);
        lv_anim_set_values(&a_old, 0, old_end_x);
        lv_anim_set_duration(&a_old, 300);
        lv_anim_set_path_cb(&a_old, lv_anim_path_ease_in_out);
        lv_anim_start(&a_old);

        /* Animate new page in */
        lv_anim_t a_new;
        lv_anim_init(&a_new);
        lv_anim_set_var(&a_new, new_obj);
        lv_anim_set_exec_cb(&a_new, slide_x_anim_cb);
        lv_anim_set_values(&a_new, new_start_x, 0);
        lv_anim_set_duration(&a_new, 300);
        lv_anim_set_path_cb(&a_new, lv_anim_path_ease_in_out);
        lv_anim_set_ready_cb(&a_new, slide_new_ready_cb);
        lv_anim_start(&a_new);
    } else {
instant:
        /* Instant switch */
        hide_page_at(active_page);
        active_page = page_index;
        show_page_at(active_page);

        /* Ensure opacity and translate are reset if we switched back from a halfway animation */
        lv_obj_t *new_obj = get_page_obj(active_page);
        if (new_obj) {
             lv_obj_set_style_opa(new_obj, LV_OPA_COVER, 0);
             lv_obj_set_style_translate_x(new_obj, 0, 0);
        }

        update_indicators();

        if (page_change_cb) page_change_cb(active_page);
    }
}
