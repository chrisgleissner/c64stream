/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

/* Everything that arrives from the network for a stream over Wi-Fi: picture
 * packets, sound packets and the list of streams. An input is a sequence of
 * records of one byte for the kind, two bytes for the size and the data. */

#include "c64-rest-client.h"
#include "c64-wifi-audio.h"
#include "c64-wifi-video.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WIRED_VIDEO_SIZE 780
#define WIRED_AUDIO_SIZE 770

bool c64_debug_logging = false;

static struct c64_wifi_video g_video;
static struct c64_wifi_audio g_audio;

static void require(bool condition)
{
    if (!condition) {
        abort();
    }
}

static void take_sound(void *opaque, const uint8_t *packet, size_t size)
{
    volatile uint8_t *sum = opaque;
    require(size == WIRED_AUDIO_SIZE);
    for (size_t i = 0; i < size; i++) {
        *sum ^= packet[i];
    }
}

static void feed_video(const uint8_t *data, size_t size)
{
    if (c64_wifi_video_feed(&g_video, data, size) != C64_WIFI_VIDEO_PICTURE) {
        return;
    }
    const unsigned count = c64_wifi_video_packet_count(&g_video);
    require(count == 60 || count == 68);
    uint8_t *packet = malloc(WIRED_VIDEO_SIZE);
    for (unsigned i = 0; i < count; i++) {
        require(c64_wifi_video_make_packet(&g_video, i, packet, WIRED_VIDEO_SIZE));
    }
    require(!c64_wifi_video_make_packet(&g_video, count, packet, WIRED_VIDEO_SIZE));
    free(packet);
}

static void parse_list(const uint8_t *data, size_t size)
{
    c64_rest_stream_t streams[2];
    size_t count = 0;
    char *text = malloc(size + 1);
    memcpy(text, data, size);
    text[size] = '\0';
    if (c64_rest_parse_streams(text, streams, 2, &count)) {
        require(count <= 2);
    }
    free(text);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    // Fields that a picture packet has to have before its code is looked at.
    static const uint8_t header[] = {0x80, 0x01, 0, 4, 2, 0};
    static struct c64_wifi_video fresh; // its tables take longer to make than to copy
    static bool made = false;
    uint8_t sum = 0;
    if (!made) {
        c64_wifi_video_init(&fresh);
        made = true;
    }
    g_video = fresh;
    c64_wifi_audio_init(&g_audio, take_sound, &sum);
    while (size > 3) {
        const uint8_t kind = data[0] % 4;
        size_t length = data[1] | (size_t)data[2] << 8;
        data += 3;
        size -= 3;
        length = length > size ? size : length;
        // An allocation of the exact size, so that a read beyond it is found.
        uint8_t *packet = malloc(length ? length : 1);
        memcpy(packet, data, length);
        if (kind == 1 && length >= C64_WIFI_VIDEO_HEADER_SIZE) {
            const uint8_t half_lines = packet[8] % 8; // a small picture, which decodes fast
            memcpy(packet + 6, header, sizeof(header));
            packet[8] = half_lines;
        }
        if (kind < 2) {
            feed_video(packet, length);
        } else if (kind == 2) {
            (void)c64_wifi_audio_feed(&g_audio, packet, length);
        } else {
            parse_list(packet, length);
        }
        free(packet);
        data += length;
        size -= length;
    }
    return 0;
}
