/**
 * @file spotify_presence_logic.c
 * @brief Pure presence classifier + account-eligibility rules.
 */

#include "spotify_presence_logic.h"

#include <ctype.h>
#include <string.h>
#include <strings.h>

#define PRESENCE_VALUE_MAX 48

static bool value_equals_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void trim_copy(char *dst, size_t dst_len, const char *src) {
    if (!dst || dst_len == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    size_t n = strnlen(src, dst_len - 1);
    while (n > 0) {
        char c = src[n - 1];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool entity_domain_is(const char *entity, const char *domain) {
    if (!entity || !domain) return false;
    size_t n = strlen(domain);
    if (strncasecmp(entity, domain, n) != 0) return false;
    return entity[n] == '.';
}

spotify_presence_state_t spotify_presence_classify_state(const char *entity,
                                                         const char *state,
                                                         const char *expected) {
    char s[PRESENCE_VALUE_MAX];
    char e[PRESENCE_VALUE_MAX];
    trim_copy(s, sizeof(s), state);
    trim_copy(e, sizeof(e), expected);

    if (s[0] == '\0' ||
        value_equals_ci(s, "unknown") ||
        value_equals_ci(s, "unavailable")) {
        return SPOTIFY_PRESENCE_UNKNOWN;
    }

    if (e[0] != '\0') {
        return value_equals_ci(s, e) ? SPOTIFY_PRESENCE_HOME
                                     : SPOTIFY_PRESENCE_AWAY;
    }

    /* Auto mode. HA's person/device_tracker domain uses "home"; helper
     * booleans use "on". Anything else is treated like a person state so a
     * template sensor returning "home" works without extra configuration. */
    if (entity_domain_is(entity, "binary_sensor") ||
        entity_domain_is(entity, "input_boolean")) {
        return value_equals_ci(s, "on") ? SPOTIFY_PRESENCE_HOME
                                        : SPOTIFY_PRESENCE_AWAY;
    }

    return value_equals_ci(s, "home") ? SPOTIFY_PRESENCE_HOME
                                      : SPOTIFY_PRESENCE_AWAY;
}

bool spotify_presence_slot_eligible(const spotify_presence_slot_snapshot_t *slot) {
    if (!slot || !slot->authorized) return false;
    if (!slot->bound) return true;
    return slot->fresh && slot->state == SPOTIFY_PRESENCE_HOME;
}

int spotify_presence_pick_first_eligible(const spotify_presence_slot_snapshot_t *slots,
                                         int count) {
    if (!slots || count <= 0) return -1;
    for (int i = 0; i < count; i++) {
        if (spotify_presence_slot_eligible(&slots[i])) return i;
    }
    return -1;
}

void spotify_presence_decide(int active,
                             const spotify_presence_slot_snapshot_t *slots,
                             int count,
                             bool may_switch_away,
                             spotify_presence_decision_t *out) {
    if (!out) return;
    out->switch_to = -1;
    out->suspend = true;

    if (!slots || count <= 0) return;

    if (active >= 0 && active < count &&
        spotify_presence_slot_eligible(&slots[active])) {
        out->suspend = false;
        return;
    }

    if (!may_switch_away) return;   /* keep selection, paused */

    int pick = spotify_presence_pick_first_eligible(slots, count);
    if (pick >= 0) {
        out->switch_to = pick;
        out->suspend = false;
    }
}
