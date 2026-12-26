/*
C64 Stream - asynchronous recording writer (C64CLK-005)
*/
#include "c64-record-writer.h"

#include <limits.h>
#include <obs-module.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "c64-logging.h"
#include "c64-record-audio.h"
#include "c64-record-video.h"
#include "c64-types.h"

#define C64_RECORD_WRITER_MAX_BYTES (8U * 1024U * 1024U)

struct c64_record_write_node {
    struct c64_record_write_node *next;
    enum c64_record_write_stream stream;
    size_t size;
    uint32_t copies; /* times the data is written */
    uint8_t data[];
};

struct c64_record_writer {
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t ready;
    struct c64_record_write_node *head;
    struct c64_record_write_node *tail;
    size_t queued_bytes;
    uint32_t video_frames_written; /* frames flushed to the current AVI segment */
    bool audio_broken;
    bool stopping;
    bool running;
    struct c64_source *context;
};

static void record_write_drop(struct c64_source *context)
{
    os_atomic_inc_long(&context->record_write_drops);
}

static void *c64_record_writer_thread(void *opaque)
{
    struct c64_record_writer *writer = opaque;
    struct c64_source *context = writer->context;

    for (;;) {
        pthread_mutex_lock(&writer->mutex);
        while (!writer->head && !writer->stopping) {
            pthread_cond_wait(&writer->ready, &writer->mutex);
        }
        if (!writer->head && writer->stopping) {
            pthread_mutex_unlock(&writer->mutex);
            break;
        }
        struct c64_record_write_node *node = writer->head;
        writer->head = node->next;
        if (!writer->head) {
            writer->tail = NULL;
        }
        writer->queued_bytes -= node->size;
        pthread_mutex_unlock(&writer->mutex);

        FILE *file = node->stream == C64_RECORD_WRITE_AUDIO ? context->audio_file : context->video_file;
        if (node->stream == C64_RECORD_WRITE_AUDIO && writer->audio_broken) {
            file = NULL;
        }
        size_t written = 0;
        for (uint32_t i = 0; file && i < node->copies; i++) {
            written = fwrite(node->data, 1, node->size, file);
            if (written != node->size) {
                break;
            }
            if (node->stream != C64_RECORD_WRITE_VIDEO) {
                continue;
            }
            /* C64STR-034 crash-recovery cadence, moved onto the writer thread:
             * refresh dwTotalFrames / RIFF size about once per second so a hard
             * crash leaves a recoverable AVI, WITHOUT putting the periodic
             * fseek+fwrite back on the packet-processing thread. The writer is
             * the sole owner of video_file, so the in-place patch is race-free;
             * the count reflects frames actually flushed to disk. avi_segment_fps
             * is stable while the writer runs (a roll stops the writer first). */
            writer->video_frames_written++;
            if (c64_avi_should_update_header((long)writer->video_frames_written, context->avi_segment_fps)) {
                (void)c64_avi_patch_header_inplace(file, writer->video_frames_written);
            }
        }
        if (written != node->size) {
            record_write_drop(context);
            C64_LOG_WARNING("" RECORD_LOG_PREFIX " Background recording write failed (%zu/%zu bytes)", written,
                            node->size);
            // A part of a sample pair would shift all later bytes, which play
            // as noise then. Without the way back, the sound of the file ends.
            if (node->stream == C64_RECORD_WRITE_AUDIO && file) {
                clearerr(file);
                const uint64_t end = 44 + context->recorded_audio_bytes; // behind the header of 44 bytes
                writer->audio_broken = end > LONG_MAX || fseek(file, (long)end, SEEK_SET) != 0;
            }
        } else if (node->stream == C64_RECORD_WRITE_AUDIO) {
            context->recorded_audio_bytes += written;
            const long frames = (long)(written / 4);
            long old_total;
            long new_total;
            do {
                old_total = os_atomic_load_long(&context->recorded_audio_samples);
                new_total = old_total + frames;
            } while (!os_atomic_compare_swap_long(&context->recorded_audio_samples, old_total, new_total));
        }
        free(node);
    }

    return NULL;
}

