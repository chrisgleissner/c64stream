/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

/* Streams over Ethernet and Wi-Fi: the link control with the real REST client
 * against an in-process fake device (fake_wifi_device.h). */

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "c64-link-control.h"
#include "c64-ingest-filter.h"
#include "c64-rest-client.h"
#include "c64-stream-control.h"
#include "c64-types.h"
#include "fake_wifi_device.h"

#include <curl/curl.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>

bool c64_debug_logging = false;

#define S 1000000000ULL
#define VIDEO_DEST "192.0.2.10:21000"
#define AUDIO_DEST "192.0.2.10:21001"
#define HOST "192.0.2.20"
#define RUN_TEST(name)                              \
    do {                                            \
        printf("Running test: %s ... ", #name);     \
        name();                                     \
        printf("OK\n");                             \
    } while (0)

// --- What the plugin provides otherwise. ---

static int g_scheduled;
static int g_refreshes;
static int g_legacy_calls;
static char g_reachable[128]; // addresses that answer, separated by spaces

void c64_schedule_retry_task(struct c64_source *context, const char *reason)
{
    (void)context;
    (void)reason;
    g_scheduled++;
}

void c64_source_request_properties_refresh(struct c64_source *context)
{
    (void)context;
    g_refreshes++;
}

bool c64_send_control_command_to(const char *host, uint32_t control_port, bool enable, uint8_t stream_id,
                                 const char *destination)
{
    (void)host;
    (void)control_port;
    (void)enable;
    (void)stream_id;
    (void)destination;
    g_legacy_calls++;
    return true;
}

bool c64_test_connectivity_any(const char *host, const uint32_t *ports, size_t port_count, int timeout_ms)
{
    assert(port_count == 2 && ports[0] == 80 && timeout_ms > 0);
    return strstr(g_reachable, host) != NULL;
}

const char *obs_module_text(const char *key)
{
    return key;
}

// --- Fixture. ---

static fake_wifi_device_t g_device;
static struct c64_source *g_ctx;

static void set_up_with(c64_connection_t connection)
{
    assert(fake_wifi_start(&g_device));
    g_scheduled = g_refreshes = g_legacy_calls = 0;
    snprintf(g_reachable, sizeof(g_reachable), "%s", HOST);
    g_ctx = calloc(1, sizeof(*g_ctx));
    pthread_mutex_init(&g_ctx->config_mutex, NULL);
    pthread_mutex_init(&g_ctx->palette_mutex, NULL);
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u", g_device.port);
    g_ctx->rest_client = c64_rest_client_create(url, NULL);
    assert(g_ctx->rest_client);
    snprintf(g_ctx->ip_address, sizeof(g_ctx->ip_address), "%s", HOST);
    g_ctx->control_port = 64;
    g_ctx->frame_interval_ns = 20000000ULL;
    g_ctx->expected_peer_ip_set = true;
    inet_pton(AF_INET, HOST, (void *)&g_ctx->expected_peer_ip);
    g_ctx->connection = connection;
    snprintf(g_ctx->wifi_settings.channel_mode, sizeof(g_ctx->wifi_settings.channel_mode), "auto");
    g_ctx->wifi_settings.sample_rate = 48000;
    g_ctx->wifi_settings.frame_interval = 1;
    c64_link_init(g_ctx);
}

static void set_up(void)
{
    set_up_with(C64_CONNECTION_AUTOMATIC);
}

static void tear_down(void)
{
    c64_rest_client_destroy(g_ctx->rest_client);
    pthread_mutex_destroy(&g_ctx->config_mutex);
    pthread_mutex_destroy(&g_ctx->palette_mutex);
    free(g_ctx);
    fake_wifi_stop(&g_device);
}

static bool start_streams(void)
{
    const bool started = c64_link_start_video(g_ctx, HOST, 64, VIDEO_DEST, AUDIO_DEST) &&
                         c64_link_start_audio(g_ctx, HOST, 64, AUDIO_DEST);
    g_ctx->streaming = started;
    g_ctx->last_video_packet_time = started ? os_gettime_ns() : 0;
    return started;
}

static bool receives(int link, int kind, const char *destination)
{
    char receiver[64];
    fake_wifi_receiver(&g_device, link, kind, receiver, sizeof(receiver));
    return !strcmp(receiver, destination);
}

static void start_on_wifi(void)
{
    FAKE_SET(&g_device, wired_status, 503);
    assert(start_streams());
    assert(g_ctx->active_link == C64_LINK_WIFI);
}

static bool status_is(c64_link_status_t status)
{
    return os_atomic_load_long(&g_ctx->link_status) == (long)status;
}

static struct sockaddr_in sender(const char *ip)
{
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    inet_pton(AF_INET, ip, &address.sin_addr);
    return address;
}

// The device accepted a start this long ago, and no picture has come since.
static void silence_for(uint64_t ns)
{
    g_ctx->last_video_packet_time = os_gettime_ns() - ns - S;
    g_ctx->link_started_ns = os_gettime_ns() - ns;
}

// The picture stopped this long ago, after a stream that ran well.
static void outage_for(uint64_t ns)
{
    g_ctx->last_video_packet_time = os_gettime_ns() - ns;
    g_ctx->link_started_ns = g_ctx->last_video_packet_time - 60 * S;
}

// --- Choice of the link. ---

static void ethernet_is_used_without_any_wifi_request(void)
{
    set_up();
    assert(start_streams());
    assert(g_ctx->active_link == C64_LINK_ETHERNET);
    assert(status_is(C64_LINK_STATUS_ETHERNET));
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, VIDEO_DEST));
    assert(receives(FAKE_ETHERNET, FAKE_AUDIO, AUDIO_DEST));
    // The same two requests as for a device without Wi-Fi streams.
    assert(g_device.requests == 2);
    tear_down();
}

static void refused_ethernet_falls_back_to_wifi_in_the_same_start(void)
{
    static const int refusals[] = {503, 500, 404};
    for (size_t i = 0; i < sizeof(refusals) / sizeof(refusals[0]); i++) {
        set_up();
        FAKE_SET(&g_device, wired_status, refusals[i]);
        assert(start_streams());
        assert(status_is(C64_LINK_STATUS_WIFI));
        assert(receives(FAKE_WIFI, FAKE_VIDEO, VIDEO_DEST));
        assert(receives(FAKE_WIFI, FAKE_AUDIO, AUDIO_DEST));
        assert(g_legacy_calls == 0);
        // The stream comes from the Wi-Fi address, which the receivers now accept.
        const struct sockaddr_in wifi = sender(FAKE_WIFI_IP);
        assert(c64_packet_from_expected_peer(g_ctx, &wifi));
        assert(c64_audio_packet_is_wifi(g_ctx, &wifi));
        assert(fake_wifi_logged(&g_device, "video:start_wifi?ip=" VIDEO_DEST "&frame_interval=1&palette=0\n") == 1);
        assert(fake_wifi_logged(&g_device,
                                "audio:start_wifi?ip=" AUDIO_DEST "&channel_mode=auto&sample_rate=48000\n") == 1);
        tear_down();
    }
}

