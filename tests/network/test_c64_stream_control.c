/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "c64-link-control.h"
#include "c64-stream-control.h"
#include "c64-rest-client.h"
#include "c64-types.h"

#include <util/platform.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>

// Provided by the plugin; redefined here so the test links without plugin-main.c.
bool c64_debug_logging = false;

#define TEST(name) static void name(void)
#define RUN_TEST(name)                                                                                               \
    do {                                                                                                             \
        printf("Running test: %s ... ", #name);                                                                     \
        name();                                                                                                      \
        printf("OK\n");                                                                                              \
    } while (0)

// --- REST client stub state, controlled per-test. ---

static struct {
    int start_calls;
    int stop_calls;
    bool start_ok;
    bool reject_palette;
    bool stop_ok;
    c64_rest_outcome_t start_outcome;
    c64_rest_outcome_t stop_outcome;
    long start_status;
    long stop_status;
    bool last_start_audio;
    bool last_start_palette;
    bool last_stop_audio;
    char last_destination[256];
} g_rest;

static struct {
    int calls;
    bool ok;
    char last_host[64];
    uint32_t last_port;
    bool last_enable;
    uint8_t last_stream_id;
    char last_destination[256];
} g_legacy;

// Whether the device lists its streams, which firmware with Wi-Fi streams does.
static bool g_stream_list_ok;

static int g_dummy_client_marker;
static c64_rest_client_t *const kDummyClient = (c64_rest_client_t *)&g_dummy_client_marker;

static void reset_stubs(void)
{
    memset(&g_rest, 0, sizeof(g_rest));
    memset(&g_legacy, 0, sizeof(g_legacy));
    g_legacy.ok = true;
    g_stream_list_ok = false;
}

// Follow-device tests take palette_mutex, which a zeroed struct does not initialize on every platform.
static void init_follow_ctx(struct c64_source *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    pthread_mutex_init(&ctx->palette_mutex, NULL);
    ctx->stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx->rest_client = kDummyClient;
    ctx->follow_device_palette = true;
    ctx->device_palette_request_supported = true;
}

bool c64_rest_stream_start_with_outcome(c64_rest_client_t *client, bool audio, const char *destination, bool palette,
                                        c64_rest_outcome_t *outcome, long *status)
{
    (void)client;
    g_rest.start_calls++;
    g_rest.last_start_audio = audio;
    g_rest.last_start_palette = palette;
    if (destination) {
        snprintf(g_rest.last_destination, sizeof(g_rest.last_destination), "%s", destination);
    }
    if (outcome) {
        *outcome = g_rest.start_outcome;
    }
    if (status) {
        *status = g_rest.start_status;
    }
    if (palette && g_rest.reject_palette) {
        if (outcome) {
            *outcome = C64_REST_BAD_REQUEST;
        }
        if (status) {
            *status = 400;
        }
        return false;
    }
    return g_rest.start_ok;
}

bool c64_rest_stream_stop_with_outcome(c64_rest_client_t *client, bool audio, c64_rest_outcome_t *outcome, long *status)
{
    (void)client;
    g_rest.stop_calls++;
    g_rest.last_stop_audio = audio;
    if (outcome) {
        *outcome = g_rest.stop_outcome;
    }
    if (status) {
        *status = g_rest.stop_status;
    }
    return g_rest.stop_ok;
}

bool c64_rest_stream_list(c64_rest_client_t *client, c64_rest_stream_t *streams, size_t max_streams, size_t *count,
                          c64_rest_outcome_t *outcome, long *status)
{
    (void)client;
    (void)streams;
    (void)max_streams;
    (void)outcome;
    (void)status;
    *count = 0;
    return g_stream_list_ok;
}

void c64_link_control_host(struct c64_source *context, char *host, size_t host_size)
{
    snprintf(host, host_size, "%s", context->link_host[0] ? context->link_host : context->ip_address);
}

bool c64_send_control_command_to(const char *host, uint32_t control_port, bool enable, uint8_t stream_id,
                                 const char *destination)
{
    g_legacy.calls++;
    if (host) {
        snprintf(g_legacy.last_host, sizeof(g_legacy.last_host), "%s", host);
    }
    g_legacy.last_port = control_port;
    g_legacy.last_enable = enable;
    g_legacy.last_stream_id = stream_id;
    if (destination) {
        snprintf(g_legacy.last_destination, sizeof(g_legacy.last_destination), "%s", destination);
    }
    return g_legacy.ok;
}

// --- Negotiation table: c64_stream_control_should_fallback, all outcomes. ---

TEST(should_fallback_only_for_not_supported)
{
    assert(!c64_stream_control_should_fallback(C64_REST_OK));
    assert(c64_stream_control_should_fallback(C64_REST_NOT_SUPPORTED));
    assert(!c64_stream_control_should_fallback(C64_REST_FORBIDDEN));
    assert(!c64_stream_control_should_fallback(C64_REST_BAD_REQUEST));
    assert(!c64_stream_control_should_fallback(C64_REST_UNREACHABLE));
    assert(!c64_stream_control_should_fallback(C64_REST_SERVER_ERROR));
}

// --- c64_stream_control_to negotiation policy. ---

TEST(rest_success_never_falls_back)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    g_rest.start_ok = true;
    g_rest.start_outcome = C64_REST_OK;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 1, "5.6.7.8:12345");

    assert(ok);
    assert(g_rest.start_calls == 1);
    assert(g_rest.last_start_audio); // stream_id == 1 => audio
    assert(!g_rest.last_start_palette);
    assert(strcmp(g_rest.last_destination, "5.6.7.8:12345") == 0);
    assert(g_legacy.calls == 0);
}

