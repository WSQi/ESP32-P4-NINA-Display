/**
 * @file test_spotify_presence.c
 * @brief Host tests for the pure Spotify presence rules.
 */

#include "spotify_presence_logic.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_classify_person(void) {
    assert(spotify_presence_classify_state("person.alex", "home", "") ==
           SPOTIFY_PRESENCE_HOME);
    assert(spotify_presence_classify_state("person.alex", "Home", "") ==
           SPOTIFY_PRESENCE_HOME);
    assert(spotify_presence_classify_state("person.alex", "not_home", "") ==
           SPOTIFY_PRESENCE_AWAY);
    assert(spotify_presence_classify_state("person.alex", "Work", "") ==
           SPOTIFY_PRESENCE_AWAY);
    assert(spotify_presence_classify_state("device_tracker.phone", "home", "") ==
           SPOTIFY_PRESENCE_HOME);
    assert(spotify_presence_classify_state("device_tracker.phone", "not_home", "") ==
           SPOTIFY_PRESENCE_AWAY);
}

static void test_classify_booleans(void) {
    assert(spotify_presence_classify_state("binary_sensor.alex_home", "on", "") ==
           SPOTIFY_PRESENCE_HOME);
    assert(spotify_presence_classify_state("binary_sensor.alex_home", "off", "") ==
           SPOTIFY_PRESENCE_AWAY);
    assert(spotify_presence_classify_state("input_boolean.alex_home", "on", "") ==
           SPOTIFY_PRESENCE_HOME);
    assert(spotify_presence_classify_state("input_boolean.alex_home", "off", "") ==
           SPOTIFY_PRESENCE_AWAY);
    assert(spotify_presence_classify_state("sensor.alex_presence", "home", "") ==
           SPOTIFY_PRESENCE_HOME);
}

static void test_classify_unknown(void) {
    assert(spotify_presence_classify_state("person.alex", "", "") ==
           SPOTIFY_PRESENCE_UNKNOWN);
    assert(spotify_presence_classify_state("person.alex", "unknown", "") ==
           SPOTIFY_PRESENCE_UNKNOWN);
    assert(spotify_presence_classify_state("person.alex", "unavailable", "") ==
           SPOTIFY_PRESENCE_UNKNOWN);
    assert(spotify_presence_classify_state("person.alex", NULL, "") ==
           SPOTIFY_PRESENCE_UNKNOWN);
}

static void test_classify_expected_and_trim(void) {
    assert(spotify_presence_classify_state("person.alex", "Gym", "Gym") ==
           SPOTIFY_PRESENCE_HOME);
    assert(spotify_presence_classify_state("person.alex", "  home  ", "") ==
           SPOTIFY_PRESENCE_HOME);
    assert(spotify_presence_classify_state("binary_sensor.alex", "on", "home") ==
           SPOTIFY_PRESENCE_AWAY);
    assert(spotify_presence_classify_state("binary_sensor.alex", "on", "on") ==
           SPOTIFY_PRESENCE_HOME);
}

static void test_eligibility(void) {
    spotify_presence_slot_snapshot_t s = {
        .authorized = true,
        .bound = false,
        .state = SPOTIFY_PRESENCE_UNBOUND,
        .fresh = true,
    };
    assert(spotify_presence_slot_eligible(&s));

    s.authorized = false;
    assert(!spotify_presence_slot_eligible(&s));

    s.authorized = true;
    s.bound = true;
    s.state = SPOTIFY_PRESENCE_HOME;
    s.fresh = true;
    assert(spotify_presence_slot_eligible(&s));

    s.fresh = false;
    assert(!spotify_presence_slot_eligible(&s));

    s.state = SPOTIFY_PRESENCE_AWAY;
    s.fresh = true;
    assert(!spotify_presence_slot_eligible(&s));

    s.state = SPOTIFY_PRESENCE_UNKNOWN;
    assert(!spotify_presence_slot_eligible(&s));

    s.state = SPOTIFY_PRESENCE_HOME;
    s.fresh = true;
    s.bound = false;
    s.state = SPOTIFY_PRESENCE_UNBOUND;
    assert(spotify_presence_slot_eligible(&s));
}