static void options_reach_the_device(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    g_ctx->wifi_settings = (struct c64_wifi_settings){"mono", 24000, 3, true};
    assert(start_streams());
    assert(fake_wifi_logged(&g_device, "&frame_interval=3&palette=1\n") == 1);
    assert(fake_wifi_logged(&g_device, "&channel_mode=mono&sample_rate=24000\n") == 1);
    // The wired stream is left alone.
    assert(fake_wifi_logged(&g_device, "video:start?") == 0);
    // Follow device needs the palette packets, whatever the option says.
    g_ctx->wifi_settings.palette = false;
    g_ctx->follow_device_palette = true;
    assert(start_streams());
    assert(fake_wifi_logged(&g_device, "&palette=1\n") == 2);
    tear_down();
}

static void explicit_ethernet_never_uses_wifi(void)
{
    set_up_with(C64_CONNECTION_ETHERNET);
    FAKE_SET(&g_device, wired_status, 503);
    assert(!start_streams());
    assert(status_is(C64_LINK_STATUS_ETHERNET_DOWN));
    assert(fake_wifi_logged(&g_device, "wifi") == 0);
    assert(fake_wifi_logged(&g_device, "GET") == 0);
    tear_down();
}

static void failures_are_told_apart(void)
{
    static const struct {
        bool api;
        int list_status;
        int wifi_status;
        c64_link_status_t expected;
    } cases[] = {
        {false, 0, 200, C64_LINK_STATUS_WIFI_UNSUPPORTED}, {true, 0, 501, C64_LINK_STATUS_WIFI_NO_HARDWARE},
        {true, 0, 503, C64_LINK_STATUS_WIFI_DOWN},         {true, 0, 404, C64_LINK_STATUS_WIFI_UNREACHABLE},
        {true, 0, 400, C64_LINK_STATUS_WIFI_FAILED},       {true, 0, 500, C64_LINK_STATUS_WIFI_FAILED},
        {true, 500, 200, C64_LINK_STATUS_WIFI_FAILED},     {true, 403, 200, C64_LINK_STATUS_PASSWORD},
        {true, 401, 200, C64_LINK_STATUS_PASSWORD},        {true, 0, 403, C64_LINK_STATUS_PASSWORD},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        set_up_with(C64_CONNECTION_WIFI);
        FAKE_SET(&g_device, has_wifi_api, cases[i].api);
        FAKE_SET(&g_device, list_status, cases[i].list_status);
        FAKE_SET(&g_device, wifi_status, cases[i].wifi_status);
        assert(!start_streams());
        assert(status_is(cases[i].expected));
        // The next attempts wait without a request.
        fake_wifi_clear_log(&g_device);
        for (int attempt = 0; attempt < 5; attempt++) {
            assert(!start_streams());
        }
        assert(g_device.requests == 0);
        assert(g_refreshes == 1);
        // Later the device is asked again.
        g_ctx->stream_link.wifi_retry_at_ns = 0;
        FAKE_SET(&g_device, has_wifi_api, true);
        FAKE_SET(&g_device, list_status, 0);
        FAKE_SET(&g_device, wifi_status, 200);
        assert(start_streams());
        assert(status_is(C64_LINK_STATUS_WIFI));
        tear_down();
    }
}

static void failed_sound_start_is_reported(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    FAKE_SET(&g_device, audio_status, 503);
    assert(!start_streams());
    assert(status_is(C64_LINK_STATUS_WIFI_DOWN));
    tear_down();
}

static void old_firmware_keeps_ethernet(void)
{
    set_up();
    FAKE_SET(&g_device, has_wifi_api, false);
    FAKE_SET(&g_device, wired_status, 500);
    assert(!start_streams());
    assert(status_is(C64_LINK_STATUS_WIFI_UNSUPPORTED));
    FAKE_SET(&g_device, wired_status, 200);
    fake_wifi_clear_log(&g_device);
    assert(start_streams());
    assert(status_is(C64_LINK_STATUS_ETHERNET));
    assert(g_device.requests == 2);
    tear_down();
}

static void legacy_control_cannot_start_wifi(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    g_ctx->stream_control_transport = C64_STREAM_TRANSPORT_LEGACY;
    assert(!start_streams());
    assert(status_is(C64_LINK_STATUS_WIFI_NEEDS_REST));
    assert(g_device.requests == 0);
    tear_down();
}

static void device_without_an_answer_says_nothing_about_wifi(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    c64_rest_client_retarget(g_ctx->rest_client, "http://127.0.0.1:1", NULL);
    assert(!start_streams());
    assert(status_is(C64_LINK_STATUS_IDLE));
    assert(!g_ctx->stream_link.wifi_retry_at_ns);
    assert(!c64_link_stream_is_healthy(g_ctx, VIDEO_DEST));
    tear_down();
}

static void a_wrong_password_is_told(void)
{
    static const int answers[] = {401, 403};
    static const c64_connection_t settings[] = {C64_CONNECTION_AUTOMATIC, C64_CONNECTION_ETHERNET, C64_CONNECTION_WIFI};
    for (int i = 0; i < 6; i++) {
        set_up_with(settings[i % 3]);
        FAKE_SET(&g_device, wired_status, answers[i / 3]);
        FAKE_SET(&g_device, wifi_status, answers[i / 3]);
        FAKE_SET(&g_device, list_status, answers[i / 3]);
        char text[128];
        assert(!start_streams());
        assert(!strcmp(c64_link_status_text(g_ctx, text, sizeof(text)), "LinkStatusPassword"));
        assert(g_legacy_calls == 0);
        // The right one is entered.
        FAKE_SET(&g_device, wired_status, 200);
        FAKE_SET(&g_device, wifi_status, 200);
        FAKE_SET(&g_device, list_status, 0);
        g_ctx->stream_link.wifi_retry_at_ns = 0;
        assert(start_streams());
        assert(status_is(settings[i % 3] == C64_CONNECTION_WIFI ? C64_LINK_STATUS_WIFI : C64_LINK_STATUS_ETHERNET));
        tear_down();
    }
}

static void receive_only_source_sends_nothing(void)
{
    set_up();
    assert(c64_link_start_video(g_ctx, "0.0.0.0", 64, VIDEO_DEST, AUDIO_DEST));
    assert(c64_link_start_audio(g_ctx, "0.0.0.0", 64, AUDIO_DEST));
    assert(g_device.requests == 0);
    assert(g_ctx->active_link == C64_LINK_NONE);
    tear_down();
}

// --- Another receiver. ---