TEST(device_palette_is_requested_only_for_video)
{
    reset_stubs();
    struct c64_source ctx;
    init_follow_ctx(&ctx);
    g_rest.start_ok = true;

    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(g_rest.last_start_palette);
    assert(ctx.device_palette_status == C64_DEVICE_PALETTE_REQUESTED);

    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 1, "dest"));
    assert(!g_rest.last_start_palette);
}

TEST(video_start_in_follow_mode_resets_palette_generation_baseline)
{
    // A device reboot restarts its palette generation counter. Any video start,
    // including the "already streaming" reconnect path, must drop the stale baseline
    // or every post-reboot palette packet is rejected as not newer.
    reset_stubs();
    struct c64_source ctx;
    init_follow_ctx(&ctx);
    g_rest.start_ok = true;
    g_rest.stop_ok = true;

    ctx.device_palette.ordering_valid = true;
    ctx.device_palette.generation = 503;
    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(!ctx.device_palette.ordering_valid);
    assert(ctx.device_palette.generation == 503); // LUT and generation value are kept

    // Audio start and stops leave the baseline alone.
    ctx.device_palette.ordering_valid = true;
    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 1, "dest"));
    assert(ctx.device_palette.ordering_valid);
    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, false, 0, "dest"));
    assert(ctx.device_palette.ordering_valid);

    // Without follow mode there is no baseline to reset.
    ctx.follow_device_palette = false;
    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(ctx.device_palette.ordering_valid);

    // Legacy transport (no REST client) resets too: the start still reaches the device.
    ctx.follow_device_palette = true;
    ctx.rest_client = NULL;
    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(!ctx.device_palette.ordering_valid);
}

TEST(device_palette_rejection_retries_without_palette)
{
    reset_stubs();
    struct c64_source ctx;
    init_follow_ctx(&ctx);
    g_rest.reject_palette = true;
    g_rest.start_ok = true;

    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(g_rest.start_calls == 2);
    assert(!g_rest.last_start_palette);
    assert(g_legacy.calls == 0);
    assert(!ctx.device_palette_request_supported);
    assert(ctx.device_palette_status == C64_DEVICE_PALETTE_UNSUPPORTED);

    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(g_rest.start_calls == 3);
    assert(!g_rest.last_start_palette);
}

// A stalled REST start falls back to legacy for that start only; the device
// still gets runtime palettes requested on the next start.
TEST(rest_stall_keeps_device_palette_supported)
{
    reset_stubs();
    struct c64_source ctx;
    init_follow_ctx(&ctx);
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_UNREACHABLE;

    assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(g_legacy.calls == 1);
    assert(ctx.device_palette_request_supported);
    assert(ctx.device_palette_status != C64_DEVICE_PALETTE_UNSUPPORTED);
}

TEST(not_supported_404_demotes_permanently_and_falls_back)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_NOT_SUPPORTED;
    g_rest.start_status = 404;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "5.6.7.8:12345");

    assert(ok); // legacy fallback succeeds
    assert(g_rest.start_calls == 1);
    assert(g_legacy.calls == 1);
    assert(g_legacy.last_enable); // enable was true
    assert(g_legacy.last_stream_id == 0);
    assert(ctx.stream_rest_demoted_until_ns == UINT64_MAX); // 404 = permanent demotion
}

