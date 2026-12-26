/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include <obs-module.h>
#include <util/platform.h>
#include <util/threading.h>
#include <inttypes.h>
#include <stdint.h>
#include <time.h>
#include "c64-network.h"
#include "c64-logging.h"
#include "c64-audio.h"
#include "c64-audio-guard.h"
#include "c64-wifi-audio.h"
#include "c64-types.h"
#include "c64-protocol.h"
#include "c64-ingest-filter.h"
#include "c64-video.h"
#include "c64-record.h"
#include "c64-record-network.h"
#include "c64-av-sync.h"
#include "c64-source.h"

// Refused for this long, with no other sound, before the user is told.
#define C64_UNKNOWN_SENDER_NS (5ULL * 1000000000ULL)

struct c64_wifi_audio_target {
    struct c64_source *context;
    uint64_t packet_time;
    bool from_handover;
};

// Seals a packet that was recognised, and queues it.
static void c64_audio_queue_packet(struct c64_source *context, const uint8_t *packet, uint64_t packet_time,
                                   bool from_handover)
{
    uint8_t sealed[C64_AUDIO_SEALED_SIZE];
    c64_audio_seal(packet, sealed);
    if (!c64_network_fifo_push_tagged(&context->audio_fifo, sealed, sizeof(sealed), packet_time, from_handover,
                                      false)) {
        os_atomic_inc_long(&context->sound_not_played);
    }
}

// Queues sound of the Wi-Fi stream, which its receiver hands out as packets of
// the wired stream with lost sound filled already.
static void c64_audio_queue_wifi_packet(void *opaque, const uint8_t *packet, size_t size)
{
    const struct c64_wifi_audio_target *target = opaque;
    if (size == C64_AUDIO_PLAIN_SIZE) {
        c64_audio_queue_packet(target->context, packet, target->packet_time, target->from_handover);
    }
}

static void c64_audio_take_wifi_packet(struct c64_source *context, struct c64_wifi_audio *audio, const uint8_t *packet,
                                       size_t size)
{
    const uint64_t blocks_lost = audio->blocks_lost;
    if (os_atomic_set_long(&context->sound_not_played, 0) != 0) {
        c64_wifi_audio_forget(audio);
    }
    const enum c64_wifi_audio_result result = c64_wifi_audio_feed(audio, packet, size);
    if (result == C64_WIFI_AUDIO_MALFORMED) {
        os_atomic_inc_long(&context->wifi_malformed);
    } else if (result == C64_WIFI_AUDIO_UNKNOWN_FORMAT && !context->wifi_sound_format_reported) {
        context->wifi_sound_format_reported = true;
        C64_LOG_WARNING("" AUDIO_LOG_PREFIX " The device sends a sound format over Wi-Fi that this version does not "
                        "know; the sound stays silent. Update the plugin or connect the device over Ethernet");
    }
    os_atomic_set_long(&context->wifi_sound_blocks_lost, os_atomic_load_long(&context->wifi_sound_blocks_lost) +
                                                             (long)(audio->blocks_lost - blocks_lost));
}

// Senders of the sound port that are no wired stream: they have sent a packet of
// another length than it has.
struct c64_other_lengths {
    uint32_t senders[8];
    unsigned next;
};

static bool c64_audio_sends_other_lengths(struct c64_other_lengths *other, uint32_t sender, size_t size)
{
    for (size_t i = 0; i < 8; i++) {
        if (other->senders[i] == sender) {
            return true;
        }
    }
    if (size == C64_AUDIO_PLAIN_SIZE) {
        return false;
    }
    other->senders[other->next++ % 8] = sender;
    return true;
}