static void stream_of_another_receiver_is_not_taken_silently(void)
{
    for (int kind = 0; kind < 2; kind++) {
        set_up_with(C64_CONNECTION_WIFI);
        fake_wifi_set_receiver(&g_device, FAKE_WIFI, kind, "192.0.2.99:11000");
        assert(!start_streams());
        assert(status_is(C64_LINK_STATUS_WIFI_IN_USE));
        assert(receives(FAKE_WIFI, kind, "192.0.2.99:11000"));
        assert(fake_wifi_logged(&g_device, "start_wifi") == 0);
        assert(c64_link_can_take_over(g_ctx));
        char text[128];
        assert(!strcmp(c64_link_status_text(g_ctx, text, sizeof(text)), "LinkStatusWifiInUse 192.0.2.99:11000"));

        // The user asks for it.
        c64_link_take_over(g_ctx);
        assert(g_scheduled == 1);
        assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST)); // nothing runs yet
        assert(start_streams());
        assert(receives(FAKE_WIFI, FAKE_VIDEO, VIDEO_DEST));
        assert(receives(FAKE_WIFI, FAKE_AUDIO, AUDIO_DEST));
        assert(!c64_link_can_take_over(g_ctx));

        // The permission holds once: when the other one takes the stream back, it keeps it.
        fake_wifi_set_receiver(&g_device, FAKE_WIFI, kind, "192.0.2.99:11000");
        assert(!start_streams());
        assert(status_is(C64_LINK_STATUS_WIFI_IN_USE));
        tear_down();
    }
}

// The permission is for the receiver that the user was shown, once.
static void a_permission_does_not_outlive_its_purpose(void)
{
    static const char *const shown = "192.0.2.99:11000";
    static const char *const another = "192.0.2.55:11000";
    for (int i = 0; i < 6; i++) {
        set_up_with(C64_CONNECTION_WIFI);
        fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, shown);
        assert(!start_streams());
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%u", g_device.port);
        const char *receiver = shown;
        int kind = FAKE_VIDEO;
        c64_link_take_over(g_ctx);
        switch (i) {
        case 0: // the device does not answer the attempt
            c64_rest_client_retarget(g_ctx->rest_client, "http://127.0.0.1:1", NULL);
            assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
            assert(!start_streams());
            c64_rest_client_retarget(g_ctx->rest_client, url, NULL);
            break;
        case 1: // the attempt ends before a request, because the device cannot be reached
            assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
            break;
        case 2: // another device is selected
            os_atomic_set_long(&g_ctx->link_device_changed, 1);
            break;
        case 3: // another setting is chosen
            os_atomic_set_long(&g_ctx->link_settings_changed, 1);
            break;
        case 4: // the stream belongs to somebody else by now
            receiver = another;
            break;
        case 5: // the sound belongs to somebody else
            fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_AUDIO, another);
            receiver = another;
            kind = FAKE_AUDIO;
            break;
        }
        fake_wifi_set_receiver(&g_device, FAKE_WIFI, kind, receiver);
        c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST);
        g_ctx->stream_link.wifi_retry_at_ns = 0;
        assert(!start_streams());
        assert(status_is(C64_LINK_STATUS_WIFI_IN_USE));
        assert(receives(FAKE_WIFI, kind, receiver));
        tear_down();
    }
}

static void a_permission_does_not_disturb_ethernet(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000");
    assert(!start_streams());
    c64_link_take_over(g_ctx);
    // The user chooses Ethernet before the worker has run.
    g_ctx->connection = C64_CONNECTION_ETHERNET;
    os_atomic_set_long(&g_ctx->link_settings_changed, 1);
    for (int i = 0; i < 5; i++) {
        assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
        assert(start_streams());
    }
    c64_link_take_over(g_ctx); // a click that comes too late has nothing to take over
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(receives(FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000"));
    tear_down();
}

static void a_failed_take_over_is_told(void)
{
    static const char *const other = "192.0.2.99:11000";
    static const int answers[] = {500, 503};
    for (int i = 0; i < 4; i++) {
        set_up_with(i / 2 ? C64_CONNECTION_WIFI : C64_CONNECTION_AUTOMATIC);
        FAKE_SET(&g_device, wired_status, 503);
        fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, other);
        assert(!start_streams());
        assert(status_is(C64_LINK_STATUS_WIFI_IN_USE));
        // The device ends the running stream first, and then refuses this one.
        FAKE_SET(&g_device, stops_first, true);
        FAKE_SET(&g_device, wifi_status, answers[i % 2]);
        c64_link_take_over(g_ctx);
        c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST);
        assert(!start_streams());
        assert(receives(FAKE_WIFI, FAKE_VIDEO, ""));
        char text[128];
        assert(!strcmp(c64_link_status_text(g_ctx, text, sizeof(text)), "LinkStatusTakeOverFailed"));
        assert(!c64_link_can_take_over(g_ctx));
        // The other one comes back: it keeps its stream until the user asks again.
        fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, other);
        g_ctx->stream_link.wifi_retry_at_ns = 0;
        fake_wifi_clear_log(&g_device);
        c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST);
        assert(!start_streams());
        assert(status_is(C64_LINK_STATUS_WIFI_IN_USE));
        assert(fake_wifi_logged(&g_device, "start_wifi") == 0);
        assert(receives(FAKE_WIFI, FAKE_VIDEO, other));
        // A refusal that left the other stream alone is told as any refusal.
        FAKE_SET(&g_device, stops_first, false);
        FAKE_SET(&g_device, wifi_status, 503);
        c64_link_take_over(g_ctx);
        c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST);
        assert(!start_streams());
        assert(status_is(C64_LINK_STATUS_WIFI_DOWN));
        tear_down();
    }
}

// Another receiver takes our Wi-Fi stream over. It keeps it, whatever happens
// to this source.
static void a_stream_that_was_taken_from_us_is_left_alone(void)
{
    static const char *const other[2] = {"192.0.2.99:11000", "192.0.2.99:11001"};
    for (int i = 0; i < 4; i++) {
        set_up();
        start_on_wifi();
        fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, other[0]);
        fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_AUDIO, other[1]);
        fake_wifi_clear_log(&g_device);
        // The picture stops, and the worker starts the streams again.
        outage_for(2 * S);
        assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
        assert(!c64_link_start_video(g_ctx, HOST, 64, VIDEO_DEST, AUDIO_DEST));
        assert(status_is(C64_LINK_STATUS_WIFI_IN_USE));
        char text[128];
        assert(strstr(c64_link_status_text(g_ctx, text, sizeof(text)), other[0]));
        switch (i) {
        case 0: // the source is closed
            c64_link_stop_wifi(g_ctx);
            break;
        case 1: // another device is selected, with a client for the old one
            c64_link_stop_wifi_streams(g_ctx->rest_client, g_ctx->wifi_video_dest, g_ctx->wifi_audio_dest);
            break;
        case 2: // the stream goes over to Ethernet
            FAKE_SET(&g_device, wired_status, 200);
            assert(start_streams());
            assert(status_is(C64_LINK_STATUS_ETHERNET));
            c64_link_stop_unused(g_ctx);
            break;
        case 3: // the device goes on being asked
            for (int n = 0; n < 5; n++) {
                g_ctx->stream_link.wifi_retry_at_ns = 0;
                c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST);
                assert(!c64_link_start_video(g_ctx, HOST, 64, VIDEO_DEST, AUDIO_DEST));
            }
            break;
        }
        assert(fake_wifi_logged(&g_device, "_wifi") == 0);
        assert(receives(FAKE_WIFI, FAKE_VIDEO, other[0]) && receives(FAKE_WIFI, FAKE_AUDIO, other[1]));
        tear_down();
    }
}

