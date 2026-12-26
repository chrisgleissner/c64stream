/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "c64-audio-timeline.h"
#include "c64-wifi-audio.h"
#include "wifi_stream_encoder.h"
#include "wifi_stream_vectors.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RUN_TEST(name)                          \
    do {                                        \
        printf("Running test: %s ... ", #name); \
        name();                                 \
        printf("OK\n");                         \
    } while (0)

#define PI 3.14159265358979323846
#define MAX_PAIRS 400000

static struct c64_wifi_audio g_audio;

// What the sink got: the pairs in order, a gap in the packet numbers as silence.
static int16_t g_out[2 * MAX_PAIRS];
static size_t g_pairs;
static uint16_t g_next_number;
static bool g_number_set;
static unsigned g_packets;
static unsigned g_skipped;

static void collect(void *opaque, const uint8_t *packet, size_t size)
{
    assert(opaque == &g_out);
    assert(size == 770);
    const uint16_t number = (uint16_t)(packet[0] | packet[1] << 8);
    if (g_number_set) {
        const uint16_t step = (uint16_t)(number - g_next_number);
        assert(step < 1000);
        g_skipped += step;
        memset(g_out + 2 * g_pairs, 0, (size_t)step * 768);
        g_pairs += (size_t)step * 192;
    }
    g_number_set = true;
    g_next_number = (uint16_t)(number + 1);
    assert(g_pairs + 192 <= MAX_PAIRS);
    for (int i = 0; i < 384; i++) {
        g_out[2 * g_pairs + (size_t)i] = (int16_t)(packet[2 + 2 * i] | packet[3 + 2 * i] << 8);
    }
    g_pairs += 192;
    g_packets++;
}

static void start(void)
{
    c64_wifi_audio_init(&g_audio, collect, &g_out);
    g_pairs = 0;
    g_number_set = false;
    g_packets = 0;
    g_skipped = 0;
}

// A tone, half as loud on the right. `at` counts pairs at 48 kHz.
static int16_t tone(double at, int side)
{
    const double v = 8000.0 * sin(2 * PI * at / 109.4);
    return (int16_t)lrint(side ? v / 2 : v);
}
#define TONE_STEP (8000.0 * 2 * PI / 109.4)

typedef enum { STEREO, MONO } channels_t;

// Feeds block `block` of the tone.
static enum c64_wifi_audio_result feed_tone(unsigned block, channels_t channels, bool half_rate)
{
    const unsigned size = half_rate ? 192 : 384;
    int16_t pairs[768];
    for (unsigned i = 0; i < size; i++) {
        const double at = half_rate ? 2.0 * (block * size + i) : block * size + i;
        pairs[2 * i] = tone(at, 0);
        pairs[2 * i + 1] = tone(at, channels == MONO ? 0 : 1);
    }
    uint8_t packet[1500];
    unsigned next = 0;
    const size_t bytes = wifi_enc_sound(pairs, 0, (uint16_t)block, channels == MONO, half_rate, 3, packet, &next);
    assert(next == size);
    return c64_wifi_audio_feed(&g_audio, packet, bytes);
}

static double largest_step(size_t from, size_t to, int side)
{
    double largest = 0;
    for (size_t i = from + 1; i < to; i++) {
        const double step = abs(g_out[2 * i + (size_t)side] - g_out[2 * (i - 1) + (size_t)side]);
        largest = step > largest ? step : largest;
    }
    return largest;
}

static double loudest(size_t from, size_t to)
{
    int peak = 0;
    for (size_t i = 2 * from; i < 2 * to; i++) {
        peak = abs(g_out[i]) > peak ? abs(g_out[i]) : peak;
    }
    return peak;
}

static void shared_vectors_decode_exactly(void)
{
    FILE *file = fopen(C64_WIFI_VECTORS, "r");
    assert(file);
    char line[4096], name[32], mode[16], hash[65] = "";
    unsigned rate, sounds = 0;
    uint8_t pcm[4 * 768];
    size_t bytes = 0;
    bool open = false;
    for (;;) {
        const bool more = fgets(line, sizeof(line), file) != NULL;
        char next_hash[65];
        const bool header = more && sscanf(line, "sound %31s %15s %u %64s", name, mode, &rate, next_hash) == 4;
        if (open && (header || !more)) {
            char got[65];
            sha256_hex(pcm, bytes, got);
            assert(strcmp(got, hash) == 0);
            sounds++;
        }
        if (!more) {
            break;
        }
        if (header) {
            strcpy(hash, next_hash);
            bytes = 0;
            open = true;
            continue;
        }
        if (!open || line[0] == '\n') {
            continue;
        }
        uint8_t packet[1500];
        const size_t size = vector_hex(line, packet, sizeof(packet));
        static struct c64_wifi_audio_block block;
        assert(c64_wifi_audio_decode(packet, size, &block));
        for (unsigned i = 0; i < 2 * block.pairs; i++) {
            pcm[bytes++] = (uint8_t)block.samples[i];
            pcm[bytes++] = (uint8_t)((uint16_t)block.samples[i] >> 8);
        }
        // A packet that is shorter or longer than its sound is refused.
        assert(!c64_wifi_audio_decode(packet, size - 1, &block));
        if (strcmp(name, "reserved") == 0) {
            // It would have the 770 bytes of an Ethernet packet, so it has one more byte of 0.
            assert(size == 771 && packet[770] == 0);
            packet[770] = 1;
            assert(!c64_wifi_audio_decode(packet, size, &block));
            packet[770] = 0;
        }
        if (size < 1440) {
            packet[size] = 0;
            assert(!c64_wifi_audio_decode(packet, size + 1, &block));
        }
    }
    fclose(file);
    assert(sounds == 7);
}

static void sound_without_loss_is_unchanged(void)
{
    start();
    for (unsigned b = 0; b < 40; b++) {
        assert(feed_tone(b, STEREO, false) == C64_WIFI_AUDIO_OK);
        assert(!g_audio.mono);
    }
    assert(g_pairs == 40 * 384 && g_packets == 80);
    for (size_t i = 0; i < g_pairs; i++) {
        assert(g_out[2 * i] == tone((double)i, 0) && g_out[2 * i + 1] == tone((double)i, 1));
    }
    assert(g_audio.blocks_lost == 0 && g_audio.filled_packets == 0);
}

// The gaps the format document's method is tested with: 8, 16, 24, 40 and 136 ms, and one of almost 2 s.
static const unsigned kGaps[] = {1, 2, 3, 5, 17, 249};

static void gaps_are_filled_without_a_click(bool half_rate, channels_t channels)
{
    for (size_t g = 0; g < sizeof(kGaps) / sizeof(kGaps[0]); g++) {
        const unsigned lost = kGaps[g];
        start();
        for (unsigned b = 0; b < 20; b++) {
            feed_tone(b, channels, half_rate);
        }
        assert(g_pairs == 20 * 384);
        for (unsigned b = 20 + lost; b < 30 + lost; b++) {
            assert(feed_tone(b, channels, half_rate) == C64_WIFI_AUDIO_OK);
        }
        // The gap keeps its length to the pair.
        assert(g_pairs == (size_t)(30 + lost) * 384);
        assert(g_audio.blocks_lost == lost);
        assert(g_audio.filled_packets + g_skipped == 2 * lost);

        // The filter of a 24 kHz stream moves the sound by up to 9 pairs.
        const size_t from = 20 * 384, to = (20 + lost) * 384, delay = half_rate ? 9 : 0;
        for (int side = 0; side < 2; side++) {
            const double step = largest_step(from - 100, to + 384, side);
            assert(step < 1.5 * TONE_STEP);
            // Both sides go on, the right one at its own level.
            for (size_t i = from; i < from + 200; i++) {
                const int left = g_out[2 * i], right = g_out[2 * i + 1];
                assert(abs(channels == MONO ? right - left : right - left / 2) <= 2);
            }
        }
        assert(loudest(from, from + 200) > 6000); // goes on, not silent
        if (lost >= 5) {
            assert(loudest(from + 1920 + delay, to) == 0); // silent after 40 ms
        }
        // More than 2 ms after the gap the sound is the one that was sent.
        if (!half_rate) {
            for (size_t i = to + 96; i < g_pairs; i++) {
                assert(g_out[2 * i] == tone((double)i, 0));
            }
        }
    }
}

static void gaps_in_stereo(void)
{
    gaps_are_filled_without_a_click(false, STEREO);
}

static void gaps_in_mono(void)
{
    gaps_are_filled_without_a_click(false, MONO);
}

static void gaps_at_24_khz(void)
{
    gaps_are_filled_without_a_click(true, STEREO);
}

// The filled sound of a steady tone keeps its period: the largest correlation wins.
static void filled_sound_keeps_the_pitch(void)
{
    start();
    for (unsigned b = 0; b < 20; b++) {
        feed_tone(b, STEREO, false);
    }
    feed_tone(21, STEREO, false);
    const size_t from = 20 * 384;
    double error = 0, energy = 0;
    for (size_t i = from; i < from + 384; i++) {
        const double expected = tone((double)i, 0) * (1.0 - (double)(i - from) / 1920);
        error += (g_out[2 * i] - expected) * (g_out[2 * i] - expected);
        energy += expected * expected;
    }
    assert(error < 0.01 * energy);
}

static void gap_at_the_start_has_no_click(void)
{
    // One block of sound is too short to find a period in: silence, reached and left smoothly.
    start();
    feed_tone(0, STEREO, false);
    feed_tone(3, STEREO, false);
    assert(g_pairs == 4 * 384);
    assert(largest_step(384 - 100, g_pairs, 0) < 1.5 * TONE_STEP);
    assert(loudest(384 + 48, 3 * 384) == 0);
    assert(g_out[2 * (3 * 384 + 200)] == tone(3 * 384 + 200, 0));

    // Packets lost before the first one that arrives: nothing is known to be missing.
    start();
    feed_tone(7, STEREO, false);
    assert(g_pairs == 384 && g_audio.blocks_lost == 0);
}

// A tone with a level of its own for each block and side.
static void feed_level(unsigned block, int left, int right)
{
    uint8_t packet[1500];
    int16_t pairs[768];
    unsigned next;
    for (unsigned i = 0; i < 384; i++) {
        const double wave = sin((double)(block * 384 + i) * 0.0785);
        pairs[2 * i] = (int16_t)lrint(left * wave);
        pairs[2 * i + 1] = (int16_t)lrint(right * wave);
    }
    const size_t size = wifi_enc_sound(pairs, 0, (uint16_t)block, false, false, 0, packet, &next);
    assert(next == 384 && c64_wifi_audio_feed(&g_audio, packet, size) == C64_WIFI_AUDIO_OK);
}

static void filled_sound_is_not_louder_than_the_last_20_ms(void)
{
    for (int side = 0; side < 2; side++) {
        start();
        for (unsigned b = 0; b < 10; b++) {
            feed_level(b, side == 0 ? 20000 : 300, side == 1 ? 20000 : 300);
        }
        for (unsigned b = 10; b < 13; b++) { // 24 ms
            feed_level(b, 300, 300);
        }
        const size_t from = g_pairs;
        feed_level(16, 300, 300);
        for (size_t i = from; i < g_pairs; i++) {
            assert(abs(g_out[2 * i]) <= 300 && abs(g_out[2 * i + 1]) <= 300);
        }
    }
}

static void sound_that_was_not_played_fills_no_gap(void)
{
    start();
    for (unsigned b = 0; b < 10; b++) {
        feed_level(b, 20000, 20000);
    }
    c64_wifi_audio_forget(&g_audio);
    const size_t from = g_pairs;
    feed_level(14, 300, 300);
    for (size_t i = from; i < g_pairs; i++) {
        assert(abs(g_out[2 * i]) <= 300);
    }
    assert(g_pairs == from + 5 * 384);
}

// Behind 100 ms of a gap only the packet numbers go on. What was before the gap is
// not the last sound any more.
static void sound_before_a_skipped_gap_fills_no_later_one(void)
{
    start();
    for (unsigned b = 0; b < 10; b++) {
        feed_level(b, 20000, 20000);
    }
    feed_level(40, 300, 300);
    assert(g_skipped > 0);
    const size_t from = g_pairs;
    feed_level(42, 300, 300);
    assert(g_pairs == from + 2 * 384);
    for (size_t i = from; i < g_pairs; i++) {
        assert(abs(g_out[2 * i]) <= 300);
    }
}

static void only_stereo_at_48_khz_is_divided(void)
{
    uint8_t packet[1500];
    int16_t pairs[768] = {0};
    struct c64_wifi_audio_block block;
    unsigned next;
    for (int format = 0; format < 4; format++) {
        const bool mono = format & 1, half_rate = format & 2;
        const unsigned whole = half_rate ? 192 : 384;
        // From pair 100 to the end of the block, and from the start to its middle.
        size_t size = wifi_enc_sound(pairs, 100, 0, mono, half_rate, 0, packet, &next);
        assert(next == whole && packet[3] == 50);
        assert(c64_wifi_audio_decode(packet, size, &block) == (format == 0));
        packet[3] = 40; // it does not reach the end now, or goes beyond it
        assert(!c64_wifi_audio_decode(packet, size, &block));
        packet[3] = 60;
        assert(!c64_wifi_audio_decode(packet, size, &block));
    }
}

static int16_t g_noise[768];

static size_t noise_packet(unsigned block, unsigned part, uint8_t *packet)
{
    unsigned next = 0;
    size_t bytes = wifi_enc_sound(g_noise, 0, (uint16_t)block, false, false, 0, packet, &next);
    assert(next < 384);
    if (part == 1) {
        const unsigned first = next;
        bytes = wifi_enc_sound(g_noise, first, (uint16_t)block, false, false, 0, packet, &next);
        assert(next == 384);
    }
    return bytes;
}

static void divided_block_with_one_half_lost(void)
{
    srand(4);
    for (int i = 0; i < 768; i++) {
        g_noise[i] = (int16_t)(rand() % 65535 - 32767);
    }
    uint8_t packet[1500];
    // Both halves.
    start();
    feed_tone(0, STEREO, false);
    size_t bytes = noise_packet(1, 0, packet);
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_OK);
    const unsigned split = g_audio.filled;
    bytes = noise_packet(1, 1, packet);
    assert(packet[3] == split / 2);
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_OK);
    assert(g_pairs == 2 * 384 && memcmp(g_out + 768, g_noise, sizeof(g_noise)) == 0);
    // Copies of either half add nothing.
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_DROPPED);
    bytes = noise_packet(1, 0, packet);
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_DROPPED);
    assert(g_pairs == 2 * 384 && g_audio.blocks_lost == 0 && g_audio.dropped == 2);

    // The first half is lost: `split` pairs are filled, the second half is in place.
    start();
    feed_tone(0, STEREO, false);
    bytes = noise_packet(1, 1, packet);
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_OK);
    assert(g_pairs == 2 * 384 && g_audio.blocks_lost == 1);
    assert(g_audio.filled == 384);
    // The second half is shorter than the 2 ms of the blend, which ends with its last pair.
    assert(384 - split < 96);
    assert(memcmp(g_out + 2 * 767, g_noise + 2 * 383, 2 * sizeof(int16_t)) == 0);
    // It arrives late after all.
    bytes = noise_packet(1, 0, packet);
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_DROPPED);

    // The second half is lost, and a whole block after it.
    start();
    feed_tone(0, STEREO, false);
    bytes = noise_packet(1, 0, packet);
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_OK);
    assert(memcmp(g_out + 768, g_noise, 2 * (g_pairs - 384) * sizeof(int16_t)) == 0);
    feed_tone(3, STEREO, false);
    assert(g_pairs == 4 * 384 && g_audio.blocks_lost == 2);
    assert(g_out[2 * (3 * 384 + 100)] == tone(3 * 384 + 100, 0));
}

