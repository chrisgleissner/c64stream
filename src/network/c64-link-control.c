/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include "c64-link-control.h"

#include "c64-logging.h"
#include "c64-network.h"
#include "c64-rest-client.h"
#include "c64-source.h"
#include "c64-stream-control.h"
#include "c64-types.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <util/platform.h>

#define LINK_LOG_PREFIX "CONNECTION:"
#define C64_LINK_REACH_TIMEOUT_MS 250
// Time that the wired picture has to arrive after a try of Ethernet.
#define C64_LINK_PROBE_WAIT_MS 1000
#define C64_LINK_PROBE_SLICE_MS 20
// Packets of one NTSC picture.
#define C64_LINK_PROBE_PACKETS 60
#define C64_LINK_MAX_STREAMS 8
// 1 % of the sound blocks of the 5 s between two statistics.
#define C64_LINK_LOSSY_BLOCKS 6
#define C64_LINK_LOSS_LOG_NS (60ULL * 1000000000ULL)

static c64_link_t c64_link_active(const struct c64_source *context)
{
    return (c64_link_t)os_atomic_load_long(&context->active_link);
}

static bool c64_link_is_receive_only(const char *host)
{
    return !strcmp(host, "0.0.0.0");
}

static bool c64_link_start_wifi_video(struct c64_source *context, const char *host, const char *video_dest,
                                      const char *audio_dest);

static const char *c64_link_status_log(c64_link_status_t status)
{
    switch (status) {
    case C64_LINK_STATUS_ETHERNET:
        return "streaming over Ethernet";
    case C64_LINK_STATUS_WIFI:
        return "streaming over Wi-Fi";
    case C64_LINK_STATUS_ETHERNET_DOWN:
        return "the device has no Ethernet connection to this computer; connect a cable, or set Connection to "
               "Automatic or Wi-Fi";
    case C64_LINK_STATUS_WIFI_UNSUPPORTED:
        return "the firmware of the device has no streams over Wi-Fi; update it, or connect the device over Ethernet";
    case C64_LINK_STATUS_WIFI_NO_HARDWARE:
        return "the FPGA image of the device has no streams over Wi-Fi; connect the device over Ethernet";
    case C64_LINK_STATUS_WIFI_DOWN:
        return "the device is not connected to Wi-Fi, or is still ending an earlier stream";
    case C64_LINK_STATUS_WIFI_UNREACHABLE:
        return "the device cannot find this computer over Wi-Fi; check that both are in the same network";
    case C64_LINK_STATUS_WIFI_IN_USE:
        return "another receiver has the Wi-Fi stream of the device";
    case C64_LINK_STATUS_WIFI_NEEDS_REST:
        return "streams over Wi-Fi need the REST API; set Stream Control Transport to Auto or Force REST";
    case C64_LINK_STATUS_WIFI_FAILED:
        return "the device refused the stream over Wi-Fi";
    default:
        return "not connected";
    }
}

static void c64_link_set_status(struct c64_source *context, c64_link_status_t status)
{
    if (os_atomic_set_long(&context->link_status, status) == (long)status) {
        return;
    }
    if (status == C64_LINK_STATUS_ETHERNET || status == C64_LINK_STATUS_WIFI) {
        C64_LOG_INFO("" LINK_LOG_PREFIX " %s", c64_link_status_log(status));
    } else if (status == C64_LINK_STATUS_WIFI_IN_USE) {
        // Only the retry worker writes wifi_other_receiver.
        C64_LOG_WARNING("" LINK_LOG_PREFIX " %s: %s", c64_link_status_log(status), context->wifi_other_receiver);
    } else if (status != C64_LINK_STATUS_IDLE) {
        C64_LOG_WARNING("" LINK_LOG_PREFIX " %s", c64_link_status_log(status));
    }
    c64_source_request_properties_refresh(context);
}

void c64_link_init(struct c64_source *context)
{
    c64_stream_link_reset(&context->stream_link, context->connection);
    os_atomic_set_long(&context->active_link, C64_LINK_NONE);
    os_atomic_set_long(&context->link_status, C64_LINK_STATUS_IDLE);
}

