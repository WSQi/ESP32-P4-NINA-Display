/**
 * @file spotify_presence.c
 * @brief Spotify account gating by Home Assistant person presence.
 *
 * Poll cadence: the Spotify poll task calls spotify_presence_poll() at most
 * every 30 s while the active account is bound (or Spotify is paused). All
 * bound authorized slots are fetched over ONE HA keep-alive connection, so a
 * three-account household costs one TLS handshake per cycle.
 *
 * Account selection:
 *   - unbound slot          -> always eligible (original behavior)
 *   - bound + fresh home    -> eligible
 *   - bound + away          -> ineligible; switch to the first eligible slot
 *   - bound + unknown/stale -> ineligible (fail closed). Keep the current
 *                              selection for a grace window so a slow HA poll
 *                              or a transient outage does not bounce accounts;
 *                              after the grace, switch or pause.
 */

#include "spotify_presence.h"
#include "spotify_auth.h"
#include "app_config.h"
#include "ha_client.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <string.h>
#include <stdio.h>

static const char *TAG = "spotify_presence";

#define PRESENCE_POLL_MS          30000
#define PRESENCE_FRESH_MS         90000   /* home sample valid for 90 s */
#define PRESENCE_INITIAL_GRACE_MS 60000   /* first HA failure: keep selection 60 s */
#define PRESENCE_SWITCH_GRACE_MS 180000   /* stale known state: switch after 3 min */

typedef struct {
    bool authorized;
    bool bound;
    char entity[SPOTIFY_PRESENCE_ENTITY_MAX];
    char expected[SPOTIFY_PRESENCE_STATE_MAX];
    spotify_presence_state_t state;
    int64_t first_try_ms;
    int64_t last_ok_ms;
    int64_t unknown_since_ms;
} presence_slot_t;

static SemaphoreHandle_t s_mutex;
static presence_slot_t s_slots[3];
static int s_slot_count;
static bool s_any_bound;
static bool s_suspended;
static bool s_force_poll;
static int64_t s_last_poll_ms;
static uint32_t s_config_gen;

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

static bool auth_header_configured(void) {
    const app_config_t *cfg = app_config_get();
    return cfg->ha_base_url[0] != '\0' && cfg->ha_token[0] != '\0';
}

