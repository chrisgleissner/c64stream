/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

/* Streams over Ethernet and Wi-Fi: the retry worker (c64-retry.c) and the link
 * control with the real REST client against an in-process fake device
 * (fake_wifi_device.h). */

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "c64-link-control.h"
#include "c64-retry.h"
#include "device/c64-device.h"
#include "device/c64-device-scan.h"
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

// --- A clock that the tests can advance (see CMakeLists.txt). ---

#undef os_gettime_ns
#undef os_sleep_ms
EXPORT uint64_t os_gettime_ns(void);
EXPORT void os_sleep_ms(uint32_t duration);

static uint64_t g_advanced_ns;

uint64_t test_gettime_ns(void)
{
    return os_gettime_ns() + g_advanced_ns;
}

void test_sleep_ms(uint32_t duration)
{
    g_advanced_ns += duration * 1000000ULL;
}

static void os_sleep_ms_real(uint32_t duration)
{
    os_sleep_ms(duration);
}

#define os_gettime_ns test_gettime_ns
#define os_sleep_ms test_sleep_ms

// --- What the plugin provides otherwise. ---

static int g_scheduled;
static int g_refreshes;
static int g_legacy_calls;
static char g_reachable[128]; // addresses that answer, separated by spaces
static char g_foreign[64];    // address that another device has now
static bool g_no_identity;    // no device tells its identity
static int g_identity_questions;
static const char *g_profile_id; // the discovered device at HOST, NULL for none
static int g_searches;
static char g_found[64];    // address that a search finds, empty for none
static bool g_search_hangs; // a search lasts until it is cancelled
static void (*g_during_search)(void);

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

bool c64_device_fetch_unique_id(const char *host, uint16_t port, uint16_t ident_port, long timeout_ms, char *out,
                                size_t out_size)
{
    assert(port == 0 && ident_port == 64 && timeout_ms > 0);
    g_identity_questions++;
    snprintf(out, out_size, "%s", !strcmp(host, g_foreign) ? "0BAD00" : "ABCDEF");
    return !g_no_identity && strstr(g_reachable, host) != NULL;
}

bool c64_test_connectivity(const char *host, uint32_t port)
{
    (void)port;
    return strstr(g_reachable, host) != NULL;
}

bool c64_device_find_address(const char *device_id, const char *known_address, uint16_t control_port,
                             const volatile bool *cancel, char *out, size_t out_size)
{
    assert(!strcmp(device_id, "abcdef") && !strcmp(known_address, HOST) && control_port == 64);
    g_searches++;
    while (g_search_hangs && !os_atomic_load_bool(cancel)) {
        os_sleep_ms_real(1);
    }
    if (g_during_search) {
        g_during_search();
    }
    snprintf(out, out_size, "%s", g_found);
    return g_found[0] != '\0';
}

