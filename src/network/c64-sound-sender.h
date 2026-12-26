/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_SOUND_SENDER_H
#define C64_SOUND_SENDER_H

/* The packets of the sound over Ethernet have no mark, and data of the Wi-Fi
 * sound played as such is noise at full volume. So each link has a port of its
 * own, and the sender has to be the one that the device names for our stream.
 * The content never decides: damaged Wi-Fi sound can pass as samples, and
 * samples as Wi-Fi sound. */

#include "c64-stream-link.h"

#include <stdbool.h>
#include <stdint.h>
#include <util/threading.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    C64_SOUND_SILENT = 0, /* nobody may be heard */
    C64_SOUND_LISTED,     /* only the addresses that the stream list names for our streams */
    C64_SOUND_ANY_WIRED,  /* the firmware has no Wi-Fi streams: every sender of this device is wired */
    C64_SOUND_UNPROVEN,   /* nothing tells the sender: only a stream of nothing but Ethernet packets */
} c64_sound_rule_t;

/* Written by one thread and read by the audio receiver, a word at a time. An
 * address keeps its meaning, so no mixture of old and new words is wrong. */
struct c64_sound_senders {
    volatile long rule;
    volatile long wired_ip; /* source of our wired sound, 0 for none (network byte order) */
    volatile long wifi_ip;  /* source of our Wi-Fi sound */
};

typedef enum {
    C64_SOUND_NONE = 0,  /* not to be played */
    C64_SOUND_PLAIN,     /* Ethernet packets */
    C64_SOUND_PACKED,    /* Wi-Fi packets */
    C64_SOUND_BY_LENGTH, /* Ethernet packets, if the sender sends no other length */
} c64_sound_format_t;

/* `port`: the link whose port the packet came to, C64_LINK_NONE for a source that
 * only receives and has one port for both.
 * `wifi_sender`: an address known to send Wi-Fi streams, 0 for none. */
static inline c64_sound_format_t c64_sound_format(const struct c64_sound_senders *senders, c64_link_t port,
                                                  uint32_t wifi_sender, uint32_t sender)
{
    const long rule = os_atomic_load_long(&senders->rule);
    const uint32_t wired_ip = (uint32_t)os_atomic_load_long(&senders->wired_ip);
    const uint32_t wifi_ip = (uint32_t)os_atomic_load_long(&senders->wifi_ip);
    if (rule == C64_SOUND_SILENT || !sender) {
        return C64_SOUND_NONE;
    }
    if (port == C64_LINK_WIFI) {
        return sender == wifi_ip ? C64_SOUND_PACKED : C64_SOUND_NONE;
    }
    if (port == C64_LINK_NONE && sender == wifi_ip) {
        return C64_SOUND_PACKED;
    }
    if (sender == wired_ip) {
        return C64_SOUND_PLAIN;
    }
    if (rule == C64_SOUND_LISTED || sender == wifi_sender) {
        return C64_SOUND_NONE;
    }
    return rule == C64_SOUND_ANY_WIRED ? C64_SOUND_PLAIN : C64_SOUND_BY_LENGTH;
}

#ifdef __cplusplus
}
#endif

#endif /* C64_SOUND_SENDER_H */
