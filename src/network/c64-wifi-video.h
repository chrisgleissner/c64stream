/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_WIFI_VIDEO_H
#define C64_WIFI_VIDEO_H

/*
 * Pure (OBS-free) receiver for the coded video stream that the Ultimate sends
 * over Wi-Fi. It collects the packets of a picture, decodes it and hands the
 * picture out as the packets of the Ethernet stream, so everything behind the
 * receive thread (ordering, recording, statistics, effects) works alike on
 * both connections. The format is described in doc/c64/c64u-stream-spec.md.
 *
 * Not thread-safe: owned by the video receive thread.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define C64_WIFI_VIDEO_ENCODING 2          // header field "encoding" of a coded picture
#define C64_WIFI_VIDEO_HEADER_SIZE 12      // same header size as the Ethernet stream
#define C64_WIFI_VIDEO_PAYLOAD_SIZE 1440   // code bytes in every packet except the last one of a picture
#define C64_WIFI_VIDEO_MAX_PACKET_SIZE (C64_WIFI_VIDEO_HEADER_SIZE + C64_WIFI_VIDEO_PAYLOAD_SIZE)
#define C64_WIFI_VIDEO_MAX_PACKETS 64      // a picture of random pixels takes 38
#define C64_WIFI_VIDEO_LINES 272           // lines that the code describes, in NTSC as well
#define C64_WIFI_VIDEO_LINE_BYTES 192      // 384 pixels of 4 bits, the left one in the low nibble
#define C64_WIFI_VIDEO_LATE 8              // packets or frames up to this many behind are late, not a restart
#define C64_WIFI_VIDEO_MAX_GAP 1000        // a larger step of the packet number is a restarted stream

enum c64_wifi_video_result {
    C64_WIFI_VIDEO_NONE = 0,  // stored, or late or repeated and dropped
    C64_WIFI_VIDEO_PICTURE,   // a picture is ready in `picture`
    C64_WIFI_VIDEO_MALFORMED, // breaks the format and was dropped
};

struct c64_wifi_video_decoder {
    uint16_t start[4096]; // start values by N << 8 | W << 4 | node
    uint16_t first_hash[4096];
    uint16_t second_hash[4096];
    uint16_t first[4096]; // adaptive tables, reset for every picture
    uint16_t second[4096];
};

struct c64_wifi_video {
    struct c64_wifi_video_decoder decoder;
    uint8_t code[C64_WIFI_VIDEO_MAX_PACKETS * C64_WIFI_VIDEO_PAYLOAD_SIZE];
    uint64_t have;      // bit n: packet n of the current picture is in `code`
    uint32_t code_size; // valid once the last packet has arrived
    uint16_t lines;     // lines the current picture has, from its last packet
    int last_index;     // index of the last packet, -1 while unknown
    bool frame_set;
    bool frame_done; // the current picture is complete; further packets of it are copies
    uint16_t frame;
    bool number_set;
    uint16_t number;   // newest packet number
    bool format_known; // a picture of at least 240 lines arrived since the stream started
    bool tall;         // a picture of more than 240 lines arrived since the stream started: PAL

    // Last picture, packed like the lines of the Ethernet stream. It keeps the
    // old content of lines that a picture that ended early does not have.
    uint8_t picture[C64_WIFI_VIDEO_LINES * C64_WIFI_VIDEO_LINE_BYTES];
    uint16_t picture_frame;
    uint16_t picture_lines; // 240 or 272
    uint16_t out_number;    // packet number of the next packet handed out

    // Counters since c64_wifi_video_init().
    uint64_t packets;
    uint64_t packets_lost;
    uint64_t pictures;
    uint64_t pictures_lost; // started, but a packet of it is missing
    uint64_t malformed;
};

void c64_wifi_video_init(struct c64_wifi_video *video);

/* True when a datagram belongs to the Wi-Fi video stream. */
bool c64_wifi_video_is_packet(const uint8_t *data, size_t size);

enum c64_wifi_video_result c64_wifi_video_feed(struct c64_wifi_video *video, const uint8_t *data, size_t size);

/* Number of Ethernet video packets that hold the last picture. */
unsigned c64_wifi_video_packet_count(const struct c64_wifi_video *video);

/* Writes Ethernet video packet `index` (780 bytes) of the last picture. */
bool c64_wifi_video_make_packet(struct c64_wifi_video *video, unsigned index, uint8_t *out, size_t out_size);

void c64_wifi_video_decoder_init(struct c64_wifi_video_decoder *decoder);

/* Decodes the first `lines` lines (at most 272) of a picture into `out`, 192
 * bytes a line. Bytes past the end of the code read as 0, so any input is safe. */
void c64_wifi_video_decode(struct c64_wifi_video_decoder *decoder, const uint8_t *code, size_t size, unsigned lines,
                           uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif // C64_WIFI_VIDEO_H
