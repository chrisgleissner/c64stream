/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include "c64-wifi-audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FLAG_STRAIGHT_1 0x02
#define FLAG_MONO 0x04
#define FLAG_HALF_RATE 0x08
#define FULL_PACKET_BITS 11392 // a packet with this many bits ends after an even number of pairs

struct bit_reader {
    const uint8_t *data;
    size_t bits; // total
    size_t at;
};

static bool read_bits(struct bit_reader *reader, unsigned count, uint32_t *value)
{
    if (count > reader->bits - reader->at) {
        return false;
    }
    uint32_t result = 0;
    unsigned done = 0;
    while (done < count) {
        const unsigned offset = (unsigned)(reader->at & 7);
        unsigned take = 8 - offset;
        if (take > count - done) {
            take = count - done;
        }
        result |= (((uint32_t)reader->data[reader->at >> 3] >> offset) & ((1U << take) - 1U)) << done;
        done += take;
        reader->at += take;
    }
    *value = result;
    return true;
}

static unsigned bit_length(uint32_t value)
{
    unsigned length = 0;
    while (value) {
        length++;
        value >>= 1;
    }
    return length;
}

static bool format_known(const uint8_t *data)
{
    return (data[2] >> 4) == 0;
}

bool c64_wifi_audio_decode(const uint8_t *data, size_t size, struct c64_wifi_audio_block *block)
{
    if (!data || !block || size <= C64_WIFI_AUDIO_HEADER_SIZE || size > C64_WIFI_AUDIO_MAX_PACKET_SIZE) {
        return false;
    }
    const uint8_t flags = data[2];
    if (!format_known(data) || (flags & (FLAG_MONO | FLAG_STRAIGHT_1)) == (FLAG_MONO | FLAG_STRAIGHT_1)) {
        return false;
    }
    block->mono = (flags & FLAG_MONO) != 0;
    block->half_rate = (flags & FLAG_HALF_RATE) != 0;
    block->size = block->half_rate ? C64_WIFI_AUDIO_BLOCK_PAIRS / 2 : C64_WIFI_AUDIO_BLOCK_PAIRS;
    block->first = 2U * data[3];
    block->pairs = 0;
    // Only stereo at 48 kHz is divided.
    const bool divides = !block->mono && !block->half_rate;
    if (block->first >= block->size || (block->first && !divides)) {
        return false;
    }

    struct bit_reader reader = {.data = data, .bits = size * 8, .at = C64_WIFI_AUDIO_HEADER_SIZE * 8};
    const int channels = block->mono ? 1 : 2;
    int32_t before[2] = {0, 0};
    int32_t difference[2] = {0, 0};
    uint32_t mean[2] = {1024, 1024};
    for (unsigned i = 0; i < block->size - block->first; i++) {
        for (int c = 0; c < channels; c++) {
            const unsigned k = bit_length(mean[c] >> 4);
            uint32_t bit = 1;
            unsigned q = 0;
            while (q < 8) {
                if (!read_bits(&reader, 1, &bit)) {
                    return false;
                }
                if (!bit) {
                    break;
                }
                q++;
            }
            uint32_t u;
            if (!read_bits(&reader, q < 8 ? k : 20, &u)) {
                return false;
            }
            if (q < 8) {
                u |= (uint32_t)q << k;
            }
            int32_t d = (u & 1) ? -(int32_t)(u >> 1) - 1 : (int32_t)(u >> 1);
            if (((flags >> c) & 1) && i >= 2) {
                d += difference[c];
            }
            const int32_t value = before[c] + d;
            // Checked for every value, which keeps all numbers above small.
            const int32_t sample = c == 0 ? value : before[0] + value;
            if (sample < INT16_MIN || sample > INT16_MAX) {
                return false;
            }
            before[c] = value;
            difference[c] = d;
            mean[c] += u - (mean[c] >> 3);
            block->samples[2 * i + (unsigned)c] = (int16_t)sample;
            if (block->mono) {
                block->samples[2 * i + 1] = (int16_t)sample;
            }
        }
        block->pairs++;
        if ((i & 1) && reader.at >= FULL_PACKET_BITS) {
            break;
        }
    }
    if (block->first + block->pairs != block->size && (block->first || !divides)) {
        return false; // the second packet of a block ends with it
    }
    // Up to the last byte, whose unused bits are 0. One more byte of 0 keeps a packet from the size of an Ethernet one.
    if ((reader.at + 7) / 8 == C64_WIFI_AUDIO_WIRED_SIZE) {
        if (size != C64_WIFI_AUDIO_WIRED_SIZE + 1 || data[size - 1] != 0) {
            return false;
        }
        size--;
    }
    return (reader.at + 7) / 8 == size && ((reader.at & 7) == 0 || (data[size - 1] >> (reader.at & 7)) == 0);
}

