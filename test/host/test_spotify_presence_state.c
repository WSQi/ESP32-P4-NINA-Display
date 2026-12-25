/**
 * @file test_spotify_presence_state.c
 * @brief Stateful tests for main/spotify_presence.c with mocked auth/HA.
 *
 * Exercises the full reconcile policy: home/away switching, unbound slots,
 * unknown grace, staleness, suspension and resume. Mocks replace NVS/auth and
 * the single HA batch fetch; the real state machine and pure rules are linked.
 */

#include "spotify_presence.h"
#include "spotify_auth.h"
#include "spotify_presence_logic.h"
#include "app_config.h"
#include "ha_client.h"
#include "esp_timer.h"
#include "cJSON.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SLOTS 3

typedef struct {
    bool authorized;
    char entity[SPOTIFY_PRESENCE_ENTITY_MAX];
    char expected[SPOTIFY_PRESENCE_STATE_MAX];
    char ha_state[HA_ENTITY_STATE_LEN];
    bool ha_ok;
} mock_slot_t;

static app_config_t g_cfg;
static mock_slot_t g_slots[SLOTS];
static int g_active;
static spotify_auth_state_t g_auth_state;
static int g_switch_calls;
static int g_fetch_calls;

static void reset_mocks(void) {
    memset(&g_cfg, 0, sizeof(g_cfg));
    memset(g_slots, 0, sizeof(g_slots));
    g_cfg.spotify_enabled = true;
    strncpy(g_cfg.ha_base_url, "http://ha.local:8123", sizeof(g_cfg.ha_base_url) - 1);
    strncpy(g_cfg.ha_token, "test-token", sizeof(g_cfg.ha_token) - 1);
    g_active = 0;
    g_auth_state = SPOTIFY_AUTH_AUTHORIZED;
    g_switch_calls = 0;
    g_fetch_calls = 0;
    for (int i = 0; i < SLOTS; i++) {
        g_slots[i].authorized = true;
        strcpy(g_slots[i].ha_state, "home");
        g_slots[i].ha_ok = true;
    }
    shim_set_time_us(1000 * 1000); /* 1000 ms: last_ok_ms=0 is a sentinel */
}

/* ── app_config mock ─────────────────────────────────────────────────── */
app_config_t *app_config_get(void) { return &g_cfg; }

/* ── Spotify auth mocks ──────────────────────────────────────────────── */
int spotify_auth_account_count(void) { return SLOTS; }
int spotify_auth_get_active_slot(void) { return g_active; }
spotify_auth_state_t spotify_auth_get_state(void) { return g_auth_state; }

bool spotify_auth_slot_authorized(int slot) {
    return slot >= 0 && slot < SLOTS && g_slots[slot].authorized;
}

bool spotify_auth_get_slot_presence(int slot, char *entity, size_t entity_len,
                                    char *state, size_t state_len) {
    if (slot < 0 || slot >= SLOTS || !entity || !state) return false;
    snprintf(entity, entity_len, "%s", g_slots[slot].entity);
    snprintf(state, state_len, "%s", g_slots[slot].expected);
    return true;
}

esp_err_t spotify_auth_switch_slot(int slot) {
    if (slot < 0 || slot >= SLOTS) return ESP_ERR_INVALID_ARG;
    g_active = slot;
    g_auth_state = SPOTIFY_AUTH_AUTHORIZED;
    g_switch_calls++;
    return ESP_OK;
}

void spotify_auth_get_slot_label(int slot, char *buf, size_t buf_size) {
    if (buf && buf_size) snprintf(buf, buf_size, "Slot %d", slot);
}

/* ── HA mocks ────────────────────────────────────────────────────────── */
static mock_slot_t *find_slot_by_entity(const char *entity) {
    for (int i = 0; i < SLOTS; i++) {
        if (strcmp(g_slots[i].entity, entity) == 0) return &g_slots[i];
    }
    return NULL;
}

int ha_client_fetch_entity_states(const char *base_url, const char *token,
                                  const char *const *entity_ids, int count,
                                  ha_entity_state_t *out) {
    (void)base_url; (void)token;
    g_fetch_calls++;
    if (!out || count <= 0) return 0;
    memset(out, 0, sizeof(*out) * (size_t)count);
    int ok = 0;
    for (int i = 0; i < count; i++) {
        mock_slot_t *s = find_slot_by_entity(entity_ids[i]);
        if (s && s->ha_ok) {
            snprintf(out[i].state, sizeof(out[i].state), "%s", s->ha_state);
            out[i].ok = true;
            ok++;
        }
    }
    return ok;
}

cJSON *ha_client_fetch_entity(const char *base_url, const char *token,
                              const char *entity_id) {
    (void)base_url; (void)token;
    mock_slot_t *s = find_slot_by_entity(entity_id);
    if (!s || !s->ha_ok) return NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "state", s->ha_state);
    return root;
}

/* ── helpers ─────────────────────────────────────────────────────────── */
static void advance_ms(int64_t ms) {
    int64_t us = esp_timer_get_time() + ms * 1000;
    shim_set_time_us(us);
}

static void bind_slot(int slot, const char *entity) {
    snprintf(g_slots[slot].entity, sizeof(g_slots[slot].entity), "%s", entity);
    spotify_presence_reset_slot(slot);
}

static void set_state(int slot, const char *ha_state) {
    snprintf(g_slots[slot].ha_state, sizeof(g_slots[slot].ha_state), "%s", ha_state);
    g_slots[slot].ha_ok = true;
}