static void copy_str(char *dst, size_t dst_len, const char *src) {
    if (!dst || dst_len == 0) return;
    if (!src) src = "";
    size_t n = strnlen(src, dst_len - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Caller holds s_mutex. */
static void load_slot_locked(int slot) {
    presence_slot_t *s = &s_slots[slot];
    char entity[SPOTIFY_PRESENCE_ENTITY_MAX];
    char expected[SPOTIFY_PRESENCE_STATE_MAX];
    bool authorized = spotify_auth_slot_authorized(slot);
    bool got = spotify_auth_get_slot_presence(slot, entity, sizeof(entity),
                                              expected, sizeof(expected));
    bool auth_changed = authorized != s->authorized;
    s->authorized = authorized;

    if (!got) {
        /* NVS read failure: retain the last known binding rather than
         * treating the slot as unbound. Reset the cached state if the
         * authorization itself changed. */
        if (auth_changed) {
            s->state = s->bound ? SPOTIFY_PRESENCE_UNKNOWN
                                : SPOTIFY_PRESENCE_UNBOUND;
            s->first_try_ms = 0;
            s->last_ok_ms = 0;
            s->unknown_since_ms = 0;
        }
        return;
    }

    bool changed = auth_changed ||
        strcmp(entity, s->entity) != 0 ||
        strcmp(expected, s->expected) != 0;

    copy_str(s->entity, sizeof(s->entity), entity);
    copy_str(s->expected, sizeof(s->expected), expected);
    s->bound = s->entity[0] != '\0';

    if (changed) {
        s->state = s->bound ? SPOTIFY_PRESENCE_UNKNOWN : SPOTIFY_PRESENCE_UNBOUND;
        s->first_try_ms = 0;
        s->last_ok_ms = 0;
        s->unknown_since_ms = 0;
    }
}

/* Caller holds s_mutex. */
static void load_all_locked(void) {
    s_any_bound = false;
    for (int i = 0; i < s_slot_count; i++) {
        load_slot_locked(i);
        if (s_slots[i].authorized && s_slots[i].bound) s_any_bound = true;
    }
}

/* Caller holds s_mutex. */
static bool slot_is_fresh_home_locked(const presence_slot_t *s, int64_t now) {
    return s->bound && s->state == SPOTIFY_PRESENCE_HOME &&
           s->last_ok_ms > 0 && (now - s->last_ok_ms) <= PRESENCE_FRESH_MS;
}

/* Caller holds s_mutex. */
static bool slot_is_eligible_locked(const presence_slot_t *s, int64_t now) {
    if (!s->authorized) return false;
    if (!s->bound) return true;
    return slot_is_fresh_home_locked(s, now);
}

/* Caller holds s_mutex. Returns true when it is safe to move away from a bound
 * active slot that is not currently eligible. */
static bool may_switch_away_locked(const presence_slot_t *s, int64_t now) {
    if (!s->authorized) return true;
    if (!s->bound) return false;

    if (s->state == SPOTIFY_PRESENCE_AWAY) {
        /* A known away state is actionable even if the sample is a little old:
         * a failed poll should not keep an away person's account active. */
        return true;
    }

    int64_t since = s->unknown_since_ms;
    int64_t grace = s->last_ok_ms > 0 ? PRESENCE_SWITCH_GRACE_MS
                                      : PRESENCE_INITIAL_GRACE_MS;
    if (since == 0) since = s->first_try_ms > 0 ? s->first_try_ms : now;
    return (now - since) >= grace;
}

/* Caller holds s_mutex. */
static bool slot_is_stale_locked(const presence_slot_t *s, int64_t now) {
    return s->bound && s->state == SPOTIFY_PRESENCE_HOME &&
           (s->last_ok_ms == 0 || (now - s->last_ok_ms) > PRESENCE_FRESH_MS);
}

void spotify_presence_init(void) {
    if (s_mutex) return;
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        ESP_LOGE(TAG, "Failed to create presence mutex");
        return;
    }
    s_slot_count = spotify_auth_account_count();
    if (s_slot_count > (int)(sizeof(s_slots) / sizeof(s_slots[0]))) {
        s_slot_count = (int)(sizeof(s_slots) / sizeof(s_slots[0]));
    }
    int recover_to = -1;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memset(s_slots, 0, sizeof(s_slots));
    load_all_locked();
    s_suspended = false;
    s_force_poll = true;
    s_last_poll_ms = 0;
    /* A restored active slot can point at an empty/logged-out slot (for
     * example after selecting an unlinked slot to add an account and then
     * rebooting). The poll loop only runs when the active slot has tokens, so
     * pick an authorized slot now; presence reconciliation takes over on the
     * next poll. */
    int active = spotify_auth_get_active_slot();
    if (active < 0 || active >= s_slot_count || !s_slots[active].authorized) {
        for (int i = 0; i < s_slot_count; i++) {
            if (s_slots[i].authorized) {
                recover_to = i;
                break;
            }
        }
    }
    xSemaphoreGive(s_mutex);
    if (recover_to >= 0) {
        esp_err_t err = spotify_auth_switch_slot(recover_to);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Recovered active Spotify account to authorized slot %d",
                     recover_to);
        } else {
            ESP_LOGW(TAG, "Could not recover Spotify account slot: %s",
                     esp_err_to_name(err));
        }
    }
    ESP_LOGI(TAG, "Spotify presence gate initialized (bound=%d)",
             s_any_bound ? 1 : 0);
}

void spotify_presence_reset(void) {
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    load_all_locked();
    s_config_gen++;
    s_force_poll = true;
    if (!s_any_bound) {
        /* No gated accounts: return to the original always-active behavior. */
        s_suspended = false;
    }
    xSemaphoreGive(s_mutex);
}

void spotify_presence_reset_slot(int slot) {
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (slot >= 0 && slot < s_slot_count) {
        load_slot_locked(slot);
        s_any_bound = false;
        for (int i = 0; i < s_slot_count; i++) {
            if (s_slots[i].authorized && s_slots[i].bound) s_any_bound = true;
        }
    }
    s_config_gen++;
    s_force_poll = true;
    if (!s_any_bound) {
        s_suspended = false;
    }
    xSemaphoreGive(s_mutex);
}

void spotify_presence_request_refresh(void) {
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_force_poll = true;
    xSemaphoreGive(s_mutex);
}

bool spotify_presence_has_bindings(void) {
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool any = s_any_bound;
    xSemaphoreGive(s_mutex);
    return any;
}

bool spotify_presence_needs_poll(void) {
    if (!s_mutex) return false;
    if (!app_config_get()->spotify_enabled) return false;

    bool force;
    bool any;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    force = s_force_poll;
    any = s_any_bound;
    bool due = s_last_poll_ms == 0 ||
               (now_ms() - s_last_poll_ms) >= PRESENCE_POLL_MS;
    xSemaphoreGive(s_mutex);

    if (!any) return false;
    /* An expired/invalid active token (ERROR) can be rescued by switching to
     * another eligible bound account, so keep presence polling alive for it.
     * NONE is left alone while an unlinked slot is being used for OAuth. */
    spotify_auth_state_t state = spotify_auth_get_state();
    if (state != SPOTIFY_AUTH_AUTHORIZED && state != SPOTIFY_AUTH_ERROR) {
        return false;
    }
    if (force) return true;
    /* Poll whenever any account is bound. Inactive bound slots need fresh
     * states for the admin UI and for validating a manual account switch, even
     * when the current account is unbound. */
    return due;
}