static void mono_and_stereo_change_within_the_stream(void)
{
    start();
    for (unsigned b = 0; b < 12; b++) {
        feed_tone(b, b & 1 ? MONO : STEREO, false);
        assert(g_audio.mono == ((b & 1) != 0));
    }
    for (size_t i = 0; i < g_pairs; i++) {
        assert(g_out[2 * i] == tone((double)i, 0));
        assert(g_out[2 * i + 1] == tone((double)i, (i / 384) & 1 ? 0 : 1));
    }
    // The same with a gap at the change. The sides of the gap follow the sound before it.
    feed_tone(14, STEREO, false); // 11 was mono, 12 and 13 are lost
    assert(g_pairs == 15 * 384);
    assert(loudest(12 * 384, 12 * 384 + 200) > 6000);
    assert(largest_step(12 * 384 - 1, 15 * 384, 0) < 1.5 * TONE_STEP);
    assert(g_out[2 * (14 * 384 + 200) + 1] == tone(14 * 384 + 200, 1));
}

static void half_rate_sound_keeps_level_and_length(void)
{
    start();
    for (unsigned b = 0; b < 40; b++) {
        feed_tone(b, STEREO, true);
    }
    assert(g_pairs == 40 * 384);
    // Every second pair is an input pair, the others lie between them. The filter delays by 9 pairs at 48 kHz.
    for (size_t i = 200; i < g_pairs; i++) {
        assert(abs(g_out[2 * i] - tone((double)i - 9, 0)) <= 60);
        assert(abs(g_out[2 * i + 1] - tone((double)i - 9, 1)) <= 40);
    }
    // Full scale does not wrap around.
    start();
    int16_t loud[384];
    for (int i = 0; i < 384; i++) {
        loud[i] = i & 2 ? 32767 : -32768;
        if (i > 200) {
            loud[i] = 32767;
        }
    }
    uint8_t packet[1500];
    unsigned next;
    const size_t bytes = wifi_enc_sound(loud, 0, 0, false, true, 0, packet, &next);
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_OK);
    for (size_t i = 2 * 230; i < 2 * 384; i++) {
        assert(g_out[i] > 32000);
    }
}