// All sound of the device comes from an address that it does not name. A proxy or
// a container can change it, and a guess could play noise.
static void c64_audio_note_unknown_sender(struct c64_source *context, uint32_t sender, uint64_t *since_ns)
{
    const uint64_t now = os_gettime_ns();
    if (now - context->last_audio_packet_time < C64_UNKNOWN_SENDER_NS) {
        *since_ns = 0;
    } else if (!*since_ns) {
        *since_ns = now;
    } else if (now - *since_ns >= C64_UNKNOWN_SENDER_NS && !os_atomic_set_bool(&context->sound_sender_unknown, true)) {
        C64_LOG_WARNING("" AUDIO_LOG_PREFIX " Sound from %u.%u.%u.%u stays silent: the device does not name this "
                        "address as the source of its stream",
                        C64_IPV4_ARGS(sender));
        c64_source_request_properties_refresh(context);
    }
}

// Audio thread function
void *audio_thread_func(void *data)
{
    struct c64_source *context = data;
    uint8_t packet[C64_WIFI_AUDIO_MAX_PACKET_SIZE + 1]; // a longer packet is cut to a length that is refused
    uint32_t wouldblock_spins = 0;
    struct c64_wifi_audio *wifi_audio = NULL; // allocated by the first Wi-Fi packet
    struct c64_wifi_audio_target wifi_target = {.context = context};
    struct c64_other_lengths other_lengths = {0};
    uint64_t unknown_since_ns = 0;
    struct c64_audio_sequence plain_sequence = C64_AUDIO_PLAIN_SEQUENCE;
    struct c64_audio_sequence unproven_sequence = C64_AUDIO_UNPROVEN_SEQUENCE;
    struct c64_audio_sequence packed_sequence = C64_AUDIO_PACKED_SEQUENCE;

    C64_LOG_DEBUG("" AUDIO_LOG_PREFIX " Audio receiver thread started on port %u", context->audio_port);

    while (os_atomic_load_bool(&context->thread_active)) {
        // Check socket validity before each recv call (prevents Windows WSAENOTSOCK errors)
        if (context->audio_socket == INVALID_SOCKET_VALUE) {
            os_sleep_ms(10); // Wait a bit before checking again
            continue;
        }

        struct sockaddr_in sender_addr;
        socklen_t sender_len = sizeof(sender_addr);
        ssize_t received = recvfrom(context->audio_socket, (char *)packet, (int)sizeof(packet), 0,
                                    (struct sockaddr *)&sender_addr, &sender_len);

        if (received < 0) {
            int error = c64_get_socket_error();
#ifdef _WIN32
            if (error == WSAEWOULDBLOCK) {
                wouldblock_spins++;
                if (wouldblock_spins < 1000) {
                    os_sleep_ms(0);
                } else {
                    os_sleep_ms(1);
                    wouldblock_spins = 0;
                }
                continue;
            }
            // On Windows, WSAENOTSOCK means socket was closed - this is normal during shutdown
            if (error == WSAENOTSOCK && context->audio_socket == INVALID_SOCKET_VALUE) {
                C64_LOG_DEBUG("" AUDIO_LOG_PREFIX
                              " Audio socket closed (WSAENOTSOCK) - exiting receiver thread gracefully");
                break; // Socket was closed, exit gracefully
            }
            // On Windows, WSAESHUTDOWN means socket was shutdown - this is normal during reconnection
            if (error == WSAESHUTDOWN) {
                C64_LOG_DEBUG("" AUDIO_LOG_PREFIX " Audio socket shutdown (WSAESHUTDOWN) - waiting for reconnection");
                os_sleep_ms(100); // Wait for reconnection to complete
                continue;         // Continue waiting instead of exiting thread
            }
#else
            if (error == EAGAIN || error == EWOULDBLOCK) {
                wouldblock_spins++;
                if (wouldblock_spins < 1000) {
                    os_sleep_ms(0);
                } else {
                    os_sleep_ms(1);
                    wouldblock_spins = 0;
                }
                continue;
            }
            // On POSIX, EBADF means socket was closed - this is normal during shutdown
            if (error == EBADF && context->audio_socket == INVALID_SOCKET_VALUE) {
                C64_LOG_DEBUG("" AUDIO_LOG_PREFIX " Audio socket closed (EBADF) - exiting receiver thread gracefully");
                break; // Socket was closed, exit gracefully
            }
#endif
            C64_LOG_ERROR("" AUDIO_LOG_PREFIX " Audio socket error: %s (error code: %d)",
                          c64_get_socket_error_string(error), error);
            break;
        }

        wouldblock_spins = 0;

        // Stage-1: UDP ingest
        // Keep the socket receive path minimal to avoid receiver-side backpressure.
        // No parsing, no sorting, no per-packet logging, no blocking.
        const uint32_t sender = sender_addr.sin_addr.s_addr;

        // Ingest ownership filter: drop packets from a sender that is not the
        // expected peer (e.g. an abandoned device still streaming).
        const bool from_handover = c64_packet_from_handover(context, &sender_addr);
        if (!c64_packet_admit(context, &sender_addr)) {
            os_atomic_inc_long(&context->debug_packets_dropped_peer);
            if ((os_atomic_load_long(&context->debug_packets_dropped_peer) & 0x3FF) == 0) {
                C64_LOG_DEBUG("" AUDIO_LOG_PREFIX
                              " dropped packet: sender %u.%u.%u.%u != expected peer (%ld total dropped)",
                              C64_IPV4_ARGS(context->rejected_peer_ip),
                              os_atomic_load_long(&context->debug_packets_dropped_peer));
            }
            continue;
        }

        if (context->sound_from_ns && os_gettime_ns() < context->sound_from_ns) {
            continue; // may be late sound of the other link
        }

        // The port and the sender decide how the packet is read, never its content.
        const c64_sound_format_t format =
            from_handover
                ? c64_sound_format(&context->handover_sound_senders, context->socket_link, 0, sender)
                : c64_sound_format(&context->sound_senders, context->socket_link, context->wifi_sender_ip, sender);
        const bool other_length = c64_audio_sends_other_lengths(&other_lengths, sender, (size_t)received);
        if (format == C64_SOUND_NONE || (format == C64_SOUND_BY_LENGTH && other_length)) {
            c64_audio_note_unknown_sender(context, sender, &unknown_since_ns);
            continue;
        }
        const bool wifi = format == C64_SOUND_PACKED;
        const bool opening = wifi && received == C64_WIFI_AUDIO_OPENING_SIZE;
        if (wifi ? !opening && received <= C64_WIFI_AUDIO_HEADER_SIZE : received != C64_AUDIO_PLAIN_SIZE) {
            continue;
        }
        if (!c64_packet_on_active_link(context, wifi, from_handover)) {
            continue;
        }
        if (opening) {
            if (wifi_audio) {
                c64_wifi_audio_opened(wifi_audio);
            }
            c64_audio_sequence_open(&packed_sequence, sender);
            continue;
        }

        const uint64_t packet_time = os_gettime_ns();
        const uint16_t number = (uint16_t)packet[0] | ((uint16_t)packet[1] << 8);
        struct c64_audio_sequence *sequence = wifi                            ? &packed_sequence
                                              : format == C64_SOUND_BY_LENGTH ? &unproven_sequence
                                                                              : &plain_sequence;
        if (!c64_audio_sequence_take(sequence, number, sender, packet_time)) {
            if (wifi || sequence->playing) {
                continue;
            }
            // Silence holds the place of the first packets, which begin the timeline.
            memset(packet + 2, 0, C64_AUDIO_PCM_SIZE);
        }
        context->last_udp_packet_time = packet_time; // DEPRECATED - kept for compatibility
        context->last_audio_packet_time = packet_time;
        if (os_atomic_set_bool(&context->sound_sender_unknown, false)) {
            c64_source_request_properties_refresh(context);
        }

        // Ensure shared synthetic start time is initialized on first packet receipt.
        c64_try_init_stream_start_ns(context, packet_time, "audio packet recv");

        os_atomic_set_long(&context->audio_packets_received, os_atomic_load_long(&context->audio_packets_received) + 1);
        os_atomic_set_long(&context->audio_bytes_received,
                           os_atomic_load_long(&context->audio_bytes_received) + (long)received);

        if (wifi) {
            if (!wifi_audio) {
                wifi_audio = bmalloc(sizeof(*wifi_audio));
                c64_wifi_audio_init(wifi_audio, c64_audio_queue_wifi_packet, &wifi_target);
            }
            wifi_target.packet_time = packet_time;
            wifi_target.from_handover = from_handover;
            c64_audio_take_wifi_packet(context, wifi_audio, packet, (size_t)received);
            continue;
        }

        c64_audio_queue_packet(context, packet, packet_time, from_handover);
    }

    bfree(wifi_audio);
    C64_LOG_DEBUG("" AUDIO_LOG_PREFIX " Audio thread stopped for C64 Stream source '%s'",
                  obs_source_get_name(context->source));
    return NULL;
}