bool c64_link_apply_settings(struct c64_source *context, obs_data_t *settings)
{
    const c64_connection_t connection = c64_connection_from_int((long)obs_data_get_int(settings, "connection"));
    struct c64_wifi_settings wifi = {0};
    const char *mode = obs_data_get_string(settings, "wifi_channel_mode");
    const bool known_mode = mode && (!strcmp(mode, "stereo") || !strcmp(mode, "mono"));
    snprintf(wifi.channel_mode, sizeof(wifi.channel_mode), "%s", known_mode ? mode : "auto");
    wifi.sample_rate = obs_data_get_int(settings, "wifi_sample_rate") == 24000 ? 24000 : 48000;
    const long long interval = obs_data_get_int(settings, "wifi_frame_interval");
    wifi.frame_interval = interval < 1 ? 1 : interval > 255 ? 255 : (int)interval;
    wifi.palette = obs_data_get_bool(settings, "wifi_palette");

    pthread_mutex_lock(&context->config_mutex);
    const struct c64_wifi_settings *old = &context->wifi_settings;
    const bool changed = context->connection != connection || strcmp(old->channel_mode, wifi.channel_mode) != 0 ||
                         old->sample_rate != wifi.sample_rate || old->frame_interval != wifi.frame_interval ||
                         old->palette != wifi.palette;
    context->connection = connection;
    context->wifi_settings = wifi;
    pthread_mutex_unlock(&context->config_mutex);
    if (changed) {
        os_atomic_set_long(&context->link_settings_changed, 1);
    }
    return changed;
}

void c64_link_control_host(struct c64_source *context, char *host, size_t host_size)
{
    pthread_mutex_lock(&context->config_mutex);
    snprintf(host, host_size, "%s", context->link_host[0] ? context->link_host : context->ip_address);
    pthread_mutex_unlock(&context->config_mutex);
}

static bool c64_link_reachable(const char *host, uint32_t control_port)
{
    const uint32_t ports[2] = {80, control_port};
    return c64_test_connectivity_any(host, ports, control_port == 80 ? 1 : 2, C64_LINK_REACH_TIMEOUT_MS);
}

static void c64_link_ip_text(uint32_t ip, char *text, size_t size)
{
    text[0] = '\0';
    struct in_addr address;
    address.s_addr = ip;
    if (ip && !inet_ntop(AF_INET, &address, text, (socklen_t)size)) {
        text[0] = '\0';
    }
}

bool c64_link_select_host(struct c64_source *context)
{
    char configured[64];
    char current[64];
    char known[3][64];
    pthread_mutex_lock(&context->config_mutex);
    const bool automatic_host = context->connection != C64_CONNECTION_ETHERNET;
    const uint32_t control_port = context->control_port;
    snprintf(configured, sizeof(configured), "%s", context->ip_address);
    snprintf(current, sizeof(current), "%s", context->link_host);
    c64_link_ip_text(context->wifi_sender_ip, known[0], sizeof(known[0]));
    c64_link_ip_text(context->expected_peer_alt_ip_set ? context->expected_peer_alt_ip : 0, known[1], sizeof(known[1]));
    c64_link_ip_text(context->learned_peer_ip_set ? context->learned_peer_ip : 0, known[2], sizeof(known[2]));
    pthread_mutex_unlock(&context->config_mutex);

    const char *use = "";
    if (automatic_host && !c64_link_is_receive_only(configured) && (known[0][0] || known[1][0] || known[2][0]) &&
        !c64_link_reachable(configured, control_port)) {
        use = current; // nothing answers: leave it as it is
        for (size_t i = 0; i < 3; i++) {
            if (known[i][0] && strcmp(known[i], configured) != 0 && c64_link_reachable(known[i], control_port)) {
                use = known[i];
                break;
            }
        }
    }
    if (!strcmp(use, current)) {
        return false;
    }
    if (use[0]) {
        C64_LOG_INFO("" LINK_LOG_PREFIX " %s does not answer; using the other address %s of the device", configured,
                     use);
    } else {
        C64_LOG_INFO("" LINK_LOG_PREFIX " using the configured address %s again", configured);
    }
    pthread_mutex_lock(&context->config_mutex);
    snprintf(context->link_host, sizeof(context->link_host), "%.63s", use);
    pthread_mutex_unlock(&context->config_mutex);
    return true;
}