static void test_pick_first(void) {
    spotify_presence_slot_snapshot_t slots[3] = {
        { .authorized = true, .bound = true, .state = SPOTIFY_PRESENCE_AWAY, .fresh = true },
        { .authorized = true, .bound = true, .state = SPOTIFY_PRESENCE_HOME, .fresh = true },
        { .authorized = true, .bound = false, .state = SPOTIFY_PRESENCE_UNBOUND, .fresh = true },
    };
    assert(spotify_presence_pick_first_eligible(slots, 3) == 1);

    slots[1].state = SPOTIFY_PRESENCE_AWAY;
    assert(spotify_presence_pick_first_eligible(slots, 3) == 2);

    slots[2].authorized = false;
    assert(spotify_presence_pick_first_eligible(slots, 3) == -1);
    assert(spotify_presence_pick_first_eligible(NULL, 3) == -1);
    assert(spotify_presence_pick_first_eligible(slots, 0) == -1);
}

static spotify_presence_slot_snapshot_t snap(bool auth, bool bound,
                                             spotify_presence_state_t state,
                                             bool fresh) {
    spotify_presence_slot_snapshot_t s = {
        .authorized = auth,
        .bound = bound,
        .state = state,
        .fresh = fresh,
    };
    return s;
}

static void test_decide(void) {
    spotify_presence_decision_t d;

    /* Active home: keep it, no pause. */
    spotify_presence_slot_snapshot_t a[3] = {
        snap(true, true, SPOTIFY_PRESENCE_HOME, true),
        snap(true, true, SPOTIFY_PRESENCE_HOME, true),
        snap(true, false, SPOTIFY_PRESENCE_UNBOUND, true),
    };
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == -1 && !d.suspend);

    /* Active away, another person home: switch to the first eligible slot. */
    a[0] = snap(true, true, SPOTIFY_PRESENCE_AWAY, true);
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == 1 && !d.suspend);

    /* Active away, first eligible is unbound. */
    a[1] = snap(true, true, SPOTIFY_PRESENCE_AWAY, true);
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == 2 && !d.suspend);

    /* All bound away, nothing eligible: pause. */
    a[2] = snap(true, true, SPOTIFY_PRESENCE_AWAY, true);
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == -1 && d.suspend);

    /* Unknown and still inside the grace: keep selection, pause. */
    a[0] = snap(true, true, SPOTIFY_PRESENCE_UNKNOWN, false);
    a[1] = snap(true, true, SPOTIFY_PRESENCE_HOME, true);
    a[2] = snap(true, false, SPOTIFY_PRESENCE_UNBOUND, true);
    spotify_presence_decide(0, a, 3, false, &d);
    assert(d.switch_to == -1 && d.suspend);

    /* Unknown grace expired: switch to a verified home account. */
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == 1 && !d.suspend);

    /* Unknown grace expired with no eligible account: pause. */
    a[1] = snap(true, true, SPOTIFY_PRESENCE_UNKNOWN, false);
    a[2] = snap(true, true, SPOTIFY_PRESENCE_AWAY, true);
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == -1 && d.suspend);

    /* Active unbound stays active even when other accounts are away. */
    a[0] = snap(true, false, SPOTIFY_PRESENCE_UNBOUND, true);
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == -1 && !d.suspend);

    /* Unauthorized slots never win. */
    a[0] = snap(false, true, SPOTIFY_PRESENCE_AWAY, true);
    a[1] = snap(false, true, SPOTIFY_PRESENCE_HOME, true);
    a[2] = snap(true, false, SPOTIFY_PRESENCE_UNBOUND, true);
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == 2 && !d.suspend);

    /* Active unauthorized, another authorized home: switch. */
    a[0] = snap(false, true, SPOTIFY_PRESENCE_AWAY, true);
    a[1] = snap(true, true, SPOTIFY_PRESENCE_HOME, true);
    a[2] = snap(true, false, SPOTIFY_PRESENCE_UNBOUND, true);
    spotify_presence_decide(0, a, 3, true, &d);
    assert(d.switch_to == 1 && !d.suspend);
}

int main(void) {
    test_classify_person();
    test_classify_booleans();
    test_classify_unknown();
    test_classify_expected_and_trim();
    test_eligibility();
    test_pick_first();
    test_decide();
    puts("test_spotify_presence: all checks passed");
    return 0;
}
