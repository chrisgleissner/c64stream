/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include "c64-audio-guard.h"

#include <string.h>

#define CONFIRM_STEP 4 // a stream that begins may lose some
#define OTHER_SENDER_WAIT_NS 40000000ULL // silence of the playing sender, 10 packets

// Coded data read as samples has a mean level of 9,300 or more and a likeness
// below 0.44 (measured with 90,000 packed packets and 200,000 random ones).
#define CODED_LEVEL 8000
#define CODED_LIKENESS_PERCENT 45

static uint64_t checksum(const uint8_t *packet)
{
    uint64_t hash = 0x6336347374726561ULL; // not 0, so an empty packet has no seal
    for (size_t i = 0; i < C64_AUDIO_PLAIN_SIZE; i++) {
        hash = (hash ^ packet[i]) * 0x100000001B3ULL;
    }
    return hash;
}

void c64_audio_seal(const uint8_t *packet, uint8_t sealed[C64_AUDIO_SEALED_SIZE])
{
    const uint64_t hash = checksum(packet);
    memmove(sealed, packet, C64_AUDIO_PLAIN_SIZE);
    memcpy(sealed + C64_AUDIO_PLAIN_SIZE, &hash, sizeof(hash));
}

bool c64_audio_seal_intact(const uint8_t *sealed, size_t size)
{
    uint64_t hash;
    if (!sealed || size != C64_AUDIO_SEALED_SIZE) {
        return false;
    }
    memcpy(&hash, sealed + C64_AUDIO_PLAIN_SIZE, sizeof(hash));
    return hash == checksum(sealed);
}

static int32_t sample(const uint8_t *pcm, size_t index)
{
    return (int16_t)((uint16_t)pcm[2 * index] | ((uint16_t)pcm[2 * index + 1] << 8));
}

static bool unlike(int64_t product, int64_t energy)
{
    return (product < 0 ? -product : product) * 100 < energy * CODED_LIKENESS_PERCENT;
}

bool c64_audio_looks_coded(const uint8_t *pcm)
{
    enum { COUNT = C64_AUDIO_PCM_SIZE / 2 };
    int64_t energy = 0;
    int64_t neighbours = 0;
    int64_t channels = 0;
    for (size_t i = 0; i < COUNT; i++) {
        const int64_t value = sample(pcm, i);
        energy += value * value;
        if (i + 2 < COUNT) {
            neighbours += value * sample(pcm, i + 2);
        }
        if ((i & 1) == 0) {
            channels += 2 * value * sample(pcm, i + 1);
        }
    }
    return energy > (int64_t)COUNT * CODED_LEVEL * CODED_LEVEL && unlike(neighbours, energy) &&
           unlike(channels, energy);
}

bool c64_audio_guard_allows(const uint8_t *sealed, size_t size)
{
    return c64_audio_seal_intact(sealed, size) && !c64_audio_looks_coded(sealed + 2);
}

static void play_from(struct c64_audio_sequence *sequence, uint16_t number, uint32_t sender, uint64_t now_ns)
{
    sequence->playing = true;
    sequence->opened = false;
    sequence->next_count = 0;
    sequence->sender = sender;
    sequence->number = number;
    sequence->heard_ns = now_ns;
}

bool c64_audio_sequence_take(struct c64_audio_sequence *sequence, uint16_t number, uint32_t sender, uint64_t now_ns)
{
    if (sequence->playing && sender != sequence->sender && now_ns - sequence->heard_ns < OTHER_SENDER_WAIT_NS) {
        return false;
    }
    if (sequence->opened && sender == sequence->next_sender) {
        play_from(sequence, number, sender, now_ns);
        return true;
    }
    if (sequence->playing && sender == sequence->sender) {
        const int step = (int16_t)(number - sequence->number);
        if (step >= -sequence->behind && step <= sequence->ahead) {
            sequence->heard_ns = now_ns;
            if (step > 0) {
                sequence->number = number;
            }
            return true;
        }
    }

    const int step = (int16_t)(number - sequence->next_number);
    const bool same = sequence->next_count > 0 && sender == sequence->next_sender;
    if (same && step == 0) {
        return false; // repeated, or the second half of a block
    }
    sequence->next_count = same && step > 0 && step <= CONFIRM_STEP ? sequence->next_count + 1 : 1;
    sequence->next_sender = sender;
    sequence->next_number = number;
    if (sequence->next_count < sequence->confirm) {
        return false;
    }
    play_from(sequence, number, sender, now_ns);
    return true;
}

void c64_audio_sequence_open(struct c64_audio_sequence *sequence, uint32_t sender)
{
    if (!sequence->playing || sender == sequence->sender) {
        sequence->opened = true;
        sequence->next_sender = sender;
    }
}
