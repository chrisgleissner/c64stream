/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include "c64-wifi-video.h"
#include "c64-protocol.h"

#include <string.h>

#define WIFI_WIDTH C64_PIXELS_PER_LINE
#define UNUSED_SHARE 256 // table entry that takes a start value when it is read

static inline uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline void put_u16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static inline uint16_t rotate12(uint16_t c, unsigned k)
{
    return (uint16_t)(((c << k) | (c >> (12 - k))) & 4095);
}

// Start value of an unused entry, from the colours above and to the left.
static uint16_t start_share(unsigned above, unsigned left, unsigned node)
{
    unsigned bit = 3;
    for (unsigned n = node; n > 1; n >>= 1) {
        bit--;
    }
    const bool above_agrees = ((16U | above) >> (bit + 1)) == node;
    const bool left_agrees = ((16U | left) >> (bit + 1)) == node;
    const bool above_bit = (above >> bit) & 1;
    const bool left_bit = (left >> bit) & 1;
    if (above_agrees && left_agrees && above_bit != left_bit) {
        return above_bit ? 300 : 212;
    }
    if (above_agrees) {
        return above_bit ? 480 : 32;
    }
    if (left_agrees) {
        return left_bit ? 480 : 32;
    }
    return UNUSED_SHARE;
}

void c64_wifi_video_decoder_init(struct c64_wifi_video_decoder *decoder)
{
    memset(decoder, 0, sizeof(*decoder));
    for (unsigned i = 0; i < 4096; i++) {
        const uint16_t c = (uint16_t)i;
        decoder->first_hash[i] = c ^ rotate12(c, 1) ^ rotate12(c, 9);
        decoder->second_hash[i] = c ^ rotate12(c, 3) ^ rotate12(c, 11);
        if ((i & 15) != 0) { // node 0 does not exist
            decoder->start[i] = start_share(i >> 8, (i >> 4) & 15, i & 15);
        }
    }
}

static inline uint16_t after_one(unsigned share)
{
    const unsigned step = (511 - share) >> 3;
    share += step ? step : 1;
    return (uint16_t)(share > 511 ? 511 : share);
}

static inline uint16_t after_zero(unsigned share)
{
    const unsigned step = share >> 3;
    return (uint16_t)(share > 1 ? share - (step ? step : 1) : 1);
}

void c64_wifi_video_decode(struct c64_wifi_video_decoder *decoder, const uint8_t *code, size_t size, unsigned lines,
                           uint8_t *out)
{
    if (!decoder || !out || (!code && size > 0)) {
        return;
    }
    if (lines > C64_WIFI_VIDEO_LINES) {
        lines = C64_WIFI_VIDEO_LINES;
    }
    for (unsigned i = 0; i < 4096; i++) {
        decoder->first[i] = UNUSED_SHARE;
        decoder->second[i] = UNUSED_SHARE;
    }

    // Colours of the line above and of this line, with a pixel of colour 0 on each side.
    uint8_t rows[2][WIFI_WIDTH + 2];
    memset(rows, 0, sizeof(rows));
    uint8_t *above = rows[0];
    uint8_t *line = rows[1];

    size_t at = 0;
    uint32_t value = 0;
    for (int i = 0; i < 3; i++) {
        value = (value << 8) | (at < size ? code[at] : 0U);
        at++;
    }
    uint32_t range = 0xFFFFFF;

    for (unsigned y = 0; y < lines; y++) {
        unsigned left = 0;
        for (unsigned x = 1; x <= WIFI_WIDTH; x++) {
            const unsigned n = above[x];
            const unsigned context = left | (n << 4);
            uint16_t *first = decoder->first;
            uint16_t *second = decoder->second;
            const unsigned a = decoder->first_hash[context | ((unsigned)above[x - 1] << 8)];
            const unsigned b = decoder->second_hash[context | ((unsigned)above[x + 1] << 8)];
            const uint16_t *start = &decoder->start[(n << 8) | (left << 4)];
            unsigned node = 1;
            for (int s = 0; s < 4; s++) {
                uint16_t *entry_a = &first[a ^ node];
                uint16_t *entry_b = &second[b ^ node];
                const unsigned p = *entry_a == UNUSED_SHARE ? start[node] : *entry_a;
                const unsigned q = *entry_b == UNUSED_SHARE ? start[node] : *entry_b;
                const uint32_t bound = (range >> 9) * ((p + q) >> 1);
                if (value < bound) {
                    range = bound;
                    *entry_a = after_one(p);
                    *entry_b = after_one(q);
                    node = (node << 1) | 1;
                } else {
                    value -= bound;
                    range -= bound;
                    *entry_a = after_zero(p);
                    *entry_b = after_zero(q);
                    node <<= 1;
                }
                while (range < 0x10000) {
                    value = (value << 8) | (at < size ? code[at] : 0U);
                    at++;
                    range <<= 8;
                }
            }
            left = node & 15;
            line[x] = (uint8_t)left;
        }
        for (unsigned x = 0; x < C64_WIFI_VIDEO_LINE_BYTES; x++) {
            *out++ = (uint8_t)(line[2 * x + 1] | (line[2 * x + 2] << 4));
        }
        uint8_t *swap = above;
        above = line;
        line = swap;
    }
}