static void c64_link_started(struct c64_source *context, c64_link_t active)
{
    const uint64_t now = os_gettime_ns();
    const c64_link_t previous = c64_link_active(context);
    if (previous != active || !context->streaming) {
        context->link_started_ns = now;
    }
    if (previous != active && (previous != C64_LINK_NONE || active == C64_LINK_WIFI)) {
        context->no_video_since_ns = 0; // the wait for the picture starts again on this link
    }
    os_atomic_set_long(&context->active_link, active);
    c64_stream_link_started(&context->stream_link, active, now);
    context->link_probe_at_ns =
        context->stream_link.connection == C64_CONNECTION_AUTOMATIC ? context->stream_link.probe_at_ns : 0;
    if (active == C64_LINK_ETHERNET) {
        context->ethernet_started = true;
    }
    c64_link_set_status(context, active == C64_LINK_WIFI ? C64_LINK_STATUS_WIFI : C64_LINK_STATUS_ETHERNET);
}

bool c64_link_update(struct c64_source *context, const char *host, const char *video_dest, const char *audio_dest)
{
    const uint64_t now_ns = os_gettime_ns();
    struct c64_stream_link *link = &context->stream_link;
    const c64_link_t active = c64_link_active(context);
    const bool device_changed = os_atomic_set_long(&context->link_device_changed, 0) != 0;
    const bool settings_changed = os_atomic_set_long(&context->link_settings_changed, 0) != 0;
    if (device_changed || settings_changed) {
        pthread_mutex_lock(&context->config_mutex);
        const c64_connection_t connection = context->connection;
        pthread_mutex_unlock(&context->config_mutex);
        c64_stream_link_reset(link, connection);
        context->link_probe_at_ns = 0;
        if (!context->streaming || active == C64_LINK_NONE) {
            return false;
        }
        // Automatic keeps the link that works; it finds Ethernet by itself.
        if (connection == C64_CONNECTION_AUTOMATIC && !device_changed) {
            c64_stream_link_started(link, active, now_ns);
            context->link_probe_at_ns = active == C64_LINK_WIFI ? now_ns : 0;
            link->probe_at_ns = context->link_probe_at_ns;
        }
        return c64_stream_link_next(link) == C64_LINK_WIFI || active != C64_LINK_ETHERNET;
    }
    if (os_atomic_load_long(&context->wifi_take_over)) {
        link->wifi_retry_at_ns = 0;
        if (link->connection == C64_CONNECTION_AUTOMATIC) {
            link->next = C64_LINK_WIFI;
        }
        return context->streaming;
    }
    if (!context->streaming || active == C64_LINK_NONE) {
        return false;
    }
    const uint64_t silent_since = context->last_video_packet_time > context->link_started_ns
                                      ? context->last_video_packet_time
                                      : context->link_started_ns;
    const uint64_t allowance = c64_link_silence_threshold_ns(context, 0);
    // A device that is switched off is silent on both links: that says nothing
    // about the link, so the choice stays.
    if (now_ns < silent_since + allowance + C64_LINK_SILENCE_NS || !c64_link_reachable(host, context->control_port) ||
        !c64_stream_link_silent(link, active, silent_since + allowance, now_ns)) {
        return false;
    }
    C64_LOG_INFO("" LINK_LOG_PREFIX " no picture over %s; trying %s", active == C64_LINK_WIFI ? "Wi-Fi" : "Ethernet",
                 active == C64_LINK_WIFI ? "Ethernet" : "Wi-Fi");
    context->link_started_ns = now_ns; // the link in use gets its time again before the next change
    // The receivers of this link keep running until the device has accepted
    // the other one.
    if (active == C64_LINK_ETHERNET) {
        return c64_link_start_wifi_video(context, host, video_dest, audio_dest);
    }
    if (c64_stream_control_to(context, host, context->control_port, true, 0, video_dest)) {
        c64_link_started(context, C64_LINK_ETHERNET);
        return true;
    }
    (void)c64_link_take_refusal(context); // Wi-Fi goes on being asked for
    return false;
}

