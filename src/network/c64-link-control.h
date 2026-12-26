/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_LINK_CONTROL_H
#define C64_LINK_CONTROL_H

/*
 * Runs the streams of a source over Ethernet or Wi-Fi: sends the requests that
 * the choice in c64-stream-link.c asks for and keeps the status for the user.
 * Everything here runs on the retry worker, except where noted.
 */

#include "c64-rest-client.h"

#include <obs-module.h>
#include <stdbool.h>
#include <stdint.h>

struct c64_source;

void c64_link_init(struct c64_source *context);
/* Any thread: takes the settings over. Returns true when they changed. */
bool c64_link_apply_settings(struct c64_source *context, obs_data_t *settings);

/* Any thread: the address for control requests. */
void c64_link_control_host(struct c64_source *context, char *host, size_t host_size);
/* Uses another known address of the device while the configured one does not
 * answer. Returns true when the address for control requests changed. */
bool c64_link_select_host(struct c64_source *context);

/* Applies changed settings, a changed device and a silent link. Returns true
 * when a running stream has to start again because of them. */
bool c64_link_update(struct c64_source *context, const char *host, const char *video_dest, const char *audio_dest);
/* Tries Ethernet beside the running Wi-Fi stream. Returns true when its
 * picture arrives and the stream should start again over Ethernet. */
bool c64_link_probe_ethernet(struct c64_source *context);
/* Asks the device for its Wi-Fi address while Ethernet works, once, when it is
 * due and the address is not known. Returns true with the address. */
bool c64_link_learn_wifi_address(struct c64_source *context, const char *audio_dest, char *address, size_t size);
/* Whether the picture arrives over the link in use and goes to video_dest. */
bool c64_link_stream_is_healthy(const struct c64_source *context, const char *video_dest);
/* The device did not answer: the wait for the picture begins with the next
 * start that it accepts. */
void c64_link_unanswered(struct c64_source *context);
/* Whether the sound arrives over Wi-Fi, so that only the picture has to start
 * again. */
bool c64_link_wifi_sound_arrives(const struct c64_source *context);
/* Whether a wired start that was just refused makes Wi-Fi the next link. */
bool c64_link_take_refusal(struct c64_source *context);

/* Start the picture and the sound over the chosen link. A picture that is
 * refused over Ethernet goes over Wi-Fi at once when the setting allows it. */
bool c64_link_start_video(struct c64_source *context, const char *host, uint32_t control_port, const char *video_dest,
                          const char *audio_dest);
bool c64_link_start_audio(struct c64_source *context, const char *host, uint32_t control_port, const char *audio_dest);
/* Stops the stream of the link that is not in use. */
void c64_link_stop_unused(struct c64_source *context);
/* Whether to stop the wired streams with the source. A source that only uses
 * Wi-Fi leaves them to whoever started them. */
bool c64_link_stops_ethernet(const struct c64_source *context);
/* Stops the Wi-Fi stream of this source, but not one that another receiver has
 * taken over. */
void c64_link_stop_wifi(struct c64_source *context);
/* The same for a device that was switched away from, with a client of its own. */
void c64_link_stop_wifi_streams(c64_rest_client_t *client, const char *video_dest, const char *audio_dest);
/* The stream has ended or the device does not answer. */
void c64_link_stopped(struct c64_source *context);

/* Processor thread: asks the worker to try Ethernet, or to learn the Wi-Fi
 * address, when it is time. */
void c64_link_request_probe_if_due(struct c64_source *context, uint64_t now_ns);
/* Processor thread: how long the picture may stay away before a retry. */
uint64_t c64_link_silence_threshold_ns(const struct c64_source *context, uint64_t threshold_ns);
/* Processor thread: counts and reports lost packets of the last interval. */
void c64_link_log_losses(struct c64_source *context, uint64_t packets_received);

/* UI thread: text for Properties, and the explicit take-over. */
const char *c64_link_status_text(struct c64_source *context, char *buffer, size_t buffer_size);
bool c64_link_can_take_over(const struct c64_source *context);
void c64_link_take_over(struct c64_source *context);

/* Reason of a retry that must not disturb a stream that runs. */
#define C64_LINK_PROBE_REASON "check the other connection"

#endif /* C64_LINK_CONTROL_H */
