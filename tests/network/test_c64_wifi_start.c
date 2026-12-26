/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

/* Where the picture and the sound of a Wi-Fi stream start on their timeline. */

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "c64-wifi-start.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define MS 1000000ULL
#define ORIGIN (5000 * MS)
#define FRAME 16715142ULL
#define SOUND 4005006ULL

// The first number that is played, with its index and the time it arrived.
struct placed {
    unsigned step;
    uint64_t index;
    uint64_t arrival;
};

// Sends numbers from `first` on. The first `ahead` ones arrive at once, the
// others from `running` on in steps of `interval`, each up to `jitter` late.
static struct placed play(struct c64_wifi_start *start, uint16_t first, unsigned ahead, uint64_t running,
                          uint64_t interval, uint64_t jitter, unsigned seed)
{
    srand(seed);
    for (unsigned step = 0; step < 2000; step++) {
        uint64_t arrival = ORIGIN + 10 * MS;
        if (step >= ahead) {
            arrival = running + step * interval;
            arrival += step % 5 == 3 ? 0 : (uint64_t)rand() % (jitter + 1);
        }
        struct placed result = {.step = step, .arrival = arrival};
        if (c64_wifi_start_index(start, (uint16_t)(first + step), ahead, arrival, interval, ORIGIN, &result.index)) {
            return result;
        }
    }
    abort();
}

static int64_t time_of(const struct placed *placed, unsigned step, uint64_t interval)
{
    return (int64_t)((placed->index + step - placed->step) * interval);
}

static void picture_and_sound_meet_whatever_the_first_packets_do(void)
{
    for (unsigned seed = 0; seed < 50; seed++) {
        struct c64_wifi_start picture = {0};
        struct c64_wifi_start sound = {0};
        // The picture runs 95 ms after its first packet and the sound 200 ms.
        const uint64_t picture_runs = ORIGIN + 105 * MS;
        const uint64_t sound_runs = ORIGIN + 210 * MS;
        const struct placed p = play(&picture, 40000, 1, picture_runs, FRAME, 60 * MS, seed);
        const struct placed s = play(&sound, 65500, 2, sound_runs, SOUND, 60 * MS, seed + 1000);
        // Number 100 of each stream belongs where it arrives without a delay.
        const int64_t picture_error = time_of(&p, 100, FRAME) - (int64_t)(picture_runs + 100 * FRAME - ORIGIN);
        const int64_t sound_error = time_of(&s, 100, SOUND) - (int64_t)(sound_runs + 100 * SOUND - ORIGIN);
        assert(llabs(picture_error) <= (int64_t)FRAME / 2 + 1);
        assert(llabs(sound_error) <= (int64_t)SOUND / 2 + 1);
        // Both begin half a second after the origin, up to the delay of a packet.
        assert(p.arrival >= ORIGIN + C64_WIFI_START_NS && p.arrival < ORIGIN + C64_WIFI_START_NS + 80 * MS);
        assert(s.arrival >= ORIGIN + C64_WIFI_START_NS && s.arrival < ORIGIN + C64_WIFI_START_NS + 80 * MS);
    }
}

static void a_stream_that_comes_late_is_watched_too(void)
{
    struct c64_wifi_start start = {0};
    const uint64_t runs = ORIGIN + 3000 * MS;
    const struct placed p = play(&start, 7, 0, runs, FRAME, 40 * MS, 1);
    assert(p.arrival >= runs + C64_WIFI_START_WATCH_NS);
    assert(llabs(time_of(&p, 0, FRAME) - (int64_t)(runs - ORIGIN)) <= (int64_t)FRAME / 2 + 1);
}

static void a_restart_and_another_format_are_watched_again(void)
{
    struct c64_wifi_start start = {0};
    uint64_t index = 0;
    uint64_t now = ORIGIN;
    for (int i = 0; i < 10; i++, now += FRAME) {
        assert(!c64_wifi_start_index(&start, (uint16_t)(500 + i), 1, now, FRAME, ORIGIN, &index));
    }
    now += 700 * MS; // beyond the end of the watch, with numbers that start again
    assert(!c64_wifi_start_index(&start, 3, 1, now, FRAME, ORIGIN, &index));
    assert(!c64_wifi_start_index(&start, 4, 1, now + FRAME, FRAME, ORIGIN, &index));
    now += 700 * MS; // the C64 runs in PAL: what was measured does not fit
    assert(!c64_wifi_start_index(&start, 5, 1, now, 19950000, ORIGIN, &index));
    assert(!c64_wifi_start_index(&start, 6, 1, now, 0, ORIGIN, &index)); // no format yet
    now += C64_WIFI_START_WATCH_NS;
    assert(c64_wifi_start_index(&start, 17, 1, now, 19950000, ORIGIN, &index));
}

static void nothing_starts_before_the_origin(void)
{
    // A buffer delay puts the origin behind the first packets.
    struct c64_wifi_start start = {.set = true, .watching = true, .first = 1, .interval_ns = FRAME, .base_ns = 5};
    uint64_t index = 9;
    assert(c64_wifi_start_index(&start, 2, 0, ORIGIN, FRAME, ORIGIN, &index) && index == 0);
}

#define RUN_TEST(name)                          \
    do {                                        \
        printf("Running test: %s ... ", #name); \
        name();                                 \
        printf("OK\n");                         \
    } while (0)

int main(void)
{
    RUN_TEST(picture_and_sound_meet_whatever_the_first_packets_do);
    RUN_TEST(a_stream_that_comes_late_is_watched_too);
    RUN_TEST(a_restart_and_another_format_are_watched_again);
    RUN_TEST(nothing_starts_before_the_origin);
    printf("All Wi-Fi start tests passed\n");
    return 0;
}