bool c64_record_writer_start(struct c64_source *context)
{
    if (!context || context->record_writer) {
        return context && context->record_writer;
    }

    struct c64_record_writer *writer = calloc(1, sizeof(*writer));
    if (!writer) {
        return false;
    }
    writer->context = context;
    if (pthread_mutex_init(&writer->mutex, NULL) != 0) {
        free(writer);
        return false;
    }
    if (pthread_cond_init(&writer->ready, NULL) != 0) {
        pthread_mutex_destroy(&writer->mutex);
        free(writer);
        return false;
    }
    if (pthread_create(&writer->thread, NULL, c64_record_writer_thread, writer) != 0) {
        pthread_cond_destroy(&writer->ready);
        pthread_mutex_destroy(&writer->mutex);
        free(writer);
        return false;
    }
    writer->running = true;
    context->record_writer = writer;
    return true;
}

void c64_record_writer_stop(struct c64_source *context)
{
    struct c64_record_writer *writer = context ? context->record_writer : NULL;
    if (!writer) {
        return;
    }

    pthread_mutex_lock(&writer->mutex);
    writer->stopping = true;
    pthread_cond_signal(&writer->ready);
    pthread_mutex_unlock(&writer->mutex);
    (void)pthread_join(writer->thread, NULL);

    pthread_cond_destroy(&writer->ready);
    pthread_mutex_destroy(&writer->mutex);
    free(writer);
    context->record_writer = NULL;
}

static bool record_writer_enqueue_copies(struct c64_source *context, enum c64_record_write_stream stream,
                                         const uint8_t *data, size_t size, uint32_t copies)
{
    struct c64_record_writer *writer = context ? context->record_writer : NULL;
    if (!writer || !data || size == 0) {
        return false;
    }

    struct c64_record_write_node *node = malloc(sizeof(*node) + size);
    if (!node) {
        record_write_drop(context);
        return false;
    }
    node->next = NULL;
    node->stream = stream;
    node->size = size;
    node->copies = copies;
    memcpy(node->data, data, size);

    pthread_mutex_lock(&writer->mutex);
    if (writer->stopping || size > C64_RECORD_WRITER_MAX_BYTES ||
        writer->queued_bytes > C64_RECORD_WRITER_MAX_BYTES - size) {
        pthread_mutex_unlock(&writer->mutex);
        free(node);
        record_write_drop(context);
        return false;
    }
    if (writer->tail) {
        writer->tail->next = node;
    } else {
        writer->head = node;
    }
    writer->tail = node;
    writer->queued_bytes += size;
    pthread_cond_signal(&writer->ready);
    pthread_mutex_unlock(&writer->mutex);
    return true;
}

bool c64_record_writer_enqueue(struct c64_source *context, enum c64_record_write_stream stream, const uint8_t *data,
                               size_t size)
{
    return record_writer_enqueue_copies(context, stream, data, size, 1);
}

bool c64_record_writer_enqueue_avi_frame(struct c64_source *context, const uint8_t *bgr, size_t frame_size,
                                         uint32_t copies)
{
    const size_t padded = frame_size + (frame_size & 1U);
    const size_t size = 8U + padded;
    uint8_t *chunk = malloc(size);
    if (!chunk) {
        record_write_drop(context);
        return false;
    }
    memcpy(chunk, "00db", 4);
    const uint32_t chunk_size = (uint32_t)frame_size;
    memcpy(chunk + 4, &chunk_size, sizeof(chunk_size));
    memcpy(chunk + 8, bgr, frame_size);
    if (frame_size & 1U) {
        chunk[8 + frame_size] = 0;
    }
    const bool queued = record_writer_enqueue_copies(context, C64_RECORD_WRITE_VIDEO, chunk, size, copies);
    free(chunk);
    return queued;
}
