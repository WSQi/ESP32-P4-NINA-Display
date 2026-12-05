/**
 * @file fork_lean_stubs.c
 * @brief No-op implementations for feature modules excluded from the fork build.
 *
 * The fork ships without the external image services (GOES/Moon/Solar/Custom/
 * Radar/Clouds), ADS-B and AllSky. Their heavy modules are kept out of the
 * build by main/CMakeLists.txt (see NINA_LEAN_EXTERNAL); every call site stays
 * untouched and links against these stubs instead. Nothing can be enabled by a
 * stale config value, so the pages simply never appear.
 *
 * Rebase help: restoring a feature means removing its lines from the
 * REMOVE_ITEM list and deleting the matching block here.
 */

#include "sdkconfig.h"

#if NINA_LEAN_EXTERNAL

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_err.h"
#include "esp_http_server.h"

#include "adsb_basemap.h"
#include "adsb_client.h"
#include "allsky_client.h"
#include "goes_client.h"
#include "moon_ephemeris.h"
#include "moon_interaction.h"
#include "lvgl.h"
#include "nina_image_page.h"
#include "nina_allsky.h"
#include "nina_adsb.h"
#include "app_config.h"
#include "radar_sites.h"

/* ── ADS-B ─────────────────────────────────────────────────────────────── */
_Atomic bool adsb_page_active = false;

void adsb_ensure_task_running(void) {}
void adsb_client_note_config_change(void) {}
bool adsb_client_snapshot(adsb_data_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    return false;
}
uint32_t adsb_basemap_generation(void) { return 0; }
const uint16_t *adsb_basemap_render(float up_deg, int *side_out) {
    (void)up_deg;
    if (side_out) *side_out = 0;
    return NULL;
}
void adsb_basemap_release_display(void) {}
void adsb_basemap_set_scope(bool scope_shown, int disc_r) {
    (void)scope_shown;
    (void)disc_r;
}

/* ── AllSky ────────────────────────────────────────────────────────────── */
void allsky_data_init(allsky_data_t *data) { (void)data; }
bool allsky_data_lock(allsky_data_t *data, int timeout_ms) {
    (void)data;
    (void)timeout_ms;
    return false;
}
void allsky_data_unlock(allsky_data_t *data) { (void)data; }
void allsky_client_poll(const char *hostname, const char *field_config_json,
                        allsky_data_t *data) {
    (void)hostname;
    (void)field_config_json;
    (void)data;
}
void allsky_client_set_page_active(bool active) { (void)active; }
esp_err_t allsky_config_get_handler(httpd_req_t *req) {
    (void)req;
    return ESP_ERR_NOT_FOUND;
}
esp_err_t allsky_proxy_get_handler(httpd_req_t *req) {
    (void)req;
    return ESP_ERR_NOT_FOUND;
}

/* ── GOES / Solar helpers ──────────────────────────────────────────────── */
const char *goes_region_name(const char *code) { (void)code; return ""; }
const char *solar_band_label(uint8_t idx) { (void)idx; return ""; }
uint8_t solar_band_crop_pct(uint8_t idx) { (void)idx; return 100; }
bool solar_band_text_mask(uint8_t idx, float *x0, float *y0, float *x1, float *y1) {
    (void)idx; (void)x0; (void)y0; (void)x1; (void)y1;
    return false;
}

/* ── Image Display config endpoints (page removed) ─────────────────────── */
esp_err_t image_display_config_get_handler(httpd_req_t *req) {
    (void)req;
    return ESP_ERR_NOT_FOUND;
}
esp_err_t image_display_config_post_handler(httpd_req_t *req) {
    (void)req;
    return ESP_ERR_NOT_FOUND;
}
esp_err_t image_display_refresh_post_handler(httpd_req_t *req) {
    (void)req;
    return ESP_ERR_NOT_FOUND;
}

/* ── Image pollers ─────────────────────────────────────────────────────── */
void image_page_poll_init(void) {}
void image_page_poll_task(void *arg) { (void)arg; }

/* ── Moon interaction / ephemeris ──────────────────────────────────────── */
_Atomic bool moon_anim_request = false;

void moon_caption(char *name_out, size_t name_sz, char *pct_out, size_t pct_sz) {
    if (name_out && name_sz) name_out[0] = '\0';
    if (pct_out && pct_sz) pct_out[0] = '\0';
}
void moon_overlay_info(char *age, size_t age_sz, char *next, size_t next_sz,
                       char *rise, size_t rise_sz, char *set, size_t set_sz) {
    if (age && age_sz) age[0] = '\0';
    if (next && next_sz) next[0] = '\0';
    if (rise && rise_sz) rise[0] = '\0';
    if (set && set_sz) set[0] = '\0';
}
void moon_compute(time_t utc, double lat, double lon, moon_state_t *out) {
    (void)utc; (void)lat; (void)lon;
    if (out) memset(out, 0, sizeof(*out));
}
void moon_drag_begin(float x_px, float y_px) { (void)x_px; (void)y_px; }
void moon_drag_move(float x_px, float y_px) { (void)x_px; (void)y_px; }
void moon_drag_end(void) {}
bool moon_drag_was_rotate(void) { return false; }

/* ── Radar helpers ─────────────────────────────────────────────────────── */
bool radar_use_rainviewer(const app_config_t *c) { (void)c; return false; }
const char *radar_site_nearest(float lat, float lon) {
    (void)lat;
    (void)lon;
    return "";
}

/* ── AllSky page ───────────────────────────────────────────────────────── */
void allsky_page_apply_theme(void) {}
lv_obj_t *allsky_page_create(lv_obj_t *parent) { (void)parent; return NULL; }
void allsky_page_refresh_config(void) {}
void allsky_page_update(const allsky_data_t *data) { (void)data; }

/* ── Image page spine ──────────────────────────────────────────────────── */
void image_page_init(bool spawn_pollers) { (void)spawn_pollers; }
image_page_t *image_page_get(image_src_t src) { (void)src; return NULL; }
image_page_t *image_page_by_page_idx(int page_idx) { (void)page_idx; return NULL; }
lv_obj_t *image_page_create(image_page_t *p, lv_obj_t *parent) {
    (void)p; (void)parent; return NULL;
}
void image_page_apply_theme(image_page_t *p) { (void)p; }
void image_page_set_active(image_page_t *p, bool active) { (void)p; (void)active; }
void image_page_render_frame(image_page_t *p) { (void)p; }
bool image_page_has_image(image_page_t *p) { (void)p; return false; }
void image_page_label(image_page_t *p, char *out, size_t sz) {
    (void)p;
    if (out && sz) out[0] = '\0';
}
bool image_page_config_enabled(const app_config_t *c, image_src_t src) {
    (void)c; (void)src; return false;
}
void image_page_config_apply_live(const app_config_t *prev, const app_config_t *cur,
                                  bool force_fetch) {
    (void)prev; (void)cur; (void)force_fetch;
}
void image_page_prefetch(int page_idx) { (void)page_idx; }

/* ── ADS-B page ────────────────────────────────────────────────────────── */
const page_ops_t *nina_adsb_page_ops(void) { return NULL; }
void nina_adsb_update(void) {}
void nina_adsb_config_changed(void) {}

#endif /* NINA_LEAN_EXTERNAL */
