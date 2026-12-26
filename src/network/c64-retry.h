/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_RETRY_H
#define C64_RETRY_H

#include <stdbool.h>
#include <stdint.h>

struct c64_source;

/* One attempt of the retry worker: starts the streams, keeps them running, and
 * changes the device or the link when that is needed. */
void c64_retry_run(struct c64_source *context);

/* What an attempt uses from the source (c64-source.c). */
void c64_refresh_resolved_ip(struct c64_source *context);
void c64_refresh_obs_ip(struct c64_source *context);
void c64_rebuild_rest_client(struct c64_source *context);
/* Takes over a change of the device. Returns true when there was one. */
bool c64_take_pending_device_transition(struct c64_source *context);
void c64_process_previous_device_stops(struct c64_source *context);
void c64_schedule_peer_stream_failover(struct c64_source *context);
void c64_try_adopt_rejected_sender(struct c64_source *context, const char *configured_ip, uint64_t now_ns);

#endif /* C64_RETRY_H */