// The same with the wired stream, when this source goes over to Wi-Fi for it.
static void a_wired_stream_that_was_taken_from_us_is_left_alone(void)
{
    set_up();
    assert(start_streams());
    fake_wifi_set_receiver(&g_device, FAKE_ETHERNET, FAKE_VIDEO, "192.0.2.77:11000");
    silence_for(5 * S);
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(start_streams());
    c64_link_stop_unused(g_ctx);
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, "192.0.2.77:11000"));
    assert(receives(FAKE_ETHERNET, FAKE_AUDIO, "")); // this one was ours
    tear_down();
}

// A device that accepts the connection but does not answer holds up the end of
// a source for one request, not for one per stream.
static void stopping_does_not_wait_long_for_an_answer(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    assert(start_streams());
    uint16_t port = 0;
    const socket_t silent = fake_listen(&port);
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u", port);
    c64_rest_client_retarget(g_ctx->rest_client, url, NULL);
    const uint64_t begin = os_gettime_ns();
    c64_link_stop_wifi(g_ctx);
    assert(os_gettime_ns() - begin < 2500 * (S / 1000));
    close(silent);
    tear_down();
}

static void take_over_works_beside_running_ethernet(void)
{
    set_up();
    FAKE_SET(&g_device, wired_status, 503);
    fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000");
    assert(!start_streams());
    assert(status_is(C64_LINK_STATUS_WIFI_IN_USE));
    c64_link_take_over(g_ctx);
    g_ctx->streaming = true;
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(start_streams());
    assert(g_ctx->active_link == C64_LINK_WIFI);
    tear_down();
}

static void a_source_on_wifi_leaves_the_wired_streams_alone(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    FAKE_SET(&g_device, wifi_status, 503);
    assert(!start_streams());
    assert(!c64_link_stops_ethernet(g_ctx));
    FAKE_SET(&g_device, wifi_status, 200);
    g_ctx->stream_link.wifi_retry_at_ns = 0;
    assert(start_streams());
    assert(!c64_link_stops_ethernet(g_ctx));
    tear_down();

    set_up(); // Automatic stops a wired stream that an earlier session left behind
    assert(c64_link_stops_ethernet(g_ctx));
    start_on_wifi();
    assert(!c64_link_stops_ethernet(g_ctx));
    g_ctx->ethernet_started = true;
    assert(c64_link_stops_ethernet(g_ctx));
    tear_down();
}

static void only_the_own_stream_is_stopped(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    assert(start_streams());
    fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000");
    c64_link_stop_wifi(g_ctx);
    assert(receives(FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000"));
    assert(receives(FAKE_WIFI, FAKE_AUDIO, ""));
    fake_wifi_clear_log(&g_device);
    c64_link_stop_wifi(g_ctx); // once
    assert(g_device.requests == 0);
    c64_link_stop_wifi_streams(NULL, VIDEO_DEST, AUDIO_DEST);
    tear_down();
}

// --- A link that comes or goes. ---

static void silent_ethernet_changes_to_wifi_without_a_gap(void)
{
    set_up();
    assert(start_streams());
    silence_for(3 * S);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    silence_for(5 * S);
    // A device that is switched off is not a reason to change.
    g_reachable[0] = '\0';
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(c64_stream_link_next(&g_ctx->stream_link) == C64_LINK_ETHERNET);
    snprintf(g_reachable, sizeof(g_reachable), "%s", HOST);
    silence_for(5 * S);
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(receives(FAKE_WIFI, FAKE_VIDEO, VIDEO_DEST));
    // The wired stream ends once the other one runs.
    assert(start_streams());
    c64_link_stop_unused(g_ctx);
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, ""));
    assert(receives(FAKE_ETHERNET, FAKE_AUDIO, ""));
    tear_down();
}

// The device answers on its control port only, for example because its web
// service is off. Every retry sends the wired start.
static void a_device_without_rest_keeps_getting_wired_starts(void)
{
    set_up();
    c64_rest_client_retarget(g_ctx->rest_client, "http://127.0.0.1:1", NULL);
    assert(start_streams());
    silence_for(5 * S);
    g_legacy_calls = 0;
    for (int i = 1; i <= 10; i++) {
        silence_for((uint64_t)(4 + i) * S);
        assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
        assert(c64_link_start_video(g_ctx, HOST, 64, VIDEO_DEST, AUDIO_DEST));
        assert(g_legacy_calls == i);
        assert(g_ctx->active_link == C64_LINK_ETHERNET);
    }
    tear_down();
}

// The same with a device that refuses Ethernet first and does not answer the
// Wi-Fi start: the next attempt begins with Ethernet again.
static void an_unanswered_wifi_start_leads_back_to_ethernet(void)
{
    set_up();
    c64_stream_link_ethernet_refused(&g_ctx->stream_link, os_gettime_ns());
    assert(c64_stream_link_next(&g_ctx->stream_link) == C64_LINK_WIFI);
    c64_rest_client_retarget(g_ctx->rest_client, "http://127.0.0.1:1", NULL);
    assert(!start_streams());
    assert(c64_stream_link_next(&g_ctx->stream_link) == C64_LINK_ETHERNET);
    tear_down();
}

// Both links work and the device restarts, which takes longer than the wait for
// the picture. The link that was in use comes first again.
static void a_restart_of_the_device_does_not_change_the_link(void)
{
    set_up();
    assert(start_streams());
    outage_for(15 * S);
    fake_wifi_set_receiver(&g_device, FAKE_ETHERNET, FAKE_VIDEO, "");
    fake_wifi_clear_log(&g_device);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(start_streams());
    assert(fake_wifi_logged(&g_device, "wifi") == 0);
    assert(status_is(C64_LINK_STATUS_ETHERNET));
    tear_down();

    // It accepts a start and only then goes away: the wait begins anew.
    set_up();
    assert(start_streams());
    silence_for(5 * S);
    c64_link_unanswered(g_ctx);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    tear_down();

    set_up();
    start_on_wifi();
    FAKE_SET(&g_device, wired_status, 200);
    outage_for(15 * S);
    fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, "");
    fake_wifi_clear_log(&g_device);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(start_streams());
    assert(fake_wifi_logged(&g_device, "video:start?") == 0);
    assert(status_is(C64_LINK_STATUS_WIFI));
    tear_down();
}

