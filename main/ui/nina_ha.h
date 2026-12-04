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
 * @brief Build the Home Assistant page (4x4 absolute tile grid, full-screen).
 * @param parent Parent LVGL container (main_cont)
 * @return The page root object (caller hides it initially).
 */
lv_obj_t *ha_page_create(lv_obj_t *parent);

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
 * @brief Reset the pager to the saved default sub-page and repaint from cache.
 * Called by the nav dispatcher when the HA page becomes visible.
 * Must be called under the LVGL display lock.
 */
void ha_page_on_show(void);

/**
 * @brief Number of Home Assistant sub-pages (1..HA_DASH_MAX_PAGES) and the
 *        currently edited/default page. Used by the web Behavior tab.
 */
int  ha_page_get_count(void);
int  ha_page_get_default(void);
/** Index of the sub-page currently on screen (safe to read from the poll task). */
int  ha_page_get_active(void);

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