/* Caller holds s_mutex. */
static void update_slot_sample_locked(int slot, const ha_entity_state_t *sample,
                                      int64_t now) {
    presence_slot_t *s = &s_slots[slot];
    if (!s->bound) {
        s->state = SPOTIFY_PRESENCE_UNBOUND;
        return;
    }

    if (s->first_try_ms == 0) s->first_try_ms = now;

    if (sample && sample->ok) {
        s->state = spotify_presence_classify_state(s->entity, sample->state,
                                                   s->expected);
        s->last_ok_ms = now;
        if (s->state == SPOTIFY_PRESENCE_UNKNOWN) {
            if (s->unknown_since_ms == 0) s->unknown_since_ms = now;
        } else {
            s->unknown_since_ms = 0;
        }
    } else {
        /* Keep the last known state for the freshness/grace logic, but mark
         * that we no longer have a fresh sample. */
        if (s->state == SPOTIFY_PRESENCE_UNBOUND) {
            s->state = SPOTIFY_PRESENCE_UNKNOWN;
        }
        if (s->unknown_since_ms == 0) s->unknown_since_ms = now;
    }
}

void spotify_presence_poll(void) {
    if (!s_mutex) return;

    const app_config_t *cfg = app_config_get();
    char base[sizeof(((app_config_t *)0)->ha_base_url)];
    char token[sizeof(((app_config_t *)0)->ha_token)];
    copy_str(base, sizeof(base), cfg->ha_base_url);
    copy_str(token, sizeof(token), cfg->ha_token);

    char entities[3][SPOTIFY_PRESENCE_ENTITY_MAX];
    int poll_slots[3];
    int poll_count = 0;
    uint32_t poll_gen;
    memset(entities, 0, sizeof(entities));
    memset(poll_slots, 0, sizeof(poll_slots));

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    poll_gen = s_config_gen;
    for (int i = 0; i < s_slot_count && poll_count < 3; i++) {
        if (s_slots[i].authorized && s_slots[i].bound) {
            copy_str(entities[poll_count], sizeof(entities[poll_count]),
                     s_slots[i].entity);
            poll_slots[poll_count] = i;
            poll_count++;
        }
    }
    xSemaphoreGive(s_mutex);

    int64_t now = now_ms();
    ha_entity_state_t samples[3];
    memset(samples, 0, sizeof(samples));

    if (poll_count > 0) {
        if (!auth_header_configured()) {
            ESP_LOGW(TAG, "Presence binding present but Home Assistant is not configured");
        } else {
            const char *ids[3] = { entities[0], entities[1], entities[2] };
            int got = ha_client_fetch_entity_states(base, token, ids, poll_count,
                                                    samples);
            if (got == 0) {
                ESP_LOGW(TAG, "Presence batch fetch failed (HA unreachable?)");
            }
        }
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (poll_gen != s_config_gen) {
        /* A binding/account changed while the fetch was in flight. Do not
         * apply samples from the previous configuration; the kick that
         * accompanied the change wakes the task for an immediate re-poll. */
        s_last_poll_ms = now;
        s_force_poll = true;
        xSemaphoreGive(s_mutex);
        return;
    }
    s_last_poll_ms = now;
    bool stale_sample = false;
    for (int i = 0; i < poll_count; i++) {
        int slot = poll_slots[i];
        if (slot < 0 || slot >= s_slot_count ||
            strcmp(entities[i], s_slots[slot].entity) != 0) {
            /* The web handler changed this binding while the HA fetch was in
             * flight. Drop the sample for the old entity and force a re-poll;
             * reset_slot() already marked the new binding unknown. */
            stale_sample = true;
            continue;
        }
        update_slot_sample_locked(slot, &samples[i], now);
    }
    s_force_poll = stale_sample;

    int active = spotify_auth_get_active_slot();
    if (active < 0 || active >= s_slot_count) active = 0;

    spotify_presence_slot_snapshot_t snaps[3];
    memset(snaps, 0, sizeof(snaps));
    for (int i = 0; i < s_slot_count; i++) {
        snaps[i].authorized = s_slots[i].authorized;
        snaps[i].bound = s_slots[i].bound;
        snaps[i].state = s_slots[i].state;
        snaps[i].fresh = !s_slots[i].bound ||
                         slot_is_fresh_home_locked(&s_slots[i], now);
    }

    bool may_switch = (active >= 0 && active < s_slot_count)
                          ? may_switch_away_locked(&s_slots[active], now)
                          : true;
    /* If the active account's stored token was rejected (invalid_grant), its
     * presence being home must not keep it pinned as eligible: allow the
     * normal decision to pick another eligible account instead. */
    if (spotify_auth_get_state() == SPOTIFY_AUTH_ERROR) {
        if (active >= 0 && active < s_slot_count) {
            snaps[active].authorized = false;
        }
        may_switch = true;
    }
    spotify_presence_decision_t decision;
    spotify_presence_decide(active, snaps, s_slot_count, may_switch, &decision);
    int switch_to = decision.switch_to;
    bool want_suspend = decision.suspend;

    if (switch_to >= 0) {
        /* Do not hold the presence mutex across the auth/NVS swap. */
        xSemaphoreGive(s_mutex);
        esp_err_t err = spotify_auth_switch_slot(switch_to);
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Presence switched Spotify account %d -> %d",
                     active, switch_to);
            want_suspend = false;
        } else {
            ESP_LOGW(TAG, "Presence account switch failed: %s", esp_err_to_name(err));
            want_suspend = true;
        }
    }

    s_suspended = want_suspend;
    xSemaphoreGive(s_mutex);
}