// The wait for the picture counts from the first accepted start, not the last.
static void a_link_without_a_picture_is_left_after_four_seconds(void)
{
    set_up();
    assert(start_streams());
    outage_for(2 * S);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(start_streams());
    outage_for(2 * S);
    const uint64_t accepted = os_gettime_ns() - 5 * S;
    g_ctx->last_video_packet_time = accepted - S;
    g_ctx->link_started_ns = accepted;
    assert(c64_link_start_video(g_ctx, HOST, 64, VIDEO_DEST, AUDIO_DEST)); // repeated by the worker
    assert(g_ctx->link_started_ns == accepted);
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(status_is(C64_LINK_STATUS_WIFI));
    tear_down();
}

static void a_new_start_accepts_new_palette_numbers(void)
{
    for (int link = 0; link < 2; link++) {
        set_up_with(link ? C64_CONNECTION_WIFI : C64_CONNECTION_ETHERNET);
        uint32_t colors[16] = {1};
        g_ctx->follow_device_palette = true;
        assert(c64_palette_state_accept(&g_ctx->device_palette, 500, colors));
        assert(!c64_palette_state_accept(&g_ctx->device_palette, 1, colors));
        assert(start_streams());
        assert(c64_palette_state_accept(&g_ctx->device_palette, 1, colors));
        tear_down();
    }
}

// When only the picture is missing, the sound goes on: the worker leaves it out.
static void sound_that_arrives_is_not_started_again(void)
{
    set_up();
    g_ctx->last_audio_packet_time = os_gettime_ns();
    assert(start_streams());
    assert(!c64_link_wifi_sound_arrives(g_ctx)); // the wired sound is started as always
    start_on_wifi();
    assert(c64_link_wifi_sound_arrives(g_ctx));
    g_ctx->last_audio_packet_time = os_gettime_ns() - 2 * S;
    assert(!c64_link_wifi_sound_arrives(g_ctx));
    g_ctx->last_audio_packet_time = os_gettime_ns();
    g_ctx->streaming = false;
    assert(!c64_link_wifi_sound_arrives(g_ctx));
    tear_down();
}

static void silent_ethernet_stays_when_wifi_is_refused(void)
{
    set_up();
    assert(start_streams());
    FAKE_SET(&g_device, has_wifi_api, false);
    silence_for(5 * S);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(g_ctx->active_link == C64_LINK_ETHERNET);
    fake_wifi_clear_log(&g_device);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(g_device.requests == 0);
    tear_down();
}

static void silent_wifi_changes_to_ethernet(void)
{
    set_up();
    start_on_wifi();
    silence_for(5 * S);
    FAKE_SET(&g_device, wired_status, 200);
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(start_streams());
    assert(status_is(C64_LINK_STATUS_ETHERNET));
    c64_link_stop_unused(g_ctx);
    assert(receives(FAKE_WIFI, FAKE_VIDEO, ""));
    assert(receives(FAKE_WIFI, FAKE_AUDIO, ""));
    tear_down();
}

// A device that answers but sends nothing over either link is asked for the
// other one every few seconds only, and the stream does not start again.
static void silence_on_both_links_does_not_cause_a_flood(void)
{
    set_up();
    start_on_wifi();
    silence_for(5 * S);
    fake_wifi_clear_log(&g_device);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(fake_wifi_logged(&g_device, "PUT /v1/streams/video:start?") == 1);
    assert(c64_stream_link_next(&g_ctx->stream_link) == C64_LINK_WIFI);
    assert(status_is(C64_LINK_STATUS_WIFI));
    for (int i = 0; i < 20; i++) {
        assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
        assert(start_streams());
    }
    assert(fake_wifi_logged(&g_device, "PUT /v1/streams/video:start?") == 1);
    tear_down();
}

static void a_long_frame_interval_is_not_silence(void)
{
    set_up();
    g_ctx->wifi_settings.frame_interval = 255;
    start_on_wifi();
    silence_for(10 * S);
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(c64_link_silence_threshold_ns(g_ctx, S) == S + 2 * 254 * g_ctx->frame_interval_ns);
    silence_for(16 * S);
    FAKE_SET(&g_device, wired_status, 200);
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    tear_down();
}

static void refusal_of_a_running_stream_counts(void)
{
    set_up();
    assert(start_streams());
    assert(!c64_link_take_refusal(g_ctx));
    FAKE_SET(&g_device, wired_status, 503);
    assert(start_streams()); // the worker repeats the start: it goes over Wi-Fi
    assert(g_ctx->active_link == C64_LINK_WIFI);
    tear_down();
}

// Wired packets that the receive thread would count.
static void send_wired_packets(void *opaque)
{
    struct c64_source *ctx = opaque;
    for (int i = 0; i < 68; i++) {
        assert(!c64_packet_on_active_link(ctx, false, false));
    }
}

static void ethernet_takes_over_when_its_packets_arrive(void)
{
    set_up();
    start_on_wifi();
    assert(!c64_link_probe_ethernet(g_ctx)); // not due yet
    g_ctx->stream_link.probe_at_ns = 1;
    FAKE_SET(&g_device, wired_status, 200);
    FAKE_SET(&g_device, opaque, g_ctx);
    FAKE_SET(&g_device, on_wired_video, send_wired_packets);
    assert(c64_link_probe_ethernet(g_ctx));
    // Its sender is known now, whichever address is configured.
    const struct sockaddr_in wired = sender(FAKE_WIRED_IP);
    assert(g_ctx->learned_peer_ip_set && c64_packet_from_expected_peer(g_ctx, &wired));
    assert(receives(FAKE_WIFI, FAKE_VIDEO, VIDEO_DEST)); // Wi-Fi runs until then
    assert(start_streams());
    c64_link_stop_unused(g_ctx);
    assert(status_is(C64_LINK_STATUS_ETHERNET));
    assert(receives(FAKE_WIFI, FAKE_VIDEO, ""));
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, VIDEO_DEST));
    tear_down();
}

static void ethernet_without_packets_does_not_take_over(void)
{
    set_up();
    start_on_wifi();
    g_ctx->stream_link.probe_at_ns = 1;
    FAKE_SET(&g_device, wired_status, 200);
    assert(!c64_link_probe_ethernet(g_ctx));
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, "")); // the try is ended
    assert(g_ctx->link_probe_at_ns > os_gettime_ns());
    g_ctx->last_video_packet_time = os_gettime_ns();
    assert(c64_link_stream_is_healthy(g_ctx, VIDEO_DEST));
    assert(!c64_link_stream_is_healthy(g_ctx, "192.0.2.11:21000"));

    // A refusal costs two requests: the list and the start.
    g_ctx->stream_link.probe_at_ns = 1;
    FAKE_SET(&g_device, wired_status, 503);
    fake_wifi_clear_log(&g_device);
    assert(!c64_link_probe_ethernet(g_ctx));
    assert(g_device.requests == 2);
    tear_down();
}

static void wired_stream_of_another_receiver_is_left_alone(void)
{
    set_up();
    start_on_wifi();
    g_ctx->stream_link.probe_at_ns = 1;
    FAKE_SET(&g_device, wired_status, 200);
    pthread_mutex_lock(&g_device.lock);
    snprintf(g_device.receiver[FAKE_ETHERNET][FAKE_VIDEO], sizeof(g_device.receiver[0][0]), "192.0.2.77:11000");
    pthread_mutex_unlock(&g_device.lock);
    assert(!c64_link_probe_ethernet(g_ctx));
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, "192.0.2.77:11000"));
    assert(g_ctx->link_probe_at_ns > os_gettime_ns());
    tear_down();
}

