/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

#pragma once

#include <stdbool.h>

/* One running stream, as GET /v1/streams lists it. */
typedef struct {
    bool audio;
    bool debug; /* the bus trace, which a wired picture start ends */
    bool wifi;
    char receiver[64];  /* "address:port" the stream goes to */
    char source_ip[64]; /* address of the device the stream comes from */
    char encoding[16];  /* format of its packets */
} c64_rest_stream_t;

#define C64_REST_MAX_STREAMS 8 /* the device has five */
