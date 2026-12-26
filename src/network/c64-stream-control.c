#include "c64-stream-control.h"
#include "c64-link-control.h"
#include "c64-logging.h"
#include "c64-protocol.h"
#include "c64-rest-client.h"
#include "c64-types.h"
#include <string.h>
#include <util/platform.h>

#define C64_STREAM_RETRY_NS (60ULL * 1000000000ULL)
#define STREAM_CONTROL_LOG_PREFIX "STREAM_CONTROL:"

bool c64_stream_control_should_fallback(c64_rest_outcome_t outcome)
{
    return outcome == C64_REST_NOT_SUPPORTED;
}

// A 404 means a device without this request, or firmware with the stream list
// that cannot find this computer on its wired port. The latter must not send
// later starts to the legacy protocol, which cannot tell the reason.
static bool c64_stream_destination_unknown(struct c64_source *context, long status)
{
    c64_rest_stream_t streams[4];
    size_t count = 0;
    return status == 404 && c64_rest_stream_list(context->rest_client, streams, 4, &count, NULL, NULL);
}

void c64_stream_control_expect_palette(struct c64_source *context)
{
    // Every video (re)start may follow a firmware reboot, which restarts the palette
    // generation counter. Drop only the ordering baseline so the last complete LUT
    // survives until the first palette packet of the new stream arrives.
    pthread_mutex_lock(&context->palette_mutex);
    context->device_palette.ordering_valid = false;
    pthread_mutex_unlock(&context->palette_mutex);
}

bool c64_stream_control_to(struct c64_source *context, const char *host, uint32_t control_port, bool enable,
                           uint8_t stream_id, const char *destination)
{
    if (!context || !host) {
        return false;
    }
    context->ethernet_refused = false;
    context->wired_start_status = 0;
    // Receive-only sources deliberately have no remote device to control.
    if (!strcmp(host, "0.0.0.0")) {
        return true;
    }

    const c64_stream_transport_t transport = (c64_stream_transport_t)context->stream_control_transport;
    if (transport == C64_STREAM_TRANSPORT_REST && !context->rest_client) {
        return false;
    }
    const uint64_t now = os_gettime_ns();
    const bool wants_palette = enable && stream_id == 0 && os_atomic_load_bool(&context->follow_device_palette);
    if (wants_palette) {
        c64_stream_control_expect_palette(context);
    }
    const bool try_rest = transport != C64_STREAM_TRANSPORT_LEGACY && context->rest_client &&
                          (transport == C64_STREAM_TRANSPORT_REST || now >= context->stream_rest_demoted_until_ns);
    // A REST request that went unanswered is a transient stall, not a device
    // without REST: it must not disable runtime palettes for later starts.
    bool rest_stalled = false;
    if (try_rest) {
        c64_rest_outcome_t outcome = C64_REST_UNREACHABLE;
        long status = 0;
        const bool palette = wants_palette && os_atomic_load_bool(&context->device_palette_request_supported);
        bool ok = enable ? c64_rest_stream_start_with_outcome(context->rest_client, stream_id == 1, destination,
                                                              palette, &outcome, &status)
                         : c64_rest_stream_stop_with_outcome(context->rest_client, stream_id == 1, &outcome, &status);
        if (!ok && enable && palette && outcome == C64_REST_BAD_REQUEST) {
            C64_LOG_INFO("" STREAM_CONTROL_LOG_PREFIX
                         " Device does not support runtime palette packets; starting video without them");
            os_atomic_set_bool(&context->device_palette_request_supported, false);
            os_atomic_set_long(&context->device_palette_status, C64_DEVICE_PALETTE_UNSUPPORTED);
            ok = c64_rest_stream_start_with_outcome(context->rest_client, false, destination, false, &outcome, &status);
        }
        if (ok) {
            if (palette && os_atomic_load_bool(&context->device_palette_request_supported)) {
                os_atomic_set_long(&context->device_palette_status, C64_DEVICE_PALETTE_REQUESTED);
            }
            C64_LOG_INFO("" STREAM_CONTROL_LOG_PREFIX " Stream %u %s via REST", stream_id,
                         enable ? "started" : "stopped");
            return true;
        }
        if (enable) {
            context->wired_start_status = status;
            const bool destination_unknown = c64_stream_destination_unknown(context, status);
            context->ethernet_refused = destination_unknown || outcome == C64_REST_SERVER_ERROR;
            if (destination_unknown) {
                C64_LOG_WARNING("" STREAM_CONTROL_LOG_PREFIX " The device cannot find this computer over Ethernet");
                return false;
            }
        }
        if (transport == C64_STREAM_TRANSPORT_REST) {
            return false;
        }
        if (c64_stream_control_should_fallback(outcome)) {
            context->stream_rest_demoted_until_ns = status == 404 ? UINT64_MAX : now + C64_STREAM_RETRY_NS;
        } else if (outcome != C64_REST_UNREACHABLE) {
            return false;
        } else {
            rest_stalled = true;
        }
        // UNREACHABLE: no HTTP answer in time. The web server can stall while
        // the control port still works, so try it for this command without
        // demoting REST. It is no auth bypass: a 401/403 answer is FORBIDDEN,
        // which never falls back.
    }

    if (wants_palette && !rest_stalled) {
        if (os_atomic_load_long(&context->device_palette_status) != C64_DEVICE_PALETTE_UNSUPPORTED) {
            C64_LOG_INFO("" STREAM_CONTROL_LOG_PREFIX
                         " Runtime device palettes require REST stream control; continuing without them");
        }
        os_atomic_set_long(&context->device_palette_status, C64_DEVICE_PALETTE_UNSUPPORTED);
    }

    return c64_send_control_command_to(host, control_port, enable, stream_id, destination);
}

bool c64_stream_control_stop_all_to(struct c64_source *context, const char *host, uint32_t control_port)
{
    // Both stops must be attempted even when the first one fails.
    const bool video_stopped = c64_stream_control_to(context, host, control_port, false, 0, NULL);
    const bool audio_stopped = c64_stream_control_to(context, host, control_port, false, 1, NULL);
    return video_stopped && audio_stopped;
}

bool c64_stream_control(struct c64_source *context, bool enable, uint8_t stream_id, const char *destination)
{
    if (!context) {
        return false;
    }
    char host[64];
    c64_link_control_host(context, host, sizeof(host));
    return c64_stream_control_to(context, host, context->control_port, enable, stream_id, destination);
}
