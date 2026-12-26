/* In-process fake of a device with streams over Ethernet and Wi-Fi: the REST
 * calls that start, stop and list them. It answers like the firmware and keeps
 * a log of the requests. Loopback only, built on the sockets of
 * fake_ultimate.h. */
#pragma once

#include "fake_ultimate.h"

enum { FAKE_ETHERNET = 0, FAKE_WIFI = 1 };
enum { FAKE_NO_ANSWER = -1 };
enum { FAKE_VIDEO = 0, FAKE_AUDIO = 1, FAKE_DEBUG = 2 };

#define FAKE_WIRED_IP "192.0.2.20"
#define FAKE_WIFI_IP "192.0.2.21"

typedef struct {
    // Behaviour, under lock while running
    bool has_wifi_api; // false: firmware without Wi-Fi streams (404)
    int wired_status;  // answer to a wired start, 200 to run it
    int wifi_status;   // answer to a Wi-Fi start, 200 to run it
    int audio_status;  // answer to a Wi-Fi start of the sound, 0 to use wifi_status
    int list_status;   // answer to the list, 0 for the normal one, FAKE_NO_ANSWER for a timeout
    int stop_status;   // answer to a stop, 0 for the normal one
    bool stops_first;  // a Wi-Fi start that is refused has ended the running stream
    bool answers_lost; // every request is carried out, but its answer does not arrive
    bool lost;         // the same for the request in progress
    // Observations, under lock
    char receiver[2][3][64]; // by link and kind, empty while stopped
    char wired_ip[64];       // source of the wired streams
    char encoding[16];       // of all streams, empty for the real ones
    char log[4096];          // one request a line
    int requests;
    // Called with the lock held when a wired picture starts.
    void (*on_wired_video)(void *opaque);
    // Called with the lock held at every request.
    void (*on_request)(void *opaque);
    void *opaque;
    // Plumbing
    socket_t http;
    uint16_t port;
    volatile bool stop;
    pthread_t thread;
    pthread_mutex_t lock;
} fake_wifi_device_t;

static void fake_wifi_list(const fake_wifi_device_t *device, char *body, size_t size)
{
    size_t used = (size_t)snprintf(body, size, "{\n  \"streams\" : [");
    const char *separator = "";
    for (int kind = 0; kind < 3; kind++) {
        for (int link = 0; link < 2; link++) {
            if (device->receiver[link][kind][0]) {
                used += (size_t)snprintf(
                    body + used, size - used,
                    "%s\n    { \"stream\" : \"%s\", \"interface\" : \"%s\", \"source_ip\" : \"%s\","
                    " \"ip\" : \"%s\", \"stops_in_ms\" : 0, \"encoding\" : \"%s\" }",
                    separator,
                    kind == FAKE_AUDIO   ? "audio"
                    : kind == FAKE_DEBUG ? "debug"
                                         : "video",
                    link ? "wifi" : "ethernet", link ? FAKE_WIFI_IP : device->wired_ip, device->receiver[link][kind],
                    device->encoding[0]  ? device->encoding
                    : kind == FAKE_AUDIO ? (link ? "rice" : "pcm")
                    : kind == FAKE_DEBUG ? "debug"
                                         : (link ? "context" : "raw"));
                separator = ",";
            }
        }
    }
    snprintf(body + used, size - used, "\n  ],\n  \"errors\" : []\n}");
}

static int fake_wifi_handle(fake_wifi_device_t *device, const char *method, char *path, char *body, size_t body_size)
{
    snprintf(body, body_size, "{ \"errors\" : [] }");
    if (!strcmp(method, "GET") && !strcmp(path, "/v1/streams")) {
        if (!device->has_wifi_api) {
            return 404;
        }
        if (device->list_status) {
            return device->list_status;
        }
        fake_wifi_list(device, body, body_size);
        return 200;
    }
    const int kind = strstr(path, "/audio:") ? FAKE_AUDIO : FAKE_VIDEO;
    const int link = strstr(path, "_wifi") ? FAKE_WIFI : FAKE_ETHERNET;
    if (strcmp(method, "PUT") != 0 || (link == FAKE_WIFI && !device->has_wifi_api)) {
        return 404;
    }
    if (strstr(path, ":stop")) {
        if (device->stop_status) {
            return device->stop_status;
        }
        device->receiver[link][kind][0] = '\0';
        return 200;
    }
    const char *destination = strstr(path, "ip=");
    if (!strstr(path, ":start") || !destination) {
        return 400;
    }
    const int status = link == FAKE_ETHERNET                             ? device->wired_status
                       : kind == FAKE_AUDIO && device->audio_status != 0 ? device->audio_status
                                                                         : device->wifi_status;
    if (status != 200 && link == FAKE_WIFI && device->stops_first) {
        device->receiver[link][kind][0] = '\0';
    }
    if (status == 200) {
        char decoded[128];
        fake_url_decode(destination + 3, decoded, sizeof(decoded));
        decoded[strcspn(decoded, "&")] = '\0';
        snprintf(device->receiver[link][kind], sizeof(device->receiver[link][kind]), "%.63s", decoded);
        if (link == FAKE_ETHERNET && kind == FAKE_VIDEO) {
            device->receiver[FAKE_ETHERNET][FAKE_DEBUG][0] = '\0';
        }
        if (link == FAKE_ETHERNET && kind == FAKE_VIDEO && device->on_wired_video) {
            device->on_wired_video(device->opaque);
        }
    }
    return status;
}