bool c64_link_stream_is_healthy(const struct c64_source *context, const char *video_dest)
{
    return context->streaming && c64_link_active(context) == C64_LINK_WIFI &&
           !strcmp(context->wifi_video_dest, video_dest) &&
           os_gettime_ns() - context->last_video_packet_time < c64_link_silence_threshold_ns(context, 1000000000ULL);
}

bool c64_link_take_refusal(struct c64_source *context)
{
    return context->ethernet_refused && c64_stream_link_ethernet_refused(&context->stream_link, os_gettime_ns());
}

static bool c64_link_wifi_refused(struct c64_source *context, c64_link_status_t status)
{
    c64_stream_link_wifi_refused(&context->stream_link, status, os_gettime_ns());
    c64_link_set_status(context, status);
    return false;
}

static c64_link_status_t c64_link_wifi_status(long http_status)
{
    switch (http_status) {
    case 404:
        return C64_LINK_STATUS_WIFI_UNREACHABLE;
    case 501:
        return C64_LINK_STATUS_WIFI_NO_HARDWARE;
    case 503:
        return C64_LINK_STATUS_WIFI_DOWN;
    default:
        return C64_LINK_STATUS_WIFI_FAILED;
    }
}

static const c64_rest_stream_t *c64_link_find_stream(const c64_rest_stream_t *streams, size_t count, bool wifi,
                                                     bool audio)
{
    for (size_t i = 0; i < count; i++) {
        if (streams[i].wifi == wifi && streams[i].audio == audio) {
            return &streams[i];
        }
    }
    return NULL;
}

// The other host that has a Wi-Fi stream of the device, or NULL.
static const char *c64_link_other_receiver(const c64_rest_stream_t *streams, size_t count, const char *video_dest,
                                           const char *audio_dest)
{
    for (size_t i = 0; i < count; i++) {
        if (streams[i].wifi && strcmp(streams[i].receiver, streams[i].audio ? audio_dest : video_dest) != 0) {
            return streams[i].receiver;
        }
    }
    return NULL;
}

static bool c64_link_request_wifi(struct c64_source *context, bool audio, const char *destination, long *status)
{
    pthread_mutex_lock(&context->config_mutex);
    const struct c64_wifi_settings settings = context->wifi_settings;
    pthread_mutex_unlock(&context->config_mutex);
    const c64_rest_wifi_options_t options = {
        .frame_interval = settings.frame_interval,
        .palette = settings.palette || os_atomic_load_bool(&context->follow_device_palette),
        .channel_mode = settings.channel_mode,
        .sample_rate = settings.sample_rate,
    };
    return c64_rest_stream_start_wifi(context->rest_client, audio, destination, &options, NULL, status);
}

static bool c64_link_start_wifi_video(struct c64_source *context, const char *host, const char *video_dest,
                                      const char *audio_dest)
{
    if (!context->rest_client || context->stream_control_transport == C64_STREAM_TRANSPORT_LEGACY) {
        return c64_link_wifi_refused(context, C64_LINK_STATUS_WIFI_NEEDS_REST);
    }
    if (!c64_stream_link_wifi_due(&context->stream_link, os_gettime_ns())) {
        return false;
    }
    c64_rest_stream_t streams[C64_LINK_MAX_STREAMS];
    size_t count = 0;
    long status = 0;
    if (!c64_rest_stream_list(context->rest_client, streams, C64_LINK_MAX_STREAMS, &count, NULL, &status)) {
        if (status == 0) {
            return false; // no answer: nothing is known about Wi-Fi
        }
        return c64_link_wifi_refused(context,
                                     status == 404 ? C64_LINK_STATUS_WIFI_UNSUPPORTED : C64_LINK_STATUS_WIFI_FAILED);
    }
    const char *other = c64_link_other_receiver(streams, count, video_dest, audio_dest);
    const bool take_over = os_atomic_set_long(&context->wifi_take_over, 0) != 0;
    if (other && !take_over) {
        pthread_mutex_lock(&context->config_mutex);
        snprintf(context->wifi_other_receiver, sizeof(context->wifi_other_receiver), "%s", other);
        pthread_mutex_unlock(&context->config_mutex);
        return c64_link_wifi_refused(context, C64_LINK_STATUS_WIFI_IN_USE);
    }
    if (other) {
        C64_LOG_INFO("" LINK_LOG_PREFIX " taking the Wi-Fi stream over from %s", other);
    }
    if (!c64_link_request_wifi(context, false, video_dest, &status)) {
        return status == 0 ? false : c64_link_wifi_refused(context, c64_link_wifi_status(status));
    }
    context->wifi_started = true;
    snprintf(context->wifi_host, sizeof(context->wifi_host), "%s", host);
    snprintf(context->wifi_video_dest, sizeof(context->wifi_video_dest), "%s", video_dest);
    snprintf(context->wifi_audio_dest, sizeof(context->wifi_audio_dest), "%s", audio_dest);

    // The stream comes from the Wi-Fi address of the device, which is not the
    // configured one when that is the wired address.
    const c64_rest_stream_t *own = NULL;
    if (c64_rest_stream_list(context->rest_client, streams, C64_LINK_MAX_STREAMS, &count, NULL, NULL)) {
        own = c64_link_find_stream(streams, count, true, false);
    }
    struct in_addr sender;
    pthread_mutex_lock(&context->config_mutex);
    if (own && inet_pton(AF_INET, own->source_ip, &sender) == 1 &&
        !os_atomic_load_long(&context->link_device_changed)) {
        context->wifi_sender_ip = sender.s_addr;
    }
    pthread_mutex_unlock(&context->config_mutex);
    c64_link_started(context, C64_LINK_WIFI);
    return true;
}