static void fail_slot(int slot) { g_slots[slot].ha_ok = false; }

static void poll(void) {
    spotify_presence_request_refresh();
    spotify_presence_poll();
}

static void expect(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        assert(cond);
    }
}

int main(void) {
    reset_mocks();

    /* Bind slot 0 to a person and slot 1 to another; slot 2 stays unbound. */
    bind_slot(0, "person.a");
    bind_slot(1, "person.b");

    /* Boot with the active slot stranded on an unlinked slot; init must pick
     * an authorized slot so presence polling can run. */
    g_slots[2].authorized = false;
    g_active = 2;
    spotify_presence_init();
    expect(g_active == 0, "init recovers stranded unlinked active slot");
    expect(g_switch_calls == 1, "init recovery switched once");
    g_slots[2].authorized = true;
    g_switch_calls = 0;
    spotify_presence_reset();

    expect(spotify_presence_has_bindings(), "bindings loaded");
    expect(!spotify_presence_account_active(), "bound active starts paused until sampled");

    /* 1. Home person keeps the active slot. */
    set_state(0, "home");
    set_state(1, "away");
    poll();
    expect(g_active == 0, "home keeps active slot");
    expect(spotify_presence_account_active(), "home account active");
    expect(!spotify_presence_is_suspended(), "not suspended while home");

    /* 2. Person A leaves; switch to B (home). */
    advance_ms(31000);
    set_state(0, "not_home");
    set_state(1, "home");
    poll();
    expect(g_active == 1, "away switches to home account");
    expect(g_switch_calls == 1, "one switch call");
    expect(spotify_presence_account_active(), "switched account active");

    /* 3. B leaves; slot 2 is unbound so it wins. */
    advance_ms(31000);
    set_state(1, "not_home");
    poll();
    expect(g_active == 2, "away switches to unbound account");
    expect(spotify_presence_account_active(), "unbound account active");

    /* 4. Unlink slot 2; both bound people away -> suspend. */
    advance_ms(31000);
    g_slots[2].authorized = false;
    set_state(0, "not_home");
    set_state(1, "not_home");
    spotify_presence_reset();
    poll();
    expect(!spotify_presence_account_active(), "no eligible account pauses");
    expect(spotify_presence_is_suspended(), "suspended flag set");

    /* 5. Person B comes home -> resume on B. */
    advance_ms(31000);
    set_state(1, "home");
    poll();
    expect(g_active == 1, "resume on home person");
    expect(spotify_presence_account_active(), "resumed account active");
    expect(!spotify_presence_is_suspended(), "resume clears suspended");

    /* 6. Unknown grace: rebind active slot to a new entity whose HA lookup
     *    fails while slot 1 is home. The selection must be kept (and paused)
     *    for the initial 60 s, then switch. */
    g_slots[2].authorized = true;
    g_active = 0;
    bind_slot(0, "person.unknown_new");
    fail_slot(0);
    set_state(1, "home");
    poll();
    expect(g_active == 0, "unknown grace keeps selection");
    expect(!spotify_presence_account_active(), "unknown keeps account paused");
    expect(spotify_presence_is_suspended(), "unknown is suspended");

    advance_ms(61000);
    poll();
    expect(g_active == 1, "unknown grace expiry switches");
    expect(spotify_presence_account_active(), "post-grace account active");

    /* 7. Stale home: A's last sample is home but older than the 90 s freshness
     *    window, so it is not usable for auto-home/API. */
    g_active = 0;
    set_state(0, "home");
    poll();
    expect(spotify_presence_account_active(), "fresh home active");
    advance_ms(91000);
    expect(!spotify_presence_account_active(), "stale home fails closed");

    /* 8. Binding cleared on the active slot -> unbound behavior immediately. */
    bind_slot(0, "");
    g_active = 0;
    expect(spotify_presence_account_active(), "unbound active slot allowed");

    /* 9. needs_poll: at least one binding remains, so the poll keeps running
     *    even when the active slot is unbound (keeps admin statuses fresh). */
    bind_slot(0, "");
    g_active = 0;
    poll();
    advance_ms(31000);
    expect(spotify_presence_needs_poll(), "bound inactive slot still needs polling");

    /* 10. A rejected active token still gets a presence poll so another
     *     eligible account can rescue playback. */
    bind_slot(0, "person.a");
    bind_slot(1, "person.b");
    g_slots[2].authorized = false;
    g_active = 0;
    g_auth_state = SPOTIFY_AUTH_ERROR;
    set_state(0, "home");
    set_state(1, "home");
    expect(spotify_presence_needs_poll(), "ERROR state keeps polling when bound");
    poll();
    expect(g_active == 1, "rejected active token switches to eligible account");
    expect(g_auth_state == SPOTIFY_AUTH_AUTHORIZED, "switch restores authorization");
    expect(spotify_presence_account_active(), "rescued account active");
    expect(!spotify_presence_is_suspended(), "rescue clears suspended");

    /* 11. While an unlinked slot is selected for OAuth the poller stays idle
     *     so the login target is not switched away mid-flow. */
    g_auth_state = SPOTIFY_AUTH_NONE;
    spotify_presence_request_refresh();
    expect(!spotify_presence_needs_poll(), "NONE stays idle during OAuth");
    g_auth_state = SPOTIFY_AUTH_AUTHORIZED;

    puts("test_spotify_presence_state: all checks passed");
    return 0;
}
