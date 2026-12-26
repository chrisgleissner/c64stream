/* Edge cases of the device-switch stop queue (c64-device-switch.c): which
 * devices switched away from are still stopped, and which must not be. */

#include "c64-device-switch.h"

#include <stdio.h>
#include <string.h>

#define CHECK(expr)                                                                                                       \
    do {                                                                                                                  \
        if (!(expr)) {                                                                                                    \
            fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__);                                \
            return 1;                                                                                                     \
        }                                                                                                                 \
    } while (0)

static int test_back_to_a_queued_device(void)
{
    c64_stop_queue_t queue = {0};
    // Two devices can share an address behind port forwarding.
    CHECK(c64_stop_queue_add(&queue, "192.0.2.20", 6400, "", 0, "abcdef", NULL, 0));
    CHECK(c64_stop_queue_add(&queue, "192.0.2.20", 6401, "", 0, NULL, NULL, 0));
    CHECK(queue.count == 2);
    c64_stop_queue_set_wifi(&queue, "192.0.2.20", 6400, "192.0.2.21", "", "", false);
    const c64_stop_entry_t *entry = &queue.entries[0];
    CHECK(c64_stop_entry_is_device(entry, "192.0.2.20", "192.0.2.20", "", 6400));
    CHECK(!c64_stop_entry_is_device(entry, "192.0.2.20", "192.0.2.20", "abcdef", 6401));
    // The address of its Wi-Fi stream, and any address with its identity.
    CHECK(c64_stop_entry_is_device(entry, "192.0.2.21", "192.0.2.21", "", 6400));
    CHECK(c64_stop_entry_is_device(entry, "192.0.2.22", "192.0.2.22", "abcdef", 6400));
    CHECK(!c64_stop_entry_is_device(entry, "192.0.2.22", "192.0.2.22", "fedcba", 6400));
    // What is not known matches nothing.
    CHECK(!c64_stop_entry_is_device(&queue.entries[1], "192.0.2.22", "", "", 6401));
    return 0;
}

static int test_repeated_switch_refreshes_entry(void)
{
    c64_stop_queue_t queue = {0};
    CHECK(c64_stop_queue_add(&queue, "c64u", 64, "old", 0, NULL, NULL, 0));
    CHECK(!c64_stop_queue_record_failure(&queue, 0, 5));
    CHECK(queue.entries[0].attempts == 1);
    // Switching away from the same device again: one entry, fresh attempts,
    // the latest credentials.
    CHECK(c64_stop_queue_add(&queue, "c64u", 64, "new", 0, NULL, NULL, 0));
    CHECK(queue.count == 1);
    CHECK(queue.entries[0].attempts == 0);
    CHECK(strcmp(queue.entries[0].password, "new") == 0);
    return 0;
}

static int test_nothing_to_stop(void)
{
    c64_stop_queue_t queue = {0};
    CHECK(!c64_stop_queue_add(&queue, "", 64, "", 0, NULL, NULL, 0));
    CHECK(!c64_stop_queue_add(&queue, "0.0.0.0", 64, "", 0, NULL, NULL, 0)); // receive-only source
    CHECK(!c64_stop_queue_add(&queue, NULL, 64, "", 0, NULL, NULL, 0));
    CHECK(queue.count == 0);
    return 0;
}

static int test_overflow_drops_oldest(void)
{
    c64_stop_queue_t queue = {0};
    char dropped[64];
    char host[32];
    for (int i = 0; i < C64_STOP_QUEUE_MAX; i++) {
        snprintf(host, sizeof(host), "10.0.0.%d", i + 1);
        CHECK(c64_stop_queue_add(&queue, host, 64, "", 0, NULL, dropped, sizeof(dropped)));
        CHECK(dropped[0] == '\0');
    }
    CHECK(c64_stop_queue_add(&queue, "10.0.0.99", 64, "", 0, NULL, dropped, sizeof(dropped)));
    CHECK(strcmp(dropped, "10.0.0.1") == 0);
    CHECK(queue.count == C64_STOP_QUEUE_MAX);
    CHECK(strcmp(queue.entries[C64_STOP_QUEUE_MAX - 1].host, "10.0.0.99") == 0);
    return 0;
}

static int test_give_up_after_attempts(void)
{
    c64_stop_queue_t queue = {0};
    CHECK(c64_stop_queue_add(&queue, "offline", 64, "", 0, NULL, NULL, 0));
    for (int i = 1; i < 5; i++) {
        CHECK(!c64_stop_queue_record_failure(&queue, 0, 5));
    }
    CHECK(c64_stop_queue_record_failure(&queue, 0, 5));
    c64_stop_queue_remove_at(&queue, 0);
    CHECK(queue.count == 0);
    c64_stop_queue_remove_at(&queue, 0); // out of range is harmless
    CHECK(!c64_stop_queue_record_failure(&queue, 0, 5));
    return 0;
}

static int test_wifi_stream_of_the_previous_device(void)
{
    c64_stop_queue_t queue = {0};
    CHECK(c64_stop_queue_add(&queue, "c64u", 64, "", 0, "abcdef", NULL, 0));
    CHECK(c64_stop_queue_add(&queue, "u64", 64, "", 0, NULL, NULL, 0));
    CHECK(queue.entries[0].wifi_host[0] == '\0');
    c64_stop_queue_set_wifi(&queue, "c64u", 64, "192.0.2.9", "192.0.2.1:11000", "192.0.2.1:11001", true);
    CHECK(strcmp(queue.entries[0].wifi_host, "192.0.2.9") == 0);
    CHECK(strcmp(queue.entries[0].identity, "abcdef") == 0 && queue.entries[1].identity[0] == '\0');
    CHECK(strcmp(queue.entries[0].wifi_video_dest, "192.0.2.1:11000") == 0);
    CHECK(strcmp(queue.entries[0].wifi_audio_dest, "192.0.2.1:11001") == 0);
    CHECK(queue.entries[0].wifi_only);
    CHECK(queue.entries[1].wifi_host[0] == '\0');
    // A later switch away from the same device over Ethernet has no Wi-Fi
    // stream to stop.
    CHECK(c64_stop_queue_add(&queue, "c64u", 64, "", 0, NULL, NULL, 0));
    CHECK(queue.entries[0].wifi_host[0] == '\0');
    CHECK(!queue.entries[0].wifi_only);
    // Unknown devices and ports are left alone.
    c64_stop_queue_set_wifi(&queue, "c64u", 65, "192.0.2.9", "", "", true);
    c64_stop_queue_set_wifi(&queue, "other", 64, "192.0.2.9", "", "", true);
    c64_stop_queue_set_wifi(NULL, "c64u", 64, "192.0.2.9", "", "", true);
    CHECK(queue.entries[0].wifi_host[0] == '\0' && queue.entries[1].wifi_host[0] == '\0');
    return 0;
}

int main(void)
{
    if (test_back_to_a_queued_device() || test_repeated_switch_refreshes_entry() || test_nothing_to_stop() ||
        test_overflow_drops_oldest() || test_give_up_after_attempts() || test_wifi_stream_of_the_previous_device()) {
        return 1;
    }
    puts("device switch queue tests passed");
    return 0;
}