// Named so for c64-link-control.c in CMakeLists.txt: the real one reads files of
// the user.
const c64_device_t *test_profile_by_host(const char *host)
{
    static c64_device_t profile;
    snprintf(profile.id, sizeof(profile.id), "%s", g_profile_id ? g_profile_id : "");
    snprintf(profile.host, sizeof(profile.host), "%s", HOST);
    return g_profile_id && !strcmp(host, HOST) ? &profile : NULL;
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
    g_scheduled = g_refreshes = g_legacy_calls = g_identity_questions = g_searches = 0;
    g_profile_id = NULL;
    g_found[0] = '\0';
    g_search_hangs = false;
    g_during_search = NULL;
    g_foreign[0] = '\0';
    g_no_identity = false;
    snprintf(g_reachable, sizeof(g_reachable), "%s", HOST);
    g_ctx = calloc(1, sizeof(*g_ctx));
    pthread_mutex_init(&g_ctx->config_mutex, NULL);
    pthread_mutex_init(&g_ctx->palette_mutex, NULL);
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u", g_device.port);
    g_ctx->rest_client = c64_rest_client_create(url, NULL);
    assert(g_ctx->rest_client);
    snprintf(g_ctx->ip_address, sizeof(g_ctx->ip_address), "%s", HOST);
    snprintf(g_ctx->hostname, sizeof(g_ctx->hostname), "%s", HOST);
    snprintf(g_ctx->obs_ip_address, sizeof(g_ctx->obs_ip_address), "192.0.2.10");
    g_ctx->video_port = 21000;
    g_ctx->audio_port = 21001;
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
    c64_link_end_search(g_ctx);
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

// The end of a stream, as in c64_abort_stream_start and c64_stop_streaming_to.
static void stop_streams(void)
{
    if (c64_link_stops_ethernet(g_ctx)) {
        g_ctx->ethernet_started = !c64_stream_control_stop_all_to(g_ctx, HOST, 64) && g_ctx->ethernet_started;
    } else {
        c64_link_stop_streams(g_ctx);
    }
    c64_link_stopped(g_ctx);
    g_ctx->streaming = false;
}

// --- What the retry worker uses from the source. ---

void c64_refresh_resolved_ip(struct c64_source *context)
{
    (void)context;
}

void c64_refresh_obs_ip(struct c64_source *context)
{
    (void)context;
}

void c64_rebuild_rest_client(struct c64_source *context)
{
    (void)context;
}

bool c64_take_pending_device_transition(struct c64_source *context)
{
    (void)context;
    return false;
}

void c64_process_previous_device_stops(struct c64_source *context)
{
    (void)context;
}

void c64_schedule_peer_stream_failover(struct c64_source *context)
{
    (void)context;
}

void c64_try_adopt_rejected_sender(struct c64_source *context, const char *configured_ip, uint64_t now_ns)
{
    (void)context;
    (void)configured_ip;
    (void)now_ns;
}

// As c64_start_streaming, without the sockets.
bool c64_start_streaming(struct c64_source *context)
{
    char host[64];
    c64_link_control_host(context, host, sizeof(host));
    if (!strstr(g_reachable, host)) {
        c64_link_stopped(context);
        c64_link_no_answer(context);
        context->streaming = false;
        return false;
    }
    const bool started = c64_link_start_video(context, host, 64, VIDEO_DEST, AUDIO_DEST);
    context->streaming = context->streaming || started;
    if (started && c64_link_start_audio(context, host, 64, AUDIO_DEST)) {
        return true;
    }
    stop_streams();
    return false;
}

// One run of the retry worker, as in c64_async_retry_task.
static void worker(void)
{
    c64_retry_run(g_ctx);
    c64_link_plan_check(g_ctx);
}

// Seconds with a picture, while the processor thread wakes the worker when it is
// time.
static void run_for(int seconds, bool sound)
{
    for (int second = 0; second < seconds; second++) {
        g_advanced_ns += S;
        g_ctx->last_video_packet_time = os_gettime_ns();
        if (sound) {
            g_ctx->last_audio_packet_time = os_gettime_ns();
        }
        const int before = g_scheduled;
        c64_link_request_probe_if_due(g_ctx, os_gettime_ns());
        if (g_scheduled != before) {
            worker();
        }
    }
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
    assert(fake_wifi_requests(&g_device) == 2);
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
        assert(fake_wifi_requests(&g_device) == 0);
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

static bool text_is(const char *key)
{
    char text[128];
    return !strcmp(c64_link_status_text(g_ctx, text, sizeof(text)), key);
}

// The picture stays when the device does not start the sound. The sound is
// asked for again, less and less often.
static void a_refused_sound_does_not_end_the_picture(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    FAKE_SET(&g_device, audio_status, 503);
    assert(start_streams());
    assert(g_ctx->active_link == C64_LINK_WIFI && receives(FAKE_WIFI, FAKE_VIDEO, VIDEO_DEST));
    assert(text_is("LinkStatusWifiNoSound"));
    fake_wifi_clear_log(&g_device);
    c64_link_plan_check(g_ctx);
    run_for(600, false);
    assert(fake_wifi_logged(&g_device, "video:start") == 0);
    assert(fake_wifi_logged(&g_device, "audio:start_wifi") == 6); // after 5, 15, 35, 75, 155 and 315 s
    FAKE_SET(&g_device, audio_status, 0);
    run_for(321, false);
    assert(receives(FAKE_WIFI, FAKE_AUDIO, AUDIO_DEST));
    assert(text_is("LinkStatusWifi"));
    tear_down();
}

// A sound that another receiver has taken stays there.
static void a_refused_sound_is_not_taken_back(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    FAKE_SET(&g_device, audio_status, 503);
    assert(start_streams());
    fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_AUDIO, "192.0.2.99:11001");
    FAKE_SET(&g_device, audio_status, 0);
    c64_link_plan_check(g_ctx);
    run_for(60, false);
    assert(receives(FAKE_WIFI, FAKE_AUDIO, "192.0.2.99:11001"));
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
    assert(fake_wifi_requests(&g_device) == 2);
    tear_down();
}

static void legacy_control_cannot_start_wifi(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    g_ctx->stream_control_transport = C64_STREAM_TRANSPORT_LEGACY;
    assert(!start_streams());
    assert(status_is(C64_LINK_STATUS_WIFI_NEEDS_REST));
    assert(fake_wifi_requests(&g_device) == 0);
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
    assert(fake_wifi_requests(&g_device) == 0);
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
            c64_link_stop_streams(g_ctx);
            break;
        case 1: // another device is selected, with a client for the old one
            c64_link_stop_own_streams(g_ctx->rest_client, true, false, g_ctx->wifi_video_dest, g_ctx->wifi_audio_dest,
                                      NULL);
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
static bool nothing_left(void)
{
    return receives(FAKE_WIFI, FAKE_VIDEO, "") && receives(FAKE_WIFI, FAKE_AUDIO, "");
}

static int g_close_after;  // requests until the source is closed, 0 for never
static size_t g_closed_at; // in the log

static void close_the_source(void *opaque)
{
    (void)opaque;
    if (g_close_after && --g_close_after == 0) {
        g_closed_at = strlen(g_device.log);
        os_atomic_set_bool(&g_ctx->retry_shutting_down, true);
    }
}

static void *close_soon(void *opaque)
{
    os_sleep_ms_real(100);
    os_atomic_set_bool(&g_ctx->retry_shutting_down, true);
    *(uint64_t *)opaque = os_gettime_ns();
    return NULL;
}

// OBS waits for a source that is being closed: for the request in progress, and
// for the ones that stop its streams. doc/internals/wifi-streams.md states about 5 s.
static void closing_does_not_wait_long_for_an_answer(void)
{
    for (int wifi = 0; wifi < 2; wifi++) {
        set_up_with(wifi ? C64_CONNECTION_WIFI : C64_CONNECTION_AUTOMATIC);
        assert(start_streams());
        uint16_t port = 0;
        const socket_t silent = fake_listen(&port);
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%u", port);
        c64_rest_client_retarget(g_ctx->rest_client, url, NULL);
        g_ctx->stream_link.wifi_retry_at_ns = 0;
        uint64_t closed_at = 0;
        pthread_t closer;
        assert(pthread_create(&closer, NULL, close_soon, &closed_at) == 0);
        worker();
        pthread_join(closer, NULL);
        // As c64_stop_streaming_to.
        c64_rest_client_set_timeout_cap(g_ctx->rest_client, C64_LINK_CLOSING_TIMEOUT_MS);
        (void)c64_rest_release_all(g_ctx->rest_client);
        stop_streams();
        const uint64_t waited = os_gettime_ns() - closed_at;
        printf("closed after %d ms\n", (int)(waited / 1000000));
        assert(waited < 5 * S);
        close(silent);
        tear_down();
    }
}

// The worker leaves the second stop to the end of the source, which is bounded.
static void closing_ends_the_stop_of_unused_streams(void)
{
    set_up();
    start_on_wifi();
    fake_wifi_clear_log(&g_device);
    os_atomic_set_long(&g_ctx->active_link, C64_LINK_ETHERNET);
    g_close_after = 2; // the list, then the stop of the picture
    FAKE_SET(&g_device, on_request, close_the_source);
    c64_link_stop_unused(g_ctx);
    assert(strstr(g_device.log, "video:stop_wifi") && !strstr(g_device.log, "audio:stop_wifi"));
    assert(g_ctx->wifi_started);
    stop_streams();
    assert(nothing_left());
    g_close_after = 0;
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
    g_ctx->ethernet_started = true; // tried beside Wi-Fi: the list decides
    assert(!c64_link_stops_ethernet(g_ctx));
    fake_wifi_set_receiver(&g_device, FAKE_ETHERNET, FAKE_VIDEO, "192.0.2.77:11000");
    c64_link_stop_streams(g_ctx);
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, "192.0.2.77:11000"));
    assert(receives(FAKE_WIFI, FAKE_VIDEO, "") && receives(FAKE_WIFI, FAKE_AUDIO, ""));
    tear_down();
}

