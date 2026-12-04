#pragma once

/**
 * @file spotify_presence.h
 * @brief Spotify account gating by Home Assistant person presence.
 *
 * Each Spotify account slot may be bound to one HA entity (person,
 * device_tracker, binary_sensor, input_boolean, or a template sensor). When a
 * slot is bound, that account is eligible only while the entity reports the
 * configured home state. If the active account's person leaves, the device
 * switches to another eligible account (or pauses Spotify when none is
 * eligible). Unbound slots keep the original "always active" behavior.
 *
 * The poll task owns all network access. The nav arbiter, UI and web handlers
 * only read the cached state.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "spotify_presence_logic.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Create the state lock and load slot bindings. Call after spotify_auth_init. */
void spotify_presence_init(void);

/** Reload slot authorization/bindings and force the next poll. */
void spotify_presence_reset(void);

/** Reset one slot's cached presence (after its binding was edited). */
void spotify_presence_reset_slot(int slot);

/** Force the next poll to run immediately (caller also kicks the poll task). */
void spotify_presence_request_refresh(void);

/** True when at least one authorized slot has a presence binding. */
bool spotify_presence_has_bindings(void);

/** True when the poll task should call spotify_presence_poll() now. */
bool spotify_presence_needs_poll(void);

/** Fetch all bound slot states over one HA connection and reconcile accounts. */
void spotify_presence_poll(void);

/**
 * True when the active slot may be used for Spotify API calls, controls and
 * auto-home. Unbound accounts always pass. Bound accounts require a fresh
 * "home" sample; unknown/stale/away fail closed.
 */
bool spotify_presence_account_active(void);

/** True when no account is eligible and Spotify is paused. */
bool spotify_presence_is_suspended(void);

/** Cached per-slot status for the admin UI / diagnostics. */
typedef struct {
    bool authorized;
    bool bound;
    spotify_presence_state_t state;
    bool fresh;
    int64_t age_ms;    /* -1 when never sampled */
    bool eligible;
} spotify_presence_slot_status_t;

void spotify_presence_get_slot_status(int slot, spotify_presence_slot_status_t *out);

/** Human-readable paused message for the Spotify status panel. */
void spotify_presence_get_pause_message(char *title, size_t title_len,
                                        char *sub, size_t sub_len);

#ifdef __cplusplus
}
#endif
