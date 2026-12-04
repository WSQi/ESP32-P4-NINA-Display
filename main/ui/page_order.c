/**
 * @file page_order.c
 * @brief Persistent user-defined page order for swipe navigation.
 */

#include "page_order.h"

#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#include <string.h>

static const char *TAG = "page_order";

#define PAGE_ORDER_NVS_NAMESPACE "page_order"
#define PAGE_ORDER_NVS_KEY       "list"

static page_ref_t s_order[PAGE_REF_ID_MAX];
static int s_count;
static bool s_init_done;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static bool order_contains(const page_ref_t *order, int count, page_ref_t id) {
    for (int i = 0; i < count; i++) {
        if (order[i] == id) return true;
    }
    return false;
}

static bool id_is_targetable(page_ref_t id) {
    const page_ref_entry_t *e = page_ref_by_id(id);
    if (!e || !e->targetable) return false;
    /* Image sources are real swipe pages too, even though their registry kind
     * is not PAGE_REF_KIND_PAGE. Overlays/settings are not targetable. */
    return e->kind == PAGE_REF_KIND_PAGE || e->kind == PAGE_REF_KIND_IMAGE_SOURCE;
}

/* Append pages this order does not contain yet. HA2/HA3 are inserted after HA1
 * so an upgrade does not park them at the far end; other future pages append. */
static bool append_missing(page_ref_t *order, int *count) {
    bool added = false;
    for (int i = 0; i < page_ref_count() && *count < PAGE_REF_ID_MAX; i++) {
        const page_ref_entry_t *e = page_ref_get(i);
        if (!e || !id_is_targetable(e->id)) continue;
        if (order_contains(order, *count, e->id)) continue;

        if ((e->id == PAGE_REF_HA2 || e->id == PAGE_REF_HA3) &&
            order_contains(order, *count, PAGE_REF_HA)) {
            int at = 0;
            for (int j = 0; j < *count; j++) {
                if (order[j] == PAGE_REF_HA) at = j + 1;
            }
            if (e->id == PAGE_REF_HA3 && order_contains(order, *count, PAGE_REF_HA2)) {
                for (int j = 0; j < *count; j++) {
                    if (order[j] == PAGE_REF_HA2) at = j + 1;
                }
            }
            memmove(&order[at + 1], &order[at], (size_t)(*count - at) * sizeof(order[0]));
            order[at] = e->id;
        } else {
            /* Insert by page index so a newly registered image/page keeps its
             * natural position instead of always landing at the end. */
            int at = *count;
            for (int j = 0; j < *count; j++) {
                const page_ref_entry_t *je = page_ref_by_id(order[j]);
                if (je && je->page_idx > e->page_idx) { at = j; break; }
            }
            memmove(&order[at + 1], &order[at], (size_t)(*count - at) * sizeof(order[0]));
            order[at] = e->id;
        }
        (*count)++;
        added = true;
    }
    return added;
}

static void move_after(page_ref_t *order, int *count, page_ref_t id,
                       page_ref_t after) {
    int from = -1, at = -1;
    for (int i = 0; i < *count; i++) {
        if (order[i] == id) from = i;
        if (order[i] == after) at = i;
    }
    if (from < 0 || at < 0 || from == at + 1) return;
    page_ref_t moved = order[from];
    if (from < at) at--;
    memmove(&order[from], &order[from + 1],
            (size_t)(*count - from - 1) * sizeof(order[0]));
    memmove(&order[at + 2], &order[at + 1],
            (size_t)(*count - at - 2) * sizeof(order[0]));
    order[at + 1] = moved;
}