// Audio timestamp validation to prevent OBS TS_SMOOTHING_THRESHOLD warnings
static void validate_audio_timestamp_progression(struct c64_source *context, uint64_t current_timestamp)
{
    if (context->last_audio_timestamp_validation > 0) {
        int64_t timestamp_delta = (int64_t)(current_timestamp - context->last_audio_timestamp_validation);
        if (context->audio_interval_ns > 0) {
            const int64_t interval = (int64_t)context->audio_interval_ns;
            // Allow timestamp deltas that are close to an integer multiple of interval.
            // This is expected when packets are dropped or arrive out-of-order.
            int64_t k = 1;
            if (timestamp_delta > 0 && interval > 0) {
                k = (timestamp_delta + (interval / 2)) / interval; // nearest integer multiple
                if (k < 1) {
                    k = 1;
                }
            }

            const int64_t expected = k * interval;
            const int64_t err = timestamp_delta - expected;
            const int64_t abs_err = (err < 0) ? -err : err;
            const int64_t tolerance = 500000; // 0.5ms

            if (timestamp_delta <= 0 || abs_err > tolerance) {
                C64_LOG_DEBUG("" AUDIO_LOG_PREFIX " Audio timestamp jump detected [%s]: delta=%" PRId64 "ns (k=%" PRId64
                              " expected=%" PRId64 "ns err=%" PRId64 "ns) ts=%" PRIu64 " packet_index=%" PRIu64
                              " processed_packets=%" PRIu64,
                              obs_source_get_name(context->source), timestamp_delta, k, expected, err,
                              current_timestamp, context->audio_timeline.packet_index, context->audio_packet_count);
            }
        }
    }
    context->last_audio_timestamp_validation = current_timestamp;
}

