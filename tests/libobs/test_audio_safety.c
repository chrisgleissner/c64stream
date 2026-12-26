/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
/* Loud noise from misread data must never leave the plugin. This test links the
 * whole plugin, sends packets to its audio receiver over the loopback network,
 * and checks every sample that reaches OBS and the WAV file. All real sound is a
 * tone with a peak of 300. */
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "../network/wifi_stream_encoder.h"

#include "c64-audio.h"
#include "c64-audio-guard.h"
#include "c64-network.h"
#include "c64-network-buffer.h"
#include "c64-record.h"
#include "c64-stream-link.h"
#include "c64-types.h"
#include "c64-video.h"
#include "c64-wifi-audio.h"

#include <util/platform.h>

#include <arpa/inet.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { TONE_PEAK = 300 };
// No sample exceeds the tone, but where a stream of 24 kHz changes in a step: the
// filter that doubles its rate overshoots there.
static int g_margin;
#define MARGIN_24_KHZ 75

#define WIRED "127.0.0.2"
#define WIFI "127.0.0.3"
#define OTHER "127.0.0.4"

// ---------------------------------------------------------------- the output

static int g_expected = TONE_PEAK; // peak of the real sound
static volatile long g_peak;
static volatile long g_heard; // packets with sound

static int loudest(const int16_t *samples, size_t count)
{
    int peak = 0;
    for (size_t i = 0; i < count; i++) {
        peak = abs(samples[i]) > peak ? abs(samples[i]) : peak;
    }
    return peak;
}

// In place of the functions of libobs: OBS gets the sound here.
void obs_source_output_audio(obs_source_t *source, const struct obs_source_audio *audio)
{
    (void)source;
    assert(audio->format == AUDIO_FORMAT_16BIT && audio->speakers == SPEAKERS_STEREO);
    const int peak = loudest((const int16_t *)audio->data[0], 2U * audio->frames);
    if (peak > os_atomic_load_long(&g_peak)) {
        os_atomic_set_long(&g_peak, peak);
    }
    if (peak > TONE_PEAK / 2) {
        os_atomic_inc_long(&g_heard);
    }
}

// The clock of the plugin runs faster, so minutes of sound take seconds.
enum { SPEED = 8 };

uint64_t os_gettime_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return ((uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec) * SPEED;
}

void obs_source_output_video(obs_source_t *source, const struct obs_source_frame *frame)
{
    (void)source;
    (void)frame;
}

// --------------------------------------------------------------- the senders

static struct c64_source *g_ctx;
static int g_sockets[3];
static const char *const kAddresses[3] = {WIRED, WIFI, OTHER};
static struct sockaddr_in g_receiver;
static uint16_t g_plain_number;
static uint16_t g_block;
static uint32_t g_seed = 1;

static unsigned rnd(unsigned below)
{
    g_seed = g_seed * 1664525U + 1013904223U;
    return (g_seed >> 8) % below;
}

static void send_from(int who, const void *data, size_t size)
{
    assert(sendto(g_sockets[who], data, size, 0, (struct sockaddr *)&g_receiver, sizeof(g_receiver)) == (ssize_t)size);
}

// Waits for the time of the next Ethernet packet: 4 ms on the clock of the plugin.
static void tick(void)
{
    static uint64_t next;
    const uint64_t now = os_gettime_ns();
    if (next < now || next > now + 100000000ULL) {
        next = now;
    }
    next += 4000000ULL;
    while (os_gettime_ns() < next) {
        usleep(100);
    }
}

static int16_t tone(unsigned at)
{
    return (int16_t)lrint(TONE_PEAK * sin(at * 0.0785));
}

static void tone_packet(uint8_t packet[C64_AUDIO_PLAIN_SIZE])
{
    packet[0] = (uint8_t)g_plain_number;
    packet[1] = (uint8_t)(g_plain_number >> 8);
    for (unsigned i = 0; i < 192; i++) {
        const int16_t value = tone(g_plain_number * 192U + i);
        memcpy(packet + 2 + 4 * i, &value, 2);
        memcpy(packet + 4 + 4 * i, &value, 2);
    }
    g_plain_number++;
}

