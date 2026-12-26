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
 * number of a packet alone gives its place.
 */

#include <stdbool.h>
#include <stdint.h>

/* Picture and sound both start this long after the shared origin, so files
 * that are recorded from them start together. */
#define C64_WIFI_START_NS 500000000ULL
/* A stream is watched for at least this long. */
#define C64_WIFI_START_WATCH_NS 250000000ULL

struct c64_wifi_start {
    bool set;
    bool watching;
    uint16_t first;       // number of the first packet or picture
    uint64_t interval_ns; // that base_ns was measured with
    uint64_t until_ns;
    int64_t base_ns; // when `first` would have arrived without a delay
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
        *start = (struct c64_wifi_start){.set = true, .first = number};
    }
    int32_t steps = (int16_t)(uint16_t)(number - start->first);
    if (steps < 0) {
        // Out of order, or a stream that has started again.
        *start = (struct c64_wifi_start){.set = true, .first = number};
        steps = 0;
    }
    if (steps < (int32_t)ahead) {
        return false;
    }
    const int64_t base = (int64_t)arrival_ns - steps * (int64_t)interval_ns;
    if (!start->watching || start->interval_ns != interval_ns) {
        start->watching = true;
        start->interval_ns = interval_ns;
        start->base_ns = base;
        start->until_ns = arrival_ns + C64_WIFI_START_WATCH_NS;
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
    return true;
}

#endif // C64_WIFI_START_H
