/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "c64-wifi-video.h"
#include "wifi_stream_encoder.h"
#include "wifi_stream_vectors.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RUN_TEST(name)                          \
    do {                                        \
        printf("Running test: %s ... ", #name); \
        name();                                 \
        printf("OK\n");                         \
    } while (0)

static struct c64_wifi_video g_video;
static uint8_t g_pixels[WIFI_ENC_PIXELS];
static uint8_t g_code[WIFI_ENC_CODE_MAX];
static uint8_t g_packet[C64_WIFI_VIDEO_MAX_PACKET_SIZE];

static uint8_t picture_pixel(const uint8_t *picture, unsigned x, unsigned y)
{
    const uint8_t two = picture[y * 192 + x / 2];
    return x & 1 ? two >> 4 : two & 15;
}

static void expect_picture(const uint8_t *pixels, unsigned from, unsigned to)
{
    for (unsigned y = from; y < to; y++) {
        for (unsigned x = 0; x < WIFI_ENC_WIDTH; x++) {
            assert(picture_pixel(g_video.picture, x, y) == pixels[y * WIFI_ENC_WIDTH + x]);
        }
    }
}

// A picture that differs with `seed` and takes several packets.
static void draw(unsigned seed, unsigned lines)
{
    memset(g_pixels, 0, sizeof(g_pixels));
    srand(seed);
    for (unsigned i = 0; i < lines * WIFI_ENC_WIDTH; i++) {
        g_pixels[i] = (uint8_t)((i % 384) % 7 == 0 ? rand() & 15 : seed & 15);
    }
}

// Feeds a whole picture except packet `skip` and returns the last result.
static enum c64_wifi_video_result feed_picture(uint16_t *number, uint16_t frame, unsigned lines, int skip)
{
    const size_t size = wifi_enc_picture(g_pixels, g_code);
    const unsigned count = wifi_enc_packet_count(size);
    enum c64_wifi_video_result result = C64_WIFI_VIDEO_NONE;
    for (unsigned i = 0; i < count; i++) {
        const size_t bytes = wifi_enc_picture_packet(g_code, size, i, (*number)++, frame, lines, g_packet);
        if ((int)i != skip) {
            result = c64_wifi_video_feed(&g_video, g_packet, bytes);
            assert(result == C64_WIFI_VIDEO_NONE || i + 1 == count);
        }
    }
    return result;
}

static void shared_vectors_decode_exactly(void)
{
    FILE *file = fopen(C64_WIFI_VECTORS, "r");
    assert(file);
    static struct c64_wifi_video_decoder decoder;
    c64_wifi_video_decoder_init(&decoder);
    static uint8_t packed[272 * 192];
    char line[4096], name[32], hash[65];
    unsigned expected = 0;
    unsigned pictures = 0;
    size_t have = 0;
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "picture %31s %u %64s", name, &expected, hash) == 3) {
            have = 0;
            continue;
        }
        if (!expected) {
            continue;
        }
        have += vector_hex(line, g_code + have, sizeof(g_code) - have);
        if (have < expected) {
            continue;
        }
        assert(have == expected);
        c64_wifi_video_decode(&decoder, g_code, have, 272, packed);
        for (unsigned i = 0; i < WIFI_ENC_PIXELS; i++) {
            g_pixels[i] = picture_pixel(packed, i % 384, i / 384);
        }
        char got[65];
        sha256_hex(g_pixels, sizeof(g_pixels), got);
        assert(strcmp(got, hash) == 0);

        // The encoder of these tests writes the same code.
        static uint8_t again[WIFI_ENC_CODE_MAX];
        assert(wifi_enc_picture(g_pixels, again) == expected);
        assert(memcmp(again, g_code, expected) == 0);
        pictures++;
        expected = 0;
    }
    fclose(file);
    assert(pictures == 3);
}

