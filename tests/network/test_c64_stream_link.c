/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

/* Choice between Ethernet and Wi-Fi, with a clock of its own. */

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "c64-stream-link.h"

#include <assert.h>
#include <stdio.h>

#define S 1000000000ULL
#define RUN_TEST(name)                              \
    do {                                            \
        printf("Running test: %s ... ", #name);     \
        name();                                     \
        printf("OK\n");                             \
    } while (0)

static void setting_values_are_checked(void)
{
    assert(c64_connection_from_int(0) == C64_CONNECTION_AUTOMATIC);
    assert(c64_connection_from_int(1) == C64_CONNECTION_ETHERNET);
    assert(c64_connection_from_int(2) == C64_CONNECTION_WIFI);
    assert(c64_connection_from_int(3) == C64_CONNECTION_AUTOMATIC);
    assert(c64_connection_from_int(-1) == C64_CONNECTION_AUTOMATIC);
}

static void automatic_begins_with_ethernet(void)
{
    struct c64_stream_link link;
    c64_stream_link_reset(&link, C64_CONNECTION_AUTOMATIC);
    assert(c64_stream_link_next(&link) == C64_LINK_ETHERNET);
    c64_stream_link_started(&link, C64_LINK_ETHERNET, S);
    assert(c64_stream_link_next(&link) == C64_LINK_ETHERNET);
    // Ethernet that works is never probed or left.
    assert(!c64_stream_link_probe_due(&link, C64_LINK_ETHERNET, 1000000 * S));
    assert(!c64_stream_link_silent(&link, C64_LINK_ETHERNET, 100 * S, 103 * S));
    assert(!c64_stream_link_silent(&link, C64_LINK_ETHERNET, 0, 103 * S));
}

static void refused_or_silent_ethernet_leads_to_wifi(void)
{
    struct c64_stream_link link;
    c64_stream_link_reset(&link, C64_CONNECTION_AUTOMATIC);
    assert(c64_stream_link_ethernet_refused(&link, S));
    assert(c64_stream_link_next(&link) == C64_LINK_WIFI);

    c64_stream_link_reset(&link, C64_CONNECTION_AUTOMATIC);
    c64_stream_link_started(&link, C64_LINK_ETHERNET, S);
    assert(!c64_stream_link_silent(&link, C64_LINK_ETHERNET, S, S + C64_LINK_SILENCE_NS - 1));
    assert(c64_stream_link_silent(&link, C64_LINK_ETHERNET, S, S + C64_LINK_SILENCE_NS));
    assert(c64_stream_link_next(&link) == C64_LINK_WIFI);
}

static void silent_wifi_leads_back_to_ethernet(void)
{
    struct c64_stream_link link;
    c64_stream_link_reset(&link, C64_CONNECTION_AUTOMATIC);
    assert(c64_stream_link_ethernet_refused(&link, S));
    c64_stream_link_started(&link, C64_LINK_WIFI, S);
    assert(c64_stream_link_silent(&link, C64_LINK_WIFI, S, 10 * S));
    assert(c64_stream_link_next(&link) == C64_LINK_ETHERNET);
}

static void explicit_setting_never_changes_the_link(void)
{
    static const c64_connection_t settings[] = {C64_CONNECTION_ETHERNET, C64_CONNECTION_WIFI};
    static const c64_link_t links[] = {C64_LINK_ETHERNET, C64_LINK_WIFI};
    for (int i = 0; i < 2; i++) {
        struct c64_stream_link link;
        c64_stream_link_reset(&link, settings[i]);
        assert(c64_stream_link_next(&link) == links[i]);
        assert(!c64_stream_link_ethernet_refused(&link, S));
        c64_stream_link_wifi_refused(&link, C64_LINK_STATUS_WIFI_DOWN, S);
        assert(c64_stream_link_next(&link) == links[i]);
        c64_stream_link_started(&link, links[i], S);
        assert(!c64_stream_link_silent(&link, links[i], S, 100 * S));
        assert(!c64_stream_link_probe_due(&link, links[i], 1000 * S));
        assert(c64_stream_link_next(&link) == links[i]);
    }
}

static void refused_wifi_waits(void)
{
    struct c64_stream_link link;
    c64_stream_link_reset(&link, C64_CONNECTION_AUTOMATIC);
    assert(c64_stream_link_ethernet_refused(&link, S));
    c64_stream_link_wifi_refused(&link, C64_LINK_STATUS_WIFI_UNSUPPORTED, S);
    assert(c64_stream_link_next(&link) == C64_LINK_ETHERNET);
    // Ethernet keeps being refused, but the device is asked for Wi-Fi once a minute only.
    assert(!c64_stream_link_ethernet_refused(&link, 2 * S));
    assert(!c64_stream_link_wifi_due(&link, S + C64_LINK_WIFI_UNSUPPORTED_NS - 1));
    assert(c64_stream_link_ethernet_refused(&link, S + C64_LINK_WIFI_UNSUPPORTED_NS));

    // The same goes for a transport setting that rules Wi-Fi out.
    c64_stream_link_wifi_refused(&link, C64_LINK_STATUS_WIFI_NEEDS_REST, S);
    assert(!c64_stream_link_wifi_due(&link, S + C64_LINK_WIFI_UNSUPPORTED_NS - 1));

    c64_stream_link_wifi_refused(&link, C64_LINK_STATUS_WIFI_IN_USE, 100 * S);
    assert(!c64_stream_link_wifi_due(&link, 100 * S + C64_LINK_WIFI_REFUSED_NS - 1));
    assert(c64_stream_link_wifi_due(&link, 100 * S + C64_LINK_WIFI_REFUSED_NS));

    // Another setting or device starts over.
    c64_stream_link_reset(&link, C64_CONNECTION_WIFI);
    assert(c64_stream_link_wifi_due(&link, 0));
}

static void ethernet_is_tried_beside_wifi(void)
{
    struct c64_stream_link link;
    c64_stream_link_reset(&link, C64_CONNECTION_AUTOMATIC);
    assert(c64_stream_link_ethernet_refused(&link, S));
    c64_stream_link_started(&link, C64_LINK_WIFI, S);
    assert(!c64_stream_link_probe_due(&link, C64_LINK_WIFI, 10 * S));
    assert(c64_stream_link_probe_due(&link, C64_LINK_WIFI, S + C64_LINK_PROBE_MIN_NS));
    // A start repeated on the same link does not move the next try away.
    c64_stream_link_started(&link, C64_LINK_WIFI, 9 * S);
    assert(c64_stream_link_probe_due(&link, C64_LINK_WIFI, S + C64_LINK_PROBE_MIN_NS));

    c64_stream_link_probed(&link, false, 11 * S);
    assert(c64_stream_link_next(&link) == C64_LINK_WIFI);
    assert(!c64_stream_link_probe_due(&link, C64_LINK_WIFI, 20 * S));
    assert(c64_stream_link_probe_due(&link, C64_LINK_WIFI, 21 * S));

    c64_stream_link_probed(&link, true, 21 * S);
    assert(c64_stream_link_next(&link) == C64_LINK_ETHERNET);
}

// One round: Ethernet runs for `up`, goes away, and Wi-Fi takes over. Returns
// the wait until Ethernet gets its next chance.
static uint64_t lose_ethernet_after(struct c64_stream_link *link, uint64_t *now, uint64_t up)
{
    c64_stream_link_started(link, C64_LINK_ETHERNET, *now);
    *now += up;
    assert(c64_stream_link_ethernet_refused(link, *now));
    c64_stream_link_started(link, C64_LINK_WIFI, *now);
    return link->probe_at_ns - *now;
}

static void loose_cable_does_not_flap(void)
{
    struct c64_stream_link link;
    uint64_t now = S;
    c64_stream_link_reset(&link, C64_CONNECTION_AUTOMATIC);
    uint64_t expected = C64_LINK_PROBE_MIN_NS;
    for (int i = 0; i < 10; i++) {
        expected = expected * 2 > C64_LINK_PROBE_MAX_NS ? C64_LINK_PROBE_MAX_NS : expected * 2;
        assert(lose_ethernet_after(&link, &now, 5 * S) == expected);
    }
    assert(expected == C64_LINK_PROBE_MAX_NS);
    // A minute without a loss makes the next return quick again.
    assert(lose_ethernet_after(&link, &now, C64_LINK_STABLE_NS) == C64_LINK_PROBE_MIN_NS);
}

int main(void)
{
    RUN_TEST(setting_values_are_checked);
    RUN_TEST(automatic_begins_with_ethernet);
    RUN_TEST(refused_or_silent_ethernet_leads_to_wifi);
    RUN_TEST(silent_wifi_leads_back_to_ethernet);
    RUN_TEST(explicit_setting_never_changes_the_link);
    RUN_TEST(refused_wifi_waits);
    RUN_TEST(ethernet_is_tried_beside_wifi);
    RUN_TEST(loose_cable_does_not_flap);
    printf("All stream link tests passed\n");
    return 0;
}
