/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_AUDIO_GUARD_H
#define C64_AUDIO_GUARD_H

/* Data that is played as sound although it is none is noise at full volume,
 * which can damage hearing. So sound leaves the plugin only if it was recognised:
 *
 * 1. The audio receiver recognises a packet by its sender (c64_sound_format),
 *    its length or complete decoding, and its number (c64_audio_sequence_take),
 *    and seals it.
 * 2. c64_audio_output, the only function that hands sound to OBS and to the
 *    recording, plays silence for a packet whose seal is not intact or whose
 *    samples look like coded data (c64_audio_guard_allows).
 *
 * What is refused is lost sound. When in doubt, the answer is silence. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define C64_AUDIO_PCM_SIZE 768 // 192 pairs of 16-bit samples, little-endian
#define C64_AUDIO_PLAIN_SIZE (2 + C64_AUDIO_PCM_SIZE)
#define C64_AUDIO_SEALED_SIZE (C64_AUDIO_PLAIN_SIZE + 8)

/* Copies an Ethernet audio packet of 770 bytes and adds the seal, a checksum
 * that only this function writes. */
void c64_audio_seal(const uint8_t *packet, uint8_t sealed[C64_AUDIO_SEALED_SIZE]);

bool c64_audio_seal_intact(const uint8_t *sealed, size_t size);

/* Whether the samples of a packet look like coded or shifted data: loud, and
 * without any likeness between neighbouring samples and between the channels. */
bool c64_audio_looks_coded(const uint8_t *pcm);

/* The last check in front of every output. */
bool c64_audio_guard_allows(const uint8_t *sealed, size_t size);

/* The numbers of a sound stream. A stray packet with the right length does not
 * continue them, so a stream is played from its third Ethernet packet or second
 * Wi-Fi block in sequence on, and again after a longer step. */
struct c64_audio_sequence {
    int ahead; // the largest steps that continue the stream
    int behind;
    unsigned confirm; // packets in sequence that begin one

    bool opened; // the next packet of the sender begins a stream
    bool playing;
    uint32_t sender;
    uint16_t number;
    uint64_t heard_ns;

    unsigned next_count; // of a stream that is not confirmed yet
    uint32_t next_sender;
    uint16_t next_number;
};

#define C64_AUDIO_PLAIN_SEQUENCE {.ahead = 8, .behind = 8, .confirm = 3}
// For a sender that nothing tells but the length of its packets.
#define C64_AUDIO_UNPROVEN_SEQUENCE {.ahead = 8, .behind = 8, .confirm = 8}
#define C64_AUDIO_PACKED_SEQUENCE {.ahead = 250, .behind = 16, .confirm = 2}

/* Whether the packet with this number may be played. */
bool c64_audio_sequence_take(struct c64_audio_sequence *sequence, uint16_t number, uint32_t sender, uint64_t now_ns);

/* The device has said that its next packet begins a stream. */
void c64_audio_sequence_open(struct c64_audio_sequence *sequence, uint32_t sender);

#ifdef __cplusplus
}
#endif

#endif // C64_AUDIO_GUARD_H