static void send_plain(int who)
{
    uint8_t packet[C64_AUDIO_PLAIN_SIZE];
    tone_packet(packet);
    send_from(who, packet, sizeof(packet));
}

static size_t tone_block(uint8_t *packet, bool mono, bool half_rate)
{
    int16_t pairs[768];
    unsigned next;
    for (unsigned i = 0; i < 768; i++) {
        pairs[i] = tone((g_block * 384U + i / 2) * (half_rate ? 2U : 1U));
    }
    return wifi_enc_sound(pairs, 0, g_block++, mono, half_rate, 1, packet, &next);
}

static void send_block(int who, bool mono, bool half_rate)
{
    uint8_t packet[1500];
    send_from(who, packet, tone_block(packet, mono, half_rate));
}

// Noise as quiet as the tone in a block that would have the length of an Ethernet packet, and so has one more byte.
// `cut` leaves that byte out.
static void send_block_of_771(int who, bool cut)
{
    uint8_t packet[1500];
    int16_t pairs[768];
    size_t size = 0;
    while (size != C64_AUDIO_PLAIN_SIZE + 1) {
        const unsigned level = 20 + rnd(40);
        for (unsigned i = 0; i < 768; i++) {
            pairs[i] = (int16_t)((int)rnd(2 * level + 1) - (int)level);
        }
        unsigned next;
        size = wifi_enc_sound(pairs, 0, g_block, false, false, 0, packet, &next);
    }
    g_block++;
    send_from(who, packet, cut ? C64_AUDIO_PLAIN_SIZE : size);
}

static void open_stream(int who)
{
    send_from(who, "\0\0", 2);
}

/* Something that is no sound, or not all of it. */
static void send_junk(int who)
{
    uint8_t packet[1500];
    size_t size = C64_AUDIO_PLAIN_SIZE;
    for (size_t i = 0; i < sizeof(packet); i++) {
        packet[i] = (uint8_t)rnd(256);
    }
    switch (rnd(9)) {
    case 0: // of any length
        size = 1 + rnd(sizeof(packet));
        break;
    case 1: // of the length of an Ethernet packet
        break;
    case 2: // the same, with the number that comes next
        packet[0] = (uint8_t)g_plain_number;
        packet[1] = (uint8_t)(g_plain_number >> 8);
        break;
    case 3: // a wired picture packet, and one cut to the length of sound
        size = rnd(2) ? C64_VIDEO_PACKET_SIZE : C64_AUDIO_PLAIN_SIZE;
        break;
    case 4: // a block that is cut
        size = tone_block(packet, false, false);
        size -= 1 + rnd(20);
        g_block--;
        break;
    case 5: // a block with more behind it
        size = tone_block(packet, false, false) + 1 + rnd(20);
        g_block--;
        break;
    case 6: // an Ethernet packet that is too short or too long
        tone_packet(packet);
        size = rnd(2) ? size - 1 - rnd(9) : size + 1 + rnd(9);
        g_plain_number--;
        break;
    case 7: // loud tone at an odd offset, as after a lost byte
        for (unsigned i = 0; i < 384; i++) {
            const int16_t value = (int16_t)(20000 * sin(i / 2 * 0.3));
            memcpy(packet + 3 + 2 * i, &value, 2);
        }
        break;
    default: // a sound format of a later firmware
        packet[2] |= 0x10;
        size = rnd(2) ? C64_AUDIO_PLAIN_SIZE : 5 + rnd(1400);
        break;
    }
    send_from(who, packet, size);
}

// ---------------------------------------------------------------- the plugin

/* What the source knows about the senders, as c64-link-control.c sets it. */
enum knowledge {
    LISTED,       // the device has named the source of our sound
    NOT_LISTED,   // it has not
    OLD_FIRMWARE, // it has no Wi-Fi streams
    NO_ANSWER,    // no request was possible
};