static void pal_and_ntsc_pictures_become_ethernet_packets(void)
{
    static const unsigned heights[] = {272, 240};
    for (int h = 0; h < 2; h++) {
        c64_wifi_video_init(&g_video);
        uint16_t number = 0;
        draw(3 + (unsigned)h, heights[h]);
        assert(feed_picture(&number, 0xFFFF, heights[h], -1) == C64_WIFI_VIDEO_PICTURE);
        assert(number > 3); // the picture takes several packets
        expect_picture(g_pixels, 0, heights[h]);
        assert(c64_wifi_video_packet_count(&g_video) == heights[h] / 4);

        uint8_t out[780];
        for (unsigned i = 0; i < heights[h] / 4; i++) {
            assert(c64_wifi_video_make_packet(&g_video, i, out, sizeof(out)));
            assert((out[0] | out[1] << 8) == (int)i);
            assert(out[2] == 0xFF && out[3] == 0xFF);
            const unsigned position = out[4] | (unsigned)out[5] << 8;
            assert((position & 0x7FFF) == i * 4);
            assert(((position & 0x8000) != 0) == (i + 1 == heights[h] / 4));
            assert(out[6] == 0x80 && out[7] == 1 && out[8] == 4 && out[9] == 4 && out[10] == 0 && out[11] == 0);
            assert(memcmp(out + 12, g_video.picture + i * 768, 768) == 0);
        }
        assert(!c64_wifi_video_make_packet(&g_video, heights[h] / 4, out, sizeof(out)));
        assert(!c64_wifi_video_make_packet(&g_video, 0, out, sizeof(out) - 1));
        // The numbers go on in the next picture.
        draw(9, heights[h]);
        assert(feed_picture(&number, 0, heights[h], -1) == C64_WIFI_VIDEO_PICTURE);
        assert(c64_wifi_video_make_packet(&g_video, 0, out, sizeof(out)));
        assert((out[0] | out[1] << 8) == (int)(heights[h] / 4));
        assert(g_video.packets_lost == 0 && g_video.pictures == 2 && g_video.pictures_lost == 0);
    }
}

static void every_colour_and_random_pictures_survive(void)
{
    c64_wifi_video_init(&g_video);
    uint16_t number = 0;
    srand(1);
    for (int i = 0; i < WIFI_ENC_PIXELS; i++) {
        g_pixels[i] = (uint8_t)(rand() & 15);
    }
    assert(feed_picture(&number, 1, 272, -1) == C64_WIFI_VIDEO_PICTURE);
    assert(number == 38); // the largest number of packets the format document names, about 54,000 bytes
    expect_picture(g_pixels, 0, 272);
    for (unsigned colour = 0; colour < 16; colour++) {
        memset(g_pixels, (int)colour, sizeof(g_pixels));
        assert(feed_picture(&number, (uint16_t)(2 + colour), 272, -1) == C64_WIFI_VIDEO_PICTURE);
        expect_picture(g_pixels, 0, 272);
    }
}

static void lost_packet_keeps_the_previous_picture(void)
{
    c64_wifi_video_init(&g_video);
    uint16_t number = 0;
    draw(1, 272);
    assert(feed_picture(&number, 10, 272, -1) == C64_WIFI_VIDEO_PICTURE);
    static uint8_t before[sizeof(g_video.picture)];
    memcpy(before, g_video.picture, sizeof(before));
    draw(2, 272);
    assert(feed_picture(&number, 11, 272, 1) == C64_WIFI_VIDEO_NONE);
    assert(memcmp(before, g_video.picture, sizeof(before)) == 0);
    draw(3, 272);
    assert(feed_picture(&number, 12, 272, -1) == C64_WIFI_VIDEO_PICTURE);
    expect_picture(g_pixels, 0, 272);
    assert(g_video.packets_lost == 1 && g_video.pictures_lost == 1 && g_video.pictures == 2);
}