static void a_try_of_ethernet_is_requested_when_due(void)
{
    set_up();
    start_on_wifi();
    const uint64_t due = g_ctx->link_probe_at_ns;
    assert(due);
    c64_link_request_probe_if_due(g_ctx, due - 1);
    assert(g_scheduled == 0);
    c64_link_request_probe_if_due(g_ctx, due);
    c64_link_request_probe_if_due(g_ctx, due + 1); // once until the worker has run
    assert(g_scheduled == 1);
    tear_down();

    set_up_with(C64_CONNECTION_WIFI);
    assert(start_streams());
    assert(!g_ctx->link_probe_at_ns); // the user wants Wi-Fi
    tear_down();
}

static void other_address_of_the_device_is_used_while_needed(void)
{
    set_up();
    char host[64];
    assert(!c64_link_select_host(g_ctx)); // no other address known: no check at all
    g_ctx->expected_peer_alt_ip_set = true;
    inet_pton(AF_INET, FAKE_WIFI_IP, (void *)&g_ctx->expected_peer_alt_ip);
    assert(!c64_link_select_host(g_ctx));

    snprintf(g_reachable, sizeof(g_reachable), "%s", FAKE_WIFI_IP); // cable pulled
    assert(c64_link_select_host(g_ctx));
    c64_link_control_host(g_ctx, host, sizeof(host));
    assert(!strcmp(host, FAKE_WIFI_IP));
    assert(!c64_link_select_host(g_ctx));

    g_reachable[0] = '\0'; // switched off: nothing changes
    assert(!c64_link_select_host(g_ctx));

    snprintf(g_reachable, sizeof(g_reachable), "%s %s", HOST, FAKE_WIFI_IP);
    assert(c64_link_select_host(g_ctx));
    c64_link_control_host(g_ctx, host, sizeof(host));
    assert(!strcmp(host, HOST));

    // The setting Ethernet stays with the address that the user gave.
    g_ctx->connection = C64_CONNECTION_ETHERNET;
    snprintf(g_reachable, sizeof(g_reachable), "%s", FAKE_WIFI_IP);
    assert(!c64_link_select_host(g_ctx));
    tear_down();
}

// The wired address of the device is configured and its Wi-Fi address is not
// known. The device is asked for it while Ethernet works, so that the stream
// goes on when the wired address stops answering.
static void the_wifi_address_is_learned_while_ethernet_works(void)
{
    set_up();
    char host[64];
    assert(start_streams());
    const uint64_t due = g_ctx->link_probe_at_ns;
    assert(due > os_gettime_ns());
    assert(!c64_link_learn_wifi_address(g_ctx, AUDIO_DEST, host, sizeof(host))); // not due yet
    g_ctx->link_probe_at_ns = 1;
    g_ctx->last_video_packet_time = os_gettime_ns();
    assert(!c64_link_probe_ethernet(g_ctx));
    assert(c64_link_learn_wifi_address(g_ctx, AUDIO_DEST, host, sizeof(host)));
    assert(!strcmp(host, FAKE_WIFI_IP));
    assert(receives(FAKE_WIFI, FAKE_AUDIO, "") && receives(FAKE_WIFI, FAKE_VIDEO, ""));
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, VIDEO_DEST) && receives(FAKE_ETHERNET, FAKE_AUDIO, AUDIO_DEST));
    assert(c64_link_stream_is_healthy(g_ctx, VIDEO_DEST)); // nothing starts again
    assert(status_is(C64_LINK_STATUS_ETHERNET));
    fake_wifi_clear_log(&g_device);
    assert(start_streams());
    assert(!g_ctx->link_probe_at_ns); // once
    assert(fake_wifi_logged(&g_device, "wifi") == 0);

    // The cable is pulled: the wired address does not answer REST either.
    snprintf(g_reachable, sizeof(g_reachable), "%s", FAKE_WIFI_IP);
    FAKE_SET(&g_device, wired_status, 503);
    assert(c64_link_select_host(g_ctx));
    c64_link_control_host(g_ctx, host, sizeof(host));
    assert(!strcmp(host, FAKE_WIFI_IP));
    assert(start_streams());
    assert(status_is(C64_LINK_STATUS_WIFI));
    tear_down();
}

static void the_wifi_address_is_learned_without_harm(void)
{
    char host[64];
    for (int i = 0; i < 10; i++) {
        set_up();
        FAKE_SET(&g_device, has_wifi_api, i != 0);
        FAKE_SET(&g_device, wifi_status, i == 1 ? 503 : i == 2 ? 501 : 200);
        if (i == 3) { // somebody listens over Wi-Fi: the list tells the address, and the stream stays
            fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_AUDIO, "192.0.2.99:11001");
        }
        if (i == 9) { // an earlier question got no answer and left its stream behind
            fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_AUDIO, AUDIO_DEST);
        }
        if (i == 4) { // discovery has found it already
            g_ctx->expected_peer_alt_ip_set = true;
            inet_pton(AF_INET, FAKE_WIFI_IP, (void *)&g_ctx->expected_peer_alt_ip);
        }
        if (i == 5) {
            g_ctx->stream_control_transport = C64_STREAM_TRANSPORT_LEGACY;
        }
        if (i == 6) {
            c64_rest_client_retarget(g_ctx->rest_client, "http://127.0.0.1:1", NULL);
        }
        assert(start_streams());
        if (i == 4 || i == 5) {
            assert(!g_ctx->link_probe_at_ns);
            tear_down();
            continue;
        }
        assert(g_ctx->link_probe_at_ns);
        g_ctx->link_probe_at_ns = 1;
        g_ctx->last_video_packet_time = os_gettime_ns() - (i == 7 ? 5 * S : 0);
        if (i == 8) { // another device was selected meanwhile
            os_atomic_set_long(&g_ctx->link_device_changed, 1);
        }
        fake_wifi_clear_log(&g_device);
        const bool learned = c64_link_learn_wifi_address(g_ctx, AUDIO_DEST, host, sizeof(host));
        assert(learned == (i == 3 || i == 9));
        assert((g_ctx->wifi_sender_ip != 0) == learned);
        assert(status_is(C64_LINK_STATUS_ETHERNET)); // what went wrong here does not concern the user
        assert(receives(FAKE_WIFI, FAKE_AUDIO, i == 3 ? "192.0.2.99:11001" : ""));
        assert(fake_wifi_logged(&g_device, "PUT") == (i == 1 || i == 2 || i == 9 ? 1 : i == 8 ? 2 : 0));
        // Firmware without such streams is not asked again; a device whose Wi-Fi is off is asked later.
        assert((g_ctx->link_probe_at_ns != 0) == (i == 1 || i == 6 || i == 7));
        tear_down();
    }

    static const c64_connection_t others[] = {C64_CONNECTION_ETHERNET, C64_CONNECTION_WIFI};
    for (int i = 0; i < 2; i++) {
        set_up_with(others[i]);
        assert(start_streams());
        assert(!g_ctx->link_probe_at_ns);
        tear_down();
    }
}