static void build_default(page_ref_t *order, int *count) {
    *count = 0;
    for (int i = 0; i < page_ref_count() && *count < PAGE_REF_ID_MAX; i++) {
        const page_ref_entry_t *e = page_ref_get(i);
        if (!e || !id_is_targetable(e->id)) continue;
        order[(*count)++] = e->id;
    }

    /* Presentation order starts as the current page-index order. */
    for (int i = 1; i < *count; i++) {
        page_ref_t key = order[i];
        const page_ref_entry_t *ke = page_ref_by_id(key);
        int j = i - 1;
        while (j >= 0) {
            const page_ref_entry_t *je = page_ref_by_id(order[j]);
            if (!je || !ke || je->page_idx <= ke->page_idx) break;
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }

    move_after(order, count, PAGE_REF_HA2, PAGE_REF_HA);
    move_after(order, count, PAGE_REF_HA3, PAGE_REF_HA2);
    append_missing(order, count);
}

static esp_err_t save_locked(const page_ref_t *order, int count) {
    uint8_t blob[PAGE_REF_ID_MAX + 1];
    blob[0] = (uint8_t)count;
    for (int i = 0; i < count; i++) blob[i + 1] = (uint8_t)order[i];

    nvs_handle_t h;
    esp_err_t err = nvs_open(PAGE_ORDER_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, PAGE_ORDER_NVS_KEY, blob, (size_t)count + 1);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void page_order_init(void) {
    if (s_init_done) return;

    page_ref_t loaded[PAGE_REF_ID_MAX];
    int loaded_count = 0;
    nvs_handle_t h;
    if (nvs_open(PAGE_ORDER_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t blob[PAGE_REF_ID_MAX + 1];
        size_t len = sizeof(blob);
        if (nvs_get_blob(h, PAGE_ORDER_NVS_KEY, blob, &len) == ESP_OK &&
            len >= 1 && blob[0] <= PAGE_REF_ID_MAX &&
            len >= (size_t)blob[0] + 1) {
            for (int i = 0; i < blob[0]; i++) {
                page_ref_t id = (page_ref_t)blob[i + 1];
                if (id_is_targetable(id) && !order_contains(loaded, loaded_count, id)) {
                    loaded[loaded_count++] = id;
                }
            }
        }
        nvs_close(h);
    }

    bool need_save = false;
    if (loaded_count == 0) {
        build_default(loaded, &loaded_count);
        need_save = true;
    } else if (append_missing(loaded, &loaded_count)) {
        need_save = true;
    }

    portENTER_CRITICAL(&s_mux);
    memcpy(s_order, loaded, sizeof(loaded[0]) * (size_t)loaded_count);
    s_count = loaded_count;
    s_init_done = true;
    portEXIT_CRITICAL(&s_mux);

    if (need_save) {
        esp_err_t err = save_locked(loaded, loaded_count);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Could not persist page order: %s", esp_err_to_name(err));
        }
    }
    ESP_LOGI(TAG, "Page order ready (%d pages)", loaded_count);
}

int page_order_count(void) {
    portENTER_CRITICAL(&s_mux);
    int n = s_count;
    portEXIT_CRITICAL(&s_mux);
    return n;
}

page_ref_t page_order_get(int i) {
    page_ref_t id = PAGE_REF_ID_MAX;
    portENTER_CRITICAL(&s_mux);
    if (i >= 0 && i < s_count) id = s_order[i];
    portEXIT_CRITICAL(&s_mux);
    return id;
}

esp_err_t page_order_set(const page_ref_t *ids, int count) {
    if (!ids || count <= 0) return ESP_ERR_INVALID_ARG;

    page_ref_t next[PAGE_REF_ID_MAX];
    int n = 0;
    for (int i = 0; i < count && n < PAGE_REF_ID_MAX; i++) {
        if (!id_is_targetable(ids[i])) continue;
        if (order_contains(next, n, ids[i])) continue;
        next[n++] = ids[i];
    }
    if (n == 0) return ESP_ERR_INVALID_ARG;
    append_missing(next, &n);

    portENTER_CRITICAL(&s_mux);
    memcpy(s_order, next, sizeof(next[0]) * (size_t)n);
    s_count = n;
    s_init_done = true;
    portEXIT_CRITICAL(&s_mux);

    esp_err_t err = save_locked(next, n);
    ESP_LOGI(TAG, "Page order saved (%d pages)", n);
    return err;
}
