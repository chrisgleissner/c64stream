/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include "c64-retry.h"

#include "c64-link-control.h"
#include "c64-logging.h"
#include "c64-network.h"
#include "c64-stream-control.h"
#include "c64-source.h"
#include "c64-types.h"
#include "device/c64-device.h"

#include <stdio.h>
#include <util/platform.h>

// Waiting a little longer than the normal two-second initial packet grace
// avoids switching interfaces for a device that is merely slow to start.
#define C64_PEER_STREAM_FAILOVER_GRACE_NS (5ULL * 1000000000ULL)

void c64_retry_run(struct c64_source *context)
{
    const bool probe_only = os_atomic_load_long(&context->link_probe_wanted) != 0;
    if (!probe_only) {
        C64_LOG_INFO("" NETWORK_LOG_PREFIX " Async retry attempt %u - %s", context->retry_count,
                     context->streaming ? "sending start commands" : "starting streaming");
    }

    // Resolve hostname -> IP in the background (never do DNS on the OBS UI thread).
    c64_refresh_resolved_ip(context);
    c64_refresh_obs_ip(context);
    if (!context->device_transition_pending && c64_link_select_host(context)) {
        os_atomic_set_long(&context->rest_rebuild_pending, 1);
    }
    if (os_atomic_compare_swap_long(&context->rest_rebuild_pending, 1, 0)) {
        c64_rebuild_rest_client(context);
    }
    // Make before break: start the newly selected device first and stop the
    // previous one afterwards, so neither the old device's round trips nor
    // its timeouts (when it is off or unreachable) delay the new picture.
    const bool switching_device = c64_take_pending_device_transition(context);

    char ip_address[64];
    char obs_ip_address[64];
    uint32_t video_port;
    uint32_t audio_port;
    uint32_t control_port;
    pthread_mutex_lock(&context->config_mutex);
    snprintf(ip_address, sizeof(ip_address), "%s", context->link_host[0] ? context->link_host : context->ip_address);
    snprintf(obs_ip_address, sizeof(obs_ip_address), "%s", context->obs_ip_address);
    video_port = context->video_port;
    audio_port = context->audio_port;
    control_port = context->control_port;
    pthread_mutex_unlock(&context->config_mutex);

    bool tcp_success = false;
    char video_dest[C64_STREAM_DEST_MAX] = "";
    char audio_dest[C64_STREAM_DEST_MAX] = "";
    const bool have_dest = c64_build_stream_dest(video_dest, sizeof(video_dest), obs_ip_address, video_port) &&
                           c64_build_stream_dest(audio_dest, sizeof(audio_dest), obs_ip_address, audio_port);
    bool switching_link = have_dest && c64_link_update(context, ip_address, video_dest, audio_dest);
    if (!switching_device && have_dest && c64_link_probe_ethernet(context, video_dest, audio_dest)) {
        switching_link = true;
    }
    if (!switching_device && !switching_link) {
        if (have_dest) {
            c64_link_retry_sound(context, ip_address, control_port, audio_dest);
        }
        if (probe_only && c64_link_stream_is_healthy(context, video_dest, audio_dest)) {
            c64_link_stop_unused(context);
            return;
        }
    }
    if (os_atomic_load_bool(&context->retry_shutting_down)) {
        return;
    }

    /* An Ultimate Wi-Fi adapter can acknowledge both REST and port-64 control
     * commands, but firmware only sends A/V streams from its wired LAN port.
     * Discovery records the other verified address as the peer alias. If the
     * current start has yielded no video after a conservative grace period,
     * promote that alias once on the UI thread and let the normal update path
     * rebuild control and UDP state for it. */
    const uint64_t now_ns = os_gettime_ns();
    const bool on_wifi = os_atomic_load_long(&context->active_link) == C64_LINK_WIFI;
    if (!on_wifi &&
        c64_device_stream_failover_needed(context->expected_peer_alt_ip_set,
                                          os_atomic_load_long(&context->peer_stream_failover_scheduled) != 0,
                                          context->no_video_since_ns, now_ns, C64_PEER_STREAM_FAILOVER_GRACE_NS)) {
        c64_schedule_peer_stream_failover(context);
    }
    if (!on_wifi) {
        c64_try_adopt_rejected_sender(context, ip_address, now_ns);
    }

    if (!context->streaming || switching_device || switching_link) {
        // Initial streaming start, or a switch of the device or the link -
        // full setup with fresh UDP sockets and reset timing state for the
        // new stream.
        context->start_is_device_switch = switching_device || switching_link;
        tcp_success = c64_start_streaming(context);
        if (tcp_success) {
            c64_link_note_identity(context);
            context->consecutive_failures = 0;
        } else {
            context->consecutive_failures++;
        }
    } else {
        // Already streaming - test connectivity and send start commands
        // Use quick connectivity test instead of recreating sockets (avoids race conditions)
        if (c64_test_connectivity(ip_address, control_port)) {
            // We are explicitly requesting the peer to (re)start streaming now.
            context->last_start_command_time_ns = os_gettime_ns();
            const long link = os_atomic_load_long(&context->active_link);
            tcp_success = have_dest &&
                          c64_link_start_video(context, ip_address, control_port, video_dest, audio_dest) &&
                          (c64_link_wifi_sound_arrives(context)
                               ? c64_link_confirm(context, audio_dest)
                               : c64_link_start_audio(context, ip_address, control_port, audio_dest));
            if (os_atomic_load_long(&context->active_link) != link) {
                // The device refused this link and took the other one: the
                // receivers start again for its stream.
                context->start_is_device_switch = true;
                tcp_success = c64_start_streaming(context);
            }
            if (tcp_success) {
                context->consecutive_failures = 0; // Reset failure counter on success
            } else {
                tcp_success = false;
                context->consecutive_failures++;
            }
        } else {
            c64_link_no_answer(context);
            tcp_success = false;
            context->consecutive_failures++;
        }
    }

    if (os_atomic_load_bool(&context->retry_shutting_down)) {
        return; // closing the source stops its streams
    }
    if (tcp_success || !context->streaming) {
        c64_link_stop_unused(context);
    }

    // Stopping devices switched away from comes after the new start, and
    // yields to a newer switch request between requests.
    c64_process_previous_device_stops(context);

    context->retry_count++;

    if (!tcp_success) {
        C64_LOG_DEBUG("TCP connection failed (%u consecutive failures)", context->consecutive_failures);
    }
}
