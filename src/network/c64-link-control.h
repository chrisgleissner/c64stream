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

/* Where the streams of a source go. */
struct c64_link_dests {
    const char *video;
    const char *audio;
};

void c64_link_init(struct c64_source *context);
/* Any thread: takes the settings over. Returns true when they changed. */
bool c64_link_apply_settings(struct c64_source *context, obs_data_t *settings);

/* Any thread: the address for control requests. */
void c64_link_control_host(struct c64_source *context, char *host, size_t host_size);
/* Any thread: the id of the device at the configured address, empty while it
 * is unknown. */
void c64_link_identity(struct c64_source *context, char *identity, size_t size);
/* Asks a device that has just started over Ethernet for its identity, once.
 * Without it, no other address can be used later. */
void c64_link_note_identity(struct c64_source *context);
/* Whether the device at this address has the identity of the configured one.
 * Asks without the password. Nothing that carries the password may go to an
 * address other than the configured one before. */
bool c64_link_is_our_device(struct c64_source *context, const char *address);
/* Uses another known address of the device while the configured one does not
 * answer and that one is confirmed. Returns true when the address for control
 * requests changed. */
bool c64_link_select_host(struct c64_source *context);

/* Applies changed settings, a changed device and a silent link. Returns true
 * when a running stream has to start again because of them. */
bool c64_link_update(struct c64_source *context, const char *host, const char *video_dest, const char *audio_dest);
/* Tries Ethernet beside the running Wi-Fi stream. Returns true when its
 * picture arrives and the stream should start again over Ethernet. */
bool c64_link_probe_ethernet(struct c64_source *context, const char *video_dest, const char *audio_dest);
/* Whether the picture arrives over the link in use and goes to video_dest. */
bool c64_link_stream_is_healthy(const struct c64_source *context, const char *video_dest, const char *audio_dest);
/* The device did not answer: the wait for the picture begins with the next
 * start that it accepts. */
void c64_link_unanswered(struct c64_source *context);
/* The same, when nothing at all answers at the known addresses. Searches the
 * local networks for the device in the background. */
void c64_link_no_answer(struct c64_source *context);
/* Ends that search and waits for it. */
void c64_link_end_search(struct c64_source *context);
/* Whether the sound arrives over Wi-Fi, so that only the picture has to start
 * again. */
bool c64_link_wifi_sound_arrives(const struct c64_source *context);
/* Whether a wired start that was just refused makes Wi-Fi the next link. */
bool c64_link_take_refusal(struct c64_source *context);

/* Start the picture and the sound over the chosen link. A picture that is
 * refused over Ethernet goes over Wi-Fi at once when the setting allows it. */
bool c64_link_start_video(struct c64_source *context, const char *host, uint32_t control_port, const char *video_dest,
                          const char *audio_dest);
/* Whether a new start may first stop all wired streams, whoever has them: only
 * with firmware that is known to have no stream list. */
bool c64_link_may_clean_up(struct c64_source *context);
/* A refused Wi-Fi sound does not end the picture: c64_link_retry_sound asks for
 * it again. */
bool c64_link_start_audio(struct c64_source *context, const char *host, uint32_t control_port, const char *audio_dest);
/* Reads once after a start who has the streams: another client can have started
 * between the list before it and the start. Then it keeps them, and this returns
 * false. Also names the address that may be heard. c64_link_start_audio does it. */
bool c64_link_confirm(struct c64_source *context, const char *audio_dest);
void c64_link_retry_sound(struct c64_source *context, const char *host, uint32_t control_port, const char *audio_dest);
/* Stops the stream of the link that is not in use, again after a while when the
 * device does not confirm it. */
void c64_link_stop_unused(struct c64_source *context);
/* Whether to stop the wired streams without asking whose they are, for
 * firmware that is known to have no stream list. Otherwise c64_link_stop_streams stops the
 * own ones only. */
bool c64_link_stops_ethernet(const struct c64_source *context);
/* Stops the streams that this source has started, but not one that another
 * receiver has by now. */
void c64_link_stop_streams(struct c64_source *context);
/* The same for a device that was switched away from, with a client of its own.
 * Returns true when the device has confirmed that none is left. NULL leaves out
 * a link. `cancel`, if not NULL, ends the sequence between two requests. `status`,
 * if not NULL, takes the answer to the list, see c64_rest_stream_list. */
bool c64_link_stop_own_streams(c64_rest_client_t *client, const struct c64_link_dests *wifi,
                               const struct c64_link_dests *ethernet, const volatile bool *cancel, long *status);
/* Whether this answer to the list means firmware without it. */
bool c64_link_is_old_firmware(long list_status);
/* The stream has ended or the device does not answer. */
void c64_link_stopped(struct c64_source *context);

/* Retry worker, at the end of every run: when it has to run again for the link
 * without another reason. The only timer that the processor thread reads. */
void c64_link_plan_check(struct c64_source *context);

/* Closes the ports that were bound for a start that did not follow. */
void c64_link_release_ports(struct c64_source *context);
/* Processor thread: wakes the worker at that time. */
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
/* Bound of each request of a source that is being closed. */
#define C64_LINK_CLOSING_TIMEOUT_MS 1000L

#endif /* C64_LINK_CONTROL_H */