void c64_wifi_video_init(struct c64_wifi_video *video)
{
    memset(video, 0, sizeof(*video));
    c64_wifi_video_decoder_init(&video->decoder);
    video->last_index = -1;
}

bool c64_wifi_video_is_packet(const uint8_t *data, size_t size)
{
    return data && size > C64_WIFI_VIDEO_HEADER_SIZE && size <= C64_WIFI_VIDEO_MAX_PACKET_SIZE &&
           get_u16(data + 10) == C64_WIFI_VIDEO_ENCODING;
}

static void begin_picture(struct c64_wifi_video *video, uint16_t frame)
{
    if (video->frame_set && !video->frame_done) {
        video->pictures_lost++;
    }
    video->frame_set = true;
    video->frame_done = false;
    video->frame = frame;
    video->have = 0;
    video->last_index = -1;
    video->lines = 0;
    video->code_size = 0;
}

// Follows the packet number: counts what is missing and notices a stream that
// has started again.
static void note_number(struct c64_wifi_video *video, uint16_t number, unsigned index)
{
    if (!video->number_set) {
        video->number_set = true;
        video->number = number;
        return;
    }
    const uint16_t step = (uint16_t)(number - video->number);
    // Every stream starts at packet 0 with a new picture. Such a packet far
    // from the newest number is a new stream even where the step alone could
    // be a large gap.
    const bool starts_anew = number == 0 && index == 0 && step > 64 && step < 65536 - C64_WIFI_VIDEO_LATE;
    if (!starts_anew && step <= C64_WIFI_VIDEO_MAX_GAP) {
        if (step > 0) {
            video->packets_lost += step - 1U;
            video->number = number;
        }
        return;
    }
    if (!starts_anew && step >= 65536 - C64_WIFI_VIDEO_LATE) {
        if (video->packets_lost > 0) {
            video->packets_lost--; // counted as lost when the packets after it arrived
        }
        return;
    }
    // Stopped and started, or changed between PAL and NTSC.
    video->number = number;
    video->format_known = false;
    video->tall = false;
    if (video->frame_set && !video->frame_done) {
        video->pictures_lost++;
    }
    video->frame_set = false;
}

static enum c64_wifi_video_result finish_picture(struct c64_wifi_video *video)
{
    video->frame_done = true;
    if (video->lines == 0) {
        return C64_WIFI_VIDEO_NONE; // the device stored nothing of it; the last picture stays
    }
    if (video->lines > C64_NTSC_HEIGHT) {
        video->tall = true;
    }
    if (video->lines >= C64_NTSC_HEIGHT) {
        video->format_known = true;
    } else if (!video->format_known) {
        return C64_WIFI_VIDEO_NONE; // ended early, and nothing tells PAL from NTSC yet
    }
    c64_wifi_video_decode(&video->decoder, video->code, video->code_size, video->lines, video->picture);
    video->picture_frame = video->frame;
    video->picture_lines = video->tall ? C64_PAL_HEIGHT : C64_NTSC_HEIGHT;
    video->pictures++;
    return C64_WIFI_VIDEO_PICTURE;
}