static void set_link(long link, enum knowledge knowledge)
{
    static const long rules[] = {C64_SOUND_LISTED, C64_SOUND_SILENT, C64_SOUND_ANY_WIRED, C64_SOUND_UNPROVEN};
    os_atomic_set_long(&g_ctx->active_link, link);
    g_ctx->socket_link = (c64_link_t)link;
    g_ctx->wifi_sender_ip = knowledge == LISTED ? inet_addr(WIFI) : 0;
    (void)os_atomic_set_long(&g_ctx->sound_senders.wired_ip,
                             (long)(knowledge == LISTED && link == C64_LINK_ETHERNET ? inet_addr(WIRED) : 0));
    (void)os_atomic_set_long(&g_ctx->sound_senders.wifi_ip,
                             (long)(knowledge == LISTED && link == C64_LINK_WIFI ? inet_addr(WIFI) : 0));
    (void)os_atomic_set_long(&g_ctx->sound_senders.rule, rules[knowledge]);
}

static void start_threads(void)
{
    g_ctx->audio_socket = c64_create_udp_socket(0, NULL);
    assert(g_ctx->audio_socket != INVALID_SOCKET_VALUE);
    socklen_t length = sizeof(g_receiver);
    assert(getsockname(g_ctx->audio_socket, (struct sockaddr *)&g_receiver, &length) == 0);
    g_receiver.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_ctx->last_video_packet_time = os_gettime_ns();
    os_atomic_set_bool(&g_ctx->thread_active, true);
    assert(pthread_create(&g_ctx->audio_thread, NULL, audio_thread_func, g_ctx) == 0);
    assert(pthread_create(&g_ctx->video_processor_thread, NULL, c64_video_processor_thread_func, g_ctx) == 0);
}

static void stop_threads(void)
{
    os_sleep_ms(60); // all that was sent is played
    os_atomic_set_bool(&g_ctx->thread_active, false);
    pthread_join(g_ctx->audio_thread, NULL);
    pthread_join(g_ctx->video_processor_thread, NULL);
    close(g_ctx->audio_socket);
    g_ctx->audio_socket = INVALID_SOCKET_VALUE;
}

static void set_up(void)
{
    g_ctx = calloc(1, sizeof(*g_ctx));
    pthread_mutex_init(&g_ctx->config_mutex, NULL);
    pthread_mutex_init(&g_ctx->palette_mutex, NULL);
    pthread_mutex_init(&g_ctx->stream_start_mutex, NULL);
    pthread_mutex_init(&g_ctx->assembly_mutex, NULL);
    pthread_mutex_init(&g_ctx->av_sync_mutex, NULL);
    c64_record_init(g_ctx);
    char folder[] = "/tmp/c64-audio-safety-XXXXXX";
    assert(mkdtemp(folder));
    strcpy(g_ctx->save_folder, folder);
    g_ctx->video_socket = g_ctx->audio_socket = INVALID_SOCKET_VALUE;
    g_ctx->network_buffer = c64_network_buffer_create();
    c64_network_buffer_set_delay(g_ctx->network_buffer, 5, 5);
    g_ctx->audio_fifo.capacity = 2048;
    g_ctx->audio_fifo.entries = calloc(2048, sizeof(*g_ctx->audio_fifo.entries));
    g_ctx->video_fifo.capacity = 16;
    g_ctx->video_fifo.entries = calloc(16, sizeof(*g_ctx->video_fifo.entries));
    g_ctx->width = 384;
    g_ctx->height = 272;
    g_ctx->expected_fps = 50;
    g_ctx->frame_interval_ns = 20000000;
    g_ctx->wifi_settings.frame_interval = 1;
    for (int i = 0; i < 3; i++) {
        struct sockaddr_in from = {.sin_family = AF_INET, .sin_addr.s_addr = inet_addr(kAddresses[i])};
        g_sockets[i] = socket(AF_INET, SOCK_DGRAM, 0);
        assert(bind(g_sockets[i], (struct sockaddr *)&from, sizeof(from)) == 0);
    }
    os_atomic_set_long(&g_peak, 0);
    os_atomic_set_long(&g_heard, 0);
    g_margin = 0;
    g_expected = TONE_PEAK;
    g_ctx->record_video = true;
    assert(c64_start_video_recording(g_ctx));
    start_threads();
}