static void order_and_copies_do_not_matter(void)
{
    c64_wifi_video_init(&g_video);
    draw(5, 272);
    const size_t size = wifi_enc_picture(g_pixels, g_code);
    const unsigned count = wifi_enc_packet_count(size);
    assert(count > 2);
    for (unsigned i = count; i-- > 0;) {
        const size_t bytes = wifi_enc_picture_packet(g_code, size, i, (uint16_t)(100 + i), 7, 272, g_packet);
        assert(c64_wifi_video_feed(&g_video, g_packet, bytes) == (i ? C64_WIFI_VIDEO_NONE : C64_WIFI_VIDEO_PICTURE));
        assert(c64_wifi_video_feed(&g_video, g_packet, bytes) == C64_WIFI_VIDEO_NONE);
    }
    expect_picture(g_pixels, 0, 272);
    assert(g_video.pictures == 1 && g_video.malformed == 0);

    // A late packet of the picture before is dropped and does not end the current one.
    uint16_t number = (uint16_t)(100 + count);
    draw(6, 272);
    const size_t next = wifi_enc_picture(g_pixels, g_code);
    size_t bytes = wifi_enc_picture_packet(g_code, next, 0, number, 8, 272, g_packet);
    assert(c64_wifi_video_feed(&g_video, g_packet, bytes) == C64_WIFI_VIDEO_NONE);
    bytes = wifi_enc_picture_packet(g_code, next, 1, (uint16_t)(number - 1), 6, 272, g_packet);
    assert(c64_wifi_video_feed(&g_video, g_packet, bytes) == C64_WIFI_VIDEO_NONE);
    enum c64_wifi_video_result result = C64_WIFI_VIDEO_NONE;
    for (unsigned i = 1; i < wifi_enc_packet_count(next); i++) {
        bytes = wifi_enc_picture_packet(g_code, next, i, (uint16_t)(number + i), 8, 272, g_packet);
        result = c64_wifi_video_feed(&g_video, g_packet, bytes);
    }
    assert(result == C64_WIFI_VIDEO_PICTURE);
    expect_picture(g_pixels, 0, 272);
}

static void reordered_packet_is_not_counted_as_lost(void)
{
    c64_wifi_video_init(&g_video);
    draw(5, 272);
    const size_t size = wifi_enc_picture(g_pixels, g_code);
    static const unsigned order[] = {0, 2, 1};
    for (int i = 0; i < 3; i++) {
        const size_t bytes = wifi_enc_picture_packet(g_code, size, order[i], (uint16_t)order[i], 1, 272, g_packet);
        c64_wifi_video_feed(&g_video, g_packet, bytes);
        assert(g_video.packets_lost == (i == 1 ? 1U : 0U));
    }
}

static void picture_that_ends_early_keeps_the_old_lines(void)
{
    c64_wifi_video_init(&g_video);
    uint16_t number = 0;
    static uint8_t old[WIFI_ENC_PIXELS];
    draw(1, 272);
    memcpy(old, g_pixels, sizeof(old));
    assert(feed_picture(&number, 1, 272, -1) == C64_WIFI_VIDEO_PICTURE);
    draw(2, 100);
    assert(feed_picture(&number, 2, 100, -1) == C64_WIFI_VIDEO_PICTURE);
    assert(g_video.picture_lines == 272);
    expect_picture(g_pixels, 0, 100);
    expect_picture(old, 100, 272);

    // 240 lines after a PAL picture: PAL that ended early, not NTSC.
    draw(3, 240);
    assert(feed_picture(&number, 3, 240, -1) == C64_WIFI_VIDEO_PICTURE);
    assert(g_video.picture_lines == 272);
    expect_picture(old, 240, 272);

    // No lines at all: repeats the frame number, and the last picture stays.
    draw(4, 0);
    assert(feed_picture(&number, 3, 0, -1) == C64_WIFI_VIDEO_NONE);
    assert(feed_picture(&number, 4, 0, -1) == C64_WIFI_VIDEO_NONE);
    expect_picture(old, 240, 272);
    assert(g_video.pictures_lost == 0);

    // As the first picture of a stream it tells nothing about the format.
    c64_wifi_video_init(&g_video);
    draw(2, 100);
    number = 0;
    assert(feed_picture(&number, 1, 100, -1) == C64_WIFI_VIDEO_NONE);
    draw(2, 240);
    assert(feed_picture(&number, 2, 240, -1) == C64_WIFI_VIDEO_PICTURE);
    assert(g_video.picture_lines == 240);
    draw(5, 100);
    assert(feed_picture(&number, 3, 100, -1) == C64_WIFI_VIDEO_PICTURE);
    assert(g_video.picture_lines == 240);
}