bool c64_link_start_video(struct c64_source *context, const char *host, uint32_t control_port, const char *video_dest,
                          const char *audio_dest)
{
    if (c64_link_is_receive_only(host)) {
        return c64_stream_control_to(context, host, control_port, true, 0, video_dest);
    }
    if (c64_stream_link_next(&context->stream_link) == C64_LINK_ETHERNET) {
        if (c64_stream_control_to(context, host, control_port, true, 0, video_dest)) {
            c64_link_started(context, C64_LINK_ETHERNET);
            return true;
        }
        if (context->ethernet_refused && context->stream_link.connection == C64_CONNECTION_ETHERNET) {
            c64_link_set_status(context, C64_LINK_STATUS_ETHERNET_DOWN);
        }
        if (!c64_link_take_refusal(context)) {
            return false;
        }
        C64_LOG_INFO("" LINK_LOG_PREFIX " the device cannot stream over Ethernet; trying Wi-Fi");
    }
    return c64_link_start_wifi_video(context, host, video_dest, audio_dest);
}

bool c64_link_start_audio(struct c64_source *context, const char *host, uint32_t control_port, const char *audio_dest)
{
    if (c64_link_active(context) != C64_LINK_WIFI) {
        return c64_stream_control_to(context, host, control_port, true, 1, audio_dest);
    }
    long status = 0;
    if (c64_link_request_wifi(context, true, audio_dest, &status)) {
        return true;
    }
    return status == 0 ? false : c64_link_wifi_refused(context, c64_link_wifi_status(status));
}

void c64_link_stop_wifi_streams(c64_rest_client_t *client, const char *video_dest, const char *audio_dest)
{
    c64_rest_stream_t streams[C64_LINK_MAX_STREAMS];
    size_t count = 0;
    if (!client || !c64_rest_stream_list(client, streams, C64_LINK_MAX_STREAMS, &count, NULL, NULL)) {
        return; // the device is gone, and its stream with it
    }
    for (int audio = 0; audio < 2; audio++) {
        const c64_rest_stream_t *own = c64_link_find_stream(streams, count, true, audio != 0);
        if (own && !strcmp(own->receiver, audio ? audio_dest : video_dest)) {
            c64_rest_stream_stop_wifi(client, audio != 0);
        }
    }
}

bool c64_link_stops_ethernet(const struct c64_source *context)
{
    return context->ethernet_started ||
           (!context->wifi_started && context->stream_link.connection != C64_CONNECTION_WIFI);
}

void c64_link_stop_wifi(struct c64_source *context)
{
    if (context->wifi_started) {
        context->wifi_started = false;
        c64_link_stop_wifi_streams(context->rest_client, context->wifi_video_dest, context->wifi_audio_dest);
    }
}