static void change_of_the_rate(void)
{
    start();
    for (unsigned b = 0; b < 20; b++) {
        feed_tone(b, STEREO, false);
    }
    feed_tone(20, STEREO, true);
    feed_tone(22, STEREO, true);
    feed_tone(23, STEREO, false);
    assert(g_pairs == 24 * 384);
}

static void late_repeated_and_restarted_blocks(void)
{
    start();
    for (unsigned b = 100; b < 120; b++) {
        feed_tone(b, STEREO, false);
    }
    const size_t pairs = g_pairs;
    assert(feed_tone(119, STEREO, false) == C64_WIFI_AUDIO_DROPPED); // repeated
    assert(feed_tone(118, STEREO, false) == C64_WIFI_AUDIO_DROPPED); // late
    assert(feed_tone(103, STEREO, false) == C64_WIFI_AUDIO_DROPPED); // 16 behind
    assert(g_pairs == pairs && g_audio.dropped == 3 && g_audio.restarts == 0);

    // 17 behind is a stream that has started again; so are 251 ahead and block 0.
    static const unsigned restart[] = {102, 119 + 251, 0};
    for (int i = 0; i < 3; i++) {
        start();
        for (unsigned b = 100; b < 120; b++) {
            feed_tone(b, STEREO, false);
        }
        const uint16_t number = g_audio.out_number;
        g_number_set = false; // the packet number jumps back
        assert(feed_tone(restart[i], STEREO, false) == C64_WIFI_AUDIO_OK);
        assert(g_audio.restarts == 1 && g_audio.blocks_lost == 0);
        assert(g_pairs == pairs + 384);
        assert((uint16_t)(number + 2 - g_audio.out_number) == C64_WIFI_AUDIO_RESTART_STEP);
        // No click where the new sound begins.
        assert(largest_step(pairs - 1, pairs + 384, 0) < 3 * TONE_STEP);
        assert(feed_tone(restart[i] + 1, STEREO, false) == C64_WIFI_AUDIO_OK);
        assert(g_audio.restarts == 1);
    }
    // The jump is one that the audio timeline takes as a restart.
    struct c64_audio_timeline timeline = {0};
    uint64_t index;
    uint32_t gap;
    c64_audio_timeline_advance(&timeline, 40, 0, &index, &gap);
    assert(c64_audio_timeline_advance(&timeline, (uint16_t)(41 - C64_WIFI_AUDIO_RESTART_STEP), 500, &index, &gap) ==
           C64_AUDIO_SEQ_RESYNC);
    assert(index == 500 && timeline.packets_lost == 0);
}