static void change_between_pal_and_ntsc_restarts_the_stream(void)
{
    // The packet number that the change happens at; 65530 is close enough to
    // 0 that the step alone would be a gap.
    static const uint16_t starts[] = {200, 30000, 65400};
    for (int i = 0; i < 3; i++) {
        c64_wifi_video_init(&g_video);
        uint16_t number = starts[i];
        draw(1, 272);
        assert(feed_picture(&number, 50, 272, -1) == C64_WIFI_VIDEO_PICTURE);
        assert(g_video.picture_lines == 272);
        number = 0;
        draw(2, 240);
        assert(feed_picture(&number, 51, 240, -1) == C64_WIFI_VIDEO_PICTURE);
        assert(g_video.picture_lines == 240);
        assert(g_video.packets_lost == 0);
        number = 0;
        draw(3, 272);
        assert(feed_picture(&number, 52, 272, -1) == C64_WIFI_VIDEO_PICTURE);
        assert(g_video.picture_lines == 272);
    }
}

static void packet_number_wraps(void)
{
    c64_wifi_video_init(&g_video);
    uint16_t number = 65534;
    draw(1, 272);
    assert(feed_picture(&number, 65535, 272, -1) == C64_WIFI_VIDEO_PICTURE);
    assert(number < 100);
    draw(2, 272);
    assert(feed_picture(&number, 0, 272, -1) == C64_WIFI_VIDEO_PICTURE);
    assert(g_video.packets_lost == 0 && g_video.malformed == 0);
}

static void restart_in_the_middle_of_a_picture(void)
{
    c64_wifi_video_init(&g_video);
    draw(1, 272);
    const size_t size = wifi_enc_picture(g_pixels, g_code);
    const size_t bytes = wifi_enc_picture_packet(g_code, size, 0, 5000, 9, 272, g_packet);
    assert(c64_wifi_video_feed(&g_video, g_packet, bytes) == C64_WIFI_VIDEO_NONE);
    uint16_t number = 0;
    assert(feed_picture(&number, 9, 272, -1) == C64_WIFI_VIDEO_PICTURE); // the same frame number again
    expect_picture(g_pixels, 0, 272);
    assert(g_video.pictures_lost == 1);
}

