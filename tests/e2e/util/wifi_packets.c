/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

/* Turns the packets of a wired stream, as util/generate_packets.py writes
 * them, into the packets that a device sends over Wi-Fi.
 *
 * Usage: wifi_packets <video dir> <audio dir> <output dir> <lines> [mono] [half_rate]
 *
 * Writes video_FFFF_PPPP.bin (frame, packet) and audio_BBBB_PP.bin (block of
 * 384 sample pairs, packet) into the output directory. */

#include "../../network/wifi_stream_encoder.h"

#include <stdio.h>

#define WIRED_HEADER 12
#define WIRED_LINES 4
#define WIRED_VIDEO_SIZE (WIRED_HEADER + WIRED_LINES * WIFI_ENC_WIDTH / 2)
#define WIRED_AUDIO_PAIRS 192
#define WIRED_AUDIO_SIZE (2 + WIRED_AUDIO_PAIRS * 4)
#define BLOCK_PAIRS (2 * WIRED_AUDIO_PAIRS)

static bool read_file(const char *directory, const char *name, uint8_t *data, size_t size)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    FILE *file = fopen(path, "rb");
    if (!file) {
        return false;
    }
    const bool complete = fread(data, 1, size, file) == size;
    fclose(file);
    return complete;
}

static void write_file(const char *directory, const char *name, const uint8_t *data, size_t size)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    FILE *file = fopen(path, "wb");
    if (!file || fwrite(data, 1, size, file) != size || fclose(file) != 0) {
        fprintf(stderr, "Cannot write %s\n", path);
        exit(1);
    }
}

static bool read_picture(const char *directory, unsigned frame, unsigned lines, uint8_t *pixels)
{
    memset(pixels, 0, WIFI_ENC_PIXELS);
    for (unsigned packet = 0; packet < lines / WIRED_LINES; packet++) {
        char name[64];
        uint8_t data[WIRED_VIDEO_SIZE];
        snprintf(name, sizeof(name), "video_%04u_%04u.bin", frame, packet);
        if (!read_file(directory, name, data, sizeof(data))) {
            return false;
        }
        uint8_t *line = pixels + packet * WIRED_LINES * WIFI_ENC_WIDTH;
        for (unsigned i = 0; i < WIRED_LINES * WIFI_ENC_WIDTH / 2; i++) {
            line[2 * i] = data[WIRED_HEADER + i] & 15;
            line[2 * i + 1] = data[WIRED_HEADER + i] >> 4;
        }
    }
    return true;
}

static bool read_block(const char *directory, unsigned block, int16_t *pairs)
{
    for (unsigned half = 0; half < 2; half++) {
        char name[64];
        uint8_t data[WIRED_AUDIO_SIZE];
        snprintf(name, sizeof(name), "audio_%04u.bin", 2 * block + half);
        if (!read_file(directory, name, data, sizeof(data))) {
            return false;
        }
        for (unsigned i = 0; i < 2 * WIRED_AUDIO_PAIRS; i++) {
            const unsigned value = data[2 + 2 * i] | (unsigned)data[3 + 2 * i] << 8;
            pairs[half * 2 * WIRED_AUDIO_PAIRS + i] = (int16_t)value;
        }
    }
    return true;
}

int main(int argc, char **argv)
{
    static uint8_t pixels[WIFI_ENC_PIXELS];
    static uint8_t code[WIFI_ENC_CODE_MAX];
    int16_t pairs[2 * BLOCK_PAIRS];
    uint8_t packet[1452];
    char name[64];
    bool mono = false, half_rate = false;

    if (argc < 5) {
        fprintf(stderr, "Usage: %s <video dir> <audio dir> <output dir> <lines> [mono] [half_rate]\n", argv[0]);
        return 1;
    }
    const char *output = argv[3];
    const unsigned lines = (unsigned)atoi(argv[4]);
    for (int i = 5; i < argc; i++) {
        mono |= strcmp(argv[i], "mono") == 0;
        half_rate |= strcmp(argv[i], "half_rate") == 0;
    }
    if (lines == 0 || lines > WIFI_ENC_LINES) {
        fprintf(stderr, "Invalid number of lines: %s\n", argv[4]);
        return 1;
    }

    uint16_t number = 0;
    unsigned frame = 0;
    for (; read_picture(argv[1], frame, lines, pixels); frame++) {
        const size_t size = wifi_enc_picture(pixels, code);
        for (unsigned i = 0; i < wifi_enc_packet_count(size); i++) {
            const size_t bytes = wifi_enc_picture_packet(code, size, i, number++, (uint16_t)frame, lines, packet);
            snprintf(name, sizeof(name), "video_%04u_%04u.bin", frame, i);
            write_file(output, name, packet, bytes);
        }
    }

    unsigned block = 0;
    for (; read_block(argv[2], block, pairs); block++) {
        if (half_rate) {
            for (unsigned i = 0; i < BLOCK_PAIRS; i++) {
                pairs[i] = pairs[4 * (i / 2) + (i & 1)];
            }
        }
        unsigned first = 0;
        for (unsigned i = 0; first < (half_rate ? BLOCK_PAIRS / 2 : BLOCK_PAIRS); i++) {
            const size_t bytes = wifi_enc_sound(pairs, first, (uint16_t)block, mono, half_rate, 3, packet, &first);
            snprintf(name, sizeof(name), "audio_%04u_%02u.bin", block, i);
            write_file(output, name, packet, bytes);
        }
    }
    printf("%u pictures in %u packets, %u blocks of sound\n", frame, number, block);
    return frame && block ? 0 : 1;
}
