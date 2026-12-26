/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_WIFI_START_H
#define C64_WIFI_START_H

/*
 * The place of a Wi-Fi stream on the shared timeline of picture and sound.
 *
 * The packets carry no time, and the two streams do not start together, so the
 * arrival has to tell. One arrival is not enough: the device sends the first
 * picture and the first block about 100 ms ahead of the running stream, and
 * the network delays single packets. So the start of a stream is not played.
 * It shows when a packet arrives that was not delayed, and from then on the
 * number of a packet alone gives its place. A stream that starts again while
 * the timeline goes on is watched again.
 */

#include "audio/c64-audio-timeline.h"

#include <stdbool.h>
#include <stdint.h>

/* Picture and sound both start this long after the shared origin, so files
 * that are recorded from them start together. */
#define C64_WIFI_START_NS 500000000ULL
/* A stream is watched for at least this long from its first packet on. */
#define C64_WIFI_START_WATCH_NS 350000000ULL
/* A number that is this far ahead of the clock, or behind it, belongs to a
 * stream that has started again. Less can be the delay of a packet. Behind
 * allows for the longest gap whose filled sound arrives at once. */
#define C64_WIFI_START_AHEAD_NS 500000000LL
#define C64_WIFI_START_BEHIND_NS 2500000000LL
/* The 16-bit numbers tell nothing after a pause of this length. */
#define C64_WIFI_START_PAUSE_NS 60000000000LL

struct c64_wifi_start {
    bool set;
    bool watching;
    uint16_t first;       // number of the first packet or picture
    uint64_t first_ns;    // its arrival
    uint64_t interval_ns; // that base_ns was measured with
    uint64_t until_ns;
    int64_t base_ns; // when `first` would have arrived without a delay
    // After the watch: the newest packet, and the newest one of an earlier
    // arrival. Sound that fills a gap arrives together with the sound behind it.
    bool placed;
    uint16_t newest, before;
    uint64_t newest_ns, before_ns;
};

/* Takes the arrival of a packet or picture. Returns false while the stream is
 * watched, and then its index on the timeline that starts at origin_ns.
 * ahead: how many of the first ones the device sends ahead of the stream. */
static inline bool c64_wifi_start_index(struct c64_wifi_start *start, uint16_t number, unsigned ahead,
                                        uint64_t arrival_ns, uint64_t interval_ns, uint64_t origin_ns, uint64_t *index)
{
    if (interval_ns == 0) {
        return false;
    }
    if (!start->set) {
        *start = (struct c64_wifi_start){.set = true, .first = number, .first_ns = arrival_ns};
    }
    int32_t steps = (int16_t)(uint16_t)(number - start->first);
    if (steps < 0) {
        // Out of order, or a stream that has started again.
        *start = (struct c64_wifi_start){.set = true, .first = number, .first_ns = arrival_ns};
        steps = 0;
    }
    if (steps < (int32_t)ahead) {
        return false;
    }
    const int64_t base = (int64_t)arrival_ns - steps * (int64_t)interval_ns;
    if (!start->watching || start->interval_ns != interval_ns) {
        if (start->watching) {
            start->first_ns = arrival_ns; // another format: what was measured does not fit
        }
        start->watching = true;
        start->interval_ns = interval_ns;
        start->base_ns = base;
        start->until_ns = start->first_ns + C64_WIFI_START_WATCH_NS;
        if (start->until_ns < origin_ns + C64_WIFI_START_NS) {
            start->until_ns = origin_ns + C64_WIFI_START_NS;
        }
    } else if (base < start->base_ns) {
        start->base_ns = base;
    }
    if (arrival_ns < start->until_ns) {
        return false;
    }
    const int64_t place = start->base_ns + steps * (int64_t)interval_ns - (int64_t)origin_ns;
    *index = place > 0 ? ((uint64_t)place + interval_ns / 2) / interval_ns : 0;
    start->placed = true;
    start->newest = start->before = number;
    start->newest_ns = start->before_ns = arrival_ns;
    return true;
}

/* Takes a packet or picture after the watch. Returns true when its number does
 * not fit the time since the one before: the stream has started again, and
 * c64_wifi_start_index() watches it. */
static inline bool c64_wifi_start_again(struct c64_wifi_start *start, uint16_t number, uint64_t arrival_ns,
                                        uint64_t interval_ns)
{
    if (arrival_ns != start->newest_ns) {
        start->before = start->newest;
        start->before_ns = start->newest_ns;
    }
    start->newest = number;
    start->newest_ns = arrival_ns;
    const int64_t steps = (int16_t)(uint16_t)(number - start->before);
    // Negative when a packet was stamped before the one in front of it.
    const int64_t elapsed = (int64_t)(arrival_ns - start->before_ns);
    const int64_t behind = elapsed - steps * (int64_t)interval_ns;
    if (behind < C64_WIFI_START_BEHIND_NS && behind > -C64_WIFI_START_AHEAD_NS && elapsed < C64_WIFI_START_PAUSE_NS) {
        return false;
    }
    start->set = start->placed = false;
    return true;
}

/* c64_audio_timeline_advance() for sound over Wi-Fi, which is dropped while it
 * is watched. A new watch leaves a gap to conceal, so a recording keeps its
 * length. Picture and sound are placed by the same clock: when one starts
 * again, `other` is watched again too. */
static inline enum c64_audio_seq_action
c64_wifi_sound_advance(struct c64_audio_timeline *timeline, struct c64_wifi_start *start, struct c64_wifi_start *other,
                       uint16_t number, uint64_t arrival_ns, uint64_t interval_ns, uint64_t origin_ns,
                       uint64_t now_slot, uint64_t *index, uint32_t *gap)
{
    if (start->placed) {
        if (!c64_wifi_start_again(start, number, arrival_ns, interval_ns)) {
            return c64_audio_timeline_advance(timeline, number, now_slot, index, gap);
        }
        other->set = other->placed = false;
    }
    if (!c64_wifi_start_index(start, number, 2, arrival_ns, interval_ns, origin_ns, index)) {
        return C64_AUDIO_SEQ_DROP;
    }
    *gap = 0;
    enum c64_audio_seq_action action = C64_AUDIO_SEQ_PLAY;
    if (timeline->seq_set) {
        const uint64_t next = timeline->packet_index + 1;
        *index = *index > next ? *index : next;
        if (*index - next > C64_AUDIO_WAV_FILL_MAX_PACKETS) {
            action = C64_AUDIO_SEQ_RESYNC;
        } else if (*index > next) {
            action = C64_AUDIO_SEQ_CONCEAL;
            *gap = (uint32_t)(*index - next);
        }
    }
    timeline->seq_set = true;
    timeline->last_seq = number;
    timeline->packet_index = *index;
    return action;
}

#endif // C64_WIFI_START_H
