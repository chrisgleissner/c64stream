#include "c64-device-switch.h"

#include <stdio.h>
#include <string.h>

bool c64_stop_queue_add(c64_stop_queue_t *queue, const char *host, uint32_t control_port, const char *password,
                        uint64_t rest_demoted_until_ns, const char *identity, char *dropped_host,
                        size_t dropped_host_size)
{
    if (dropped_host && dropped_host_size) {
        dropped_host[0] = '\0';
    }
    if (!queue || !host || !host[0] || !strcmp(host, "0.0.0.0")) {
        return false;
    }
    size_t slot = queue->count;
    for (size_t i = 0; i < queue->count; i++) {
        if (!strcmp(queue->entries[i].host, host) && queue->entries[i].control_port == control_port) {
            slot = i;
            break;
        }
    }
    if (slot == C64_STOP_QUEUE_MAX) {
        if (dropped_host && dropped_host_size) {
            snprintf(dropped_host, dropped_host_size, "%s", queue->entries[0].host);
        }
        c64_stop_queue_remove_at(queue, 0);
        slot = queue->count;
    }
    c64_stop_entry_t *entry = &queue->entries[slot];
    snprintf(entry->host, sizeof(entry->host), "%s", host);
    entry->control_port = control_port;
    snprintf(entry->password, sizeof(entry->password), "%s", password ? password : "");
    entry->rest_demoted_until_ns = rest_demoted_until_ns;
    entry->attempts = 0;
    snprintf(entry->identity, sizeof(entry->identity), "%s", identity ? identity : "");
    entry->wifi_host[0] = '\0';
    entry->wifi_only = false;
    entry->wired_video_dest[0] = entry->wired_audio_dest[0] = '\0';
    entry->has_stream_list = entry->no_stream_list = false;
    if (slot == queue->count) {
        queue->count++;
    }
    return true;
}

void c64_stop_queue_set_wifi(c64_stop_queue_t *queue, const char *host, uint32_t control_port, const char *wifi_host,
                             const char *video_dest, const char *audio_dest, bool wifi_only)
{
    for (size_t i = 0; queue && host && i < queue->count; i++) {
        c64_stop_entry_t *entry = &queue->entries[i];
        if (!strcmp(entry->host, host) && entry->control_port == control_port) {
            snprintf(entry->wifi_host, sizeof(entry->wifi_host), "%s", wifi_host);
            snprintf(entry->wifi_video_dest, sizeof(entry->wifi_video_dest), "%s", video_dest);
            snprintf(entry->wifi_audio_dest, sizeof(entry->wifi_audio_dest), "%s", audio_dest);
            entry->wifi_only = wifi_only;
        }
    }
}

void c64_stop_queue_set_wired(c64_stop_queue_t *queue, const char *host, uint32_t control_port, const char *video_dest,
                              const char *audio_dest, bool has_stream_list, bool no_stream_list)
{
    for (size_t i = 0; queue && host && i < queue->count; i++) {
        c64_stop_entry_t *entry = &queue->entries[i];
        if (!strcmp(entry->host, host) && entry->control_port == control_port) {
            snprintf(entry->wired_video_dest, sizeof(entry->wired_video_dest), "%s", video_dest);
            snprintf(entry->wired_audio_dest, sizeof(entry->wired_audio_dest), "%s", audio_dest);
            entry->has_stream_list = has_stream_list;
            entry->no_stream_list = no_stream_list;
        }
    }
}

bool c64_stop_entry_is_device(const c64_stop_entry_t *entry, const char *host, const char *used, const char *identity,
                              uint32_t control_port)
{
    return entry->control_port == control_port &&
           (!strcmp(entry->host, host) || (used[0] && !strcmp(entry->wifi_host, used)) ||
            (identity[0] && !strcmp(entry->identity, identity)));
}

void c64_stop_queue_remove_at(c64_stop_queue_t *queue, size_t index)
{
    if (!queue || index >= queue->count) {
        return;
    }
    memmove(&queue->entries[index], &queue->entries[index + 1], (queue->count - index - 1) * sizeof(queue->entries[0]));
    queue->count--;
    memset(&queue->entries[queue->count], 0, sizeof(queue->entries[0]));
}

bool c64_stop_queue_record_failure(c64_stop_queue_t *queue, size_t index, uint32_t max_attempts)
{
    if (!queue || index >= queue->count) {
        return false;
    }
    return ++queue->entries[index].attempts >= max_attempts;
}