static bool c64_debug_audio_has_signal(const uint8_t *samples, size_t samples_size)
{
    // Fast audio pop detection for debug/testing:
    // non-pop is (almost) silent, pop is a strong deviation (full-volume test tone).
    // Samples are 16-bit signed little-endian stereo interleaved.

    const int threshold = 4096; // Strong signal threshold; avoids false positives from SID noise

    if (samples_size < 4) {
        return false;
    }

    // Audio packets are fixed-size in practice (192 stereo samples = 768 bytes), so we can use
    // a tiny fixed probe set without any divisions.
    const size_t sample_count = samples_size / 2;
    if (sample_count <= 336) {
        // Fallback (should not happen in normal operation)
        for (size_t i = 0; i < sample_count; i++) {
            const uint8_t lo = samples[i * 2 + 0];
            const uint8_t hi = samples[i * 2 + 1];
            const int16_t v = (int16_t)((uint16_t)lo | ((uint16_t)hi << 8));
            const int abs_v = (v < 0) ? (int)(-v) : (int)v;
            if (abs_v >= threshold) {
                return true;
            }
        }
        return false;
    }

    static const size_t probe_idx[8] = {0, 48, 96, 144, 192, 240, 288, 336};
    for (size_t p = 0; p < 8; p++) {
        const size_t i = probe_idx[p];
        const uint8_t lo = samples[i * 2 + 0];
        const uint8_t hi = samples[i * 2 + 1];
        const int16_t v = (int16_t)((uint16_t)lo | ((uint16_t)hi << 8));
        const int abs_v = (v < 0) ? (int)(-v) : (int)v;
        if (abs_v >= threshold) {
            return true;
        }
    }

    return false;
}

