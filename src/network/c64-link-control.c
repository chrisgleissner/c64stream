/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include "c64-link-control.h"

#include "device/c64-device-scan.h"
#include "device/c64-device.h"
#include "c64-ingest-filter.h"
#include "c64-logging.h"
#include "c64-network.h"
#include "c64-rest-client.h"
#include "c64-source.h"
#include "c64-stream-control.h"
#include "c64-types.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <util/platform.h>

#define LINK_LOG_PREFIX "CONNECTION:"
#define C64_LINK_REACH_TIMEOUT_MS 250
// Time that the wired picture has to arrive after a try of Ethernet.
#define C64_LINK_PROBE_WAIT_MS 1000
#define C64_LINK_PROBE_SLICE_MS 20
// Packets of one NTSC picture.
#define C64_LINK_PROBE_PACKETS 60
// Bound of each request for the identity of a device.
#define C64_LINK_IDENTITY_TIMEOUT_MS 1000L
// Searches for another address of a device that has stopped answering: this
// many until it answers again, with a growing time from one to the next.
#define C64_LINK_SEARCHES 10
#define C64_LINK_SEARCH_PAUSE_MIN_NS (10ULL * 1000000000ULL)
#define C64_LINK_SEARCH_PAUSE_MAX_NS (320ULL * 1000000000ULL)
// The worker looks at the link at most this often without another reason, and
// this often while the status does not fit the running stream.
#define C64_LINK_CHECK_MIN_NS 1000000000ULL
#define C64_LINK_RECOVER_NS (5ULL * 1000000000ULL)
// Looks for a sound that is missing beside a running picture.
#define C64_LINK_SOUND_RETRY_MIN_NS (5ULL * 1000000000ULL)
#define C64_LINK_SOUND_RETRY_MAX_NS (320ULL * 1000000000ULL)
// Stops of a stream that is no longer used, 2, 4, 8, 16 and 32 s apart.
#define C64_LINK_STOP_RETRY_NS (2ULL * 1000000000ULL)
#define C64_LINK_STOP_ATTEMPTS 6
// A start without an answer can still be carried out for this long.
#define C64_LINK_LATE_START_NS (2ULL * 1000000000ULL)
// A list that was read this short before a start is the one for it.
#define C64_LINK_FRESH_LIST_NS 1000000000ULL
// A picture or sound of the last second counts as arriving.
#define C64_LINK_ARRIVING_NS 1000000000ULL
// 1 % of the sound blocks of the 5 s between two statistics.
#define C64_LINK_LOSSY_BLOCKS 6
#define C64_LINK_LOSS_LOG_NS (60ULL * 1000000000ULL)

static c64_link_t c64_link_active(const struct c64_source *context)
{
    return (c64_link_t)os_atomic_load_long(&context->active_link);
}

// The source is being closed: no request follows except those that stop its
// streams.
static bool c64_link_closing(const struct c64_source *context)
{
    return os_atomic_load_bool(&context->retry_shutting_down);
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
    case C64_LINK_STATUS_ETHERNET_IN_USE:
        return "another receiver has the Ethernet stream of the device";
    case C64_LINK_STATUS_BOTH_IN_USE:
        return "other receivers have the Ethernet and the Wi-Fi stream of the device";
    case C64_LINK_STATUS_UNKNOWN_FORMAT:
        return "the device sends its stream in a format that this version does not know; update C64 Stream";
    case C64_LINK_STATUS_WIFI_NEEDS_REST:
        return "streams over Wi-Fi need the REST API; set Stream Control Transport to Auto or Force REST";
    case C64_LINK_STATUS_WIFI_FAILED:
        return "the device refused the stream over Wi-Fi";
    case C64_LINK_STATUS_PASSWORD:
        return "the device refused the password; enter its Network Password";
    case C64_LINK_STATUS_TAKE_OVER_FAILED:
        return "the device ended the stream of the other receiver, but did not start this one";
    case C64_LINK_STATUS_NO_ANSWER:
        return "the device does not answer at its address, and no other address of it is confirmed; switch it on, "
               "connect its cable, or enter its Wi-Fi address in C64U Host";
    case C64_LINK_STATUS_STREAMS_UNKNOWN:
        return "the device does not tell who has its streams, so none is started; asking again";
    default:
        return "not connected";
    }
}

static bool c64_link_is_in_use(long status)
{
    return status == C64_LINK_STATUS_WIFI_IN_USE || status == C64_LINK_STATUS_ETHERNET_IN_USE ||
           status == C64_LINK_STATUS_BOTH_IN_USE;
}

// http_status: the answer that led to the status, 0 for none.
static void c64_link_set_status(struct c64_source *context, c64_link_status_t status, long http_status)
{
    if (os_atomic_set_long(&context->link_status, status) == (long)status) {
        return;
    }
    if (status == C64_LINK_STATUS_ETHERNET || status == C64_LINK_STATUS_WIFI) {
        C64_LOG_INFO("" LINK_LOG_PREFIX " %s", c64_link_status_log(status));
    } else if (c64_link_is_in_use(status)) {
        // Only the retry worker writes the names of the receivers.
        C64_LOG_WARNING("" LINK_LOG_PREFIX " %s: %s%s%s", c64_link_status_log(status),
                        status == C64_LINK_STATUS_WIFI_IN_USE ? "" : context->wired_other_receiver,
                        status == C64_LINK_STATUS_BOTH_IN_USE ? ", " : "",
                        status == C64_LINK_STATUS_ETHERNET_IN_USE ? "" : context->wifi_other_receiver);
    } else if (http_status) {
        C64_LOG_WARNING("" LINK_LOG_PREFIX " %s (HTTP status %ld)", c64_link_status_log(status), http_status);
    } else if (status != C64_LINK_STATUS_IDLE) {
        C64_LOG_WARNING("" LINK_LOG_PREFIX " %s", c64_link_status_log(status));
    }
    c64_source_request_properties_refresh(context);
}