void c64_wifi_audio_init(struct c64_wifi_audio *audio, c64_wifi_audio_sink_t sink, void *opaque)
{
    memset(audio, 0, sizeof(*audio));
    audio->sink = sink;
    audio->opaque = opaque;
    audio->size = C64_WIFI_AUDIO_BLOCK_PAIRS;
}

void c64_wifi_audio_opened(struct c64_wifi_audio *audio)
{
    audio->opened = audio->block_set;
}

void c64_wifi_audio_forget(struct c64_wifi_audio *audio)
{
    audio->history_pairs = 0;
}

static void put_pair(struct c64_wifi_audio *audio, int16_t left, int16_t right)
{
    uint8_t *p = audio->out + 2 + 4 * audio->out_pairs;
    p[0] = (uint8_t)((uint16_t)left & 0xFF);
    p[1] = (uint8_t)((uint16_t)left >> 8);
    p[2] = (uint8_t)((uint16_t)right & 0xFF);
    p[3] = (uint8_t)((uint16_t)right >> 8);
    if (++audio->out_pairs == C64_WIFI_AUDIO_OUT_PAIRS) {
        audio->out[0] = (uint8_t)audio->out_number;
        audio->out[1] = (uint8_t)(audio->out_number >> 8);
        audio->out_number++;
        audio->out_pairs = 0;
        if (audio->sink) {
            audio->sink(audio->opaque, audio->out, sizeof(audio->out));
        }
    }
}

static int16_t to_sample(int32_t value)
{
    return (int16_t)(value < INT16_MIN ? INT16_MIN : value > INT16_MAX ? INT16_MAX : value);
}

// Hands out one pair at 48 kHz, or two for a pair of a 24 kHz stream. The
// device halves the rate with a half-band filter; the same filter, applied to
// the pairs with a 0 between them, doubles it. Every second pair is then an
// unchanged input pair, which leaves ten factors for the others.
static void output_pair(struct c64_wifi_audio *audio, int16_t left, int16_t right)
{
    if (!audio->half_rate) {
        put_pair(audio, left, right);
        return;
    }
    static const int16_t factor[5] = {7, -20, 44, -95, 320};
    int32_t between[2];
    const int16_t in[2] = {left, right};
    for (int c = 0; c < 2; c++) {
        int16_t *taps = audio->taps[c];
        memmove(taps + 1, taps, 9 * sizeof(*taps));
        taps[0] = in[c];
        int32_t sum = 256;
        for (int i = 0; i < 5; i++) {
            sum += factor[i] * ((int32_t)taps[i] + taps[9 - i]);
        }
        between[c] = sum >> 9;
    }
    put_pair(audio, to_sample(between[0]), to_sample(between[1]));
    put_pair(audio, audio->taps[0][4], audio->taps[1][4]);
}

static void remember(struct c64_wifi_audio *audio, const int16_t *samples, unsigned pairs)
{
    const unsigned keep = C64_WIFI_AUDIO_HISTORY_PAIRS;
    if (pairs > keep) {
        samples += 2 * (pairs - keep);
        pairs = keep;
    }
    if (audio->history_pairs + pairs > keep) {
        const unsigned drop = audio->history_pairs + pairs - keep;
        memmove(audio->history, audio->history + 2 * drop, (size_t)(audio->history_pairs - drop) * 2 * sizeof(int16_t));
        audio->history_pairs -= drop;
    }
    memcpy(audio->history + 2 * audio->history_pairs, samples, (size_t)pairs * 2 * sizeof(int16_t));
    audio->history_pairs += pairs;
}

// The sound that continues the history: `lag` pairs of it, repeated and faded.
struct continuation {
    int16_t period[2 * C64_WIFI_AUDIO_HISTORY_PAIRS];
    unsigned lag;
    unsigned fade;
};

static void continuation_value(const struct continuation *next, unsigned i, double value[2])
{
    const double level = i < next->fade ? 1.0 - (double)i / next->fade : 0.0;
    const unsigned from = 2 * (i % next->lag);
    value[0] = next->period[from] * level;
    value[1] = next->period[from + 1] * level;
}