// Ensure the format-specific audio packet interval is initialized.
// PAL:  192 samples ÷ 47982.8869047619 Hz = 4,001,416.96 ns/packet
// NTSC: 192 samples ÷ 47940.3408482143 Hz = 4,005,005.95 ns/packet
static void c64_ensure_audio_interval(struct c64_source *context)
{
    if (context->audio_interval_ns != 0) {
        return;
    }
    if (context->audio_sample_rate > 0) {
        context->audio_interval_ns = (uint64_t)((192ULL * 1000000000ULL) / context->audio_sample_rate);
        C64_LOG_INFO("" AUDIO_LOG_PREFIX " Audio packet interval: %" PRIu64 " ns (rate=%.4f Hz)",
                     context->audio_interval_ns, context->audio_sample_rate);
    } else {
        context->audio_sample_rate = C64_PAL_AUDIO_SAMPLE_RATE;
        context->audio_interval_ns = (uint64_t)((192ULL * 1000000000ULL) / context->audio_sample_rate);
        C64_LOG_WARNING("" AUDIO_LOG_PREFIX " Format not detected, using PAL audio rate: %.4f Hz",
                        context->audio_sample_rate);
    }
}

// Synthetic timestamp for a packet index on the shared stream timeline.
static inline uint64_t c64_audio_index_timestamp(const struct c64_source *context, uint64_t index)
{
    return context->stream_start_ns + index * context->audio_interval_ns;
}

void c64_audio_log_network_errors(struct c64_source *context, bool force)
{
    if (!context) {
        return;
    }

    const struct c64_audio_timeline *tl = &context->audio_timeline;
    const uint64_t fifo_drops = (uint64_t)os_atomic_load_long(&context->audio_fifo.dropped_full);
    const bool changed = tl->packets_lost != context->network_error_window_lost ||
                         tl->concealed != context->network_error_window_concealed ||
                         tl->late_dropped != context->network_error_window_late ||
                         tl->duplicates != context->network_error_window_duplicates ||
                         tl->resyncs != context->network_error_window_resyncs || fifo_drops != 0;
    if (!changed) {
        return;
    }

    const uint64_t now = os_gettime_ns();
    const bool first_warning = context->network_error_last_warning_ns == 0;
    const bool due = first_warning || now - context->network_error_last_warning_ns >= 60000000000ULL;
    if (!force && !due) {
        return;
    }

    /* Do not emit any steady-state line for a clean stream. The first loss is
     * immediately visible; thereafter the summary is rate-limited to 60 s.
     * For a short recording `force` reports the still-open window at stop. */
    C64_LOG_WARNING("Network errors (last 60s): audio lost=%" PRIu64 " concealed=%" PRIu64 " late=%" PRIu64
                    " dup=%" PRIu64 " resync=%" PRIu64 " fifo_drops=%" PRIu64 " | video gaps=%ld drops=0",
                    tl->packets_lost - context->network_error_window_lost,
                    tl->concealed - context->network_error_window_concealed,
                    tl->late_dropped - context->network_error_window_late,
                    tl->duplicates - context->network_error_window_duplicates,
                    tl->resyncs - context->network_error_window_resyncs, fifo_drops,
                    os_atomic_load_long(&context->video_sequence_errors));

    /* Advance the window baseline on EVERY emitted summary, including the
     * immediate first warning. Skipping it there (the previous behaviour) left
     * the baseline pinned at 0, so the first rate-limited 60 s summary re-counted
     * every loss already shown in the first warning - contradicting the
     * "last 60s" label. Each reported delta is now genuinely "since the last
     * summary". */
    context->network_error_last_warning_ns = now;
    context->network_error_window_lost = tl->packets_lost;
    context->network_error_window_concealed = tl->concealed;
    context->network_error_window_late = tl->late_dropped;
    context->network_error_window_duplicates = tl->duplicates;
    context->network_error_window_resyncs = tl->resyncs;
}