void c64_link_init(struct c64_source *context)
{
    c64_stream_link_reset(&context->stream_link, context->connection);
    context->sound_retry_wait_ns = C64_LINK_SOUND_RETRY_MIN_NS;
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

static bool c64_link_picture_arrives(const struct c64_source *context, uint64_t allowance_ns)
{
    return context->streaming && os_gettime_ns() - context->last_video_packet_time < allowance_ns;
}

// Writes the other addresses of the device that are known, without duplicates.
static size_t c64_link_other_addresses(struct c64_source *context, char known[3][64])
{
    pthread_mutex_lock(&context->config_mutex);
    const uint32_t addresses[3] = {context->wifi_sender_ip,
                                   context->expected_peer_alt_ip_set ? context->expected_peer_alt_ip : 0,
                                   context->learned_peer_ip_set ? context->learned_peer_ip : 0};
    char configured[64];
    snprintf(configured, sizeof(configured), "%s", context->ip_address);
    pthread_mutex_unlock(&context->config_mutex);
    size_t count = 0;
    for (size_t i = 0; i < 3; i++) {
        c64_link_ip_text(addresses[i], known[count], sizeof(known[count]));
        bool wanted = known[count][0] && strcmp(known[count], configured) != 0;
        for (size_t n = 0; n < count; n++) {
            wanted = wanted && strcmp(known[count], known[n]) != 0;
        }
        count += wanted;
    }
    return count;
}

// Asks for the hardware identity, always without the password.
static bool c64_link_read_identity(struct c64_source *context, const char *host, char *identity, size_t size)
{
    char unique_id[64];
    return !c64_link_closing(context) &&
           c64_device_fetch_unique_id(host, 0, (uint16_t)context->control_port, C64_LINK_IDENTITY_TIMEOUT_MS, unique_id,
                                      sizeof(unique_id)) &&
           c64_device_id_from_host(identity, size, unique_id, NULL);
}

// Remembers the identity of the device at the configured address. It is what
// every other address is compared with.
static bool c64_link_learn_identity(struct c64_source *context)
{
    char configured[64];
    pthread_mutex_lock(&context->config_mutex);
    const bool known = context->device_identity[0] != '\0';
    snprintf(configured, sizeof(configured), "%s", context->ip_address);
    pthread_mutex_unlock(&context->config_mutex);
    char identity[sizeof(context->device_identity)];
    if (known || !c64_link_read_identity(context, configured, identity, sizeof(identity))) {
        return known;
    }
    pthread_mutex_lock(&context->config_mutex);
    const bool current = !strcmp(context->ip_address, configured);
    if (current) {
        snprintf(context->device_identity, sizeof(context->device_identity), "%s", identity);
    }
    pthread_mutex_unlock(&context->config_mutex);
    return current;
}

void c64_link_identity(struct c64_source *context, char *identity, size_t size)
{
    char hosts[2][64];
    pthread_mutex_lock(&context->config_mutex);
    snprintf(identity, size, "%s", context->device_identity);
    snprintf(hosts[0], sizeof(hosts[0]), "%s", context->hostname);
    snprintf(hosts[1], sizeof(hosts[1]), "%s", context->ip_address);
    pthread_mutex_unlock(&context->config_mutex);
    // Until the device has told it, the profile that discovery made of this
    // address. The selected profile may name another device than the address.
    for (size_t i = 0; i < 2 && !identity[0]; i++) {
        const c64_device_t *profile = c64_device_registry_find_by_host(hosts[i]);
        if (c64_device_profile_is_identified(profile)) {
            snprintf(identity, size, "%s", profile->id);
        }
    }
}

void c64_link_note_identity(struct c64_source *context)
{
    if (context->stream_link.connection == C64_CONNECTION_AUTOMATIC && c64_link_active(context) == C64_LINK_ETHERNET) {
        (void)c64_link_learn_identity(context);
    }
}

bool c64_link_is_our_device(struct c64_source *context, const char *address)
{
    char expected[sizeof(context->device_identity)];
    char identity[sizeof(expected)];
    c64_link_identity(context, expected, sizeof(expected));
    return expected[0] && c64_link_read_identity(context, address, identity, sizeof(identity)) &&
           !strcmp(identity, expected);
}

bool c64_link_select_host(struct c64_source *context)
{
    char configured[64];
    char current[64];
    pthread_mutex_lock(&context->config_mutex);
    const bool automatic_host = context->connection != C64_CONNECTION_ETHERNET;
    const uint32_t control_port = context->control_port;
    snprintf(configured, sizeof(configured), "%s", context->ip_address);
    snprintf(current, sizeof(current), "%s", context->link_host);
    pthread_mutex_unlock(&context->config_mutex);
    char known[3][64];
    const size_t count =
        automatic_host && !c64_link_is_receive_only(configured) ? c64_link_other_addresses(context, known) : 0;

    const char *use = "";
    if (count && !c64_link_reachable(configured, control_port)) {
        for (size_t i = 0; i < count && !use[0] && !c64_link_closing(context); i++) {
            const bool answers = c64_link_reachable(known[i], control_port);
            // An address can belong to another device by now. Only a check of
            // the identity opens it for requests, which carry the password.
            if (answers ? c64_link_is_our_device(context, known[i]) ||
                              (!strcmp(known[i], current) && c64_link_picture_arrives(context, C64_LINK_ARRIVING_NS))
                        : !strcmp(known[i], current)) {
                use = known[i]; // one in use that does not answer at all stays
            }
        }
        if (c64_link_closing(context)) {
            return false;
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

// The stream list names the address of every stream that runs over Wi-Fi.
static void c64_link_note_wifi_address(struct c64_source *context, const c64_rest_stream_t *streams, size_t count)
{
    struct in_addr sender;
    for (size_t i = 0; i < count; i++) {
        if (streams[i].wifi && inet_pton(AF_INET, streams[i].source_ip, &sender) == 1) {
            pthread_mutex_lock(&context->config_mutex);
            if (!os_atomic_load_long(&context->link_device_changed)) {
                context->wifi_sender_ip = sender.s_addr;
            }
            pthread_mutex_unlock(&context->config_mutex);
            return;
        }
    }
}

bool c64_link_is_old_firmware(long list_status)
{
    return list_status == 404 || list_status == C64_REST_REFUSED;
}

static bool c64_link_read_streams(struct c64_source *context, c64_rest_stream_t *streams, size_t *count, long *status)
{
    long answer = 0;
    *count = 0;
    bool listed = false;
    const uint64_t fresh_at = context->fresh_at_ns;
    context->fresh_at_ns = 0;
    if (fresh_at && os_gettime_ns() - fresh_at < C64_LINK_FRESH_LIST_NS) {
        listed = context->fresh_listed;
        answer = context->fresh_status;
        *count = context->fresh_count;
        memcpy(streams, context->fresh_streams, sizeof(context->fresh_streams));
    } else if (!c64_link_closing(context)) {
        listed = c64_rest_stream_list(context->rest_client, streams, C64_REST_MAX_STREAMS, count, NULL, &answer);
    }
    // Only these two answers mean older firmware. A busy device, a timeout or a
    // wrong password says nothing about the list.
    if (listed || answer > 0) {
        context->no_stream_list = false;
    }
    if (!listed && c64_link_is_old_firmware(answer)) {
        context->no_stream_list = !context->has_stream_list;
    }
    if (status) {
        *status = answer == C64_REST_REFUSED ? 0 : answer;
    }
    if (listed) {
        context->has_stream_list = true;
        context->stream_rest_demoted_until_ns = 0; // its REST API starts streams, too
        c64_link_note_wifi_address(context, streams, *count);
    }
    return listed; // a device that had the list once and answers 404 has a fault: nothing is concluded from it
}

static void c64_link_keep_streams(struct c64_source *context, const c64_rest_stream_t *streams, size_t count,
                                  bool listed, long status)
{
    memcpy(context->fresh_streams, streams, sizeof(context->fresh_streams));
    context->fresh_listed = listed;
    context->fresh_count = count;
    context->fresh_status = status;
    context->fresh_at_ns = os_gettime_ns();
}

bool c64_link_may_clean_up(struct c64_source *context)
{
    c64_rest_stream_t streams[C64_REST_MAX_STREAMS] = {0};
    size_t count = 0;
    long status = 0;
    context->fresh_at_ns = 0;
    const bool listed = c64_link_read_streams(context, streams, &count, &status);
    c64_link_keep_streams(context, streams, count, listed, status);
    return context->no_stream_list && !c64_link_closing(context);
}

// Nobody is heard until the list names the sender again.
static void c64_link_silence_sound(struct c64_source *context)
{
    (void)os_atomic_set_long(&context->sound_senders.rule, C64_SOUND_SILENT);
    (void)os_atomic_set_long(&context->sound_senders.wired_ip, 0);
    (void)os_atomic_set_long(&context->sound_senders.wifi_ip, 0);
}

static void c64_link_hear(struct c64_source *context, c64_sound_rule_t rule, uint32_t wired_ip, uint32_t wifi_ip)
{
    pthread_mutex_lock(&context->config_mutex);
    if (!os_atomic_load_long(&context->link_device_changed)) { // else these are the senders of the previous device
        (void)os_atomic_set_long(&context->sound_senders.wired_ip, (long)wired_ip);
        (void)os_atomic_set_long(&context->sound_senders.wifi_ip, (long)wifi_ip);
        (void)os_atomic_set_long(&context->sound_senders.rule, rule);
    }
    pthread_mutex_unlock(&context->config_mutex);
}

void c64_link_unanswered(struct c64_source *context)
{
    context->link_started_ns = 0;
}

static void *c64_link_search_main(void *opaque)
{
    struct c64_source *context = opaque;
    char identity[sizeof(context->device_identity)];
    char configured[sizeof(context->ip_address)];
    char found[64];
    c64_link_identity(context, identity, sizeof(identity));
    pthread_mutex_lock(&context->config_mutex);
    snprintf(configured, sizeof(configured), "%s", context->ip_address);
    pthread_mutex_unlock(&context->config_mutex);
    struct in_addr address;
    if (identity[0] &&
        c64_device_find_address(identity, configured, (uint16_t)context->control_port, &context->address_search_cancel,
                                found, sizeof(found)) &&
        inet_pton(AF_INET, found, &address) == 1) {
        pthread_mutex_lock(&context->config_mutex);
        if (!strcmp(context->ip_address, configured) && !os_atomic_load_long(&context->link_device_changed)) {
            C64_LOG_INFO("" LINK_LOG_PREFIX " found the device at %s", found);
            context->wifi_sender_ip = address.s_addr;
        }
        pthread_mutex_unlock(&context->config_mutex);
    }
    os_atomic_set_bool(&context->address_search_active, false);
    return NULL;
}

void c64_link_end_search(struct c64_source *context)
{
    if (context->address_search_valid) {
        os_atomic_set_bool(&context->address_search_cancel, true);
        pthread_join(context->address_search_thread, NULL);
        context->address_search_valid = false;
    }
}

// The device has stopped answering at every known address. It may still be
// connected over Wi-Fi.
static void c64_link_search_address(struct c64_source *context)
{
    const uint64_t now = os_gettime_ns();
    if (context->stream_link.connection != C64_CONNECTION_AUTOMATIC || !context->address_searches_left ||
        os_atomic_load_bool(&context->address_search_active)) {
        return;
    }
    if (now < context->address_search_at_ns || c64_link_closing(context)) {
        return;
    }
    c64_link_end_search(context); // the one before has ended by itself
    context->address_search_at_ns = now + context->address_search_wait_ns;
    if (context->address_search_wait_ns < C64_LINK_SEARCH_PAUSE_MAX_NS) {
        context->address_search_wait_ns *= 2;
    }
    os_atomic_set_bool(&context->address_search_cancel, false);
    os_atomic_set_bool(&context->address_search_active, true);
    context->address_searches_left--;
    if (pthread_create(&context->address_search_thread, NULL, c64_link_search_main, context) == 0) {
        context->address_search_valid = true;
    } else {
        os_atomic_set_bool(&context->address_search_active, false);
    }
}

void c64_link_no_answer(struct c64_source *context)
{
    c64_link_unanswered(context);
    c64_link_search_address(context);
    if (context->stream_link.connection != C64_CONNECTION_ETHERNET) {
        c64_link_set_status(context, C64_LINK_STATUS_NO_ANSWER, 0);
    }
}

static c64_link_status_t c64_link_running_status(c64_link_t active)
{
    return active == C64_LINK_WIFI ? C64_LINK_STATUS_WIFI : C64_LINK_STATUS_ETHERNET;
}

// Shown while the picture runs over Wi-Fi without its sound.
static void c64_link_set_sound_refused(struct c64_source *context, bool refused)
{
    context->sound_retry_at_ns = 0;
    if (!refused) {
        context->sound_retry_wait_ns = C64_LINK_SOUND_RETRY_MIN_NS;
    }
    if (os_atomic_set_bool(&context->wifi_sound_refused, refused) != refused) {
        c64_source_request_properties_refresh(context);
    }
}

static void c64_link_started(struct c64_source *context, c64_link_t active)
{
    const uint64_t now = os_gettime_ns();
    const c64_link_t previous = c64_link_active(context);
    if (previous != active || !context->streaming || !context->link_started_ns) {
        context->link_started_ns = now;
    }
    if (previous != active && (previous != C64_LINK_NONE || active == C64_LINK_WIFI)) {
        context->no_video_since_ns = 0; // the wait for the picture starts again on this link
    }
    os_atomic_set_long(&context->active_link, active);
    c64_stream_link_started(&context->stream_link, active, now);
    context->address_searches_left = C64_LINK_SEARCHES;
    context->address_search_at_ns = 0;
    context->address_search_wait_ns = C64_LINK_SEARCH_PAUSE_MIN_NS;
    if (active == C64_LINK_ETHERNET) {
        c64_link_set_sound_refused(context, false);
    }
    c64_link_set_status(context, c64_link_running_status(active), 0);
}

static bool c64_link_is_password_refusal(long http_status)
{
    return http_status == 401 || http_status == 403;
}

static const c64_rest_stream_t *c64_link_find_stream(const c64_rest_stream_t *streams, size_t count, bool wifi,
                                                     bool audio)
{
    for (size_t i = 0; i < count; i++) {
        if (!streams[i].debug && streams[i].wifi == wifi && streams[i].audio == audio) {
            return &streams[i];
        }
    }
    return NULL;
}

struct c64_dest_pair {
    char video[C64_STREAM_DEST_MAX];
    char audio[C64_STREAM_DEST_MAX];
};

// The destinations over Wi-Fi that belong to those over Ethernet.
static struct c64_dest_pair c64_link_wifi_dests(const char *video_dest, const char *audio_dest)
{
    struct c64_dest_pair wifi = {0};
    const char *video = strrchr(video_dest, ':');
    const char *audio = strrchr(audio_dest, ':');
    if (video && audio) {
        const int video_port = atoi(video + 1);
        const int audio_port = atoi(audio + 1);
        const int step = c64_wifi_port_step((uint32_t)video_port, (uint32_t)audio_port);
        snprintf(wifi.video, sizeof(wifi.video), "%.*s:%d", (int)(video - video_dest), video_dest, video_port + step);
        snprintf(wifi.audio, sizeof(wifi.audio), "%.*s:%d", (int)(audio - audio_dest), audio_dest, audio_port + step);
    }
    return wifi;
}

// Picture and sound of a receiver go to different ports of one host.
static bool c64_link_same_host(const char *a, const char *b)
{
    const size_t length = strcspn(a, ":");
    return length == strcspn(b, ":") && !strncmp(a, b, length);
}

static bool c64_link_goes_to(const c64_rest_stream_t *stream, const char *video_dest, const char *audio_dest)
{
    return !stream->debug && !strcmp(stream->receiver, stream->audio ? audio_dest : video_dest);
}

// Also after the port or the address of this computer has changed.
static bool c64_link_is_own_stream(const struct c64_source *context, const c64_rest_stream_t *stream)
{
    return stream->wifi
               ? context->wifi_started && c64_link_goes_to(stream, context->wifi_video_dest, context->wifi_audio_dest)
               : context->ethernet_started &&
                     c64_link_goes_to(stream, context->wired_video_dest, context->wired_audio_dest);
}

// The other host that has a stream of the device over this link, or NULL. The
// destinations are those over Ethernet. A stream of `permitted` does not count.
// The bus trace does, because a wired picture ends it.
static const char *c64_link_other_receiver(const struct c64_source *context, const c64_rest_stream_t *streams,
                                           size_t count, bool wifi, const char *video_dest, const char *audio_dest,
                                           const char *permitted)
{
    const struct c64_dest_pair own_wifi = c64_link_wifi_dests(video_dest, audio_dest);
    if (wifi) {
        video_dest = own_wifi.video;
        audio_dest = own_wifi.audio;
    }
    for (size_t i = 0; i < count; i++) {
        if (streams[i].wifi == wifi && !c64_link_goes_to(&streams[i], video_dest, audio_dest) &&
            !c64_link_same_host(streams[i].receiver, permitted) && !c64_link_is_own_stream(context, &streams[i])) {
            return streams[i].receiver;
        }
    }
    return NULL;
}

// Notes who has a link, for the status. NULL keeps the name.
static void c64_link_note_receivers(struct c64_source *context, const char *wired, const char *wifi)
{
    pthread_mutex_lock(&context->config_mutex);
    if (wired) {
        snprintf(context->wired_other_receiver, sizeof(context->wired_other_receiver), "%s", wired);
    }
    if (wifi) {
        snprintf(context->wifi_other_receiver, sizeof(context->wifi_other_receiver), "%s", wifi);
    }
    pthread_mutex_unlock(&context->config_mutex);
}

// Takes the permission of the user for this link, which holds for one start.
static void c64_link_take_permission(struct c64_source *context, c64_link_t link, char *permitted, size_t size)
{
    permitted[0] = '\0';
    if (context->take_over_now_link == link) {
        snprintf(permitted, size, "%s", context->take_over_now);
        context->take_over_now[0] = '\0';
    }
}

// Multicast: other receivers of the group use the stream as well.
static bool c64_link_is_group(const char *destination)
{
    const int first = atoi(destination);
    return first >= 224 && first <= 239;
}

// Whether the device sends to our group already, so that it needs no start.
static bool c64_link_group_runs(const c64_rest_stream_t *streams, size_t count, bool audio, const char *destination)
{
    const c64_rest_stream_t *running = c64_link_find_stream(streams, count, false, audio);
    return running && c64_link_is_group(destination) && !strcmp(running->receiver, destination);
}

static void c64_link_own_wired(struct c64_source *context, bool started, const char *video_dest, const char *audio_dest)
{
    context->ethernet_started = started;
    snprintf(context->wired_video_dest, sizeof(context->wired_video_dest), "%s", video_dest);
    snprintf(context->wired_audio_dest, sizeof(context->wired_audio_dest), "%s", audio_dest);
}

void c64_link_release_ports(struct c64_source *context)
{
    for (int i = 0; i < 2; i++) {
        if (context->held_ports[i]) {
            close(context->held_sockets[i]);
            context->held_ports[i] = 0;
        }
    }
}

// Binds the ports of a start before its request, so that a running stream goes on
// when another program has them. Those of the running receivers are bound already.
static bool c64_link_hold_ports(struct c64_source *context, const char *video_dest, const char *audio_dest)
{
    const char *const text[2] = {strrchr(video_dest, ':'), strrchr(audio_dest, ':')};
    if (!text[0] || !text[1]) {
        return false;
    }
    const uint32_t ports[2] = {(uint32_t)atoi(text[0] + 1), (uint32_t)atoi(text[1] + 1)};
    if ((context->socket_ports[0] == ports[0] && context->socket_ports[1] == ports[1]) ||
        (context->held_ports[0] == ports[0] && context->held_ports[1] == ports[1])) {
        return true;
    }
    c64_link_release_ports(context);
    for (int i = 0; i < 2; i++) {
        const socket_t sock = c64_create_udp_socket(ports[i], NULL);
        if (sock == INVALID_SOCKET_VALUE) {
            c64_link_release_ports(context);
            return false;
        }
        context->held_sockets[i] = sock;
        context->held_ports[i] = ports[i];
    }
    return true;
}

// Whether a destination is a port of this computer. The caller has bound it, so no
// other program receives there.
static bool c64_link_is_our_port(const char *destination)
{
    char ip[C64_STREAM_DEST_MAX];
    const char *port = strrchr(destination, ':');
    if (!port) {
        return false;
    }
    snprintf(ip, sizeof(ip), "%.*s", (int)(port - destination), destination);
    return c64_owns_udp_port(ip, (uint32_t)atoi(port + 1));
}

// Ends a stream of the other link that goes to the ports of the next start: an
// earlier run of this source that was killed, or the source with other ports, has
// left it. A stream to any other address or port is left alone.
// Late packets must not be read as those of the new stream. Returns whether
// it sent requests, so that the list has to be read again.
static bool c64_link_clear_ports(struct c64_source *context, const c64_rest_stream_t *streams, size_t count, bool wifi,
                                 const char *video_dest, const char *audio_dest)
{
    bool found = false;
    for (size_t i = 0; i < count; i++) {
        found |= streams[i].wifi != wifi && c64_link_goes_to(&streams[i], video_dest, audio_dest);
    }
    if (!found || !c64_link_is_our_port(video_dest) || !c64_link_is_our_port(audio_dest)) {
        return false; // it is not for this computer alone
    }
    C64_LOG_INFO("" LINK_LOG_PREFIX " ending an earlier %s stream to the ports of this source",
                 wifi ? "Ethernet" : "Wi-Fi");
    const struct c64_link_dests ours = {video_dest, audio_dest};
    (void)c64_link_stop_own_streams(context->rest_client, wifi ? NULL : &ours, wifi ? &ours : NULL,
                                    &context->retry_shutting_down, NULL);
    context->sound_from_ns = c64_ports_note((uint32_t)atoi(strrchr(audio_dest, ':') + 1), !wifi);
    return true;
}

static bool c64_link_start_wired_video(struct c64_source *context, const char *host, uint32_t control_port,
                                       const char *video_dest, const char *audio_dest)
{
    if (c64_link_closing(context)) {
        return false;
    }
    context->ethernet_in_use = false;
    context->ethernet_refused = false;
    context->wired_start_status = 0;
    char permitted[sizeof(context->take_over_now)];
    c64_link_take_permission(context, C64_LINK_ETHERNET, permitted, sizeof(permitted));
    c64_rest_stream_t streams[C64_REST_MAX_STREAMS];
    size_t count = 0;
    long list_status = 0;
    const bool listed = c64_link_read_streams(context, streams, &count, &list_status);
    if (!listed && !context->no_stream_list) {
        // Another receiver may have the stream.
        context->wired_start_status = c64_link_is_password_refusal(list_status) ? list_status : 0;
        if (!context->has_stream_list && !context->wired_start_status && !c64_link_closing(context)) {
            c64_link_set_status(context, C64_LINK_STATUS_STREAMS_UNKNOWN, list_status);
        }
        return false;
    }
    const char *other = c64_link_other_receiver(context, streams, count, false, video_dest, audio_dest, permitted);
    if (other) {
        const char *on_wifi = c64_link_other_receiver(context, streams, count, true, video_dest, audio_dest, "");
        c64_link_note_receivers(context, other, on_wifi);
        os_atomic_set_bool(&context->other_link_free,
                           !on_wifi && context->stream_link.connection == C64_CONNECTION_ETHERNET);
        context->ethernet_in_use = true;
        context->ethernet_refused = true;
        c64_link_keep_streams(context, streams, count, true, list_status); // for Wi-Fi, which may be next
        return false;
    }
    const bool take_over = c64_link_other_receiver(context, streams, count, false, video_dest, audio_dest, "") != NULL;
    if (take_over) {
        C64_LOG_INFO("" LINK_LOG_PREFIX " taking the Ethernet stream over from %s", permitted);
    }
    if (!c64_link_hold_ports(context, video_dest, audio_dest)) {
        return false;
    }
    if (c64_link_clear_ports(context, streams, count, false, video_dest, audio_dest) &&
        (!c64_link_read_streams(context, streams, &count, NULL) ||
         c64_link_other_receiver(context, streams, count, false, video_dest, audio_dest, permitted))) {
        return false; // the next attempt tells who has it
    }
    if (listed && (c64_link_active(context) != C64_LINK_ETHERNET || !context->streaming)) {
        c64_link_silence_sound(context);
    } else if (!listed) {
        // Without an answer, only the packets tell whether the firmware has Wi-Fi streams.
        c64_link_hear(context, list_status == 404 ? C64_SOUND_ANY_WIRED : C64_SOUND_UNPROVEN, 0, 0);
    }
    if (c64_link_closing(context)) {
        return false;
    }
    if (c64_link_group_runs(streams, count, false, video_dest)) {
        c64_link_own_wired(context, context->ethernet_started, video_dest, audio_dest);
        c64_link_started(context, C64_LINK_ETHERNET);
        return true;
    }
    // Noted before the request: a start whose answer is lost may run.
    const bool started_before = context->ethernet_started;
    char before[2][C64_STREAM_DEST_MAX];
    snprintf(before[0], sizeof(before[0]), "%s", context->wired_video_dest);
    snprintf(before[1], sizeof(before[1]), "%s", context->wired_audio_dest);
    c64_link_own_wired(context, true, video_dest, audio_dest);
    if (c64_stream_control_to(context, host, control_port, true, 0, video_dest)) {
        c64_link_started(context, C64_LINK_ETHERNET);
        return true;
    }
    if (context->wired_start_status) {
        c64_link_own_wired(context, started_before, before[0], before[1]);
        if (take_over && c64_link_read_streams(context, streams, &count, NULL) &&
            !c64_link_find_stream(streams, count, false, false)) {
            c64_link_set_status(context, C64_LINK_STATUS_TAKE_OVER_FAILED, context->wired_start_status);
        }
    } else {
        context->late_start_ns = os_gettime_ns() + C64_LINK_LATE_START_NS;
    }
    return false;
}

bool c64_link_update(struct c64_source *context, const char *host, const char *video_dest, const char *audio_dest)
{
    const uint64_t now_ns = os_gettime_ns();
    struct c64_stream_link *link = &context->stream_link;
    const c64_link_t active = c64_link_active(context);
    const bool device_changed = os_atomic_set_long(&context->link_device_changed, 0) != 0;
    const bool settings_changed = os_atomic_set_long(&context->link_settings_changed, 0) != 0;
    pthread_mutex_lock(&context->config_mutex);
    const c64_connection_t connection = context->connection;
    snprintf(context->take_over_now, sizeof(context->take_over_now), "%s",
             device_changed || settings_changed ? "" : context->take_over_from);
    context->take_over_now_link = context->take_over_link;
    context->take_over_from[0] = '\0';
    pthread_mutex_unlock(&context->config_mutex);
    if (device_changed || settings_changed) {
        c64_stream_link_reset(link, connection);
        if (device_changed) {
            os_atomic_set_bool(&context->address_search_cancel, true); // it is for the previous device
            context->address_searches_left = 0;
            context->peer_check_at_ns = 0;
            context->has_stream_list = context->no_stream_list = false;
            context->fresh_at_ns = 0;
        }
        if (!context->streaming || active == C64_LINK_NONE) {
            return false;
        }
        // Automatic keeps the link that works; it finds Ethernet by itself.
        if (connection == C64_CONNECTION_AUTOMATIC && !device_changed) {
            c64_stream_link_started(link, active, now_ns);
            if (active == C64_LINK_WIFI) {
                link->probe_at_ns = now_ns;
            }
        }
        return c64_stream_link_next(link) == C64_LINK_WIFI || active != C64_LINK_ETHERNET;
    }
    if (context->take_over_now[0]) {
        if (context->take_over_now_link == C64_LINK_WIFI) {
            link->wifi_retry_at_ns = 0;
        }
        if (link->connection == C64_CONNECTION_AUTOMATIC) {
            link->next = context->take_over_now_link;
        }
        return context->streaming;
    }
    if (!context->streaming || active == C64_LINK_NONE) {
        return false;
    }
    if (c64_link_picture_arrives(context, c64_link_silence_threshold_ns(context, C64_LINK_ARRIVING_NS)) &&
        (os_atomic_load_long(&context->link_status) != (long)c64_link_running_status(active) ||
         c64_stream_link_next(link) != active)) {
        // The picture goes on although a repeated start was refused or got no
        // answer. Everything that belongs to a running stream applies again.
        c64_stream_link_started(link, active, now_ns);
        c64_link_set_status(context, c64_link_running_status(active), 0);
    }
    if (context->last_video_packet_time >= context->link_started_ns) {
        // Pictures have come since the last start. When they stop, the link in
        // use is started again before the other one gets its chance, because
        // the device may have been restarted.
        c64_link_unanswered(context);
    }
    if (!context->link_started_ns) {
        return false;
    }
    const uint64_t silent_since = context->link_started_ns;
    const uint64_t allowance = c64_link_silence_threshold_ns(context, 0);
    // A device that is switched off is silent on both links: that says nothing
    // about the link, so the choice stays.
    if (now_ns < silent_since + allowance + C64_LINK_SILENCE_NS) {
        return false;
    }
    if (!c64_link_reachable(host, context->control_port)) {
        c64_link_unanswered(context);
        return false;
    }
    if (!c64_stream_link_silent(link, active, silent_since + allowance, now_ns)) {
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
    if (c64_link_start_wired_video(context, host, context->control_port, video_dest, audio_dest)) {
        return true;
    }
    (void)c64_link_take_refusal(context); // Wi-Fi goes on being asked for
    return false;
}

bool c64_link_stream_is_healthy(const struct c64_source *context, const char *video_dest, const char *audio_dest)
{
    // The wired stream has no destination of its own to compare: a changed one
    // brings a retry with another reason, which does not ask here.
    const c64_link_t active = c64_link_active(context);
    const struct c64_dest_pair wifi = c64_link_wifi_dests(video_dest, audio_dest);
    return active != C64_LINK_NONE && (active != C64_LINK_WIFI || !strcmp(context->wifi_video_dest, wifi.video)) &&
           c64_link_picture_arrives(context, c64_link_silence_threshold_ns(context, C64_LINK_ARRIVING_NS));
}

static bool c64_link_sound_arrives(const struct c64_source *context)
{
    return context->streaming && os_gettime_ns() - context->last_audio_packet_time < C64_LINK_ARRIVING_NS;
}

bool c64_link_wifi_sound_arrives(const struct c64_source *context)
{
    return c64_link_active(context) == C64_LINK_WIFI && c64_link_sound_arrives(context);
}

bool c64_link_take_refusal(struct c64_source *context)
{
    return context->ethernet_refused && c64_stream_link_ethernet_refused(&context->stream_link, os_gettime_ns());
}

static bool c64_link_wifi_refused(struct c64_source *context, c64_link_status_t status, long http_status)
{
    c64_stream_link_wifi_refused(&context->stream_link, status, os_gettime_ns());
    if (context->ethernet_in_use && status != C64_LINK_STATUS_BOTH_IN_USE && status != C64_LINK_STATUS_PASSWORD) {
        status = C64_LINK_STATUS_ETHERNET_IN_USE; // Wi-Fi was only the second choice
    }
    c64_link_set_status(context, status, http_status);
    return false;
}

// No answer: nothing is known about Wi-Fi.
static bool c64_link_wifi_unanswered(struct c64_source *context)
{
    c64_stream_link_wifi_unanswered(&context->stream_link, os_gettime_ns());
    return false;
}

static c64_link_status_t c64_link_wifi_status(long http_status)
{
    switch (http_status) {
    case 401:
    case 403:
        return C64_LINK_STATUS_PASSWORD;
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

struct c64_wifi_ownership {
    bool started;
    char host[sizeof(((struct c64_source *)0)->wifi_host)];
    char video_dest[C64_STREAM_DEST_MAX];
    char audio_dest[C64_STREAM_DEST_MAX];
};

// Notes the Wi-Fi stream of this source. `before` takes the note that it
// replaces, NULL when it is not needed.
static void c64_link_own_wifi(struct c64_source *context, const char *host, const char *video_dest,
                              const char *audio_dest, struct c64_wifi_ownership *before)
{
    if (before) {
        before->started = context->wifi_started;
        snprintf(before->host, sizeof(before->host), "%s", context->wifi_host);
        snprintf(before->video_dest, sizeof(before->video_dest), "%s", context->wifi_video_dest);
        snprintf(before->audio_dest, sizeof(before->audio_dest), "%s", context->wifi_audio_dest);
    }
    context->wifi_started = true;
    snprintf(context->wifi_host, sizeof(context->wifi_host), "%s", host);
    snprintf(context->wifi_video_dest, sizeof(context->wifi_video_dest), "%s", video_dest);
    snprintf(context->wifi_audio_dest, sizeof(context->wifi_audio_dest), "%s", audio_dest);
}

static bool c64_link_start_wifi_video(struct c64_source *context, const char *host, const char *video_dest,
                                      const char *audio_dest)
{
    if (c64_link_closing(context)) {
        return false;
    }
    if (!context->rest_client || context->stream_control_transport == C64_STREAM_TRANSPORT_LEGACY) {
        return c64_link_wifi_refused(context, C64_LINK_STATUS_WIFI_NEEDS_REST, 0);
    }
    if (!c64_stream_link_wifi_due(&context->stream_link, os_gettime_ns())) {
        return false;
    }
    char permitted[sizeof(context->take_over_now)];
    c64_link_take_permission(context, C64_LINK_WIFI, permitted, sizeof(permitted));
    c64_rest_stream_t streams[C64_REST_MAX_STREAMS];
    size_t count = 0;
    long status = 0;
    if (!c64_link_read_streams(context, streams, &count, &status)) {
        if (status == 0) {
            return c64_link_wifi_unanswered(context);
        }
        return c64_link_wifi_refused(context,
                                     status == 404                          ? C64_LINK_STATUS_WIFI_UNSUPPORTED
                                     : c64_link_is_password_refusal(status) ? C64_LINK_STATUS_PASSWORD
                                                                            : C64_LINK_STATUS_WIFI_FAILED,
                                     status);
    }
    const char *other = c64_link_other_receiver(context, streams, count, true, video_dest, audio_dest, permitted);
    if (other) {
        const char *wired = c64_link_other_receiver(context, streams, count, false, video_dest, audio_dest, "");
        const bool automatic = context->stream_link.connection == C64_CONNECTION_AUTOMATIC;
        c64_link_note_receivers(context, wired, other);
        os_atomic_set_bool(&context->other_link_free, !wired && !automatic);
        return c64_link_wifi_refused(context,
                                     wired && automatic ? C64_LINK_STATUS_BOTH_IN_USE : C64_LINK_STATUS_WIFI_IN_USE, 0);
    }
    if (c64_link_closing(context)) {
        return false;
    }
    const struct c64_dest_pair to = c64_link_wifi_dests(video_dest, audio_dest);
    if (!c64_link_hold_ports(context, to.video, to.audio)) {
        c64_stream_link_wifi_refused(&context->stream_link, C64_LINK_STATUS_WIFI_FAILED, os_gettime_ns());
        return false;
    }
    if (c64_link_clear_ports(context, streams, count, true, to.video, to.audio) &&
        (!c64_link_read_streams(context, streams, &count, NULL) ||
         c64_link_other_receiver(context, streams, count, true, video_dest, audio_dest, permitted))) {
        return false; // the next attempt tells who has it
    }
    const bool take_over = c64_link_other_receiver(context, streams, count, true, video_dest, audio_dest, "") != NULL;
    if (take_over) {
        C64_LOG_INFO("" LINK_LOG_PREFIX " taking the Wi-Fi stream over from %s", permitted);
    }
    if (c64_link_active(context) != C64_LINK_WIFI || !context->streaming) {
        c64_link_silence_sound(context);
    }
    c64_stream_control_expect_palette(context);
    // Noted before the request: a start whose answer is lost may run.
    struct c64_wifi_ownership before;
    c64_link_own_wifi(context, host, to.video, to.audio, &before);
    if (!c64_link_request_wifi(context, false, to.video, &status)) {
        if (status == 0) {
            context->late_start_ns = os_gettime_ns() + C64_LINK_LATE_START_NS;
            return c64_link_wifi_unanswered(context);
        }
        c64_link_own_wifi(context, before.host, before.video_dest, before.audio_dest, NULL);
        context->wifi_started = before.started;
        // The device ends the running stream before it starts the new one.
        c64_link_status_t reason = c64_link_wifi_status(status);
        if (take_over && c64_link_read_streams(context, streams, &count, NULL) &&
            !c64_link_find_stream(streams, count, true, false)) {
            reason = C64_LINK_STATUS_TAKE_OVER_FAILED;
        }
        return c64_link_wifi_refused(context, reason, status);
    }
    // Asked while the configured address answers. Without it, the Wi-Fi address
    // cannot be confirmed when the cable is pulled.
    (void)c64_link_learn_identity(context);
    c64_link_started(context, C64_LINK_WIFI);
    return true;
}

bool c64_link_start_video(struct c64_source *context, const char *host, uint32_t control_port, const char *video_dest,
                          const char *audio_dest)
{
    if (c64_link_is_receive_only(host)) {
        c64_link_hear(context, C64_SOUND_UNPROVEN, 0, 0);
        return c64_stream_control_to(context, host, control_port, true, 0, video_dest);
    }
    context->ethernet_in_use = false;
    if (c64_stream_link_next(&context->stream_link) == C64_LINK_ETHERNET) {
        if (c64_link_start_wired_video(context, host, control_port, video_dest, audio_dest)) {
            return true;
        }
        c64_link_unanswered(context);
        if (c64_link_is_password_refusal(context->wired_start_status)) {
            c64_link_set_status(context, C64_LINK_STATUS_PASSWORD, context->wired_start_status);
        } else if (context->ethernet_in_use) {
            // Wi-Fi may be free. While it is not asked again yet, both are in use.
            if (context->stream_link.connection == C64_CONNECTION_ETHERNET ||
                (!c64_stream_link_wifi_due(&context->stream_link, os_gettime_ns()) &&
                 os_atomic_load_long(&context->link_status) != C64_LINK_STATUS_BOTH_IN_USE)) {
                c64_link_set_status(context, C64_LINK_STATUS_ETHERNET_IN_USE, 0);
            }
        } else if (context->ethernet_refused && context->stream_link.connection == C64_CONNECTION_ETHERNET) {
            c64_link_set_status(context, C64_LINK_STATUS_ETHERNET_DOWN, 0);
        }
        if (!c64_link_take_refusal(context)) {
            return false;
        }
        C64_LOG_INFO("" LINK_LOG_PREFIX " %s over Ethernet; trying Wi-Fi",
                     context->ethernet_in_use ? "another receiver has the stream" : "the device cannot stream");
    }
    return c64_link_start_wifi_video(context, host, video_dest, audio_dest);
}

static void c64_link_look_for_sound_later(struct c64_source *context)
{
    context->sound_retry_at_ns = os_gettime_ns() + context->sound_retry_wait_ns;
    if (context->sound_retry_wait_ns < C64_LINK_SOUND_RETRY_MAX_NS) {
        context->sound_retry_wait_ns *= 2;
    }
}

// Lets the sender be heard that the list names for our sound over this link.
// Returns false without such an entry.
static bool c64_link_hear_listed(struct c64_source *context, const c64_rest_stream_t *streams, size_t count, bool wifi,
                                 const char *audio_dest)
{
    const c64_rest_stream_t *sound = c64_link_find_stream(streams, count, wifi, true);
    struct in_addr address;
    bool two_formats = false; // two streams go to one port from one address
    for (size_t i = 0; sound && i < count; i++) {
        two_formats |= &streams[i] != sound && !strcmp(streams[i].receiver, audio_dest) &&
                       !strcmp(streams[i].source_ip, sound->source_ip);
    }
    const bool ours = sound && !strcmp(sound->receiver, audio_dest);
    const bool known_format = ours && !strcmp(sound->encoding, wifi ? "rice" : "pcm");
    if (ours && !known_format && !os_atomic_load_bool(&context->sound_format_unknown)) {
        C64_LOG_WARNING("" LINK_LOG_PREFIX " the sound stays silent: its format \"%s\" is unknown", sound->encoding);
    }
    if (os_atomic_set_bool(&context->sound_format_unknown, ours && !known_format) != (ours && !known_format)) {
        c64_source_request_properties_refresh(context);
    }
    if (!known_format || inet_pton(AF_INET, sound->source_ip, &address) != 1 || two_formats) {
        c64_link_silence_sound(context);
        return false;
    }
    if (wifi) {
        c64_link_hear(context, C64_SOUND_LISTED, 0, address.s_addr);
        return true;
    }
    pthread_mutex_lock(&context->config_mutex);
    const bool known_device = context->expected_peer_ip_set && !os_atomic_load_long(&context->link_device_changed);
    if (known_device && address.s_addr != context->expected_peer_ip) {
        // The device was addressed by its Wi-Fi address or through a gateway.
        context->learned_peer_ip = address.s_addr;
        context->learned_peer_ip_set = true;
    }
    pthread_mutex_unlock(&context->config_mutex);
    c64_link_hear(context, C64_SOUND_LISTED, address.s_addr, 0);
    return true;
}

bool c64_link_confirm(struct c64_source *context, const char *audio_dest)
{
    if (!context->has_stream_list) {
        return true;
    }
    const bool wifi = c64_link_active(context) == C64_LINK_WIFI;
    const char *video_dest = wifi ? context->wifi_video_dest : context->wired_video_dest;
    audio_dest = wifi ? context->wifi_audio_dest : audio_dest;
    c64_rest_stream_t streams[C64_REST_MAX_STREAMS];
    size_t count = 0;
    if (!c64_link_read_streams(context, streams, &count, NULL)) {
        c64_link_look_for_sound_later(context);
        return true;
    }
    const c64_rest_stream_t *picture = c64_link_find_stream(streams, count, wifi, false);
    if (picture && strcmp(picture->receiver, video_dest) != 0) {
        c64_link_silence_sound(context);
        c64_link_note_receivers(context, wifi ? NULL : picture->receiver, wifi ? picture->receiver : NULL);
        os_atomic_set_bool(&context->other_link_free, false);
        c64_link_set_status(context, wifi ? C64_LINK_STATUS_WIFI_IN_USE : C64_LINK_STATUS_ETHERNET_IN_USE, 0);
        return false;
    }
    if (picture && strcmp(picture->encoding, wifi ? "context" : "raw") != 0) {
        c64_link_silence_sound(context);
        C64_LOG_WARNING("" LINK_LOG_PREFIX " the format \"%s\" of the picture is unknown", picture->encoding);
        if (wifi) {
            return c64_link_wifi_refused(context, C64_LINK_STATUS_UNKNOWN_FORMAT, 0);
        }
        c64_link_set_status(context, C64_LINK_STATUS_UNKNOWN_FORMAT, 0);
        return false;
    }
    if (!c64_link_hear_listed(context, streams, count, wifi, audio_dest)) {
        c64_link_look_for_sound_later(context);
    }
    return true;
}

bool c64_link_start_audio(struct c64_source *context, const char *host, uint32_t control_port, const char *audio_dest)
{
    if (c64_link_closing(context)) {
        return false;
    }
    if (c64_link_active(context) != C64_LINK_WIFI) {
        const bool group = !context->ethernet_started && c64_link_is_group(audio_dest);
        return (group || c64_stream_control_to(context, host, control_port, true, 1, audio_dest)) &&
               (c64_link_is_receive_only(host) || c64_link_confirm(context, audio_dest));
    }
    long status = 0;
    if (c64_link_request_wifi(context, true, context->wifi_audio_dest, &status)) {
        c64_link_set_sound_refused(context, false);
        return c64_link_confirm(context, audio_dest);
    }
    // The picture runs, or its silence is noticed by itself. The answer to the
    // sound says nothing about the link, so only the sound is asked for again.
    if (!os_atomic_load_bool(&context->wifi_sound_refused)) {
        C64_LOG_WARNING("" LINK_LOG_PREFIX " the device did not start the sound over Wi-Fi (HTTP status %ld); trying "
                        "again beside the picture",
                        status);
    }
    c64_link_set_sound_refused(context, true);
    const bool confirmed = c64_link_confirm(context, audio_dest);
    if (!context->sound_retry_at_ns) {
        c64_link_look_for_sound_later(context);
    }
    return confirmed;
}

void c64_link_retry_sound(struct c64_source *context, const char *host, uint32_t control_port, const char *audio_dest)
{
    const c64_link_t active = c64_link_active(context);
    if (!context->streaming || active == C64_LINK_NONE || !context->sound_retry_at_ns ||
        os_gettime_ns() < context->sound_retry_at_ns) {
        return;
    }
    if (c64_link_sound_arrives(context)) {
        c64_link_set_sound_refused(context, false);
        return;
    }
    c64_rest_stream_t streams[C64_REST_MAX_STREAMS];
    size_t count = 0;
    if (c64_link_read_streams(context, streams, &count, NULL)) {
        const c64_rest_stream_t *sound = c64_link_find_stream(streams, count, active == C64_LINK_WIFI, true);
        const char *to = active == C64_LINK_WIFI ? context->wifi_audio_dest : audio_dest;
        if (sound && !c64_link_is_own_stream(context, sound) && strcmp(sound->receiver, to) != 0) {
            context->sound_retry_at_ns = 0; // another receiver has it and keeps it
            return;
        }
        if (os_atomic_load_long(&context->sound_senders.rule) == C64_SOUND_SILENT &&
            c64_link_hear_listed(context, streams, count, active == C64_LINK_WIFI, to)) {
            c64_link_look_for_sound_later(context);
            return; // it runs and was not heard
        }
    } else if (active != C64_LINK_WIFI) {
        c64_link_look_for_sound_later(context);
        return;
    }
    (void)c64_link_start_audio(context, host, control_port, audio_dest);
}

bool c64_link_stop_own_streams(c64_rest_client_t *client, const struct c64_link_dests *wifi,
                               const struct c64_link_dests *ethernet, const volatile bool *cancel, long *status)
{
    c64_rest_stream_t streams[C64_REST_MAX_STREAMS];
    size_t count = 0;
    long answer = 0;
    if (!client) {
        return true;
    }
    const bool listed = c64_rest_stream_list(client, streams, C64_REST_MAX_STREAMS, &count, NULL, &answer);
    if (status) {
        *status = answer;
    }
    if (!listed) {
        return answer == 404; // firmware without the list has no streams over Wi-Fi
    }
    bool stopped = true;
    for (size_t i = 0; i < count; i++) {
        const c64_rest_stream_t *own = &streams[i];
        const struct c64_link_dests *dests = own->wifi ? wifi : ethernet;
        if (cancel && os_atomic_load_bool(cancel)) {
            return false;
        }
        if (dests && c64_link_goes_to(own, dests->video, dests->audio)) {
            stopped &= own->wifi ? c64_rest_stream_stop_wifi(client, own->audio)
                                 : c64_rest_stream_stop(client, own->audio);
        }
    }
    return stopped;
}

bool c64_link_stops_ethernet(const struct c64_source *context)
{
    return context->no_stream_list && c64_link_active(context) != C64_LINK_WIFI && !context->wifi_started &&
           (context->ethernet_started || context->stream_link.connection != C64_CONNECTION_WIFI);
}

// Stops streams of this source and forgets them once the device has confirmed
// it. Otherwise they are tried again, a limited number of times. Returns true
// when the device answers and is not done.
static bool c64_link_stop(struct c64_source *context, bool wifi, bool ethernet, const volatile bool *cancel)
{
    if (!wifi && !ethernet) {
        context->stop_retry_at_ns = 0;
        context->stop_attempts = 0;
        return false;
    }
    long status = 0;
    const struct c64_link_dests on_wifi = {context->wifi_video_dest, context->wifi_audio_dest};
    const struct c64_link_dests on_wire = {context->wired_video_dest, context->wired_audio_dest};
    if (!c64_link_stop_own_streams(context->rest_client, wifi ? &on_wifi : NULL, ethernet ? &on_wire : NULL, cancel,
                                   &status)) {
        if (++context->stop_attempts < C64_LINK_STOP_ATTEMPTS) {
            context->stop_retry_at_ns = os_gettime_ns() + (C64_LINK_STOP_RETRY_NS << (context->stop_attempts - 1));
            return status > 0;
        }
        C64_LOG_WARNING("" LINK_LOG_PREFIX " the device did not confirm the end of its unused stream; giving up "
                        "after %d attempts",
                        C64_LINK_STOP_ATTEMPTS);
    }
    const uint64_t now = os_gettime_ns();
    if (now < context->late_start_ns) {
        context->stop_retry_at_ns = context->late_start_ns; // the list did not show it yet
        return true;
    }
    context->late_start_ns = 0;
    context->wifi_started = context->wifi_started && !wifi;
    context->ethernet_started = context->ethernet_started && !ethernet;
    context->stop_retry_at_ns = 0;
    context->stop_attempts = 0;
    return false;
}

void c64_link_stop_streams(struct c64_source *context)
{
    // The list tells for both links with one request what is still this
    // source's own.
    if (c64_link_stop(context, context->wifi_started, context->ethernet_started && !c64_link_stops_ethernet(context),
                      NULL) &&
        c64_link_closing(context)) {
        // Once more, because no worker looks again after this.
        const uint64_t now = os_gettime_ns();
        if (now < context->late_start_ns) {
            os_sleep_ms((uint32_t)((context->late_start_ns - now) / 1000000) + 1);
        }
        c64_link_stop(context, context->wifi_started, context->ethernet_started && !c64_link_stops_ethernet(context),
                      NULL);
    }
}

void c64_link_stop_unused(struct c64_source *context)
{
    if (context->stop_retry_at_ns && os_gettime_ns() < context->stop_retry_at_ns) {
        return;
    }
    const c64_link_t active = c64_link_active(context);
    c64_link_stop(context, context->wifi_started && active != C64_LINK_WIFI,
                  context->ethernet_started && active != C64_LINK_ETHERNET && !c64_link_stops_ethernet(context),
                  &context->retry_shutting_down); // closing the source stops them with short requests
}

void c64_link_stopped(struct c64_source *context)
{
    os_atomic_set_long(&context->active_link, C64_LINK_NONE);
    c64_link_silence_sound(context);
    c64_link_set_sound_refused(context, false);
    const long status = os_atomic_load_long(&context->link_status);
    if (status == C64_LINK_STATUS_ETHERNET || status == C64_LINK_STATUS_WIFI) {
        c64_link_set_status(context, C64_LINK_STATUS_IDLE, 0);
    }
}

// Whether the wired picture arrives at its port within a short time.
static bool c64_link_wait_for_wired_picture(struct c64_source *context, socket_t sock)
{
    int packets = 0;
    for (int waited = 0; waited < C64_LINK_PROBE_WAIT_MS && packets < C64_LINK_PROBE_PACKETS;
         waited += C64_LINK_PROBE_SLICE_MS) {
        if (c64_link_closing(context) || os_atomic_load_long(&context->retry_requested)) {
            break;
        }
        os_sleep_ms(C64_LINK_PROBE_SLICE_MS);
        uint8_t packet[C64_VIDEO_PACKET_SIZE + 1];
        struct sockaddr_in from;
        socklen_t from_size = sizeof(from);
        ssize_t size;
        while ((size = recvfrom(sock, (char *)packet, (int)sizeof(packet), 0, (struct sockaddr *)&from, &from_size)) >
               0) {
            packets += c64_video_packet_is_wired(packet, (size_t)size) && c64_packet_from_expected_peer(context, &from);
            from_size = sizeof(from);
        }
    }
    return packets >= C64_LINK_PROBE_PACKETS;
}

bool c64_link_probe_ethernet(struct c64_source *context, const char *video_dest, const char *audio_dest)
{
    struct c64_stream_link *link = &context->stream_link;
    if (!context->streaming || !context->rest_client ||
        !c64_stream_link_probe_due(link, c64_link_active(context), os_gettime_ns())) {
        return false;
    }
    bool arrived = false;
    c64_rest_stream_t streams[C64_REST_MAX_STREAMS];
    size_t count = 0;
    bool try_it = c64_link_read_streams(context, streams, &count, NULL);
    if (try_it) {
        try_it = !c64_link_other_receiver(context, streams, count, false, video_dest, audio_dest, "");
    }
    if (try_it && !c64_link_closing(context) && c64_link_hold_ports(context, video_dest, audio_dest)) {
        const bool started_before = context->ethernet_started;
        c64_link_own_wired(context, true, video_dest, audio_dest);
        long status = 0;
        if (!c64_rest_stream_probe(context->rest_client, video_dest, &status)) {
            try_it = false;
            if (status) {
                context->ethernet_started = started_before;
            } else {
                context->late_start_ns = os_gettime_ns() + C64_LINK_LATE_START_NS;
            }
        }
        struct in_addr sender;
        if (try_it && c64_link_read_streams(context, streams, &count, NULL)) {
            const c64_rest_stream_t *wired = c64_link_find_stream(streams, count, false, false);
            pthread_mutex_lock(&context->config_mutex);
            if (wired && context->expected_peer_ip_set && inet_pton(AF_INET, wired->source_ip, &sender) == 1 &&
                !os_atomic_load_long(&context->link_device_changed)) {
                context->learned_peer_ip = sender.s_addr;
                context->learned_peer_ip_set = true;
            }
            pthread_mutex_unlock(&context->config_mutex);
        }
        arrived = try_it && c64_link_wait_for_wired_picture(context, context->held_sockets[0]);
        if (!arrived && !c64_link_closing(context)) { // closing stops it with everything else
            c64_link_stop_unused(context);
        }
    }
    c64_stream_link_probed(link, arrived, os_gettime_ns());
    if (arrived) {
        C64_LOG_INFO("" LINK_LOG_PREFIX " Ethernet works again; changing over from Wi-Fi");
    }
    return arrived;
}

static void c64_link_plan(uint64_t *next, uint64_t at_ns)
{
    if (at_ns && (!*next || at_ns < *next)) {
        *next = at_ns;
    }
}

void c64_link_plan_check(struct c64_source *context)
{
    c64_link_release_ports(context); // of a start that was refused
    const uint64_t now = os_gettime_ns();
    const c64_link_t active = c64_link_active(context);
    uint64_t next = 0;
    if (context->streaming && active != C64_LINK_NONE) {
        if (active == C64_LINK_WIFI) {
            c64_link_plan(&next, context->stream_link.connection == C64_CONNECTION_AUTOMATIC
                                     ? context->stream_link.probe_at_ns
                                     : 0);
        }
        c64_link_plan(&next, context->sound_retry_at_ns);
        c64_link_plan(&next, context->stop_retry_at_ns);
        if (os_atomic_load_long(&context->link_status) != (long)c64_link_running_status(active) ||
            c64_stream_link_next(&context->stream_link) != active) {
            c64_link_plan(&next, now + C64_LINK_RECOVER_NS);
        }
    }
    context->link_check_at_ns = next && next < now + C64_LINK_CHECK_MIN_NS ? now + C64_LINK_CHECK_MIN_NS : next;
    os_atomic_set_long(&context->link_probe_wanted, 0);
}

void c64_link_request_probe_if_due(struct c64_source *context, uint64_t now_ns)
{
    const uint64_t due = context->link_check_at_ns;
    if (due && now_ns >= due && !os_atomic_load_long(&context->retry_in_progress) &&
        !os_atomic_load_long(&context->retry_requested) && !os_atomic_set_long(&context->link_probe_wanted, 1)) {
        c64_schedule_retry_task(context, C64_LINK_PROBE_REASON);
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
        [C64_LINK_STATUS_ETHERNET_IN_USE] = "LinkStatusEthernetInUse",
        [C64_LINK_STATUS_BOTH_IN_USE] = "LinkStatusBothInUse",
        [C64_LINK_STATUS_UNKNOWN_FORMAT] = "LinkStatusUnknownFormat",
        [C64_LINK_STATUS_WIFI_NEEDS_REST] = "LinkStatusWifiNeedsRest",
        [C64_LINK_STATUS_WIFI_FAILED] = "LinkStatusWifiFailed",
        [C64_LINK_STATUS_PASSWORD] = "LinkStatusPassword",
        [C64_LINK_STATUS_TAKE_OVER_FAILED] = "LinkStatusTakeOverFailed",
        [C64_LINK_STATUS_NO_ANSWER] = "LinkStatusNoAnswer",
        [C64_LINK_STATUS_STREAMS_UNKNOWN] = "LinkStatusStreamsUnknown",
    };
    const long status = os_atomic_load_long(&context->link_status);
    if (status == C64_LINK_STATUS_WIFI && os_atomic_load_bool(&context->wifi_sound_refused)) {
        return obs_module_text("LinkStatusWifiNoSound");
    }
    if (status == C64_LINK_STATUS_WIFI && os_atomic_load_bool(&context->wifi_lossy)) {
        return obs_module_text("LinkStatusWifiLossy");
    }
    if ((status == C64_LINK_STATUS_WIFI || status == C64_LINK_STATUS_ETHERNET) &&
        os_atomic_load_bool(&context->sound_format_unknown)) {
        return obs_module_text("LinkStatusUnknownFormat");
    }
    if ((status == C64_LINK_STATUS_WIFI || status == C64_LINK_STATUS_ETHERNET) &&
        os_atomic_load_bool(&context->sound_sender_unknown)) {
        return obs_module_text("LinkStatusSoundSenderUnknown");
    }
    if (c64_link_is_in_use(status)) {
        char wired[sizeof(context->wired_other_receiver)];
        char wifi[sizeof(context->wifi_other_receiver)];
        pthread_mutex_lock(&context->config_mutex);
        snprintf(wired, sizeof(wired), "%s", context->wired_other_receiver);
        snprintf(wifi, sizeof(wifi), "%s", context->wifi_other_receiver);
        pthread_mutex_unlock(&context->config_mutex);
        if (status == C64_LINK_STATUS_BOTH_IN_USE) {
            snprintf(buffer, buffer_size, "%s %s (Ethernet), %s (Wi-Fi)", obs_module_text(keys[status]), wired, wifi);
            return buffer;
        }
        const bool on_wifi = status == C64_LINK_STATUS_WIFI_IN_USE;
        const char *free_link = !os_atomic_load_bool(&context->other_link_free) ? ""
                                : on_wifi ? obs_module_text("LinkStatusEthernetFree")
                                          : obs_module_text("LinkStatusWifiFree");
        snprintf(buffer, buffer_size, "%s %s%s%s", obs_module_text(keys[status]), on_wifi ? wifi : wired,
                 free_link[0] ? "\n" : "", free_link);
        return buffer;
    }
    return obs_module_text(keys[status]);
}

bool c64_link_can_take_over(const struct c64_source *context)
{
    return c64_link_is_in_use(os_atomic_load_long(&context->link_status));
}

void c64_link_take_over(struct c64_source *context)
{
    pthread_mutex_lock(&context->config_mutex);
    const long status = os_atomic_load_long(&context->link_status);
    // Of two streams in use, the one over Ethernet: it is the first choice.
    const bool wifi = status == C64_LINK_STATUS_WIFI_IN_USE;
    const bool asked = c64_link_is_in_use(status) &&
                       context->connection != (wifi ? C64_CONNECTION_ETHERNET : C64_CONNECTION_WIFI);
    if (asked) {
        snprintf(context->take_over_from, sizeof(context->take_over_from), "%s",
                 wifi ? context->wifi_other_receiver : context->wired_other_receiver);
        context->take_over_link = wifi ? C64_LINK_WIFI : C64_LINK_ETHERNET;
    }
    pthread_mutex_unlock(&context->config_mutex);
    if (!asked) {
        return;
    }
    c64_schedule_retry_task(context, "take over the stream");
}