// Firmware that lists its streams answers 404 when it cannot find this computer
// on its wired port. REST stays in use, and the caller learns of the refusal.
TEST(unknown_destination_404_is_a_refusal_not_a_missing_request)
{
    static const int transports[] = {C64_STREAM_TRANSPORT_AUTO, C64_STREAM_TRANSPORT_REST};
    for (size_t i = 0; i < sizeof(transports) / sizeof(transports[0]); i++) {
        reset_stubs();
        g_stream_list_ok = true;
        struct c64_source ctx = {0};
        ctx.stream_control_transport = transports[i];
        ctx.rest_client = kDummyClient;
        ctx.has_stream_list = true;
        g_rest.start_outcome = C64_REST_NOT_SUPPORTED;
        g_rest.start_status = 404;

        assert(!c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
        assert(ctx.ethernet_refused);
        assert(g_legacy.calls == 0);
        assert(ctx.stream_rest_demoted_until_ns == 0);

        g_rest.start_ok = true;
        assert(c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
        assert(!ctx.ethernet_refused);
    }
}

TEST(only_a_server_error_or_an_unknown_destination_is_a_refusal)
{
    static const struct {
        c64_rest_outcome_t outcome;
        long status;
        bool refused;
    } cases[] = {
        {C64_REST_SERVER_ERROR, 503, true},   {C64_REST_SERVER_ERROR, 500, true}, {C64_REST_NOT_SUPPORTED, 404, false},
        {C64_REST_NOT_SUPPORTED, 501, false}, {C64_REST_FORBIDDEN, 403, false},   {C64_REST_BAD_REQUEST, 400, false},
        {C64_REST_UNREACHABLE, 0, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset_stubs();
        struct c64_source ctx = {0};
        ctx.rest_client = kDummyClient;
        g_rest.start_outcome = cases[i].outcome;
        g_rest.start_status = cases[i].status;
        (void)c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");
        assert(ctx.ethernet_refused == cases[i].refused);
    }
}

TEST(not_supported_501_demotes_with_expiry_and_falls_back)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_NOT_SUPPORTED;
    g_rest.start_status = 501;

    uint64_t before = os_gettime_ns();
    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");
    uint64_t after = os_gettime_ns();

    assert(ok);
    assert(g_legacy.calls == 1);
    // 501 demotes with a ~60s expiry, not permanently.
    assert(ctx.stream_rest_demoted_until_ns != UINT64_MAX);
    assert(ctx.stream_rest_demoted_until_ns >= before + 59ULL * 1000000000ULL);
    assert(ctx.stream_rest_demoted_until_ns <= after + 61ULL * 1000000000ULL);
}

TEST(forbidden_403_never_falls_back)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_FORBIDDEN;
    g_rest.start_status = 403;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    // Constraint: 403 must never trigger a fallback (auth bypass).
    assert(!ok);
    assert(g_rest.start_calls == 1);
    assert(g_legacy.calls == 0);
    assert(ctx.stream_rest_demoted_until_ns == 0);
}

// A REST request without an answer (stalled web server) is retried once over
// the control port, without demoting REST for later commands.
TEST(unreachable_tries_legacy_without_demotion)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_UNREACHABLE;
    g_rest.start_status = 0;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    assert(ok == g_legacy.ok);
    assert(g_legacy.calls == 1);
    assert(ctx.stream_rest_demoted_until_ns == 0);

    // Device really down: both fail, still no demotion.
    reset_stubs();
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_UNREACHABLE;
    g_legacy.ok = false;
    assert(!c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(g_legacy.calls == 1);
    assert(ctx.stream_rest_demoted_until_ns == 0);

    // Force REST never falls back.
    reset_stubs();
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_REST;
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_UNREACHABLE;
    assert(!c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(g_legacy.calls == 0);
}

TEST(bad_request_never_falls_back)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_BAD_REQUEST;
    g_rest.start_status = 400;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    assert(!ok);
    assert(g_legacy.calls == 0);
    assert(ctx.stream_rest_demoted_until_ns == 0);
}

TEST(server_error_never_falls_back)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_SERVER_ERROR;
    g_rest.start_status = 500;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    assert(!ok);
    assert(g_legacy.calls == 0);
    assert(ctx.stream_rest_demoted_until_ns == 0);
}