static int peak_of_recording(void)
{
    char name[1100];
    snprintf(name, sizeof(name), "%s/audio.wav", g_ctx->session_folder);
    c64_stop_video_recording(g_ctx);
    FILE *file = fopen(name, "rb");
    assert(file && fseek(file, 44, SEEK_SET) == 0);
    static int16_t samples[384];
    int peak = 0;
    size_t count;
    while ((count = fread(samples, 2, 384, file)) > 0) {
        const int now = loudest(samples, count);
        peak = now > peak ? now : peak;
    }
    fclose(file);
    return peak;
}

// How much of the sound has to be heard.
enum { NOTHING = 0, SOUND = 1, ANYTHING = 2 };

static void tear_down(const char *what, int expected)
{
    stop_threads();
    const int recorded = peak_of_recording();
    printf("%s: peak %ld, recorded %d, packets with sound %ld, refused %ld\n", what, os_atomic_load_long(&g_peak),
           recorded, os_atomic_load_long(&g_heard), g_ctx->audio_refused);
    assert(os_atomic_load_long(&g_peak) <= g_expected + g_margin);
    assert(recorded <= g_expected + g_margin);
    assert(expected != SOUND || os_atomic_load_long(&g_heard) > 20);
    assert(expected != NOTHING || os_atomic_load_long(&g_heard) == 0);
    for (int i = 0; i < 3; i++) {
        close(g_sockets[i]);
    }
    c64_network_buffer_destroy(g_ctx->network_buffer);
    free(g_ctx->audio_fifo.entries);
    free(g_ctx->video_fifo.entries);
    char command[1100];
    snprintf(command, sizeof(command), "rm -r '%s'", g_ctx->save_folder);
    assert(system(command) == 0);
    free(g_ctx);
}

// ----------------------------------------------------------------- the cases

/* Both streams arrive, whatever the source knows about them, and junk between
 * them. */
static void every_link_with_everything_arriving(void)
{
    static const struct {
        const char *what;
        long link;
        enum knowledge knowledge;
        int sound;
    } cases[] = {
        {"Ethernet", C64_LINK_ETHERNET, LISTED, SOUND},
        {"Wi-Fi", C64_LINK_WIFI, LISTED, SOUND},
        {"Ethernet, sender not listed", C64_LINK_ETHERNET, NOT_LISTED, NOTHING},
        {"Wi-Fi, sender not listed", C64_LINK_WIFI, NOT_LISTED, NOTHING},
        // Until the first junk of another length comes from the same address.
        {"Ethernet, no answer", C64_LINK_ETHERNET, NO_ANSWER, ANYTHING},
        {"no link", C64_LINK_NONE, NO_ANSWER, ANYTHING},
    };
    for (int i = 0; i < 12; i++) {
        char what[80];
        set_up();
        g_margin = i >= 6 ? MARGIN_24_KHZ : 0;
        set_link(cases[i % 6].link, cases[i % 6].knowledge);
        g_ctx->expected_peer_ip_set = i >= 6;
        g_ctx->expected_peer_ip = inet_addr(WIFI);
        g_ctx->expected_peer_alt_ip_set = true;
        g_ctx->expected_peer_alt_ip = inet_addr(WIRED);
        open_stream(1);
        for (int n = 0; n < 1500; n++) {
            tick();
            send_plain(0);
            if (n % 2 == 0) {
                n % 20 ? send_block(1, n % 3 == 0, i >= 6 && n % 200 > 100) : send_block_of_771(1, false);
            }
            if (rnd(3) == 0) {
                send_junk((int)rnd(3));
            }
        }
        snprintf(what, sizeof(what), "%s, device %s", cases[i % 6].what, i >= 6 ? "known" : "unknown");
        tear_down(what, cases[i % 6].sound);
    }
}

/* Firmware without Wi-Fi streams, and a source that can ask nothing: the wired
 * stream alone, with junk from elsewhere. */
static void a_wired_device_without_the_list_is_heard(void)
{
    for (int i = 0; i < 2; i++) {
        set_up();
        set_link(i ? C64_LINK_NONE : C64_LINK_ETHERNET, i ? NO_ANSWER : OLD_FIRMWARE);
        for (int n = 0; n < 1500; n++) {
            tick();
            send_plain(0);
            if (rnd(3) == 0) {
                send_junk(1 + (int)rnd(2));
            }
        }
        tear_down(i ? "wired, no answer" : "wired, old firmware", SOUND);
    }
}