void c64_link_stop_unused(struct c64_source *context, const char *host, uint32_t control_port)
{
    const c64_link_t active = c64_link_active(context);
    if (active == C64_LINK_ETHERNET) {
        c64_link_stop_wifi(context);
    } else if (active == C64_LINK_WIFI && context->ethernet_started) {
        context->ethernet_started = false;
        c64_stream_control_stop_all_to(context, host, control_port);
    }
}

void c64_link_stopped(struct c64_source *context)
{
    os_atomic_set_long(&context->active_link, C64_LINK_NONE);
    context->link_probe_at_ns = 0;
    const long status = os_atomic_load_long(&context->link_status);
    if (status == C64_LINK_STATUS_ETHERNET || status == C64_LINK_STATUS_WIFI) {
        c64_link_set_status(context, C64_LINK_STATUS_IDLE);
    }
}

bool c64_link_probe_ethernet(struct c64_source *context)
{
    os_atomic_set_long(&context->link_probe_wanted, 0);
    struct c64_stream_link *link = &context->stream_link;
    if (!context->streaming || !context->rest_client ||
        !c64_stream_link_probe_due(link, c64_link_active(context), os_gettime_ns())) {
        return false;
    }
    os_atomic_set_long(&context->wired_probe_packets, 0);
    bool arrived = false;
    c64_rest_stream_t streams[C64_LINK_MAX_STREAMS];
    size_t count = 0;
    bool free_to_try = c64_rest_stream_list(context->rest_client, streams, C64_LINK_MAX_STREAMS, &count, NULL, NULL);
    if (free_to_try) {
        // The wired stream has one receiver too; a start would take it away.
        const c64_rest_stream_t *running = c64_link_find_stream(streams, count, false, false);
        free_to_try = !running || !strcmp(running->receiver, context->wifi_video_dest);
    }
    if (free_to_try && c64_rest_stream_probe(context->rest_client, context->wifi_video_dest)) {
        struct in_addr sender;
        if (c64_rest_stream_list(context->rest_client, streams, C64_LINK_MAX_STREAMS, &count, NULL, NULL)) {
            const c64_rest_stream_t *wired = c64_link_find_stream(streams, count, false, false);
            pthread_mutex_lock(&context->config_mutex);
            if (wired && context->expected_peer_ip_set && inet_pton(AF_INET, wired->source_ip, &sender) == 1 &&
                !os_atomic_load_long(&context->link_device_changed)) {
                context->learned_peer_ip = sender.s_addr;
                context->learned_peer_ip_set = true;
            }
            pthread_mutex_unlock(&context->config_mutex);
        }
        for (int waited = 0; waited < C64_LINK_PROBE_WAIT_MS && !arrived; waited += C64_LINK_PROBE_SLICE_MS) {
            if (os_atomic_load_bool(&context->retry_shutting_down) || os_atomic_load_long(&context->retry_requested)) {
                break;
            }
            os_sleep_ms(C64_LINK_PROBE_SLICE_MS);
            arrived = os_atomic_load_long(&context->wired_probe_packets) >= C64_LINK_PROBE_PACKETS;
        }
        if (!arrived) {
            c64_rest_stream_stop(context->rest_client, false);
        }
    }
    c64_stream_link_probed(link, arrived, os_gettime_ns());
    context->link_probe_at_ns = link->probe_at_ns;
    if (arrived) {
        C64_LOG_INFO("" LINK_LOG_PREFIX " Ethernet works again; changing over from Wi-Fi");
    }
    return arrived;
}

void c64_link_request_probe_if_due(struct c64_source *context, uint64_t now_ns)
{
    const uint64_t due = context->link_probe_at_ns;
    if (due && now_ns >= due && !os_atomic_load_long(&context->retry_in_progress) &&
        !os_atomic_set_long(&context->link_probe_wanted, 1)) {
        c64_schedule_retry_task(context, "try Ethernet");
    }
}

uint64_t c64_link_silence_threshold_ns(const struct c64_source *context, uint64_t threshold_ns)
{
    // A single word, read without the lock: at worst one retry comes early.
    return c64_link_active(context) == C64_LINK_WIFI
               ? threshold_ns + 2 * (uint64_t)(context->wifi_settings.frame_interval - 1) * context->frame_interval_ns
               : threshold_ns;
}