// Hand one 192-frame packet (real or concealment fill) to OBS with its
// seq-exact synthetic timestamp. Shared by the PLAY path and the concealment
// path so both recordings stay sample- and timeline-identical.
static void c64_audio_submit_to_obs(struct c64_source *context, const uint8_t *samples, uint64_t index)
{
    struct obs_source_audio audio_output = {0};
    audio_output.frames = 192;
    audio_output.samples_per_sec = (uint32_t)context->audio_sample_rate;
    audio_output.format = AUDIO_FORMAT_16BIT;
    audio_output.speakers = SPEAKERS_STEREO;
    audio_output.timestamp = c64_audio_index_timestamp(context, index);
    audio_output.data[0] = (uint8_t *)samples;

    obs_source_output_audio(context->source, &audio_output);
    context->last_audio_submit_ns = os_gettime_ns();
    context->last_audio_ts_ns = audio_output.timestamp;
}

// The only way out: every sample that OBS plays or the recording holds goes
// through here, behind the last check.
static void c64_audio_output(struct c64_source *context, const uint8_t *sealed, uint64_t index, bool play)
{
    static const uint8_t silence[C64_AUDIO_PCM_SIZE];
    const uint8_t *samples = c64_audio_guard_allows(sealed, C64_AUDIO_SEALED_SIZE) ? sealed + 2 : silence;
    if (play) {
        c64_audio_submit_to_obs(context, samples, index);
    }
    c64_record_audio_data(context, samples, C64_AUDIO_PCM_SIZE);
}

// C64CLK-001: materialise a sequence gap before playing the packet that ended
// it. Fill is hold-last-sample with fade (never zeros - SID DC offset), each
// synthetic packet carries its exact synthetic timestamp, and the same bytes
// go to OBS and the WAV so A/V sync and WAV/AVI duration stay exact. The OBS
// path conceals at most C64_AUDIO_CONCEAL_MAX_PACKETS (~100 ms) per gap; the
// WAV is filled for the whole gap (capped upstream at
// C64_AUDIO_WAV_FILL_MAX_PACKETS by the RESYNC policy).
static void c64_audio_conceal_gap(struct c64_source *context, const uint8_t *next_samples, uint64_t real_index,
                                  uint32_t gap)
{
    if (!context->audio_last_sample_set || gap == 0) {
        return;
    }

    struct c64_audio_conceal_fill fill = {
        .last_left = context->audio_last_left,
        .last_right = context->audio_last_right,
        .next_left = (int16_t)((uint16_t)next_samples[0] | ((uint16_t)next_samples[1] << 8)),
        .next_right = (int16_t)((uint16_t)next_samples[2] | ((uint16_t)next_samples[3] << 8)),
    };

    uint8_t fill_packet[C64_AUDIO_SEALED_SIZE] = {0};
    for (uint32_t k = 0; k < gap; k++) {
        c64_audio_conceal_fill_packet(&fill, k, gap, fill_packet + 2);
        c64_audio_seal(fill_packet, fill_packet);
        c64_audio_output(context, fill_packet, real_index - gap + k, k < C64_AUDIO_CONCEAL_MAX_PACKETS);
    }
}