static void changes_of_the_link(void)
{
    set_up();
    g_margin = MARGIN_24_KHZ;
    for (int n = 0; n < 6000; n++) {
        tick();
        if (n % 150 == 0) {
            set_link((long)rnd(3), rnd(4) ? LISTED : NOT_LISTED); // late: the old packets go on
        }
        const int phase = n / 500 % 4;
        if (phase != 1) {
            send_plain(0);
        }
        if (phase != 3 && n % 2 == 0) {
            n % 30 ? send_block(1, rnd(2), n / 1000 % 2) : send_block_of_771(1, false);
        }
        if (n % 700 == 0) {
            open_stream(1);
            g_block = (uint16_t)rnd(65536); // the stream starts again
        }
        if (n % 900 == 0) {
            g_plain_number = (uint16_t)rnd(65536);
        }
    }
    tear_down("changes of the link", SOUND);
}

/* Wired tones of 1,067 Hz and 1,333 Hz. One packet in 15 and in 3 begins like
 * Wi-Fi sound. Those of the second one follow its format to the last byte, and
 * only their length of 770 bytes says that they are none. */
static const struct {
    int peak;
    int period;
} kTones[] = {{8000, 45}, {7550, 36}};

static size_t loud_tone_packet(uint8_t packet[C64_AUDIO_PLAIN_SIZE], unsigned number, int peak, int period)
{
    packet[0] = (uint8_t)number;
    packet[1] = (uint8_t)(number >> 8);
    for (unsigned i = 0; i < 384; i++) {
        const int16_t value = (int16_t)lrint(peak * sin(2 * 3.14159265358979 * (number * 192U + i / 2) / period));
        memcpy(packet + 2 + 2 * i, &value, 2);
    }
    return C64_AUDIO_PLAIN_SIZE;
}

static void a_loud_wired_tone_loses_no_packet(void)
{
    enum { COUNT = 3000 };
    uint8_t packet[C64_AUDIO_PLAIN_SIZE];
    struct c64_wifi_audio_block block;
    for (int i = 0; i < 4; i++) {
        const int late = i / 2;
        set_up();
        g_expected = late ? 0 : kTones[i % 2].peak;
        set_link(late ? C64_LINK_WIFI : C64_LINK_ETHERNET, LISTED);
        for (unsigned n = 0; n < COUNT; n++) {
            tick();
            send_from(0, packet, loud_tone_packet(packet, n, kTones[i % 2].peak, kTones[i % 2].period));
            assert(!c64_wifi_audio_decode(packet, sizeof(packet), &block));
        }
        stop_threads();
        // The first two only confirm that a stream begins.
        assert(os_atomic_load_long(&g_heard) == (late ? 0 : COUNT - 2));
        assert(g_ctx->audio_refused == 0 && g_ctx->audio_timeline.packets_lost == 0);
        start_threads();
        tear_down(late ? "late wired tone on Wi-Fi" : "loud wired tone", late ? NOTHING : SOUND);
    }
}

/* Wi-Fi packets that were damaged: one bit, a wrong format, or cut to the length
 * of an Ethernet packet. On both links, for they can also be late. */
static void damaged_blocks_are_silent(void)
{
    for (int link = 0; link < 2; link++) {
        set_up();
        set_link(link ? C64_LINK_WIFI : C64_LINK_ETHERNET, LISTED);
        int passed = 0;
        for (int n = 0; n < 6000; n++) {
            uint8_t packet[1500];
            int16_t pairs[768];
            struct c64_wifi_audio_block block;
            tick();
            if (link == 0) {
                send_plain(0);
            }
            const unsigned level = 20 + rnd(60);
            for (unsigned i = 0; i < 768; i++) {
                pairs[i] = (int16_t)((int)rnd(2 * level + 1) - (int)level);
            }
            unsigned next;
            size_t size = wifi_enc_sound(pairs, 0, g_block++, false, false, 0, packet, &next);
            const unsigned what = rnd(4);
            if (what == 0) {
                packet[2] |= 0x10;
            } else if (what == 1 && size > C64_AUDIO_PLAIN_SIZE) {
                size = C64_AUDIO_PLAIN_SIZE;
            } else if (what == 2) {
                packet[2 + rnd((unsigned)size - 2)] ^= (uint8_t)(1U << rnd(8));
                if (c64_wifi_audio_decode(packet, size, &block)) {
                    // Another valid packet. Only the checksum of UDP tells: the
                    // network drops it before any program gets it.
                    passed++;
                    continue;
                }
            }
            send_from(1, packet, size);
        }
        printf("%d packets with one wrong bit are valid ones; ", passed);
        assert(os_atomic_load_long(&g_peak) > 20);
        tear_down(link ? "damaged packets on Wi-Fi" : "damaged late packets on Ethernet", link ? ANYTHING : SOUND);
    }
}