bool spotify_presence_account_active(void) {
    if (!s_mutex) return true; /* pre-init: preserve legacy behavior */
    const app_config_t *cfg = app_config_get();
    if (!cfg->spotify_enabled) return false;
    if (spotify_auth_get_state() != SPOTIFY_AUTH_AUTHORIZED) return false;

    int active = spotify_auth_get_active_slot();
    int64_t now = now_ms();
    bool ok = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (active >= 0 && active < s_slot_count) {
        presence_slot_t *s = &s_slots[active];
        if (!s->authorized) {
            ok = false;
        } else if (!s->bound) {
            ok = true; /* unbound = original behavior */
        } else {
            ok = slot_is_fresh_home_locked(s, now);
        }
    }
    /* A manual switch to an eligible slot must clear a stale pause even if the
     * poll task is parked on a page where presence polling cannot run. */
    if (ok && s_suspended) {
        s_suspended = false;
    }
    xSemaphoreGive(s_mutex);
    return ok;
}

bool spotify_presence_is_suspended(void) {
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool suspended = s_suspended;
    xSemaphoreGive(s_mutex);
    return suspended;
}

void spotify_presence_get_slot_status(int slot, spotify_presence_slot_status_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->age_ms = -1;
    out->state = SPOTIFY_PRESENCE_UNKNOWN;
    if (!s_mutex) return;

    int64_t now = now_ms();
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (slot >= 0 && slot < s_slot_count) {
        presence_slot_t *s = &s_slots[slot];
        out->authorized = s->authorized;
        out->bound = s->bound;
        out->state = s->bound ? s->state : SPOTIFY_PRESENCE_UNBOUND;
        out->fresh = !s->bound ||
            (s->state == SPOTIFY_PRESENCE_HOME && s->last_ok_ms > 0 &&
             (now - s->last_ok_ms) <= PRESENCE_FRESH_MS) ||
            (s->state == SPOTIFY_PRESENCE_AWAY && s->last_ok_ms > 0 &&
             (now - s->last_ok_ms) <= PRESENCE_FRESH_MS);
        if (s->last_ok_ms > 0) out->age_ms = now - s->last_ok_ms;
        out->eligible = slot_is_eligible_locked(s, now);
    }
    xSemaphoreGive(s_mutex);
}

void spotify_presence_get_pause_message(char *title, size_t title_len,
                                        char *sub, size_t sub_len) {
    if (!title || title_len == 0 || !sub || sub_len == 0) return;
    copy_str(title, title_len, "Spotify Paused");
    copy_str(sub, sub_len, "No linked account has someone at home");

    if (!s_mutex) return;
    if (!auth_header_configured()) {
        copy_str(title, title_len, "Spotify Paused");
        copy_str(sub, sub_len, "Home Assistant presence is not configured");
        return;
    }

    int active = spotify_auth_get_active_slot();
    int64_t now = now_ms();
    bool waiting = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (active >= 0 && active < s_slot_count) {
        presence_slot_t *s = &s_slots[active];
        waiting = s->bound && (s->state == SPOTIFY_PRESENCE_UNKNOWN ||
                               slot_is_stale_locked(s, now));
    }
    xSemaphoreGive(s_mutex);

    if (waiting) {
        char label[32];
        spotify_auth_get_slot_label(active, label, sizeof(label));
        snprintf(sub, sub_len, "Waiting for %s at home", label);
    }
}