// Finds the distance at which the sound before the last 20 ms is most similar
// to them. Without enough sound before the gap, the last pair is held and faded
// within 1 ms, which leaves silence without a click.
static void find_continuation(const struct c64_wifi_audio *audio, unsigned rate, struct continuation *next)
{
    const unsigned span = rate / 50;
    const unsigned low = rate / 500;
    const unsigned high = rate * 8 / 100;
    const unsigned have = audio->history_pairs;
    const int16_t *history = audio->history;
    if (have < span + low) {
        next->lag = 1;
        next->fade = rate / 1000;
        next->period[0] = have ? history[2 * have - 2] : 0;
        next->period[1] = have ? history[2 * have - 1] : 0;
        return;
    }
    int32_t sum[C64_WIFI_AUDIO_HISTORY_PAIRS];
    for (unsigned i = 0; i < have; i++) {
        sum[i] = (int32_t)history[2 * i] + history[2 * i + 1];
    }
    double best = -2.0;
    unsigned lag = low;
    for (unsigned k = low; k < high && k + span <= have; k++) {
        int64_t dot = 0;
        int64_t before = 0;
        int64_t newest = 0;
        for (unsigned i = have - span; i < have; i++) {
            const int64_t s = sum[i - k];
            const int64_t t = sum[i];
            dot += s * t;
            before += s * s;
            newest += t * t;
        }
        const double energy = (double)before * (double)newest;
        const double likeness = energy > 0.0 ? (double)dot / sqrt(energy) : 0.0;
        if (likeness > best + 1e-3) { // of equal ones the shortest distance
            best = likeness;
            lag = k;
        }
    }
    next->lag = lag;
    next->fade = rate / 25;
    memcpy(next->period, history + 2 * (have - lag), (size_t)lag * 2 * sizeof(int16_t));
    // Not louder on either side than its last 20 ms: the sound that is repeated
    // can reach back to a louder one.
    for (unsigned c = 0; c < 2; c++) {
        int peak = 0;
        int newest = 0;
        for (unsigned i = 0; i < lag; i++) {
            peak = abs(next->period[2 * i + c]) > peak ? abs(next->period[2 * i + c]) : peak;
        }
        for (unsigned i = have - span; i < have; i++) {
            newest = abs(history[2 * i + c]) > newest ? abs(history[2 * i + c]) : newest;
        }
        for (unsigned i = 0; peak > newest && i < lag; i++) {
            next->period[2 * i + c] = (int16_t)(next->period[2 * i + c] * newest / peak);
        }
    }
}

// Hands out `missing` pairs of filled sound, then the block, whose start is
// blended with the continuation.
static void output_after_gap(struct c64_wifi_audio *audio, unsigned missing, struct c64_wifi_audio_block *block)
{
    const unsigned rate = audio->half_rate ? 24000 : 48000;
    const unsigned per_pair = audio->half_rate ? 2 : 1;
    struct continuation next;
    find_continuation(audio, rate, &next);
    if (missing > 0) {
        audio->filled_packets += (missing * per_pair + C64_WIFI_AUDIO_OUT_PAIRS - 1) / C64_WIFI_AUDIO_OUT_PAIRS;
    }

    double value[2];
    int16_t filled[2 * C64_WIFI_AUDIO_OUT_PAIRS];
    unsigned i = 0;
    while (i < missing) {
        if (i >= rate / 10 && audio->out_pairs == 0) {
            // Silence from here on. The packet numbers alone keep its length,
            // so a long gap does not flood the buffers behind this module.
            const unsigned skip = (missing - i) * per_pair / C64_WIFI_AUDIO_OUT_PAIRS;
            if (skip > 0) {
                audio->out_number = (uint16_t)(audio->out_number + skip);
                audio->filled_packets -= skip; // the audio timeline counts these
                i += skip * C64_WIFI_AUDIO_OUT_PAIRS / per_pair;
                memset(audio->history, 0, sizeof(audio->history));
                audio->history_pairs = C64_WIFI_AUDIO_HISTORY_PAIRS;
            }
        }
        // Up to the end of an outgoing packet, where the skip above can start.
        unsigned count = (C64_WIFI_AUDIO_OUT_PAIRS - audio->out_pairs) / per_pair;
        if (count > missing - i) {
            count = missing - i;
        }
        for (unsigned n = 0; n < count; n++) {
            continuation_value(&next, i + n, value);
            filled[2 * n] = (int16_t)lrint(value[0]);
            filled[2 * n + 1] = (int16_t)lrint(value[1]);
            output_pair(audio, filled[2 * n], filled[2 * n + 1]);
        }
        remember(audio, filled, count);
        i += count;
    }

    const unsigned blend = block->pairs < rate / 500 ? block->pairs : rate / 500;
    for (i = 0; i < blend; i++) {
        const double weight = blend > 1 ? (double)i / (blend - 1) : 1.0;
        continuation_value(&next, missing + i, value);
        for (int c = 0; c < 2; c++) {
            int16_t *sample = &block->samples[2 * i + (unsigned)c];
            *sample = (int16_t)lrint(*sample * weight + value[c] * (1.0 - weight));
        }
    }
}