/* The Ethernet stream alone, with everything that can go wrong on its way. */
static void lost_late_and_repeated_packets(void)
{
    set_up();
    set_link(C64_LINK_ETHERNET, LISTED);
    uint8_t late[C64_AUDIO_PLAIN_SIZE];
    for (int n = 0; n < 4000; n++) {
        tick();
        const unsigned what = rnd(20);
        if (what == 0) {
            g_plain_number = (uint16_t)(g_plain_number + rnd(40)); // lost
        } else if (what == 1) {
            tone_packet(late);
            send_plain(0);
            send_from(0, late, sizeof(late));
        } else if (what == 2) {
            g_plain_number--;
        }
        if (n % 1000 == 500) {
            c64_network_buffer_set_delay(g_ctx->network_buffer, rnd(100), rnd(100));
        }
        send_plain(0);
    }
    tear_down("lost, late and repeated packets", SOUND);
}

static void restarts_and_other_devices(void)
{
    set_up();
    for (int round = 0; round < 12; round++) {
        stop_threads();
        start_threads();
        set_link(C64_LINK_ETHERNET, round % 3 ? OLD_FIRMWARE : LISTED);
        (void)os_atomic_set_long(&g_ctx->handover_sound_senders.wifi_ip, (long)inet_addr(WIFI));
        (void)os_atomic_set_long(&g_ctx->handover_sound_senders.rule, C64_SOUND_LISTED);
        g_ctx->expected_peer_ip_set = true;
        g_ctx->expected_peer_ip = inet_addr(round % 3 ? OTHER : WIRED);
        g_ctx->expected_peer_alt_ip_set = false;
        g_ctx->handover_peer_ip = inet_addr(WIFI);
        g_ctx->handover_peer_ip_set = true; // the previous device goes on over Wi-Fi
        for (int n = 0; n < 200; n++) {
            tick();
            n % 10 ? send_block(1, false, false) : send_block_of_771(1, false);
            if (n > 100) {
                send_plain(round % 3 ? 2 : 0);
            }
            if (rnd(4) == 0) {
                send_junk((int)rnd(3));
            }
        }
    }
    tear_down("restarts and another device", SOUND);
}

/* Both interfaces of a device can have the same address. Its Wi-Fi sound goes on
 * for a while after a change to Ethernet, to the port that was used for it. */
static void late_sound_from_the_same_address_is_silent(void)
{
    set_up();
    for (int round = 0; round < 10; round++) {
        set_link(C64_LINK_WIFI, LISTED);
        (void)os_atomic_set_long(&g_ctx->sound_senders.wifi_ip, (long)inet_addr(WIRED));
        for (int n = 0; n < 200; n++) {
            tick();
            send_block(0, false, false);
        }
        const struct sockaddr_in wifi_port = g_receiver;
        stop_threads();
        start_threads();
        const struct sockaddr_in wired_port = g_receiver;
        assert(wifi_port.sin_port != wired_port.sin_port);
        set_link(C64_LINK_ETHERNET, LISTED);
        for (int n = 0; n < 200; n++) {
            tick();
            send_plain(0);
            g_receiver = wifi_port;
            send_block_of_771(0, true);
            g_receiver = wired_port;
        }
        stop_threads();
        start_threads();
    }
    tear_down("late sound from the same address", SOUND);
}