static void malformed_packets_are_refused(void)
{
    c64_wifi_video_init(&g_video);
    draw(1, 272);
    const size_t size = wifi_enc_picture(g_pixels, g_code);
    const unsigned count = wifi_enc_packet_count(size);
    size_t bytes = wifi_enc_picture_packet(g_code, size, 0, 0, 1, 272, g_packet);
    uint8_t bad[1500] = {0};
#define EXPECT_BAD(length, statement)                                                 \
    do {                                                                              \
        memcpy(bad, g_packet, bytes);                                                 \
        statement;                                                                    \
        assert(c64_wifi_video_feed(&g_video, bad, length) == C64_WIFI_VIDEO_MALFORMED); \
    } while (0)
    EXPECT_BAD(0, (void)0);
    EXPECT_BAD(12, (void)0);
    EXPECT_BAD(bytes - 1, (void)0); // only the last packet may be shorter
    EXPECT_BAD(bytes + 1, (void)0);
    EXPECT_BAD(sizeof(bad), (void)0);
    EXPECT_BAD(bytes, bad[6] = 0x7F);                  // width
    EXPECT_BAD(bytes, bad[9] = 8);                     // bits per pixel
    EXPECT_BAD(bytes, bad[10] = 3);                    // encoding
    EXPECT_BAD(bytes, bad[10] = 0);                    // Ethernet packet
    EXPECT_BAD(bytes, bad[4] = 64);                    // packet index past the buffer
    EXPECT_BAD(bytes, (bad[4] = 0xFF, bad[5] = 0x7F)); // largest index
    EXPECT_BAD(bytes, (bad[5] = 0x80, bad[8] = 137));  // more than 272 lines
    assert(c64_wifi_video_feed(&g_video, NULL, 100) == C64_WIFI_VIDEO_MALFORMED);
    assert(c64_wifi_video_feed(NULL, bad, 100) == C64_WIFI_VIDEO_MALFORMED);
    assert(!c64_wifi_video_make_packet(&g_video, 0, bad, sizeof(bad))); // no picture yet
    assert(c64_wifi_video_packet_count(NULL) == 0);
    assert(g_video.packets == 0);

    // Nothing of that is part of a picture.
    uint16_t number = 0;
    assert(feed_picture(&number, 1, 272, -1) == C64_WIFI_VIDEO_PICTURE);
    expect_picture(g_pixels, 0, 272);

    // A packet after the last one, before and after the last one has arrived.
    c64_wifi_video_init(&g_video);
    memcpy(bad, g_packet, bytes);
    wifi_enc_picture_packet(g_code, size, 0, 10, 2, 272, bad);
    bad[4] = (uint8_t)(count + 2);
    assert(c64_wifi_video_feed(&g_video, bad, 1452) == C64_WIFI_VIDEO_NONE);
    const size_t tail = wifi_enc_picture_packet(g_code, size, count - 1, 9, 2, 272, g_packet);
    assert(c64_wifi_video_feed(&g_video, g_packet, tail) == C64_WIFI_VIDEO_MALFORMED);
    g_packet[2] = 3;
    assert(c64_wifi_video_feed(&g_video, g_packet, tail) == C64_WIFI_VIDEO_NONE);
    bad[2] = 3;
    assert(c64_wifi_video_feed(&g_video, bad, 1452) == C64_WIFI_VIDEO_MALFORMED);
}

static void truncated_and_empty_code_stays_in_bounds(void)
{
    static struct c64_wifi_video_decoder decoder;
    c64_wifi_video_decoder_init(&decoder);
    uint8_t *out = malloc(272 * 192);
    assert(out);
    for (size_t size = 0; size < 5; size++) {
        uint8_t *code = malloc(size + 1); // on the heap, so that ASan sees a read past the end
        memset(code, 0xA5, size + 1);
        c64_wifi_video_decode(&decoder, code, size, 1000, out); // the number of lines is limited too
        free(code);
    }
    c64_wifi_video_decode(&decoder, NULL, 4, 272, out);
    c64_wifi_video_decode(&decoder, NULL, 0, 272, out);
    c64_wifi_video_decode(NULL, out, 4, 272, out);
    free(out);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN_TEST(shared_vectors_decode_exactly);
    RUN_TEST(pal_and_ntsc_pictures_become_ethernet_packets);
    RUN_TEST(every_colour_and_random_pictures_survive);
    RUN_TEST(lost_packet_keeps_the_previous_picture);
    RUN_TEST(order_and_copies_do_not_matter);
    RUN_TEST(reordered_packet_is_not_counted_as_lost);
    RUN_TEST(picture_that_ends_early_keeps_the_old_lines);
    RUN_TEST(change_between_pal_and_ntsc_restarts_the_stream);
    RUN_TEST(packet_number_wraps);
    RUN_TEST(restart_in_the_middle_of_a_picture);
    RUN_TEST(malformed_packets_are_refused);
    RUN_TEST(truncated_and_empty_code_stays_in_bounds);
    return 0;
}