static void block_number_wraps(void)
{
    start();
    for (unsigned b = 65530; b < 65536 + 6; b++) {
        if (b != 65536) { // block 0 is lost
            assert(feed_tone(b, STEREO, false) == C64_WIFI_AUDIO_OK);
        }
    }
    assert(g_pairs == 12 * 384 && g_audio.blocks_lost == 1 && g_audio.restarts == 0);
}

static void unknown_format_plays_silence(void)
{
    start();
    for (unsigned b = 0; b < 10; b++) {
        feed_tone(b, STEREO, false);
    }
    uint8_t packet[100] = {10, 0, 0x10, 0xFF, 1, 2, 3};
    assert(c64_wifi_audio_feed(&g_audio, packet, sizeof(packet)) == C64_WIFI_AUDIO_UNKNOWN_FORMAT);
    assert(c64_wifi_audio_feed(&g_audio, packet, sizeof(packet)) == C64_WIFI_AUDIO_DROPPED);
    packet[0] = 11;
    assert(c64_wifi_audio_feed(&g_audio, packet, 4) == C64_WIFI_AUDIO_UNKNOWN_FORMAT);
    feed_tone(12, STEREO, false);
    assert(g_pairs == 13 * 384);
    assert(loudest(10 * 384 + 96, 12 * 384) == 0);
    assert(largest_step(10 * 384 - 1, 13 * 384, 0) < 1.5 * TONE_STEP);
    assert(g_audio.blocks_lost == 0);
}

