/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include "c64-stream-link.h"

#include <string.h>

c64_connection_t c64_connection_from_int(long value)
{
    return value == C64_CONNECTION_ETHERNET || value == C64_CONNECTION_WIFI ? (c64_connection_t)value
                                                                            : C64_CONNECTION_AUTOMATIC;
}

void c64_stream_link_reset(struct c64_stream_link *link, c64_connection_t connection)
{
    memset(link, 0, sizeof(*link));
    link->connection = connection;
    link->next = C64_LINK_ETHERNET;
    link->probe_wait_ns = C64_LINK_PROBE_MIN_NS;
}

c64_link_t c64_stream_link_next(const struct c64_stream_link *link)
{
    switch (link->connection) {
    case C64_CONNECTION_ETHERNET:
        return C64_LINK_ETHERNET;
    case C64_CONNECTION_WIFI:
        return C64_LINK_WIFI;
    default:
        return link->next;
    }
}

bool c64_stream_link_wifi_due(const struct c64_stream_link *link, uint64_t now_ns)
{
    return now_ns >= link->wifi_retry_at_ns;
}

void c64_stream_link_started(struct c64_stream_link *link, c64_link_t active, uint64_t now_ns)
{
    if (active == C64_LINK_ETHERNET) {
        if (!link->ethernet_since_ns) {
            link->ethernet_since_ns = now_ns;
        }
        link->probe_at_ns = 0;
    } else if (active == C64_LINK_WIFI) {
        link->ethernet_since_ns = 0;
        if (!link->probe_at_ns) {
            link->probe_at_ns = now_ns + link->probe_wait_ns;
        }
    }
    link->next = active;
}

// Ethernet is gone. If it had just taken over from Wi-Fi, wait longer before
// it gets the next chance.
static void c64_stream_link_ethernet_lost(struct c64_stream_link *link, uint64_t now_ns)
{
    if (link->ethernet_since_ns) {
        if (now_ns - link->ethernet_since_ns >= C64_LINK_STABLE_NS) {
            link->probe_wait_ns = C64_LINK_PROBE_MIN_NS;
        } else if (link->probe_wait_ns < C64_LINK_PROBE_MAX_NS) {
            link->probe_wait_ns *= 2;
        }
        link->ethernet_since_ns = 0;
    }
}

bool c64_stream_link_ethernet_refused(struct c64_stream_link *link, uint64_t now_ns)
{
    if (link->connection != C64_CONNECTION_AUTOMATIC) {
        return false;
    }
    c64_stream_link_ethernet_lost(link, now_ns);
    if (!c64_stream_link_wifi_due(link, now_ns)) {
        return false;
    }
    link->next = C64_LINK_WIFI;
    return true;
}

void c64_stream_link_wifi_refused(struct c64_stream_link *link, c64_link_status_t status, uint64_t now_ns)
{
    const bool unsupported = status == C64_LINK_STATUS_WIFI_UNSUPPORTED || status == C64_LINK_STATUS_WIFI_NO_HARDWARE ||
                             status == C64_LINK_STATUS_WIFI_NEEDS_REST;
    link->wifi_retry_at_ns = now_ns + (unsupported ? C64_LINK_WIFI_UNSUPPORTED_NS : C64_LINK_WIFI_REFUSED_NS);
    link->next = C64_LINK_ETHERNET;
    link->probe_at_ns = 0;
}

void c64_stream_link_wifi_unanswered(struct c64_stream_link *link, uint64_t now_ns)
{
    if (link->connection == C64_CONNECTION_AUTOMATIC) {
        c64_stream_link_wifi_refused(link, C64_LINK_STATUS_IDLE, now_ns);
    }
}

bool c64_stream_link_silent(struct c64_stream_link *link, c64_link_t active, uint64_t silent_since_ns, uint64_t now_ns)
{
    if (link->connection != C64_CONNECTION_AUTOMATIC || !silent_since_ns ||
        now_ns < silent_since_ns + C64_LINK_SILENCE_NS) {
        return false;
    }
    if (active == C64_LINK_WIFI) {
        link->next = C64_LINK_ETHERNET;
        link->probe_at_ns = 0;
        return true;
    }
    return active == C64_LINK_ETHERNET && c64_stream_link_ethernet_refused(link, now_ns);
}

bool c64_stream_link_probe_due(const struct c64_stream_link *link, c64_link_t active, uint64_t now_ns)
{
    return link->connection == C64_CONNECTION_AUTOMATIC && active == C64_LINK_WIFI && link->probe_at_ns &&
           now_ns >= link->probe_at_ns;
}

void c64_stream_link_probed(struct c64_stream_link *link, bool arrived, uint64_t now_ns)
{
    if (arrived) {
        link->next = C64_LINK_ETHERNET;
        link->probe_at_ns = 0;
    } else {
        link->probe_at_ns = now_ns + link->probe_wait_ns;
    }
}