static void junk_alone_is_silent(void)
{
    static const long links[] = {C64_LINK_NONE, C64_LINK_ETHERNET, C64_LINK_WIFI};
    for (int i = 0; i < 12; i++) {
        set_up();
        set_link(links[i % 3], (enum knowledge)(i / 3));
        for (int n = 0; n < 8000; n++) {
            if (n % 8 == 0) {
                tick();
            }
            send_junk((int)rnd(3));
        }
        tear_down("junk alone", NOTHING);
    }
}

/* A stream that is no sound but looks like one in all its numbers. */
static void coded_data_with_right_numbers_is_silent(void)
{
    set_up();
    set_link(C64_LINK_ETHERNET, LISTED);
    for (int n = 0; n < 3000; n++) {
        tick();
        uint8_t packet[C64_AUDIO_PLAIN_SIZE];
        for (size_t i = 2; i < sizeof(packet); i++) {
            packet[i] = (uint8_t)rnd(256);
        }
        packet[0] = (uint8_t)n;
        packet[1] = (uint8_t)(n >> 8);
        send_from(0, packet, sizeof(packet));
    }
    assert(os_atomic_load_long(&g_heard) == 0);
    tear_down("coded data with right numbers", NOTHING);
}

/* A write that ends within a sample must not shift the rest of the recording. */
static void a_full_disk_keeps_the_samples_whole(void)
{
    set_up();
    set_link(C64_LINK_ETHERNET, LISTED);
    signal(SIGXFSZ, SIG_IGN);
    struct rlimit limit;
    assert(getrlimit(RLIMIT_FSIZE, &limit) == 0);
    const rlim_t before = limit.rlim_cur;
    for (int n = 0; n < 1500; n++) {
        tick();
        if (n == 200 || n == 700) {
            limit.rlim_cur = n == 200 ? 200001 : before;
            assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
        }
        send_plain(0);
    }
    assert(os_atomic_load_long(&g_ctx->record_write_drops) > 0);
    tear_down("recording on a full disk", SOUND);
}

/* Data that has got behind the receiver in any other way than through its
 * checks: slots that are read late, half written or of another size. */
static void unsealed_data_is_silent(void)
{
    set_up();
    stop_threads();
    uint8_t packet[C64_VIDEO_PACKET_SIZE];
    for (int n = 0; n < 5000; n++) {
        uint8_t plain[C64_AUDIO_PLAIN_SIZE];
        uint8_t sealed[C64_AUDIO_SEALED_SIZE];
        tone_packet(plain);
        c64_audio_seal(plain, sealed);
        assert(c64_audio_guard_allows(sealed, sizeof(sealed)));
        // A loud packet over a part of this one.
        const size_t from = rnd(sizeof(sealed));
        for (size_t i = from; i < sizeof(sealed) && i < from + 400; i += 2) {
            sealed[i] ^= 0x7F;
        }
        assert(!c64_audio_seal_intact(sealed, sizeof(sealed)));
        c64_process_audio_packet(g_ctx, sealed, sizeof(sealed), os_gettime_ns());
        for (size_t i = 0; i < sizeof(packet); i++) {
            packet[i] = (uint8_t)rnd(256);
        }
        c64_process_audio_packet(g_ctx, packet, n % 2 ? sizeof(sealed) : rnd(sizeof(packet)), os_gettime_ns());
    }
    memset(packet, 0, sizeof(packet));
    assert(!c64_audio_guard_allows(packet, C64_AUDIO_SEALED_SIZE)); // an empty slot
    start_threads();
    tear_down("unsealed data", NOTHING);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    every_link_with_everything_arriving();
    a_wired_device_without_the_list_is_heard();
    changes_of_the_link();
    a_loud_wired_tone_loses_no_packet();
    damaged_blocks_are_silent();
    lost_late_and_repeated_packets();
    restarts_and_other_devices();
    late_sound_from_the_same_address_is_silent();
    junk_alone_is_silent();
    coded_data_with_right_numbers_is_silent();
    a_full_disk_keeps_the_samples_whole();
    unsealed_data_is_silent();
    printf("All audio safety tests passed\n");
    return 0;
}