static void *fake_wifi_main(void *opaque)
{
    fake_wifi_device_t *device = opaque;
    while (!os_atomic_load_bool(&device->stop)) {
        socket_t client = fake_accept(device->http, 20);
        if (client == INVALID_SOCKET_VALUE) {
            continue;
        }
        char request[2048];
        char method[8] = {0};
        char path[300] = {0};
        char body[2048];
        fake_recv_until(client, request, sizeof(request), "\r\n\r\n");
        if (sscanf(request, "%7s %299s", method, path) == 2) {
            pthread_mutex_lock(&device->lock);
            device->requests++;
            const size_t used = strlen(device->log);
            snprintf(device->log + used, sizeof(device->log) - used, "%s %s\n", method, path);
            const int status = fake_wifi_handle(device, method, path, body, sizeof(body));
            device->lost = device->answers_lost;
            if (device->on_request) {
                device->on_request(device->opaque);
            }
            const bool lost = device->lost;
            pthread_mutex_unlock(&device->lock);
            if (status == FAKE_NO_ANSWER) {
                fake_recv_until(client, request, sizeof(request), "\r\n\r\n"); // until the client gives up
                close(client);
                continue;
            }
            char header[200];
            snprintf(header, sizeof(header),
                     "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     status, strlen(body));
            if (!lost) {
                fake_send(client, header, strlen(header));
                fake_send(client, body, strlen(body));
            }
        }
        close(client);
    }
    return NULL;
}

static bool fake_wifi_start(fake_wifi_device_t *device)
{
    memset(device, 0, sizeof(*device));
    device->has_wifi_api = true;
    snprintf(device->wired_ip, sizeof(device->wired_ip), "%s", FAKE_WIRED_IP);
    device->wired_status = 200;
    device->wifi_status = 200;
    device->http = fake_listen(&device->port);
    pthread_mutex_init(&device->lock, NULL);
    return device->http != INVALID_SOCKET_VALUE && pthread_create(&device->thread, NULL, fake_wifi_main, device) == 0;
}

static void fake_wifi_stop(fake_wifi_device_t *device)
{
    os_atomic_set_bool(&device->stop, true);
    pthread_join(device->thread, NULL);
    close(device->http);
    pthread_mutex_destroy(&device->lock);
}

static void fake_wifi_receiver(fake_wifi_device_t *device, int link, int kind, char *out, size_t size)
{
    pthread_mutex_lock(&device->lock);
    snprintf(out, size, "%s", device->receiver[link][kind]);
    pthread_mutex_unlock(&device->lock);
}

static void fake_wifi_set_receiver(fake_wifi_device_t *device, int link, int kind, const char *receiver)
{
    pthread_mutex_lock(&device->lock);
    snprintf(device->receiver[link][kind], sizeof(device->receiver[link][kind]), "%s", receiver);
    pthread_mutex_unlock(&device->lock);
}

// Number of requests in the log that contain the text.
static int fake_wifi_logged(fake_wifi_device_t *device, const char *text)
{
    int count = 0;
    pthread_mutex_lock(&device->lock);
    for (const char *p = strstr(device->log, text); p; p = strstr(p + 1, text)) {
        count++;
    }
    pthread_mutex_unlock(&device->lock);
    return count;
}

static int fake_wifi_requests(fake_wifi_device_t *device)
{
    pthread_mutex_lock(&device->lock);
    const int requests = device->requests;
    pthread_mutex_unlock(&device->lock);
    return requests;
}

static void fake_wifi_clear_log(fake_wifi_device_t *device)
{
    pthread_mutex_lock(&device->lock);
    device->log[0] = '\0';
    device->requests = 0;
    pthread_mutex_unlock(&device->lock);
}