// Process audio packet and send to OBS for playback
void c64_process_audio_packet(struct c64_source *context, const uint8_t *audio_data, size_t data_size,
                              uint64_t timestamp_ns)
{
    if (!context || !audio_data) {
        return;
    }
    uint8_t muted[C64_AUDIO_SEALED_SIZE] = {0};
    if (!c64_audio_guard_allows(audio_data, data_size)) {
        os_atomic_inc_long(&context->sound_not_played);
        const uint64_t now = os_gettime_ns();
        context->audio_refused++;
        if (context->audio_refused_log_ns == 0 || now - context->audio_refused_log_ns >= 60000000000ULL) {
            C64_LOG_WARNING("" AUDIO_LOG_PREFIX " %ld audio packets are damaged or no sound; silence is played",
                            context->audio_refused);
            context->audio_refused_log_ns = now;
        }
        if (!c64_audio_seal_intact(audio_data, data_size)) {
            return; // its number cannot be trusted either
        }
        muted[0] = audio_data[0];
        muted[1] = audio_data[1];
        c64_audio_seal(muted, muted);
        audio_data = muted;
    }

    // Skip the 2-byte sequence number header to get to audio samples
    const uint8_t *samples = audio_data + 2;
    // 192 stereo samples per packet, 16-bit signed little-endian
    const size_t samples_size = C64_AUDIO_PCM_SIZE;

    // Ensure shared synthetic start time is initialized (fallback: receipt timestamp)
    // and that the format-specific interval is ready before deriving the slot.
    c64_try_init_stream_start_ns(context, timestamp_ns, "audio packet pop");
    if (!os_atomic_load_bool(&context->stream_start_set) || context->stream_start_ns == 0) {
        return;
    }
    c64_ensure_audio_interval(context);

    const uint16_t packet_seq = (uint16_t)audio_data[0] | ((uint16_t)audio_data[1] << 8);
    const uint64_t now_ns = os_gettime_ns();
    const uint64_t now_slot =
        now_ns > context->stream_start_ns ? (now_ns - context->stream_start_ns) / context->audio_interval_ns : 0;
    uint64_t packet_index = 0;
    uint32_t conceal_gap = 0;
    const enum c64_audio_seq_action action =
        c64_source_on_wifi(context)
            ? c64_wifi_sound_advance(&context->audio_timeline, &context->wifi_sound_start, &context->wifi_picture_start,
                                     packet_seq, timestamp_ns, context->audio_interval_ns, c64_wifi_origin_ns(context),
                                     now_slot, &packet_index, &conceal_gap)
            : c64_audio_timeline_advance(&context->audio_timeline, packet_seq, now_slot, &packet_index, &conceal_gap);
    if (action == C64_AUDIO_SEQ_DROP) {
        os_atomic_inc_long(&context->sound_not_played);
        c64_audio_log_network_errors(context, false);
        return;
    }

    if (action == C64_AUDIO_SEQ_RESYNC) {
        // A device restart or outage beyond the fill cap is an honest stream
        // discontinuity.  Rate-limit it here; C64CLK-003 adds the aggregate
        // network summary for all sequence errors.
        if (now_ns - context->audio_resync_warn_ns >= 60000000000ULL) {
            C64_LOG_WARNING("" AUDIO_LOG_PREFIX " Audio timeline resynchronised after sequence discontinuity");
            context->audio_resync_warn_ns = now_ns;
        }
    } else if (action == C64_AUDIO_SEQ_CONCEAL) {
        c64_audio_conceal_gap(context, samples, packet_index, conceal_gap);
    }
    if (action != C64_AUDIO_SEQ_PLAY) {
        c64_audio_log_network_errors(context, false);
    }

    const uint64_t audio_timestamp = c64_audio_index_timestamp(context, packet_index);
    context->audio_packet_count++;

    bool has_signal = false;
    bool audio_pop_rise = false;
    if (c64_debug_logging) {
        // Keep debug-only detection extremely cheap: sparse probes + simple hysteresis.
        const bool probed_has_signal = c64_debug_audio_has_signal(samples, samples_size);
        const bool was_has_signal = context->av_sync_last_audio_has_signal;
        if (!was_has_signal) {
            has_signal = probed_has_signal;
        } else {
            // Hysteresis: once "signal" is detected, keep it for a bit to avoid flicker.
            // This improves edge detection stability for A/V sync without extra work.
            has_signal = probed_has_signal;
        }
        // Rising edge only; debounce is handled inside c64_av_sync.
        if (!was_has_signal && has_signal) {
            const struct c64_av_sync_state *state = &context->av_sync[C64_AV_SYNC_ORIGIN_OBS];
            if (!(state->video_pop_count == 0 && state->audio_pop_count == 0)) {
                audio_pop_rise = true;
            }
        }
        context->av_sync_last_audio_has_signal = has_signal;
    }

    // Validate timestamp progression for debugging
    validate_audio_timestamp_progression(context, audio_timestamp);

    c64_audio_output(context, audio_data, packet_index, true);

    if (!context->first_audio_ts_logged) {
        context->first_audio_ts_logged = true;
        context->first_audio_ts_ns = audio_timestamp;

        int64_t initial_delta = 0;
        if (context->first_video_ts_logged) {
            initial_delta = (int64_t)context->first_audio_ts_ns - (int64_t)context->first_video_ts_ns;
        }

        C64_LOG_INFO("" AUDIO_LOG_PREFIX " FIRST AUDIO SUBMIT: stream_start_ns=%" PRIu64 " first_audio_ts_ns=%" PRIu64
                     " first_video_ts_ns=%" PRIu64 " initial_audio_minus_video_delta_ns=%" PRId64,
                     context->stream_start_ns, context->first_audio_ts_ns, context->first_video_ts_ns, initial_delta);

        if (context->first_video_ts_logged && !context->initial_av_delta_logged) {
            context->initial_av_delta_logged = true;
        }
    }

    // Emit AV-sync pop only once it's been handed off to OBS.
    if (c64_debug_logging && audio_pop_rise) {
        c64_av_sync_on_audio_pop(context, C64_AV_SYNC_ORIGIN_OBS, context->last_audio_submit_ns);
    }

    if (context->last_video_ts_ns != 0) {
        static uint32_t av_sync_log_counter = 0;
        if ((++av_sync_log_counter % 5000) == 0) {
            int64_t delta_ns = (int64_t)context->last_audio_ts_ns - (int64_t)context->last_video_ts_ns;
            double delta_ms = (double)((delta_ns < 0) ? -delta_ns : delta_ns) / 1000000.0;
            const char *lead = (delta_ns >= 0) ? "audio" : "video";
            C64_LOG_DEBUG("" AUDIO_LOG_PREFIX " A/V SYNC: synthetic delta: %s +%.1f ms", lead, delta_ms);
        }
    }

    // Log audio delivery to CSV if enabled (high-level event: audio samples delivered to OBS)
    if (context->timing_file) {
        c64_obs_log_audio_event(context, samples_size, has_signal);
    }

    // Very rare spot checks for audio timestamp debugging (every 10 minutes)
    static int audio_timestamp_debug_count = 0;
    static uint64_t last_audio_log_time = 0;
    uint64_t now = now_ns;
    if ((++audio_timestamp_debug_count % 50000) == 0 ||
        (now - last_audio_log_time >= 600000000000ULL)) { // Every 50k packets OR 10 minutes
        uint64_t delivery_delay = now - audio_timestamp;
        C64_LOG_DEBUG("" AUDIO_LOG_PREFIX " 🎵 AUDIO SPOT CHECK: audio_ts=%" PRIu64 ", packet_ts=%" PRIu64
                      ", delivery_delay=%" PRIu64 "ms (processed: %d)",
                      audio_timestamp, timestamp_ns, delivery_delay / 1000000, audio_timestamp_debug_count);
        last_audio_log_time = now;
    }

    // The next gap starts from the final sample of this real packet.  Keeping
    // this after all submissions means a late packet cannot perturb the hold
    // value: DROP returns above before reaching here.
    const size_t last = 191U * 4U;
    context->audio_last_left = (int16_t)((uint16_t)samples[last] | ((uint16_t)samples[last + 1] << 8));
    context->audio_last_right = (int16_t)((uint16_t)samples[last + 2] | ((uint16_t)samples[last + 3] << 8));
    context->audio_last_sample_set = true;
}
