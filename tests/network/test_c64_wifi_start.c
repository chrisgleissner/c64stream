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
#include "c64-wifi-audio.h"
#include "wifi_stream_encoder.h"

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

static void a_picture_every_few_seconds_does_not_wait_long(void)
{
    struct c64_wifi_start start = {0};
    uint64_t index = 0;
    const uint64_t step = 255 * FRAME;
    assert(!c64_wifi_start_index(&start, 10, 1, ORIGIN, FRAME, ORIGIN, &index));
    assert(c64_wifi_start_index(&start, 265, 1, ORIGIN + 100 * MS + step, FRAME, ORIGIN, &index));
    assert(index == 255 + 6);
}

// --- Sound that starts again while the timeline goes on. ---

static struct c64_audio_timeline g_timeline;
static struct c64_wifi_start g_sound;
static struct c64_wifi_start g_picture;
static uint64_t g_now;
static uint64_t g_true_time; // when the packet would arrive without a delay
static uint64_t g_last_index;
static uint64_t g_played;
static uint64_t g_concealed;
static int64_t g_error;

static void take_sound(void *opaque, const uint8_t *packet, size_t size)
{
    (void)opaque;
    assert(size == 770);
    uint64_t index = 0;
    uint32_t gap = 0;
    const uint16_t number = (uint16_t)(packet[0] | (packet[1] << 8));
    const enum c64_audio_seq_action action = c64_wifi_sound_advance(
        &g_timeline, &g_sound, &g_picture, number, g_now, SOUND, ORIGIN, (g_now - ORIGIN) / SOUND, &index, &gap);
    if (action != C64_AUDIO_SEQ_DROP) {
        assert(g_played == 0 || index == g_last_index + 1 + gap || action == C64_AUDIO_SEQ_RESYNC);
        assert(g_played == 0 || index > g_last_index);
        g_last_index = index;
        g_played++;
        g_concealed += gap;
        g_error = (int64_t)(ORIGIN + index * SOUND) - (int64_t)g_true_time;
    }
    g_true_time += SOUND;
}

// Sends `count` blocks from `number` on, as the device does after a start: the
// first one `early` before the steady stream that begins at `runs`.
static void send_sound(struct c64_wifi_audio *audio, uint16_t number, unsigned count, uint64_t runs, uint64_t early)
{
    static const int16_t silence[2 * 384];
    for (unsigned i = 0; i < count; i++) {
        uint8_t packet[C64_WIFI_AUDIO_MAX_PACKET_SIZE];
        unsigned sent = 0;
        const size_t size = wifi_enc_sound(silence, 0, (uint16_t)(number + i), true, false, 0, packet, &sent);
        g_true_time = runs + i * 2 * SOUND;
        g_now = i == 0 ? runs - early : g_true_time;
        assert(c64_wifi_audio_feed(audio, packet, size) != C64_WIFI_AUDIO_MALFORMED);
    }
}

static void begin_sound(struct c64_wifi_audio *audio, uint16_t number, unsigned count)
{
    memset(&g_timeline, 0, sizeof(g_timeline));
    g_sound = g_picture = (struct c64_wifi_start){0};
    g_picture.set = g_picture.placed = true;
    g_played = g_concealed = 0;
    c64_wifi_audio_init(audio, take_sound, NULL);
    send_sound(audio, number, count, ORIGIN + 100 * MS, 100 * MS);
    assert(g_played > 0 && llabs(g_error) <= (int64_t)SOUND);
    assert(g_picture.placed); // the picture was placed by itself
}

static void sound_that_starts_again_is_placed_again(void)
{
    static struct c64_wifi_audio audio;
    // The number that the stream had reached before it starts again with 0.
    static const uint16_t reached[] = {300, 20, 40000, 65336, 0, 10, 65500, 65300};
    for (size_t i = 0; i < sizeof(reached) / sizeof(reached[0]); i++) {
        begin_sound(&audio, (uint16_t)(reached[i] - 299), 300);
        if (i > 1) { // a number that shows it needs no opening packet
            c64_wifi_audio_opened(&audio);
        }
        const uint64_t runs = g_true_time + 1500 * MS;
        const uint64_t before = g_last_index;
        send_sound(&audio, 0, 300, runs, 100 * MS);
        assert(llabs(g_error) <= (int64_t)SOUND);
        assert(!g_picture.set && !g_picture.placed); // the picture is placed by the same clock
        // Nothing is left out of a recording.
        assert(g_concealed >= 370 && g_concealed + g_played > g_last_index - before);
    }
}

static void a_gap_is_no_new_start(void)
{
    static struct c64_wifi_audio audio;
    static const unsigned lost[] = {1, 10, 60, 120, 240};
    for (size_t i = 0; i < sizeof(lost) / sizeof(lost[0]); i++) {
        begin_sound(&audio, 65400, 300);
        const uint64_t runs = g_true_time + lost[i] * 2 * SOUND;
        const uint64_t played = g_played;
        send_sound(&audio, (uint16_t)(65400 + 300 + lost[i]), 10, runs, 0);
        assert(g_picture.placed);
        assert(g_played >= played + 20);
        assert(llabs(g_error) <= (int64_t)SOUND);
    }
    // Packets that were held up for 0.4 s and arrive at once.
    begin_sound(&audio, 1, 300);
    const uint64_t played = g_played;
    const uint64_t runs = g_true_time;
    for (unsigned i = 0; i < 50; i++) {
        const uint64_t due = runs + i * 2 * SOUND;
        send_sound(&audio, (uint16_t)(301 + i), 1, due, due - (runs + 400 * MS + i * 10000));
    }
    assert(g_picture.placed && g_played == played + 100 && g_concealed == 0);
}

static void a_new_start_is_told_from_a_pause(void)
{
    struct c64_wifi_start start = {.placed = true, .newest = 100, .before = 100, .newest_ns = 1, .before_ns = 1};
    const struct c64_wifi_start placed = start;
    // The pictures of an outage are missing, and their numbers too.
    assert(!c64_wifi_start_again(&start, (uint16_t)(100 + 600), 1 + 600 * FRAME, FRAME));
    // Two packets whose times are the wrong way round.
    start = placed;
    start.before_ns = start.newest_ns = 1 + MS;
    assert(!c64_wifi_start_again(&start, 101, 1, FRAME));
    // The device was restarted: its numbers begin anew.
    start = placed;
    assert(c64_wifi_start_again(&start, 3, 1 + 600 * FRAME, FRAME) && !start.placed);
    start = placed;
    assert(c64_wifi_start_again(&start, 200, 1 + 600 * FRAME, FRAME));
    start = placed;
    assert(c64_wifi_start_again(&start, 5000, 1 + 600 * FRAME, FRAME));
    start = placed;
    assert(c64_wifi_start_again(&start, 101, 1 + C64_WIFI_START_PAUSE_NS, FRAME));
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
    RUN_TEST(a_picture_every_few_seconds_does_not_wait_long);
    RUN_TEST(sound_that_starts_again_is_placed_again);
    RUN_TEST(a_gap_is_no_new_start);
    RUN_TEST(a_new_start_is_told_from_a_pause);
    printf("All Wi-Fi start tests passed\n");
    return 0;
}