enum c64_wifi_video_result c64_wifi_video_feed(struct c64_wifi_video *video, const uint8_t *data, size_t size)
{
    if (!video || !c64_wifi_video_is_packet(data, size)) {
        if (video) {
            video->malformed++;
        }
        return C64_WIFI_VIDEO_MALFORMED;
    }
    const uint16_t number = get_u16(data);
    const uint16_t frame = get_u16(data + 2);
    const uint16_t position = get_u16(data + 4);
    const bool last = (position & 0x8000) != 0;
    const unsigned index = position & 0x7FFF;
    const size_t payload = size - C64_WIFI_VIDEO_HEADER_SIZE;
    if (get_u16(data + 6) != WIFI_WIDTH || data[9] != 4 || index >= C64_WIFI_VIDEO_MAX_PACKETS ||
        (!last && payload != C64_WIFI_VIDEO_PAYLOAD_SIZE) || (last && data[8] > C64_WIFI_VIDEO_LINES / 2)) {
        video->malformed++;
        return C64_WIFI_VIDEO_MALFORMED;
    }

    video->packets++;
    note_number(video, number, index);

    if (!video->frame_set || frame != video->frame) {
        const uint16_t behind = (uint16_t)(video->frame - frame);
        if (video->frame_set && behind <= C64_WIFI_VIDEO_LATE) {
            return C64_WIFI_VIDEO_NONE; // of a picture that has been given up
        }
        begin_picture(video, frame);
    }
    if (video->frame_done || (video->have & (1ULL << index)) != 0) {
        return C64_WIFI_VIDEO_NONE; // a copy, or a picture without lines that repeats the frame number
    }
    if ((video->last_index >= 0 && (int)index > video->last_index) || (last && (video->have >> index) != 0)) {
        video->malformed++;
        return C64_WIFI_VIDEO_MALFORMED; // a packet after the last one
    }

    memcpy(video->code + (size_t)index * C64_WIFI_VIDEO_PAYLOAD_SIZE, data + C64_WIFI_VIDEO_HEADER_SIZE, payload);
    video->have |= 1ULL << index;
    if (last) {
        video->last_index = (int)index;
        video->lines = (uint16_t)(2 * data[8]);
        video->code_size = (uint32_t)(index * C64_WIFI_VIDEO_PAYLOAD_SIZE + payload);
    }
    if (video->last_index < 0) {
        return C64_WIFI_VIDEO_NONE;
    }
    const uint64_t all = UINT64_MAX >> (C64_WIFI_VIDEO_MAX_PACKETS - 1 - video->last_index);
    return video->have == all ? finish_picture(video) : C64_WIFI_VIDEO_NONE;
}

unsigned c64_wifi_video_packet_count(const struct c64_wifi_video *video)
{
    return video ? video->picture_lines / C64_LINES_PER_PACKET : 0;
}

bool c64_wifi_video_make_packet(struct c64_wifi_video *video, unsigned index, uint8_t *out, size_t out_size)
{
    const unsigned count = c64_wifi_video_packet_count(video);
    if (index >= count || !out || out_size < C64_VIDEO_PACKET_SIZE) {
        return false;
    }
    const unsigned line = index * C64_LINES_PER_PACKET;
    put_u16(out, video->out_number++);
    put_u16(out + 2, video->picture_frame);
    put_u16(out + 4, (uint16_t)(line | (index + 1 == count ? 0x8000U : 0U)));
    put_u16(out + 6, WIFI_WIDTH);
    out[8] = C64_LINES_PER_PACKET;
    out[9] = 4;
    put_u16(out + 10, 0);
    memcpy(out + C64_VIDEO_HEADER_SIZE, video->picture + (size_t)line * C64_WIFI_VIDEO_LINE_BYTES,
           C64_VIDEO_PACKET_SIZE - C64_VIDEO_HEADER_SIZE);
    return true;
}