TEST(forced_legacy_never_tries_rest)
{
    reset_stubs();
    struct c64_source ctx;
    // Follow mode locks palette_mutex. A zeroed pthread mutex happens to work
    // on Linux but crashes on Windows (w32-pthreads), so initialise it.
    init_follow_ctx(&ctx);
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_LEGACY;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    assert(ok);
    assert(g_rest.start_calls == 0);
    assert(g_legacy.calls == 1);
    assert(ctx.device_palette_status == C64_DEVICE_PALETTE_UNSUPPORTED);
}

TEST(forced_rest_never_falls_back_even_when_fallback_eligible)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_REST;
    ctx.rest_client = kDummyClient;
    g_rest.start_ok = false;
    g_rest.start_outcome = C64_REST_NOT_SUPPORTED; // would normally be fallback-eligible
    g_rest.start_status = 404;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    assert(!ok);
    assert(g_rest.start_calls == 1);
    assert(g_legacy.calls == 0);
    assert(ctx.stream_rest_demoted_until_ns == 0); // never recorded; forced REST short-circuits first
}

TEST(permanent_demotion_skips_rest_on_next_call)
{
    reset_stubs();
    struct c64_source ctx;
    init_follow_ctx(&ctx); // initialises palette_mutex, needed by follow mode
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    ctx.stream_rest_demoted_until_ns = UINT64_MAX;
    ctx.follow_device_palette = true;
    ctx.device_palette_request_supported = true;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    assert(ok);
    assert(g_rest.start_calls == 0);
    assert(g_legacy.calls == 1);
    assert(ctx.device_palette_status == C64_DEVICE_PALETTE_UNSUPPORTED);
}

TEST(expiry_demotion_retries_rest_after_expiry)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    ctx.stream_rest_demoted_until_ns = os_gettime_ns() - 1; // already expired
    g_rest.start_ok = true;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    assert(ok);
    assert(g_rest.start_calls == 1);
    assert(g_legacy.calls == 0);
}

TEST(no_rest_client_goes_straight_to_legacy)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = NULL;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest");

    assert(ok);
    assert(g_rest.start_calls == 0);
    assert(g_legacy.calls == 1);
}

TEST(stop_uses_stop_with_outcome_and_audio_flag)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_AUTO;
    ctx.rest_client = kDummyClient;
    g_rest.stop_ok = true;

    bool ok = c64_stream_control_to(&ctx, "1.2.3.4", 64, false, 1, NULL);

    assert(ok);
    assert(g_rest.stop_calls == 1);
    assert(g_rest.start_calls == 0);
    assert(g_rest.last_stop_audio); // stream_id == 1 => audio
    assert(g_legacy.calls == 0);
}

