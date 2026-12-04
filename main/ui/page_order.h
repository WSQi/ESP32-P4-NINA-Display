#pragma once

/**
 * @file page_order.h
 * @brief User-defined device page order for swipe navigation.
 *
 * The registry's page_ref ids and page indices are frozen. This list only
 * defines presentation order: every targetable page is present, and the
 * dashboard walks this list when the user swipes left/right.
 *
 * Stored outside app_config_t in the dedicated NVS namespace "page_order" so
 * adding/removing pages does not require a config-version migration.
 */

#include "page_registry.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Load the saved order, or build and persist the default one on first boot.
 *  Call after NVS/app_config init and before create_nina_dashboard(). */
void page_order_init(void);

int page_order_count(void);

/** Registry id at presentation position @p i, or PAGE_REF_ID_MAX. */
page_ref_t page_order_get(int i);

/** Replace the order. Unknown/non-targetable ids are dropped and missing
 *  targetable pages are appended so navigation never loses a page. */
esp_err_t page_order_set(const page_ref_t *ids, int count);

#ifdef __cplusplus
}
#endif