enum c64_wifi_audio_result c64_wifi_audio_feed(struct c64_wifi_audio *audio, const uint8_t *data, size_t size)
{
    if (!audio || !data) {
        return C64_WIFI_AUDIO_MALFORMED;
    }
    struct c64_wifi_audio_block *block = &audio->decoded;
    // Of a packet in an unknown format only the block number and the format have a known meaning.
    const bool unknown = size >= 3 && size <= C64_WIFI_AUDIO_MAX_PACKET_SIZE && !format_known(data);
    if (unknown) {
        block->first = 0;
        block->size = audio->size;
        block->pairs = audio->size;
        block->mono = false;
        block->half_rate = audio->half_rate;
        memset(block->samples, 0, sizeof(block->samples));
    } else if (!c64_wifi_audio_decode(data, size, block)) {
        audio->malformed++;
        return C64_WIFI_AUDIO_MALFORMED;
    }

    const uint16_t number = (uint16_t)(data[0] | (data[1] << 8));
    unsigned missing = 0;
    bool restarted = false;
    if (audio->opened) {
        restarted = true;
    } else if (audio->block_set && number == audio->block) {
        if (block->first == 0 || block->first < audio->filled || block->size != audio->size) {
            audio->dropped++;
            return C64_WIFI_AUDIO_DROPPED;
        }
        missing = block->first - audio->filled;
        audio->blocks_lost += missing > 0;
    } else if (audio->block_set) {
        const uint16_t step = (uint16_t)(number - audio->block);
        if (step >= 65536 - C64_WIFI_AUDIO_BLOCKS_BEHIND) {
            audio->dropped++;
            return C64_WIFI_AUDIO_DROPPED;
        }
        if (step <= C64_WIFI_AUDIO_BLOCKS_AHEAD) {
            const unsigned unfinished = audio->size - audio->filled;
            missing = unfinished + (step - 1U) * block->size + block->first;
            audio->blocks_lost += (unfinished > 0) + (step - 1U) + (block->first > 0);
        } else {
            restarted = true;
        }
    }

    if (block->half_rate != audio->half_rate) {
        // Sound of the other rate cannot continue at this one.
        audio->history_pairs = 0;
        memset(audio->taps, 0, sizeof(audio->taps));
        audio->half_rate = block->half_rate;
    }
    if (restarted) {
        // Nothing is missing. The timeline finds the place of this block by the clock.
        audio->restarts++;
        audio->out_number = (uint16_t)(audio->out_number - C64_WIFI_AUDIO_RESTART_STEP);
        audio->out_pairs = 0;
        if (audio->history_pairs > 1) {
            memcpy(audio->history, audio->history + 2 * (audio->history_pairs - 1), 2 * sizeof(int16_t));
            audio->history_pairs = 1; // short sound: the last pair fades out within 1 ms
        }
    }
    audio->packets++;
    audio->opened = false;
    audio->block_set = true;
    audio->block = number;
    audio->size = block->size;
    audio->filled = block->first + block->pairs;
    if (!unknown) {
        audio->mono = block->mono;
    }

    if (missing > 0 || restarted || unknown || audio->after_silence) {
        output_after_gap(audio, missing, block);
    }
    audio->after_silence = unknown;
    for (unsigned i = 0; i < block->pairs; i++) {
        output_pair(audio, block->samples[2 * i], block->samples[2 * i + 1]);
    }
    remember(audio, block->samples, block->pairs);
    return unknown ? C64_WIFI_AUDIO_UNKNOWN_FORMAT : C64_WIFI_AUDIO_OK;
}
