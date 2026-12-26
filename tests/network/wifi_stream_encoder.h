/* Encoder of the two Wi-Fi stream formats for tests that need packets without a
 * device. It follows doc/c64/c64u-stream-spec.md and shares no code with the
 * decoders in src/. Pictures are 384 x 272 colour numbers, one per byte. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WIFI_ENC_WIDTH 384
#define WIFI_ENC_LINES 272
#define WIFI_ENC_PIXELS (WIFI_ENC_WIDTH * WIFI_ENC_LINES)
#define WIFI_ENC_PAYLOAD 1440
#define WIFI_ENC_CODE_MAX (4 * WIFI_ENC_PIXELS)

// ------------------------------------------------------------------ pictures

typedef struct {
    uint8_t *out;
    size_t size;
    uint32_t low, range;
    int cache;
    unsigned pending;
} wifi_enc_coder_t;

static void wifi_enc_shift(wifi_enc_coder_t *c)
{
    if (c->low < 0xFF0000 || c->low >= 0x1000000) {
        const unsigned carry = c->low >> 24;
        if (c->cache >= 0) {
            c->out[c->size++] = (uint8_t)(c->cache + (int)carry);
        }
        for (; c->pending; c->pending--) {
            c->out[c->size++] = (uint8_t)(255 + carry);
        }
        c->cache = (c->low >> 16) & 255;
    } else {
        c->pending++;
    }
    c->low = (c->low & 0xFFFF) << 8;
}

static void wifi_enc_bit(wifi_enc_coder_t *c, unsigned share, unsigned bit)
{
    const uint32_t bound = (c->range >> 9) * share;
    if (bit) {
        c->range = bound;
    } else {
        c->low += bound;
        c->range -= bound;
    }
    while (c->range < 0x10000) {
        wifi_enc_shift(c);
        c->range <<= 8;
    }
}

static unsigned wifi_enc_rotate(unsigned c, unsigned k)
{
    return ((c << k) | (c >> (12 - k))) & 4095;
}

static unsigned wifi_enc_share(unsigned entry, unsigned above, unsigned left, unsigned node, int s)
{
    if (entry != 256) {
        return entry;
    }
    const bool a = ((16 | above) >> (s + 1)) == node;
    const bool b = ((16 | left) >> (s + 1)) == node;
    const unsigned i = (above >> s) & 1;
    const unsigned j = (left >> s) & 1;
    if (a && b && i != j) {
        return i ? 300 : 212;
    }
    return a ? (i ? 480 : 32) : b ? (j ? 480 : 32) : 256;
}

static uint16_t wifi_enc_move(unsigned p, unsigned bit)
{
    if (bit) {
        const unsigned up = (511 - p) / 8 ? (511 - p) / 8 : 1;
        return (uint16_t)(p + up > 511 ? 511 : p + up);
    }
    const unsigned down = p / 8 ? p / 8 : 1;
    return (uint16_t)(p <= down ? 1 : p - down);
}

/* Returns the size of the code; `out` holds WIFI_ENC_CODE_MAX bytes. */
static size_t wifi_enc_picture(const uint8_t *pixels, uint8_t *out)
{
    static uint16_t first[4096], second[4096];
    for (int i = 0; i < 4096; i++) {
        first[i] = second[i] = 256;
    }
    wifi_enc_coder_t c = {.out = out, .range = 0xFFFFFF, .cache = -1};
    for (int y = 0; y < WIFI_ENC_LINES; y++) {
        for (int x = 0; x < WIFI_ENC_WIDTH; x++) {
            const uint8_t *p = pixels + y * WIFI_ENC_WIDTH + x;
            const unsigned w = x ? p[-1] : 0;
            const unsigned n = y ? p[-WIFI_ENC_WIDTH] : 0;
            const unsigned nw = x && y ? p[-WIFI_ENC_WIDTH - 1] : 0;
            const unsigned ne = y && x < WIFI_ENC_WIDTH - 1 ? p[-WIFI_ENC_WIDTH + 1] : 0;
            unsigned a = w | n << 4 | nw << 8;
            unsigned b = w | n << 4 | ne << 8;
            a ^= wifi_enc_rotate(a, 1) ^ wifi_enc_rotate(a, 9);
            b ^= wifi_enc_rotate(b, 3) ^ wifi_enc_rotate(b, 11);
            unsigned node = 1;
            for (int s = 3; s >= 0; s--) {
                const unsigned bit = (*p >> s) & 1;
                const unsigned one = wifi_enc_share(first[a ^ node], n, w, node, s);
                const unsigned two = wifi_enc_share(second[b ^ node], n, w, node, s);
                wifi_enc_bit(&c, (one + two) >> 1, bit);
                first[a ^ node] = wifi_enc_move(one, bit);
                second[b ^ node] = wifi_enc_move(two, bit);
                node = node << 1 | bit;
            }
        }
    }
    for (int i = 0; i < 4; i++) {
        wifi_enc_shift(&c);
    }
    return c.size;
}

