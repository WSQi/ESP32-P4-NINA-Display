#pragma once

/**
 * @file nina_ha.h
 * @brief Home Assistant dashboard page — absolute 4x4 grid renderer.
 *
 * The layout comes from main/ha_dashboard.c (shared with the web builder and
 * the host tests). Each tile is a bento card positioned on a fixed 4x4 grid
 * scaled to the panel; sizes are 1x1, 2x1, 1x2 and 2x2. The page is created
 * once (hidden), fed by the shared ha_data_t (populated by ha_poll_task via
 * ha_client_poll), and re-themed / rebuilt on config change.
 *
 * All functions run with the LVGL display lock held by the CALLER, except
 * ha_page_camera_offer(), which is called from the HA poll task and takes the
 * display lock itself.
 */

#include "lvgl.h"
#include "ha_client.h"

/**
 * @brief Build one Home Assistant sub-page (4x4 absolute tile grid, full-screen).
 * @param parent Parent LVGL container (main_cont)
 * @param page   Sub-page index 0..HA_DASH_MAX_PAGES-1
 * @return The page root object (caller hides it initially), or NULL when the
 *         page is out of range. The first call builds all sub-page roots; later
 *         calls return the matching one.
 */
lv_obj_t *ha_page_create(lv_obj_t *parent, int page);

/** Root object for HA sub-page @p page, or NULL. Safe before creation. */
lv_obj_t *ha_page_get_root(int page);

/**
 * @brief One-time migration of the old global HA "default page" to the new
 *        per-device-page pins (HA2/HA3). Clears the obsolete field.
 */
void ha_page_migrate_legacy_default(void);

/**
 * @brief Map an absolute page index (PAGE_IDX_HA/HA2/HA3) to its HA sub-page
 *        (0..2), or -1 when @p abs_page_idx is not an HA page.
 */
int  ha_page_abs_to_subpage(int abs_page_idx);

/**
 * @brief True when the page on screen is an HA page whose active sub-page has
 *        a media_player tile. The nav arbiter uses this to keep the user on a
 *        working media card instead of yanking them to the native Spotify page
 *        when playback starts.
 */
bool ha_page_media_card_visible(void);

/**
 * @brief Update all tile widgets from the latest resolved HA data.
 * Caller holds data->mutex AND the display lock. Mirrors json_page_update.
 */
void ha_page_update(const ha_data_t *data);

/** Apply the current theme to all page widgets. Mirrors json_page_apply_theme. */
void ha_page_apply_theme(void);

/**
 * @brief Re-read ha_tiles_config and rebuild the tile widget tree.
 * Call after ha_tiles_config changes (from the config POST handler, under the
 * display lock). Mirrors json_page_refresh_config.
 */
void ha_page_refresh_config(void);

/**
 * @brief Drop all HA page LVGL/tile state before a dashboard screen rebuild.
 * Does not touch the old objects (the caller is replacing the screen); frees
 * only the PSRAM tile buffers this module owns.
 */
void ha_page_reset_tree(void);

/**
 * @brief Number of Home Assistant sub-pages (1..HA_DASH_MAX_PAGES).
 */
int  ha_page_get_count(void);

/** Compact tile cell record for the decorative HA page preview thumbnail. */
#define HA_PREVIEW_MAX_TILES 12
typedef struct {
    uint8_t  x, y, w, h;   /* 4x4 grid position + span */
    uint32_t color;        /* flat tinted card colour */
} ha_preview_tile_t;

/**
 * @brief Read the tile layout summary for an HA sub-page (0..2) for previews.
 * Returns the number of tiles written (0 when the page is empty/out of range).
 * Caller holds the LVGL display lock (reads the UI-owned layout snapshot).
 */
int ha_page_preview_get(int subpage, ha_preview_tile_t *out, int max_count);

/**
 * @brief Copy the last known local Spotify-capable device list (Cast / Android
 *        TV / Apple TV) for the native Spotify page.
 *
 * Reads the HA client's lock-free mirror, so it is safe on the LVGL task
 * without taking the HA data mutex. Returns the number of entries copied, or 0
 * on a torn read (retry on the next tick).
 */
int  ha_page_local_media_copy(ha_local_media_t *out, int max_count);

/** Generation of the local-device snapshot; bumps on every refresh attempt. */
uint32_t ha_page_local_media_gen(void);

/**
 * @brief Refresh the local-device list. Keeps the HA poller awake for a short
 *        burst when no HA page is visible, so the request is actually serviced.
 * Safe to call from the LVGL task.
 */
void ha_page_request_local_media(void);

/**
 * @brief Launch the Spotify app on a local Cast / Android TV / Apple TV player
 *        through Home Assistant's media_player.play_media. Safe from LVGL: the
 *        call is queued and sent by the HA poll task.
 */
void ha_page_play_spotify_local(const char *entity_id, const char *platform);

/** Close any open tile/status popup (called when the HA page is hidden). */
void ha_page_show(void);
void ha_page_hide(void);

/** True when an HA popup (tile detail or Status card) is currently open. */
bool ha_page_popup_open(void);

/**
 * @brief Offer a fetched camera JPEG to the page.
 *
 * Called from the HA poll task (NOT the LVGL task) by tasks.c after
 * ha_client_poll_cameras(). Decodes the JPEG into PSRAM and swaps it into the
 * matching camera/image tile under the display lock. No-op if the entity has no
 * camera tile. @p jpg is borrowed for the duration of the call.
 */
void ha_page_camera_offer(const char *entity_id, const uint8_t *jpg,
                          size_t len, void *ctx);

/**
 * @brief Offer a fetched album cover to the page.
 *
 * Called from the HA poll task by tasks.c after ha_client_poll_media_art().
 * Decodes (and, when possible, PPA-scales) the JPEG to the media tile's art
 * box, then swaps it into the matching media_player tile under the display
 * lock. No-op if the entity has no visible media tile. @p jpg is borrowed for
 * the duration of the call. Returns true when the cover reached a tile, false
 * on decode/lock/lookup failure so the poll task retries next cycle.
 */
bool ha_page_media_art_offer(const char *entity_id, const uint8_t *jpg,
                             size_t len, void *ctx);