TEST(forced_rest_without_client_does_not_use_legacy)
{
    reset_stubs();
    struct c64_source ctx = {0};
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_REST;

    assert(!c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(!c64_stream_control_to(&ctx, "1.2.3.4", 64, false, 1, NULL));
    assert(g_rest.start_calls == 0);
    assert(g_rest.stop_calls == 0);
    assert(g_legacy.calls == 0);
}

TEST(receive_only_mode_requires_no_remote_control)
{
    static const int transports[] = {C64_STREAM_TRANSPORT_AUTO, C64_STREAM_TRANSPORT_REST, C64_STREAM_TRANSPORT_LEGACY};
    for (size_t i = 0; i < sizeof(transports) / sizeof(transports[0]); i++) {
        reset_stubs();
        struct c64_source ctx = {0};
        ctx.stream_control_transport = transports[i];
        assert(c64_stream_control_to(&ctx, "0.0.0.0", 64, true, 0, "dest"));
        assert(c64_stream_control_stop_all_to(&ctx, "0.0.0.0", 64));
        assert(g_rest.start_calls == 0);
        assert(g_rest.stop_calls == 0);
        assert(g_legacy.calls == 0);
    }
}

TEST(legacy_send_failures_are_reported)
{
    static const int transports[] = {C64_STREAM_TRANSPORT_AUTO, C64_STREAM_TRANSPORT_LEGACY};
    for (size_t i = 0; i < sizeof(transports) / sizeof(transports[0]); i++) {
        reset_stubs();
        struct c64_source ctx = {0};
        ctx.stream_control_transport = transports[i];
        g_legacy.ok = false;
        assert(!c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
        assert(!c64_stream_control_to(&ctx, "1.2.3.4", 64, false, 1, NULL));
        assert(g_legacy.calls == 2);
    }

    reset_stubs();
    struct c64_source ctx = {0};
    ctx.rest_client = kDummyClient;
    g_rest.start_outcome = C64_REST_NOT_SUPPORTED;
    g_rest.start_status = 404;
    g_legacy.ok = false;
    assert(!c64_stream_control_to(&ctx, "1.2.3.4", 64, true, 0, "dest"));
    assert(g_rest.start_calls == 1);
    assert(g_legacy.calls == 1);
}

TEST(stop_all_attempts_audio_after_video_failure)
{
    reset_stubs();
    struct c64_source ctx = {0};
    ctx.rest_client = kDummyClient;
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_REST;
    g_rest.stop_ok = false;
    g_rest.stop_outcome = C64_REST_UNREACHABLE;
    assert(!c64_stream_control_stop_all_to(&ctx, "1.2.3.4", 64));
    assert(g_rest.stop_calls == 2);
    assert(g_rest.last_stop_audio);

    reset_stubs();
    g_rest.stop_ok = true;
    assert(c64_stream_control_stop_all_to(&ctx, "1.2.3.4", 64));
    assert(g_rest.stop_calls == 2);

    reset_stubs();
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_LEGACY;
    g_legacy.ok = false;
    assert(!c64_stream_control_stop_all_to(&ctx, "1.2.3.4", 64));
    assert(g_legacy.calls == 2);
    assert(g_legacy.last_stream_id == 1);
}

TEST(null_context_or_host_returns_false)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rest_client = kDummyClient;

    assert(!c64_stream_control_to(NULL, "1.2.3.4", 64, true, 0, "dest"));
    assert(!c64_stream_control_to(&ctx, NULL, 64, true, 0, "dest"));
    assert(g_rest.start_calls == 0);
    assert(g_legacy.calls == 0);
}

TEST(wrapper_reads_host_and_port_from_context)
{
    reset_stubs();
    struct c64_source ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.stream_control_transport = C64_STREAM_TRANSPORT_LEGACY;
    snprintf(ctx.ip_address, sizeof(ctx.ip_address), "%s", "192.168.1.64");
    ctx.control_port = 64;

    bool ok = c64_stream_control(&ctx, true, 0, "dest");

    assert(ok);
    assert(g_legacy.calls == 1);
    assert(strcmp(g_legacy.last_host, "192.168.1.64") == 0);
    assert(g_legacy.last_port == 64);
}

TEST(wrapper_null_context_returns_false)
{
    reset_stubs();
    assert(!c64_stream_control(NULL, true, 0, "dest"));
    assert(g_rest.start_calls == 0);
    assert(g_legacy.calls == 0);
}

int main(void)
{
    // Unbuffered, so the last test started is visible if the process crashes.
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN_TEST(should_fallback_only_for_not_supported);
    RUN_TEST(rest_success_never_falls_back);
    RUN_TEST(device_palette_is_requested_only_for_video);
    RUN_TEST(video_start_in_follow_mode_resets_palette_generation_baseline);
    RUN_TEST(device_palette_rejection_retries_without_palette);
    RUN_TEST(rest_stall_keeps_device_palette_supported);
    RUN_TEST(not_supported_404_demotes_permanently_and_falls_back);
    RUN_TEST(unknown_destination_404_is_a_refusal_not_a_missing_request);
    RUN_TEST(only_a_server_error_or_an_unknown_destination_is_a_refusal);
    RUN_TEST(not_supported_501_demotes_with_expiry_and_falls_back);
    RUN_TEST(forbidden_403_never_falls_back);
    RUN_TEST(unreachable_tries_legacy_without_demotion);
    RUN_TEST(bad_request_never_falls_back);
    RUN_TEST(server_error_never_falls_back);
    RUN_TEST(forced_legacy_never_tries_rest);
    RUN_TEST(forced_rest_never_falls_back_even_when_fallback_eligible);
    RUN_TEST(permanent_demotion_skips_rest_on_next_call);
    RUN_TEST(expiry_demotion_retries_rest_after_expiry);
    RUN_TEST(no_rest_client_goes_straight_to_legacy);
    RUN_TEST(stop_uses_stop_with_outcome_and_audio_flag);
    RUN_TEST(forced_rest_without_client_does_not_use_legacy);
    RUN_TEST(receive_only_mode_requires_no_remote_control);
    RUN_TEST(legacy_send_failures_are_reported);
    RUN_TEST(stop_all_attempts_audio_after_video_failure);
    RUN_TEST(null_context_or_host_returns_false);
    RUN_TEST(wrapper_reads_host_and_port_from_context);
    RUN_TEST(wrapper_null_context_returns_false);
    return 0;
}