void c64_link_log_losses(struct c64_source *context, uint64_t packets_received)
{
    if (c64_link_active(context) != C64_LINK_WIFI) {
        return;
    }
    const long packets = os_atomic_set_long(&context->wifi_video_packets_lost, 0);
    const long pictures = os_atomic_set_long(&context->wifi_pictures_lost, 0);
    const long blocks = os_atomic_set_long(&context->wifi_sound_blocks_lost, 0);
    const long malformed = os_atomic_set_long(&context->wifi_malformed, 0);
    const uint64_t now = os_gettime_ns();
    const bool lossy = (uint64_t)packets * 100 > packets_received || blocks > C64_LINK_LOSSY_BLOCKS || malformed > 0;
    if (lossy) {
        const bool due = !context->wifi_loss_logged_ns || now - context->wifi_loss_logged_ns >= C64_LINK_LOSS_LOG_NS;
        if (due) {
            context->wifi_loss_logged_ns = now;
            C64_LOG_WARNING("" LINK_LOG_PREFIX " Wi-Fi lost %ld picture packets (%ld pictures), %ld sound blocks; %ld "
                            "packets were not readable. Move the device closer to the access point, choose Mono, "
                            "24 kHz or fewer pictures, or update the Wi-Fi module of the device",
                            packets, pictures, blocks, malformed);
        }
        context->wifi_loss_seen_ns = now;
    }
    const bool show = context->wifi_loss_seen_ns && now - context->wifi_loss_seen_ns < C64_LINK_LOSS_LOG_NS;
    if (show != os_atomic_set_bool(&context->wifi_lossy, show)) {
        c64_source_request_properties_refresh(context);
    }
}

const char *c64_link_status_text(struct c64_source *context, char *buffer, size_t buffer_size)
{
    static const char *const keys[] = {
        [C64_LINK_STATUS_IDLE] = "LinkStatusIdle",
        [C64_LINK_STATUS_ETHERNET] = "LinkStatusEthernet",
        [C64_LINK_STATUS_WIFI] = "LinkStatusWifi",
        [C64_LINK_STATUS_ETHERNET_DOWN] = "LinkStatusEthernetDown",
        [C64_LINK_STATUS_WIFI_UNSUPPORTED] = "LinkStatusWifiUnsupported",
        [C64_LINK_STATUS_WIFI_NO_HARDWARE] = "LinkStatusWifiNoHardware",
        [C64_LINK_STATUS_WIFI_DOWN] = "LinkStatusWifiDown",
        [C64_LINK_STATUS_WIFI_UNREACHABLE] = "LinkStatusWifiUnreachable",
        [C64_LINK_STATUS_WIFI_IN_USE] = "LinkStatusWifiInUse",
        [C64_LINK_STATUS_WIFI_NEEDS_REST] = "LinkStatusWifiNeedsRest",
        [C64_LINK_STATUS_WIFI_FAILED] = "LinkStatusWifiFailed",
    };
    const long status = os_atomic_load_long(&context->link_status);
    if (status == C64_LINK_STATUS_WIFI && os_atomic_load_bool(&context->wifi_lossy)) {
        return obs_module_text("LinkStatusWifiLossy");
    }
    if (status == C64_LINK_STATUS_WIFI_IN_USE) {
        char other[sizeof(context->wifi_other_receiver)];
        pthread_mutex_lock(&context->config_mutex);
        snprintf(other, sizeof(other), "%s", context->wifi_other_receiver);
        pthread_mutex_unlock(&context->config_mutex);
        snprintf(buffer, buffer_size, "%s %s", obs_module_text(keys[status]), other);
        return buffer;
    }
    return obs_module_text(keys[status]);
}

bool c64_link_can_take_over(const struct c64_source *context)
{
    return os_atomic_load_long(&context->link_status) == C64_LINK_STATUS_WIFI_IN_USE;
}

void c64_link_take_over(struct c64_source *context)
{
    os_atomic_set_long(&context->wifi_take_over, 1);
    c64_schedule_retry_task(context, "take over the Wi-Fi stream");
}