// --- Settings. ---

static obs_data_t *settings(int connection, const char *mode, int rate, int interval, bool palette)
{
    obs_data_t *data = obs_data_create();
    obs_data_set_int(data, "connection", connection);
    obs_data_set_string(data, "wifi_channel_mode", mode);
    obs_data_set_int(data, "wifi_sample_rate", rate);
    obs_data_set_int(data, "wifi_frame_interval", interval);
    obs_data_set_bool(data, "wifi_palette", palette);
    return data;
}

static bool apply(int connection, const char *mode, int rate, int interval, bool palette)
{
    obs_data_t *data = settings(connection, mode, rate, interval, palette);
    const bool changed = c64_link_apply_settings(g_ctx, data);
    obs_data_release(data);
    return changed;
}

static void settings_are_checked(void)
{
    set_up();
    assert(!apply(0, "auto", 48000, 1, false));
    assert(apply(2, "stereo", 24000, 7, true));
    assert(!strcmp(g_ctx->wifi_settings.channel_mode, "stereo"));
    assert(g_ctx->wifi_settings.sample_rate == 24000);
    assert(g_ctx->wifi_settings.frame_interval == 7);
    assert(g_ctx->wifi_settings.palette);
    assert(!apply(2, "stereo", 24000, 7, true));
    // Values from an old or edited file.
    assert(apply(9, "5.1", 44100, 0, false));
    assert(g_ctx->connection == C64_CONNECTION_AUTOMATIC);
    assert(!strcmp(g_ctx->wifi_settings.channel_mode, "auto"));
    assert(g_ctx->wifi_settings.sample_rate == 48000);
    assert(g_ctx->wifi_settings.frame_interval == 1);
    assert(apply(0, "mono", 48000, 9999, false));
    assert(g_ctx->wifi_settings.frame_interval == 255);
    tear_down();
}

static void a_change_restarts_only_the_stream_it_concerns(void)
{
    set_up();
    assert(start_streams());
    // Wi-Fi options do not touch a wired stream.
    assert(apply(0, "mono", 48000, 1, false));
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(g_ctx->link_probe_at_ns); // the Wi-Fi address is still to be learned
    assert(apply(1, "mono", 48000, 1, false));
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(!g_ctx->link_probe_at_ns);
    assert(apply(2, "mono", 48000, 1, false));
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(start_streams());
    assert(status_is(C64_LINK_STATUS_WIFI));
    assert(apply(2, "stereo", 48000, 1, false));
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    // Automatic keeps Wi-Fi and looks for Ethernet at once.
    assert(apply(0, "stereo", 48000, 1, false));
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(c64_stream_link_next(&g_ctx->stream_link) == C64_LINK_WIFI);
    assert(g_ctx->link_probe_at_ns && g_ctx->link_probe_at_ns <= os_gettime_ns());
    assert(apply(1, "stereo", 48000, 1, false));
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(start_streams());
    assert(status_is(C64_LINK_STATUS_ETHERNET));
    tear_down();
}

