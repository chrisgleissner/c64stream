/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_WIFI_AUDIO_H
#define C64_WIFI_AUDIO_H

/*
 * Pure (OBS-free) receiver for the packed sound stream that the Ultimate sends
 * over Wi-Fi. It decodes the packets, fills lost sound, doubles the rate of a
 * 24 kHz stream and hands the sound out as the packets of the Ethernet stream:
 * 192 stereo pairs behind a packet number. Sound that is heard and sound that
 * is recorded take the same path, so both hold the filled sound. The format is
 * described in doc/c64/c64u-stream-spec.md.
 *
 * Lost sound continues with the period that matches the sound before the gap
 * best, fades to silence over 40 ms and blends into the next sound over 2 ms.
 * A gap is never shortened, so sound and picture stay together.
 *
 * Not thread-safe: owned by the audio receive thread.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define C64_WIFI_AUDIO_HEADER_SIZE 4
#define C64_WIFI_AUDIO_OPENING_SIZE 2 // the device opens every stream with a packet of this size
#define C64_WIFI_AUDIO_MAX_PACKET_SIZE 1440
#define C64_WIFI_AUDIO_BLOCK_PAIRS 384    // 8 ms at 48 kHz; half of it at 24 kHz
#define C64_WIFI_AUDIO_OUT_PAIRS 192      // pairs in an Ethernet audio packet
#define C64_WIFI_AUDIO_OUT_SIZE (2 + 4 * C64_WIFI_AUDIO_OUT_PAIRS)
#define C64_WIFI_AUDIO_BLOCKS_AHEAD 250   // a step of up to this many blocks is the next block or a gap
#define C64_WIFI_AUDIO_BLOCKS_BEHIND 16   // a block of up to this many blocks back is late
#define C64_WIFI_AUDIO_HISTORY_PAIRS 4800 // 100 ms at 48 kHz: the last 20 ms compared 80 ms back
// A stream that has started again continues this many packet numbers back, which
// the audio timeline takes as a restart (C64_AUDIO_RESYNC_THRESHOLD).
#define C64_WIFI_AUDIO_RESTART_STEP 1000

enum c64_wifi_audio_result {
    C64_WIFI_AUDIO_OK = 0,
    C64_WIFI_AUDIO_DROPPED,        // late or repeated
    C64_WIFI_AUDIO_MALFORMED,      // breaks the format and was dropped
    C64_WIFI_AUDIO_UNKNOWN_FORMAT, // a sound format of a later firmware; silence was played
};

/* Takes one Ethernet audio packet of 770 bytes. */
typedef void (*c64_wifi_audio_sink_t)(void *opaque, const uint8_t *packet, size_t size);

struct c64_wifi_audio_block {
    unsigned first; // number of the first pair in the block
    unsigned pairs;
    unsigned size; // pairs of a whole block at this rate
    bool mono;
    bool half_rate;
    int16_t samples[2 * C64_WIFI_AUDIO_BLOCK_PAIRS];
};

struct c64_wifi_audio {
    c64_wifi_audio_sink_t sink;
    void *opaque;

    bool block_set;
    bool opened;     // the next packet belongs to another stream
    uint16_t block;  // number of the newest block
    unsigned size;   // pairs of that block
    unsigned filled; // pairs of it that have arrived
    bool half_rate;
    bool after_silence; // the next sound starts out of silence and is faded in

    int16_t history[2 * C64_WIFI_AUDIO_HISTORY_PAIRS]; // newest pair last, at the rate of the stream
    unsigned history_pairs;
    int16_t taps[2][10]; // newest pair first: input of the filter that doubles the rate

    uint8_t out[C64_WIFI_AUDIO_OUT_SIZE];
    unsigned out_pairs;
    uint16_t out_number;

    struct c64_wifi_audio_block decoded;

    // State and counters since c64_wifi_audio_init().
    bool mono; // of the newest packet
    uint64_t packets;
    uint64_t blocks_lost;    // blocks with sound missing
    uint64_t filled_packets; // lost sound that was handed out as filled sound, in Ethernet packets, rounded up
    uint64_t dropped;        // late or repeated
    uint64_t restarts;
    uint64_t malformed;
};

void c64_wifi_audio_init(struct c64_wifi_audio *audio, c64_wifi_audio_sink_t sink, void *opaque);

/* The device has opened a stream: the next packet starts one, whatever its
 * number is. */
void c64_wifi_audio_opened(struct c64_wifi_audio *audio);

enum c64_wifi_audio_result c64_wifi_audio_feed(struct c64_wifi_audio *audio, const uint8_t *data, size_t size);

/* Decodes one packet of sound format 0. Returns false for anything that the
 * format does not allow, without reading past `size`. */
bool c64_wifi_audio_decode(const uint8_t *data, size_t size, struct c64_wifi_audio_block *block);

enum c64_wifi_audio_kind {
    C64_WIFI_AUDIO_PLAIN = 0, // the length of an Ethernet packet
    C64_WIFI_AUDIO_PACKED,    // of the Wi-Fi stream
    C64_WIFI_AUDIO_UNCLEAR,   // packed by its content, from a sender without any other packed packet
};

/* Tells which stream a sound packet belongs to. During a change of the link
 * both streams can arrive, whatever the source has asked for, so the packet
 * itself decides: an Ethernet packet always has the same length, and a packed one
 * of that length decodes to exactly its last byte, which samples do not. A sound
 * format that this version does not know shows by the other lengths of its
 * stream: `packed_sender` keeps the address they came from, 0 at the start. */
enum c64_wifi_audio_kind c64_wifi_audio_kind(const uint8_t *data, size_t size, uint32_t sender,
                                             uint32_t *packed_sender);

#ifdef __cplusplus
}
#endif

#endif // C64_WIFI_AUDIO_H
