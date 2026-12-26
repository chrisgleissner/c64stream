/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_STREAM_LINK_H
#define C64_STREAM_LINK_H

/*
 * Chooses between the Ethernet and the Wi-Fi stream of a device. Pure and
 * OBS-free: the retry worker reports what happened and asks what to do next
 * (src/network/c64-link-control.c does the requests).
 *
 * Automatic prefers Ethernet. Wi-Fi follows when the device refuses the wired
 * stream or the wired picture stays away. While Wi-Fi runs, the wired stream
 * is tried beside it from time to time and takes over only once its packets
 * arrive. Every loss of Ethernet soon after such a change doubles the time to
 * the next try, so a loose cable does not make the picture flap.
 */

#include <stdbool.h>
#include <stdint.h>

/* No picture for this long on one link: try the other one. */
#define C64_LINK_SILENCE_NS (4ULL * 1000000000ULL)
/* Time between two tries of Ethernet while Wi-Fi runs. */
#define C64_LINK_PROBE_MIN_NS (10ULL * 1000000000ULL)
#define C64_LINK_PROBE_MAX_NS (320ULL * 1000000000ULL)
/* Ethernet that ran for this long counts as stable again. */
#define C64_LINK_STABLE_NS (60ULL * 1000000000ULL)
/* Time to the next Wi-Fi start after a refusal. */
#define C64_LINK_WIFI_UNSUPPORTED_NS (60ULL * 1000000000ULL)
#define C64_LINK_WIFI_REFUSED_NS (5ULL * 1000000000ULL)

/* The user's setting; the values are saved in scenes. */
typedef enum {
    C64_CONNECTION_AUTOMATIC = 0,
    C64_CONNECTION_ETHERNET = 1,
    C64_CONNECTION_WIFI = 2,
} c64_connection_t;

typedef enum {
    C64_LINK_NONE = 0,
    C64_LINK_ETHERNET = 1,
    C64_LINK_WIFI = 2,
} c64_link_t;

/* What the user is told about the link. */
typedef enum {
    C64_LINK_STATUS_IDLE = 0,
    C64_LINK_STATUS_ETHERNET,
    C64_LINK_STATUS_WIFI,
    C64_LINK_STATUS_ETHERNET_DOWN,    /* the device refuses the wired stream */
    C64_LINK_STATUS_WIFI_UNSUPPORTED, /* the firmware has no Wi-Fi streams */
    C64_LINK_STATUS_WIFI_NO_HARDWARE, /* the FPGA image has no Wi-Fi streams */
    C64_LINK_STATUS_WIFI_DOWN,        /* the device is not connected to Wi-Fi */
    C64_LINK_STATUS_WIFI_UNREACHABLE, /* the device cannot find this computer over Wi-Fi */
    C64_LINK_STATUS_WIFI_IN_USE,      /* another receiver has the Wi-Fi stream */
    C64_LINK_STATUS_ETHERNET_IN_USE,  /* another receiver has the wired stream */
    C64_LINK_STATUS_BOTH_IN_USE,
    C64_LINK_STATUS_UNKNOWN_FORMAT,   /* other receivers have both */
    C64_LINK_STATUS_WIFI_NEEDS_REST,  /* the legacy control protocol cannot start it */
    C64_LINK_STATUS_WIFI_FAILED,      /* any other refusal */
    C64_LINK_STATUS_PASSWORD,         /* the device asks for another password */
    C64_LINK_STATUS_TAKE_OVER_FAILED, /* the other receiver lost its stream, and this one got none */
    C64_LINK_STATUS_NO_ANSWER,        /* nothing answers, and no other address of the device is confirmed */
    C64_LINK_STATUS_STREAMS_UNKNOWN,  /* the device has not told yet who has its streams */
} c64_link_status_t;

struct c64_stream_link {
    c64_connection_t connection;
    c64_link_t next;           /* link the next start uses; Automatic only */
    uint64_t wifi_retry_at_ns; /* no Wi-Fi start before this time */
    uint64_t probe_at_ns;      /* next try of Ethernet, 0 for none */
    uint64_t probe_wait_ns;
    uint64_t ethernet_since_ns; /* start of the running wired stream, 0 for none */
};

c64_connection_t c64_connection_from_int(long value);

/* Start over, for a new setting or another device. */
void c64_stream_link_reset(struct c64_stream_link *link, c64_connection_t connection);
/* The link for the next start. */
c64_link_t c64_stream_link_next(const struct c64_stream_link *link);
/* Whether a Wi-Fi start may be sent now. */
bool c64_stream_link_wifi_due(const struct c64_stream_link *link, uint64_t now_ns);
/* A stream runs over this link now. */
void c64_stream_link_started(struct c64_stream_link *link, c64_link_t active, uint64_t now_ns);
/* The device refused the wired stream. Returns true when Wi-Fi is next. */
bool c64_stream_link_ethernet_refused(struct c64_stream_link *link, uint64_t now_ns);
/* The Wi-Fi start failed; status tells how long to wait. */
void c64_stream_link_wifi_refused(struct c64_stream_link *link, c64_link_status_t status, uint64_t now_ns);
/* The device did not answer the Wi-Fi start. Ethernet is next. */
void c64_stream_link_wifi_unanswered(struct c64_stream_link *link, uint64_t now_ns);
/* No picture since silent_since_ns (0 for none). Returns true when the other
 * link is next. */
bool c64_stream_link_silent(struct c64_stream_link *link, c64_link_t active, uint64_t silent_since_ns, uint64_t now_ns);
/* Whether to try Ethernet beside the running Wi-Fi stream now. */
bool c64_stream_link_probe_due(const struct c64_stream_link *link, c64_link_t active, uint64_t now_ns);
/* Result of that try. */
void c64_stream_link_probed(struct c64_stream_link *link, bool arrived, uint64_t now_ns);

#endif /* C64_STREAM_LINK_H */