static void another_device_starts_over(void)
{
    set_up();
    start_on_wifi();
    os_atomic_set_long(&g_ctx->link_device_changed, 1);
    assert(c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    assert(c64_stream_link_next(&g_ctx->stream_link) == C64_LINK_ETHERNET);
    c64_link_stopped(g_ctx);
    assert(status_is(C64_LINK_STATUS_IDLE));
    assert(g_ctx->active_link == C64_LINK_NONE);
    tear_down();
}

// --- What the user sees. ---

static void every_status_has_a_text(void)
{
    set_up();
    char text[128];
    for (long status = C64_LINK_STATUS_IDLE; status <= C64_LINK_STATUS_TAKE_OVER_FAILED; status++) {
        g_ctx->link_status = status;
        const char *shown = c64_link_status_text(g_ctx, text, sizeof(text));
        assert(shown && !strncmp(shown, "LinkStatus", 10));
    }
    tear_down();
}

static void losses_are_shown_until_a_quiet_minute(void)
{
    set_up();
    char text[128];
    os_atomic_set_long(&g_ctx->wifi_video_packets_lost, 500);
    c64_link_log_losses(g_ctx, 1000); // no Wi-Fi stream: nothing to report
    assert(!g_ctx->wifi_lossy);
    start_on_wifi();
    os_atomic_set_long(&g_ctx->wifi_video_packets_lost, 5);
    os_atomic_set_long(&g_ctx->wifi_sound_blocks_lost, 2);
    c64_link_log_losses(g_ctx, 1000);
    assert(!g_ctx->wifi_lossy);
    os_atomic_set_long(&g_ctx->wifi_video_packets_lost, 50);
    c64_link_log_losses(g_ctx, 1000);
    assert(g_ctx->wifi_lossy);
    assert(!strcmp(c64_link_status_text(g_ctx, text, sizeof(text)), "LinkStatusWifiLossy"));
    assert(g_ctx->wifi_video_packets_lost == 0);
    c64_link_log_losses(g_ctx, 1000);
    assert(g_ctx->wifi_lossy);
    g_ctx->wifi_loss_seen_ns = os_gettime_ns() - 61 * S;
    c64_link_log_losses(g_ctx, 1000);
    assert(!g_ctx->wifi_lossy);
    os_atomic_set_long(&g_ctx->wifi_sound_blocks_lost, 20);
    c64_link_log_losses(g_ctx, 1000);
    assert(g_ctx->wifi_lossy);
    tear_down();
}

// --- Receive filter. ---

static void only_one_stream_reaches_the_pipeline(void)
{
    set_up();
    const struct sockaddr_in wired = sender(FAKE_WIRED_IP);
    const struct sockaddr_in wifi = sender(FAKE_WIFI_IP);
    g_ctx->active_link = C64_LINK_ETHERNET;
    assert(c64_packet_on_active_link(g_ctx, false, false));
    assert(!c64_packet_on_active_link(g_ctx, true, false));
    assert(!c64_source_on_wifi(g_ctx));
    assert(!c64_audio_packet_is_wifi(g_ctx, &wired));
    g_ctx->active_link = C64_LINK_WIFI;
    assert(c64_audio_packet_is_wifi(g_ctx, &wired)); // the sender is not known: the link in use decides
    g_ctx->wifi_sender_ip = wifi.sin_addr.s_addr;
    assert(!c64_audio_packet_is_wifi(g_ctx, &wired));
    assert(c64_audio_packet_is_wifi(g_ctx, &wifi));
    assert(!c64_packet_on_active_link(g_ctx, false, false));
    assert(c64_packet_on_active_link(g_ctx, false, true)); // previous device during a switch
    assert(c64_packet_on_active_link(g_ctx, true, false));
    // A receive-only source takes both.
    g_ctx->active_link = C64_LINK_NONE;
    assert(c64_packet_on_active_link(g_ctx, false, false) && c64_packet_on_active_link(g_ctx, true, false));
    assert(c64_source_on_wifi(g_ctx));
    tear_down();
}

// --- The list of streams. ---

static void stream_list_is_read(void)
{
    c64_rest_stream_t streams[4];
    size_t count = 9;
    assert(
        c64_rest_parse_streams("{ \"streams\" : [ { \"stream\" : \"audio\", \"ip\" : \"a:1\", \"interface\":\"wifi\","
                               "\"stops_in_ms\" : 0, \"source_ip\":\"b\" }, { \"stream\" : \"debug\" }, {\"stream\":"
                               "\"video\",\"interface\":\"ethernet\",\"ip\":\"interface\"} ], \"errors\" : [ ] }",
                               streams, 4, &count));
    assert(count == 2);
    assert(streams[0].audio && streams[0].wifi);
    assert(!strcmp(streams[0].receiver, "a:1") && !strcmp(streams[0].source_ip, "b"));
    assert(!streams[1].audio && !streams[1].wifi && !strcmp(streams[1].receiver, "interface"));
    assert(c64_rest_parse_streams("{\"streams\":[]}", streams, 4, &count) && count == 0);
    // More entries than fit, a value that is cut, and text that is no list.
    assert(c64_rest_parse_streams("{\"streams\":[{\"stream\":\"video\"},{\"stream\":\"video\"}]}", streams, 1, &count));
    assert(count == 1);
    static const char *const broken[] = {"",
                                         "{}",
                                         "\"streams\"",
                                         "{\"streams\":[",
                                         "{\"streams\":[{",
                                         "{\"streams\":[{\"stream",
                                         "{\"streams\":[{\"stream\":",
                                         "{\"streams\":[{\"stream\":\"video\\",
                                         "{\"streams\":[{\"stream\":\"video\"}"};
    for (size_t i = 0; i < sizeof(broken) / sizeof(broken[0]); i++) {
        assert(!c64_rest_parse_streams(broken[i], streams, 4, &count));
    }
    assert(!c64_rest_parse_streams(NULL, streams, 4, &count));
}

static void requests_check_their_arguments(void)
{
    set_up();
    c64_rest_wifi_options_t options = {1, false, "auto", 48000};
    c64_rest_stream_t streams[1];
    size_t count;
    char long_destination[300];
    memset(long_destination, 'x', sizeof(long_destination) - 1);
    long_destination[sizeof(long_destination) - 1] = '\0';
    c64_rest_client_t *client = g_ctx->rest_client;
    assert(!c64_rest_stream_start_wifi(NULL, false, VIDEO_DEST, &options, NULL, NULL));
    assert(!c64_rest_stream_start_wifi(client, false, "", &options, NULL, NULL));
    assert(!c64_rest_stream_start_wifi(client, false, VIDEO_DEST, NULL, NULL, NULL));
    assert(!c64_rest_stream_start_wifi(client, false, long_destination, &options, NULL, NULL));
    assert(!c64_rest_stream_probe(client, long_destination));
    assert(!c64_rest_stream_probe(NULL, VIDEO_DEST));
    assert(!c64_rest_stream_stop_wifi(NULL, false));
    assert(!c64_rest_stream_list(NULL, streams, 1, &count, NULL, NULL));
    assert(g_device.requests == 0);
    tear_down();
}

int main(void)
{
    (void)fake_start;
    (void)fake_stop;
    (void)fake_rest_host;
    (void)fake_put_file;
    (void)fake_set_setting;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    RUN_TEST(ethernet_is_used_without_any_wifi_request);
    RUN_TEST(refused_ethernet_falls_back_to_wifi_in_the_same_start);
    RUN_TEST(options_reach_the_device);
    RUN_TEST(explicit_ethernet_never_uses_wifi);
    RUN_TEST(failures_are_told_apart);
    RUN_TEST(failed_sound_start_is_reported);
    RUN_TEST(old_firmware_keeps_ethernet);
    RUN_TEST(legacy_control_cannot_start_wifi);
    RUN_TEST(device_without_an_answer_says_nothing_about_wifi);
    RUN_TEST(a_wrong_password_is_told);
    RUN_TEST(receive_only_source_sends_nothing);
    RUN_TEST(stream_of_another_receiver_is_not_taken_silently);
    RUN_TEST(a_permission_does_not_outlive_its_purpose);
    RUN_TEST(a_permission_does_not_disturb_ethernet);
    RUN_TEST(a_failed_take_over_is_told);
    RUN_TEST(a_stream_that_was_taken_from_us_is_left_alone);
    RUN_TEST(a_wired_stream_that_was_taken_from_us_is_left_alone);
    RUN_TEST(stopping_does_not_wait_long_for_an_answer);
    RUN_TEST(take_over_works_beside_running_ethernet);
    RUN_TEST(a_source_on_wifi_leaves_the_wired_streams_alone);
    RUN_TEST(only_the_own_stream_is_stopped);
    RUN_TEST(silent_ethernet_changes_to_wifi_without_a_gap);
    RUN_TEST(a_device_without_rest_keeps_getting_wired_starts);
    RUN_TEST(an_unanswered_wifi_start_leads_back_to_ethernet);
    RUN_TEST(a_restart_of_the_device_does_not_change_the_link);
    RUN_TEST(a_link_without_a_picture_is_left_after_four_seconds);
    RUN_TEST(a_new_start_accepts_new_palette_numbers);
    RUN_TEST(sound_that_arrives_is_not_started_again);
    RUN_TEST(silent_ethernet_stays_when_wifi_is_refused);
    RUN_TEST(silent_wifi_changes_to_ethernet);
    RUN_TEST(silence_on_both_links_does_not_cause_a_flood);
    RUN_TEST(a_long_frame_interval_is_not_silence);
    RUN_TEST(refusal_of_a_running_stream_counts);
    RUN_TEST(ethernet_takes_over_when_its_packets_arrive);
    RUN_TEST(ethernet_without_packets_does_not_take_over);
    RUN_TEST(wired_stream_of_another_receiver_is_left_alone);
    RUN_TEST(a_try_of_ethernet_is_requested_when_due);
    RUN_TEST(other_address_of_the_device_is_used_while_needed);
    RUN_TEST(the_wifi_address_is_learned_while_ethernet_works);
    RUN_TEST(the_wifi_address_is_learned_without_harm);
    RUN_TEST(settings_are_checked);
    RUN_TEST(a_change_restarts_only_the_stream_it_concerns);
    RUN_TEST(another_device_starts_over);
    RUN_TEST(every_status_has_a_text);
    RUN_TEST(losses_are_shown_until_a_quiet_minute);
    RUN_TEST(only_one_stream_reaches_the_pipeline);
    RUN_TEST(stream_list_is_read);
    RUN_TEST(requests_check_their_arguments);
    curl_global_cleanup();
    printf("All link control tests passed\n");
    return 0;
}