static unsigned wifi_enc_packet_count(size_t code_size)
{
    return (unsigned)((code_size + WIFI_ENC_PAYLOAD - 1) / WIFI_ENC_PAYLOAD);
}

/* Writes packet `index` of a picture into `out` (1,452 bytes) and returns its size. */
static size_t wifi_enc_picture_packet(const uint8_t *code, size_t code_size, unsigned index, uint16_t number,
                                      uint16_t frame, unsigned lines, uint8_t *out)
{
    const unsigned count = wifi_enc_packet_count(code_size);
    const bool last = index + 1 == count;
    const size_t at = (size_t)index * WIFI_ENC_PAYLOAD;
    const size_t payload = last ? code_size - at : WIFI_ENC_PAYLOAD;
    const uint16_t position = (uint16_t)(index | (last ? 0x8000 : 0));
    const uint8_t header[12] = {(uint8_t)number,
                                (uint8_t)(number >> 8),
                                (uint8_t)frame,
                                (uint8_t)(frame >> 8),
                                (uint8_t)position,
                                (uint8_t)(position >> 8),
                                0x80,
                                0x01,
                                (uint8_t)(lines / 2),
                                4,
                                2,
                                0};
    memcpy(out, header, sizeof(header));
    memcpy(out + 12, code + at, payload);
    return 12 + payload;
}

// --------------------------------------------------------------------- sound

typedef struct {
    uint8_t *out;
    size_t bits;
} wifi_enc_bits_t;

static void wifi_enc_put(wifi_enc_bits_t *b, uint32_t value, unsigned count)
{
    for (unsigned i = 0; i < count; i++, b->bits++) {
        if ((b->bits & 7) == 0) {
            b->out[b->bits >> 3] = 0;
        }
        b->out[b->bits >> 3] |= (uint8_t)(((value >> i) & 1) << (b->bits & 7));
    }
}

/* Encodes the block `pairs` (interleaved left, right) from pair `first` on into
 * one packet of at most 1,440 bytes. `next` is the pair the block goes on with,
 * or its size when it is finished. */
static size_t wifi_enc_sound(const int16_t *pairs, unsigned first, uint16_t number, bool mono, bool half_rate,
                             unsigned straight, uint8_t *out, unsigned *next)
{
    const unsigned size = half_rate ? 192 : 384;
    wifi_enc_bits_t b = {.out = out};
    wifi_enc_put(&b, number, 16);
    wifi_enc_put(&b, (mono ? 4U : 0U) | (half_rate ? 8U : 0U) | (straight & (mono ? 1U : 3U)), 8);
    wifi_enc_put(&b, first / 2, 8);
    int before[2] = {0, 0}, difference[2] = {0, 0};
    unsigned mean[2] = {1024, 1024};
    unsigned n = first;
    while (n < size) {
        const int left = pairs[2 * n], right = pairs[2 * n + 1];
        const int sum = left + right;
        const int value[2] = {mono ? (sum - (sum & 1)) / 2 : left, right - left};
        for (int c = 0; c < (mono ? 1 : 2); c++) {
            const int d = value[c] - before[c];
            const int error = ((straight >> c) & 1) && n - first >= 2 ? d - difference[c] : d;
            before[c] = value[c];
            difference[c] = d;
            const unsigned u = error >= 0 ? 2U * (unsigned)error : 2U * (unsigned)-error - 1U;
            unsigned k = 0;
            while (((mean[c] >> 4) >> k) != 0) {
                k++;
            }
            if ((u >> k) >= 8) {
                wifi_enc_put(&b, 255, 8);
                wifi_enc_put(&b, u, 20);
            } else {
                wifi_enc_put(&b, (1U << (u >> k)) - 1U, (u >> k) + 1);
                wifi_enc_put(&b, u & ((1U << k) - 1U), k);
            }
            mean[c] += u - (mean[c] >> 3);
        }
        n++;
        if (((n - first) & 1) == 0 && b.bits / 8 >= 1424) {
            break;
        }
    }
    *next = n;
    if ((b.bits + 7) / 8 == 770) { // the size of an Ethernet packet
        out[770] = 0;
        return 771;
    }
    return (b.bits + 7) / 8;
}
