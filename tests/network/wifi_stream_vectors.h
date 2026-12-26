/* Reader of wifi_stream_vectors.txt, the test vectors that the firmware and its
 * clients share, and the SHA-256 that they are compared with. */
#pragma once

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t sha256_rotate(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_hex(const uint8_t *data, size_t size, char out[65])
{
    // The constants are the fractional parts of the cube roots of the first 64 primes.
    static const uint32_t k[64] = {0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
                                   0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
                                   0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
                                   0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
                                   0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
                                   0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
                                   0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
                                   0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
                                   0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
                                   0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const size_t total = (size + 9 + 63) / 64 * 64;
    for (size_t at = 0; at < total; at += 64) {
        uint8_t block[64];
        for (size_t i = 0; i < 64; i++) {
            const size_t n = at + i;
            block[i] = n < size ? data[n] : n == size ? 0x80 : 0;
            if (n >= total - 8) {
                block[i] = (uint8_t)(((uint64_t)size * 8) >> (8 * (total - 1 - n)));
            }
        }
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = (uint32_t)block[4 * i] << 24 | (uint32_t)block[4 * i + 1] << 16 | (uint32_t)block[4 * i + 2] << 8 |
                   block[4 * i + 3];
        }
        for (int i = 16; i < 64; i++) {
            const uint32_t a = w[i - 15], b = w[i - 2];
            w[i] = w[i - 16] + (sha256_rotate(a, 7) ^ sha256_rotate(a, 18) ^ (a >> 3)) + w[i - 7] +
                   (sha256_rotate(b, 17) ^ sha256_rotate(b, 19) ^ (b >> 10));
        }
        uint32_t s[8];
        memcpy(s, h, sizeof(s));
        for (int i = 0; i < 64; i++) {
            const uint32_t t1 = s[7] + (sha256_rotate(s[4], 6) ^ sha256_rotate(s[4], 11) ^ sha256_rotate(s[4], 25)) +
                                ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
            const uint32_t t2 = (sha256_rotate(s[0], 2) ^ sha256_rotate(s[0], 13) ^ sha256_rotate(s[0], 22)) +
                                ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            memmove(s + 1, s, 7 * sizeof(*s));
            s[4] += t1;
            s[0] = t1 + t2;
        }
        for (int i = 0; i < 8; i++) {
            h[i] += s[i];
        }
    }
    for (int i = 0; i < 8; i++) {
        snprintf(out + 8 * i, 9, "%08x", (unsigned)h[i]);
    }
}

/* Appends the bytes of a line of hex digits to `out`. */
static size_t vector_hex(const char *line, uint8_t *out, size_t limit)
{
    size_t n = 0;
    while (isxdigit((unsigned char)line[0]) && isxdigit((unsigned char)line[1]) && n < limit) {
        unsigned value = 0;
        sscanf(line, "%2x", &value);
        out[n++] = (uint8_t)value;
        line += 2;
    }
    return n;
}