static void only_the_own_stream_is_stopped(void)
{
    set_up_with(C64_CONNECTION_WIFI);
    assert(start_streams());
    fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000");
    c64_link_stop_streams(g_ctx);
    assert(receives(FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000"));
    assert(receives(FAKE_WIFI, FAKE_AUDIO, ""));
    fake_wifi_clear_log(&g_device);
    c64_link_stop_streams(g_ctx); // once
    assert(fake_wifi_requests(&g_device) == 0);
    assert(c64_link_stop_own_streams(NULL, true, true, VIDEO_DEST, AUDIO_DEST, NULL));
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
    assert(fake_wifi_requests(&g_device) == 0);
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
    c64_link_plan_check(g_ctx);
    assert(g_ctx->link_check_at_ns > os_gettime_ns());
    g_ctx->last_video_packet_time = os_gettime_ns();
    assert(c64_link_stream_is_healthy(g_ctx, VIDEO_DEST));
    assert(!c64_link_stream_is_healthy(g_ctx, "192.0.2.11:21000"));

    // A refusal costs two requests: the list and the start.
    g_ctx->stream_link.probe_at_ns = 1;
    FAKE_SET(&g_device, wired_status, 503);
    fake_wifi_clear_log(&g_device);
    assert(!c64_link_probe_ethernet(g_ctx));
    assert(fake_wifi_requests(&g_device) == 2);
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
    c64_link_plan_check(g_ctx);
    assert(g_ctx->link_check_at_ns > os_gettime_ns());
    tear_down();
}

static void a_try_of_ethernet_is_requested_when_due(void)
{
    set_up();
    start_on_wifi();
    c64_link_plan_check(g_ctx);
    const uint64_t due = g_ctx->link_check_at_ns;
    assert(due);
    c64_link_request_probe_if_due(g_ctx, due - 1);
    assert(g_scheduled == 0);
    c64_link_request_probe_if_due(g_ctx, due);
    c64_link_request_probe_if_due(g_ctx, due + 1); // once until the worker has run
    assert(g_scheduled == 1);
    tear_down();

    set_up_with(C64_CONNECTION_WIFI);
    assert(start_streams());
    c64_link_plan_check(g_ctx);
    assert(!g_ctx->link_check_at_ns); // the user wants Wi-Fi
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
    g_profile_id = "abcdef";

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

static void set_alias(const char *address)
{
    g_ctx->expected_peer_alt_ip_set = true;
    inet_pton(AF_INET, address, (void *)&g_ctx->expected_peer_alt_ip);
}

// The stored address can belong to another device by now, whatever answers
// there. Nothing is sent to it before it has shown the identity of the device.
static void an_address_is_used_only_with_the_identity_of_the_device(void)
{
    for (int i = 0; i < 6; i++) {
        set_up();
        set_alias(FAKE_WIFI_IP);
        char host[64];
        switch (i) {
        case 0: // the profile names the device
            g_profile_id = "abcdef";
            break;
        case 1: // the same, and the address went to another device
            g_profile_id = "abcdef";
            snprintf(g_foreign, sizeof(g_foreign), "%s", FAKE_WIFI_IP);
            break;
        case 2: // the profile was entered by hand, which says nothing about the device
            g_profile_id = "192-0-2-20";
            break;
        case 3: // the same, but the device has told its identity over Ethernet
        case 4: // and the address went to another device
            g_profile_id = "192-0-2-20";
            assert(start_streams());
            c64_link_note_identity(g_ctx);
            snprintf(g_foreign, sizeof(g_foreign), "%s", i == 4 ? FAKE_WIFI_IP : "");
            break;
        case 5: // the device does not tell its identity
            g_profile_id = "abcdef";
            g_no_identity = true;
            break;
        }
        g_ctx->last_video_packet_time = 0;
        snprintf(g_reachable, sizeof(g_reachable), "%s", FAKE_WIFI_IP); // the cable is pulled
        fake_wifi_clear_log(&g_device);
        const bool ours = i == 0 || i == 3;
        assert(c64_link_select_host(g_ctx) == ours);
        c64_link_control_host(g_ctx, host, sizeof(host));
        assert(!strcmp(host, ours ? FAKE_WIFI_IP : HOST));
        assert(fake_wifi_requests(&g_device) == 0);
        if (ours) {
            // Checked again at every run: the address goes back when it changes hands.
            snprintf(g_foreign, sizeof(g_foreign), "%s", FAKE_WIFI_IP);
            assert(c64_link_select_host(g_ctx));
            c64_link_control_host(g_ctx, host, sizeof(host));
            assert(!strcmp(host, HOST));
        }
        tear_down();
    }
}

// The user sees what to do when the device cannot be found without its cable.
static void a_device_that_does_not_answer_is_told(void)
{
    set_up();
    assert(start_streams());
    g_reachable[0] = '\0';
    g_ctx->last_video_packet_time = os_gettime_ns() - 3 * S;
    worker();
    assert(text_is("LinkStatusNoAnswer"));
    // The picture comes back by itself.
    snprintf(g_reachable, sizeof(g_reachable), "%s", HOST);
    assert(g_ctx->link_check_at_ns);
    g_advanced_ns += 6 * S;
    g_ctx->last_video_packet_time = os_gettime_ns();
    c64_link_request_probe_if_due(g_ctx, os_gettime_ns());
    assert(g_scheduled == 1);
    fake_wifi_clear_log(&g_device);
    worker();
    assert(text_is("LinkStatusEthernet") && fake_wifi_requests(&g_device) == 0);
    tear_down();

    set_up_with(C64_CONNECTION_ETHERNET);
    g_reachable[0] = '\0';
    worker();
    assert(text_is("LinkStatusIdle"));
    tear_down();
}

static void wait_for_the_search(void)
{
    while (os_atomic_load_bool(&g_ctx->address_search_active)) {
        os_sleep_ms_real(1);
    }
}

// The worker while nothing answers, every five seconds. Returns the number of
// searches.
static int stay_silent_for(int seconds)
{
    const int before = g_searches;
    for (int second = 0; second < seconds; second += 5) {
        g_advanced_ns += 5 * S;
        os_atomic_set_long(&g_ctx->link_probe_wanted, 0);
        worker();
        wait_for_the_search();
    }
    return g_searches - before;
}

// A healthy wired stream causes one question for the identity and no search.
// A device that has stopped answering is searched, with growing pauses.
static void only_a_silent_device_is_searched(void)
{
    static const struct {
        c64_connection_t connection;
        bool no_identity;
        int questions;
        int searches;
    } cases[] = {
        {C64_CONNECTION_AUTOMATIC, false, 1, 10},
        {C64_CONNECTION_AUTOMATIC, true, 1, 0}, // nothing to recognise the device by
        {C64_CONNECTION_ETHERNET, false, 0, 0},
        {C64_CONNECTION_WIFI, false, 1, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        set_up_with(cases[i].connection);
        g_no_identity = cases[i].no_identity;
        assert(stay_silent_for(0) == 0);
        g_reachable[0] = '\0';
        assert(stay_silent_for(60) == 0); // it has not answered since it was chosen
        snprintf(g_reachable, sizeof(g_reachable), "%s", HOST);
        worker();
        assert(g_ctx->streaming);
        fake_wifi_clear_log(&g_device);
        run_for(3600, true);
        assert(fake_wifi_requests(&g_device) == 0 && g_searches == 0);
        assert(g_identity_questions == cases[i].questions);

        g_reachable[0] = '\0';
        const int early = stay_silent_for(60);
        assert(early == (cases[i].searches ? 3 : 0)); // at once, then after 10 and 20 s
        assert(early + stay_silent_for(7200) == cases[i].searches);
        assert(fake_wifi_requests(&g_device) == 0);
        if (cases[i].searches) {
            // An answer allows new searches.
            snprintf(g_reachable, sizeof(g_reachable), "%s", HOST);
            worker();
            g_reachable[0] = '\0';
            assert(stay_silent_for(60) == 3);
        }
        tear_down();
    }
}

static void choose_another_device(void)
{
    pthread_mutex_lock(&g_ctx->config_mutex);
    snprintf(g_ctx->ip_address, sizeof(g_ctx->ip_address), "192.0.2.30");
    pthread_mutex_unlock(&g_ctx->config_mutex);
}

// The address that a search finds serves the stream after its identity was
// checked. The search changes nothing else, and closing does not wait for it.
static void a_found_address_is_used(void)
{
    for (int i = 0; i < 4; i++) {
        set_up();
        worker();
        FAKE_SET(&g_device, wired_status, 503);
        snprintf(g_reachable, sizeof(g_reachable), "%s", FAKE_WIFI_IP);
        snprintf(g_found, sizeof(g_found), "%s", FAKE_WIFI_IP);
        g_during_search = i == 1 ? choose_another_device : NULL;
        g_search_hangs = i == 3;
        worker();
        if (i == 3) {
            c64_link_end_search(g_ctx);
        }
        wait_for_the_search();
        assert(g_searches == 1 && !g_ctx->link_host[0]);
        if (i == 1) {
            assert(!g_ctx->wifi_sender_ip); // it is not an address of that device
            tear_down();
            continue;
        }
        if (i == 2) { // another device has the address meanwhile
            snprintf(g_foreign, sizeof(g_foreign), "%s", FAKE_WIFI_IP);
        }
        fake_wifi_clear_log(&g_device);
        worker();
        if (i == 2) {
            assert(!g_ctx->link_host[0] && fake_wifi_requests(&g_device) == 0);
        } else {
            assert(!strcmp(g_ctx->link_host, FAKE_WIFI_IP) && !strcmp(g_ctx->ip_address, HOST));
            assert(status_is(C64_LINK_STATUS_WIFI) && receives(FAKE_WIFI, FAKE_VIDEO, VIDEO_DEST));
        }
        tear_down();
    }
}

static void a_wifi_stream_tells_the_address(void)
{
    // A running Wi-Fi stream tells the address, and the device its identity, so
    // the address can be used when the configured one stops answering.
    set_up();
    start_on_wifi();
    assert(g_ctx->wifi_sender_ip == sender(FAKE_WIFI_IP).sin_addr.s_addr);
    snprintf(g_reachable, sizeof(g_reachable), "%s", FAKE_WIFI_IP);
    assert(c64_link_select_host(g_ctx));
    snprintf(g_reachable, sizeof(g_reachable), "%s", HOST);
    assert(c64_link_select_host(g_ctx));
    // Of another device, the address means nothing.
    g_ctx->wifi_sender_ip = 0;
    os_atomic_set_long(&g_ctx->link_device_changed, 1);
    assert(start_streams());
    assert(!g_ctx->wifi_sender_ip);
    tear_down();
}

// --- Streams that this source has started. ---

// The Wi-Fi stream is stopped after the change to Ethernet, also when the
// device fails at first. It is not asked for ever.
static void a_failed_stop_is_repeated(void)
{
    for (int i = 0; i < 5; i++) {
        set_up();
        start_on_wifi();
        FAKE_SET(&g_device, wired_status, 200);
        g_ctx->stream_link.next = C64_LINK_ETHERNET;
        assert(start_streams());
        switch (i) {
        case 0:
            FAKE_SET(&g_device, stop_status, 500);
            break;
        case 1:
            FAKE_SET(&g_device, list_status, 500);
            break;
        case 2:
        case 3:
            FAKE_SET(&g_device, answers_lost, true);
            break;
        case 4: // meanwhile another receiver takes the picture
            FAKE_SET(&g_device, stop_status, 500);
            break;
        }
        c64_link_stop_unused(g_ctx);
        c64_link_plan_check(g_ctx);
        assert(!nothing_left() && g_ctx->wifi_started);
        if (i == 3) { // it never answers
            fake_wifi_clear_log(&g_device);
            run_for(600, true);
            assert(fake_wifi_requests(&g_device) == 5 && !g_ctx->wifi_started);
            tear_down();
            continue;
        }
        FAKE_SET(&g_device, stop_status, 0);
        FAKE_SET(&g_device, list_status, 0);
        FAKE_SET(&g_device, answers_lost, false);
        if (i == 4) {
            fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000");
        }
        run_for(5, true);
        assert(receives(FAKE_WIFI, FAKE_VIDEO, i == 4 ? "192.0.2.99:11000" : ""));
        assert(receives(FAKE_WIFI, FAKE_AUDIO, "") && !g_ctx->wifi_started);
        fake_wifi_clear_log(&g_device);
        run_for(600, true);
        assert(fake_wifi_requests(&g_device) == 0);
        tear_down();
    }
}

static void lose_the_answer_to_a_start(void *opaque)
{
    fake_wifi_device_t *device = opaque;
    const char *last = device->log;
    for (const char *line = last; *line; line = strchr(line, '\n') + 1) {
        last = line;
    }
    if (strstr(last, ":start")) {
        device->lost = true;
    }
}

// A start whose answer is lost has started a stream. It is this source's, and
// the source stops it.
static void a_start_without_an_answer_is_stopped(void)
{
    set_up();
    g_ctx->stream_link.next = C64_LINK_WIFI;
    FAKE_SET(&g_device, opaque, &g_device);
    FAKE_SET(&g_device, on_request, lose_the_answer_to_a_start);
    assert(!c64_link_start_video(g_ctx, HOST, 64, VIDEO_DEST, AUDIO_DEST));
    assert(receives(FAKE_WIFI, FAKE_VIDEO, VIDEO_DEST));
    c64_link_stop_unused(g_ctx);
    assert(nothing_left() && !g_ctx->wifi_started);
    tear_down();

    // Ethernet, tried beside Wi-Fi.
    set_up();
    start_on_wifi();
    FAKE_SET(&g_device, wired_status, 200);
    FAKE_SET(&g_device, opaque, &g_device);
    FAKE_SET(&g_device, on_request, lose_the_answer_to_a_start);
    g_ctx->stream_link.probe_at_ns = 1;
    assert(!c64_link_probe_ethernet(g_ctx));
    assert(fake_wifi_logged(&g_device, "PUT /v1/streams/video:start?") == 2);
    assert(receives(FAKE_ETHERNET, FAKE_VIDEO, "") && !g_ctx->ethernet_started);
    assert(receives(FAKE_WIFI, FAKE_VIDEO, VIDEO_DEST));
    tear_down();
}

// --- The end of a source. ---

// Whatever the worker is doing: once the source is closed, it starts nothing
// more, and the end of the source stops every stream that it had started.
static void closing_ends_every_sequence_of_requests(void)
{
    for (int situation = 0; situation < 3; situation++) {
        for (int at = 1; at < 12; at++) {
            set_up();
            FAKE_SET(&g_device, wired_status, 503);
            if (situation > 0) {
                assert(start_streams());
                g_ctx->last_video_packet_time = os_gettime_ns();
                if (situation == 1) { // a try of Ethernet
                    g_ctx->stream_link.probe_at_ns = 1;
                } else { // a silent stream
                    g_ctx->last_audio_packet_time = 0;
                    silence_for(5 * S);
                }
                FAKE_SET(&g_device, wired_status, 200);
            }
            fake_wifi_clear_log(&g_device);
            g_close_after = at;
            FAKE_SET(&g_device, on_request, close_the_source);
            worker();
            const bool closed = g_ctx->retry_shutting_down;
            const char *after = closed ? g_device.log + g_closed_at : "";
            if (strstr(after, ":start")) {
                printf("situation %d, closed after request %d:\n%s", situation, at, g_device.log);
                assert(false);
            }
            stop_streams();
            assert(nothing_left());
            assert(receives(FAKE_ETHERNET, FAKE_VIDEO, "") && receives(FAKE_ETHERNET, FAKE_AUDIO, ""));
            assert(!g_ctx->wifi_started && !g_ctx->ethernet_started);
            g_close_after = 0;
            tear_down();
        }
    }
}

// --- Minutes of trouble. ---

typedef struct {
    bool flows[2];  // whether the packets of a stream arrive, by link
    int window[10]; // requests of the last ten seconds
    int most;       // in ten seconds
    int runs;       // of the worker
    uint64_t retried_ns;
} trouble_t;

static bool g_wired_flows;

static void send_wired_packets_if_they_arrive(void *opaque)
{
    struct c64_source *ctx = opaque;
    if (g_wired_flows) {
        os_atomic_set_long(&ctx->wired_probe_packets, 68);
    }
}

// The threads of the plugin for one second: packets arrive or not, and the
// processor thread wakes the worker as c64_video_processor_thread_func does.
static void pass_a_second(trouble_t *trouble)
{
    static const char *const own[2] = {VIDEO_DEST, AUDIO_DEST};
    const int before = fake_wifi_requests(&g_device);
    for (int tick = 0; tick < 20; tick++) {
        g_advanced_ns += S / 20;
        const uint64_t now = os_gettime_ns();
        const c64_link_t active = (c64_link_t)g_ctx->active_link;
        const int link = active == C64_LINK_WIFI ? FAKE_WIFI : FAKE_ETHERNET;
        g_wired_flows = trouble->flows[FAKE_ETHERNET];
        if (g_ctx->streaming && active != C64_LINK_NONE && trouble->flows[link]) {
            if (receives(link, FAKE_VIDEO, own[0])) {
                g_ctx->last_video_packet_time = now;
            }
            if (receives(link, FAKE_AUDIO, own[1])) {
                g_ctx->last_audio_packet_time = now;
            }
        }
        const int scheduled = g_scheduled;
        const bool silent = now - g_ctx->last_video_packet_time > c64_link_silence_threshold_ns(g_ctx, S);
        if ((!g_ctx->streaming || silent) && now - trouble->retried_ns >= S) {
            trouble->retried_ns = now;
            os_atomic_set_long(&g_ctx->link_probe_wanted, 0);
            g_scheduled++;
        } else if (g_ctx->streaming) {
            c64_link_request_probe_if_due(g_ctx, now);
        }
        if (g_scheduled != scheduled) {
            trouble->runs++;
            worker();
        }
    }
    memmove(trouble->window, trouble->window + 1, sizeof(trouble->window) - sizeof(trouble->window[0]));
    trouble->window[9] = fake_wifi_requests(&g_device) - before;
    int sum = 0;
    for (int i = 0; i < 10; i++) {
        sum += trouble->window[i];
    }
    trouble->most = sum > trouble->most ? sum : trouble->most;
    pthread_mutex_lock(&g_device.lock);
    if (strlen(g_device.log) > sizeof(g_device.log) / 2) {
        g_device.log[0] = '\0';
    }
    pthread_mutex_unlock(&g_device.lock);
}

// After every kind of refusal of every request, with and without a picture, the
// device gets few requests, and Ethernet gets its chance again.
static void refusals_do_not_cause_a_flood(void)
{
    static const int answers[] = {401, 404, 500, 501, 503};
    for (int request = 0; request < 7; request++) {
        for (size_t i = 0; i < (request < 5 ? sizeof(answers) / sizeof(answers[0]) : 1); i++) {
            for (int picture = 0; picture < 2; picture++) {
                set_up();
                trouble_t trouble = {.flows = {true, true}};
                FAKE_SET(&g_device, opaque, g_ctx);
                FAKE_SET(&g_device, on_wired_video, send_wired_packets_if_they_arrive);
                start_on_wifi();
                c64_link_plan_check(g_ctx);
                pass_a_second(&trouble);
                switch (request) {
                case 0:
                    // A wired start knows no 501; it would mean firmware without REST control.
                    FAKE_SET(&g_device, wired_status, answers[i] == 501 ? 500 : answers[i]);
                    break;
                case 1:
                    FAKE_SET(&g_device, wifi_status, answers[i]);
                    break;
                case 2:
                    FAKE_SET(&g_device, audio_status, answers[i]);
                    break;
                case 3:
                    FAKE_SET(&g_device, list_status, answers[i]);
                    break;
                case 4:
                    FAKE_SET(&g_device, stop_status, answers[i]);
                    break;
                case 5:
                    FAKE_SET(&g_device, answers_lost, true);
                    break;
                case 6: // another receiver has the stream
                    fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_VIDEO, "192.0.2.99:11000");
                    fake_wifi_set_receiver(&g_device, FAKE_WIFI, FAKE_AUDIO, "192.0.2.99:11001");
                    break;
                }
                // The picture stops for two seconds, so the streams start again.
                trouble.flows[FAKE_WIFI] = false;
                pass_a_second(&trouble);
                pass_a_second(&trouble);
                trouble.flows[FAKE_WIFI] = picture != 0;
                for (int second = 0; second < 60; second++) {
                    pass_a_second(&trouble);
                }
                if (trouble.most > 50 || trouble.runs > 70) {
                    printf("request %d answered with %d, picture %d: %d requests in 10 s, %d runs ", request,
                           answers[i], picture, trouble.most, trouble.runs);
                    assert(false);
                }
                // The cable comes back, and the device answers as usual.
                FAKE_SET(&g_device, wired_status, 200);
                FAKE_SET(&g_device, wifi_status, 200);
                FAKE_SET(&g_device, audio_status, 0);
                FAKE_SET(&g_device, list_status, 0);
                FAKE_SET(&g_device, stop_status, 0);
                FAKE_SET(&g_device, answers_lost, false);
                trouble.flows[FAKE_WIFI] = true;
                for (int second = 0; second < 90; second++) {
                    pass_a_second(&trouble);
                }
                if (g_ctx->active_link != C64_LINK_ETHERNET || !status_is(C64_LINK_STATUS_ETHERNET)) {
                    printf("request %d answered with %d, picture %d: link %ld, status %ld ", request, answers[i],
                           picture, g_ctx->active_link, g_ctx->link_status);
                    assert(false);
                }
                assert(request == 6 || nothing_left());
                tear_down();
            }
        }
    }
}

// Any sequence of such events, for each setting. The numbers are pseudo-random
// and the same in every run.
static void no_sequence_of_events_causes_a_flood(void)
{
    static const int answers[] = {200, 200, 200, 200, 401, 404, 500, 501, 503};
    static const c64_connection_t connections[] = {C64_CONNECTION_AUTOMATIC, C64_CONNECTION_ETHERNET,
                                                   C64_CONNECTION_WIFI};
    uint32_t seed = 1;
    for (int run = 0; run < 24; run++) {
        const c64_connection_t connection = connections[run % 3];
        set_up_with(connection);
        set_alias(FAKE_WIFI_IP);
        trouble_t trouble = {.flows = {true, true}};
        FAKE_SET(&g_device, opaque, g_ctx);
        FAKE_SET(&g_device, on_wired_video, send_wired_packets_if_they_arrive);
        for (int event = 0; event < 40; event++) {
            seed = seed * 1103515245U + 12345U;
            const int answer = answers[(seed >> 20) % (sizeof(answers) / sizeof(answers[0]))];
            switch ((seed >> 16) % 13) {
            case 0:
            case 1:
                FAKE_SET(&g_device, wired_status, answer == 501 ? 500 : answer);
                break;
            case 2:
                FAKE_SET(&g_device, wifi_status, answer);
                break;
            case 3:
                FAKE_SET(&g_device, audio_status, answer);
                break;
            case 4:
                FAKE_SET(&g_device, list_status, answer == 200 ? 0 : answer);
                break;
            case 5:
                FAKE_SET(&g_device, stop_status, answer == 200 ? 0 : answer);
                break;
            case 6:
                trouble.flows[FAKE_ETHERNET] = !trouble.flows[FAKE_ETHERNET];
                break;
            case 7:
                trouble.flows[FAKE_WIFI] = !trouble.flows[FAKE_WIFI];
                break;
            case 8:
                snprintf(g_reachable, sizeof(g_reachable), "%s", (seed >> 24) & 1 ? HOST : FAKE_WIFI_IP);
                break;
            case 9:
                snprintf(g_foreign, sizeof(g_foreign), "%s", (seed >> 24) & 1 ? "" : FAKE_WIFI_IP);
                break;
            case 10:
                FAKE_SET(&g_device, stops_first, (seed >> 24) & 1);
                break;
            case 11:
                FAKE_SET(&g_device, answers_lost, ((seed >> 24) & 3) == 0);
                break;
            case 12: // the streams end from outside
                for (int link = 0; link < 2; link++) {
                    fake_wifi_set_receiver(&g_device, link, FAKE_VIDEO, "");
                    fake_wifi_set_receiver(&g_device, link, (seed >> 24) & 1, "");
                }
                break;
            }
            for (uint32_t second = 0; second < 1 + (seed >> 26); second++) {
                pass_a_second(&trouble);
            }
        }
        if (trouble.most > 50) {
            printf("run %d: %d requests in 10 s ", run, trouble.most);
            assert(false);
        }
        // The trouble ends. Nothing of it stays.
        g_foreign[0] = '\0';
        snprintf(g_reachable, sizeof(g_reachable), "%s", HOST);
        FAKE_SET(&g_device, wired_status, 200);
        FAKE_SET(&g_device, wifi_status, 200);
        FAKE_SET(&g_device, audio_status, 0);
        FAKE_SET(&g_device, list_status, 0);
        FAKE_SET(&g_device, stop_status, 0);
        FAKE_SET(&g_device, answers_lost, false);
        trouble.flows[FAKE_ETHERNET] = trouble.flows[FAKE_WIFI] = true;
        for (int second = 0; second < 700; second++) {
            pass_a_second(&trouble);
        }
        trouble.most = 0;
        for (int second = 0; second < 300; second++) {
            pass_a_second(&trouble);
        }
        assert(g_ctx->streaming && trouble.most <= 10);
        assert(status_is(connection == C64_CONNECTION_WIFI ? C64_LINK_STATUS_WIFI : C64_LINK_STATUS_ETHERNET));
        const int used = connection == C64_CONNECTION_WIFI ? FAKE_WIFI : FAKE_ETHERNET;
        assert(receives(used, FAKE_VIDEO, VIDEO_DEST) && receives(used, FAKE_AUDIO, AUDIO_DEST));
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
    c64_link_plan_check(g_ctx);
    assert(!g_ctx->link_check_at_ns); // nothing to do for a wired stream
    assert(apply(1, "mono", 48000, 1, false));
    assert(!c64_link_update(g_ctx, HOST, VIDEO_DEST, AUDIO_DEST));
    c64_link_plan_check(g_ctx);
    assert(!g_ctx->link_check_at_ns);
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
    assert(c64_stream_link_probe_due(&g_ctx->stream_link, C64_LINK_WIFI, os_gettime_ns()));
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
    for (long status = C64_LINK_STATUS_IDLE; status <= C64_LINK_STATUS_NO_ANSWER; status++) {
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
    assert(!c64_rest_stream_probe(client, long_destination, NULL));
    assert(!c64_rest_stream_probe(NULL, VIDEO_DEST, NULL));
    assert(!c64_rest_stream_stop_wifi(NULL, false));
    assert(!c64_rest_stream_list(NULL, streams, 1, &count, NULL, NULL));
    assert(fake_wifi_requests(&g_device) == 0);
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
    RUN_TEST(a_refused_sound_does_not_end_the_picture);
    RUN_TEST(a_refused_sound_is_not_taken_back);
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
    RUN_TEST(closing_does_not_wait_long_for_an_answer);
    RUN_TEST(closing_ends_the_stop_of_unused_streams);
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
    RUN_TEST(an_address_is_used_only_with_the_identity_of_the_device);
    RUN_TEST(a_device_that_does_not_answer_is_told);
    RUN_TEST(only_a_silent_device_is_searched);
    RUN_TEST(a_found_address_is_used);
    RUN_TEST(a_wifi_stream_tells_the_address);
    RUN_TEST(a_failed_stop_is_repeated);
    RUN_TEST(a_start_without_an_answer_is_stopped);
    RUN_TEST(closing_ends_every_sequence_of_requests);
    RUN_TEST(refusals_do_not_cause_a_flood);
    RUN_TEST(no_sequence_of_events_causes_a_flood);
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