static void malformed_packets_are_refused(void)
{
    static struct c64_wifi_audio_block block;
    uint8_t packet[1500];
    unsigned next;
    int16_t pairs[768] = {0};
    size_t bytes = wifi_enc_sound(pairs, 0, 5, true, false, 0, packet, &next);
    assert(c64_wifi_audio_decode(packet, bytes, &block));
    start();
    assert(c64_wifi_audio_feed(&g_audio, packet, 4) == C64_WIFI_AUDIO_MALFORMED);
    assert(c64_wifi_audio_feed(&g_audio, packet, 0) == C64_WIFI_AUDIO_MALFORMED);
    assert(c64_wifi_audio_feed(&g_audio, NULL, 10) == C64_WIFI_AUDIO_MALFORMED);
    assert(c64_wifi_audio_feed(NULL, packet, bytes) == C64_WIFI_AUDIO_MALFORMED);
    assert(!c64_wifi_audio_decode(packet, 1441, &block));
    packet[2] = 6; // mono with prediction for the channel that is not sent
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_MALFORMED);
    packet[2] = 4;
    packet[3] = 192; // starts at the end of the block
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_MALFORMED);
    packet[2] = 12;
    packet[3] = 96; // the same at 24 kHz
    assert(c64_wifi_audio_feed(&g_audio, packet, bytes) == C64_WIFI_AUDIO_MALFORMED);
    assert(g_audio.malformed == 5 && g_pairs == 0 && !g_audio.block_set);

    // Values that leave 16 bits: every bit is 1, so each value adds the largest error.
    memset(packet, 0xFF, sizeof(packet));
    packet[2] = 0;
    packet[3] = 0;
    assert(!c64_wifi_audio_decode(packet, 1440, &block));
    packet[2] = 3;
    assert(!c64_wifi_audio_decode(packet, 1440, &block));

    // Random bytes behind a valid header, on the heap at their exact size for ASan.
    srand(2);
    for (int i = 0; i < 20000; i++) {
        const size_t size = 1 + (size_t)rand() % 1440;
        uint8_t *random = malloc(size);
        for (size_t n = 0; n < size; n++) {
            random[n] = (uint8_t)rand();
        }
        if (size > 2) {
            random[2] &= 0x0F;
        }
        (void)c64_wifi_audio_decode(random, size, &block);
        free(random);
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN_TEST(shared_vectors_decode_exactly);
    RUN_TEST(sound_without_loss_is_unchanged);
    RUN_TEST(gaps_in_stereo);
    RUN_TEST(gaps_in_mono);
    RUN_TEST(gaps_at_24_khz);
    RUN_TEST(filled_sound_keeps_the_pitch);
    RUN_TEST(gap_at_the_start_has_no_click);
    RUN_TEST(filled_sound_is_not_louder_than_the_last_20_ms);
    RUN_TEST(sound_that_was_not_played_fills_no_gap);
    RUN_TEST(sound_before_a_skipped_gap_fills_no_later_one);
    RUN_TEST(only_stereo_at_48_khz_is_divided);
    RUN_TEST(divided_block_with_one_half_lost);
    RUN_TEST(mono_and_stereo_change_within_the_stream);
    RUN_TEST(half_rate_sound_keeps_level_and_length);
    RUN_TEST(change_of_the_rate);
    RUN_TEST(late_repeated_and_restarted_blocks);
    RUN_TEST(block_number_wraps);
    RUN_TEST(unknown_format_plays_silence);
    RUN_TEST(malformed_packets_are_refused);
    return 0;
}
