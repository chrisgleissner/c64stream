/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

/* The connection setting and the Wi-Fi options: properties, defaults, INI
 * files, and the shipped properties.ini and locale. */

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "c64-link-control.h"
#include "c64-link-properties.h"
#include "c64-stream-link.h"
#include "c64-types.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

bool c64_debug_logging = false;

#define RUN_TEST(name)                          \
    do {                                        \
        printf("Running test: %s ... ", #name); \
        name();                                 \
        printf("OK\n");                         \
    } while (0)

static const char *const wifi_options[] = {"wifi_channel_mode", "wifi_sample_rate", "wifi_frame_interval",
                                           "wifi_palette"};

// Returns the key itself, so that a text shows which key was asked for.
const char *obs_module_text(const char *key)
{
    return key;
}

static bool g_can_take_over;
static int g_take_overs;

const char *c64_link_status_text(struct c64_source *context, char *buffer, size_t buffer_size)
{
    (void)context;
    snprintf(buffer, buffer_size, "status text");
    return buffer;
}

bool c64_link_can_take_over(const struct c64_source *context)
{
    (void)context;
    return g_can_take_over;
}

void c64_link_take_over(struct c64_source *context)
{
    (void)context;
    g_take_overs++;
}

static bool read_setting(obs_data_t *data, const char *key, const char *value)
{
    return c64_link_properties_read_ini(data, key, value, false, true);
}

static void defaults_are_those_of_the_rest_api(void)
{
    obs_data_t *data = obs_data_create();
    c64_link_properties_set_defaults(data);
    assert(obs_data_get_int(data, "connection") == C64_CONNECTION_AUTOMATIC);
    assert(strcmp(obs_data_get_string(data, "wifi_channel_mode"), "auto") == 0);
    assert(obs_data_get_int(data, "wifi_sample_rate") == 48000);
    assert(obs_data_get_int(data, "wifi_frame_interval") == 1);
    assert(!obs_data_get_bool(data, "wifi_palette"));
    obs_data_release(data);
}

static void lists_offer_every_choice(void)
{
    obs_properties_t *props = obs_properties_create();
    c64_link_properties_add(props, NULL);
    obs_property_t *connection = obs_properties_get(props, "connection");
    assert(obs_property_list_item_count(connection) == 3);
    assert(obs_property_list_item_int(connection, 0) == C64_CONNECTION_AUTOMATIC);
    assert(strcmp(obs_property_list_item_name(connection, 0), "Connection.Automatic") == 0);
    assert(obs_property_list_item_int(connection, 1) == C64_CONNECTION_ETHERNET);
    assert(strcmp(obs_property_list_item_name(connection, 1), "Connection.Ethernet") == 0);
    assert(obs_property_list_item_int(connection, 2) == C64_CONNECTION_WIFI);
    assert(strcmp(obs_property_list_item_name(connection, 2), "Connection.Wifi") == 0);

    obs_property_t *mode = obs_properties_get(props, "wifi_channel_mode");
    assert(obs_property_list_item_count(mode) == 3);
    assert(strcmp(obs_property_list_item_string(mode, 0), "auto") == 0);
    assert(strcmp(obs_property_list_item_string(mode, 1), "stereo") == 0);
    assert(strcmp(obs_property_list_item_string(mode, 2), "mono") == 0);

    obs_property_t *rate = obs_properties_get(props, "wifi_sample_rate");
    assert(obs_property_list_item_int(rate, 0) == 48000 && obs_property_list_item_int(rate, 1) == 24000);
    obs_property_t *interval = obs_properties_get(props, "wifi_frame_interval");
    assert(obs_property_int_min(interval) == 1 && obs_property_int_max(interval) == 255);
    for (size_t i = 0; i < 4; i++) {
        assert(obs_property_long_description(obs_properties_get(props, wifi_options[i])));
    }
    // Without a source there is no status to show.
    assert(!obs_properties_get(props, "link_status"));
    obs_properties_destroy(props);
}

static void wifi_options_are_hidden_for_ethernet(void)
{
    obs_properties_t *props = obs_properties_create();
    c64_link_properties_add(props, NULL);
    obs_property_t *connection = obs_properties_get(props, "connection");
    obs_data_t *data = obs_data_create();
    for (int choice = 0; choice < 3; choice++) {
        obs_data_set_int(data, "connection", choice);
        assert(obs_property_modified(connection, data));
        for (size_t i = 0; i < 4; i++) {
            assert(obs_property_visible(obs_properties_get(props, wifi_options[i])) ==
                   (choice != C64_CONNECTION_ETHERNET));
        }
    }
    obs_data_release(data);
    obs_properties_destroy(props);
}

static enum obs_text_info_type status_type(struct c64_source *context)
{
    obs_properties_t *props = obs_properties_create();
    c64_link_properties_add(props, context);
    obs_property_t *status = obs_properties_get(props, "link_status");
    assert(strcmp(obs_property_description(status), "LinkStatus: status text") == 0);
    const enum obs_text_info_type type = obs_property_text_info_type(status);
    obs_properties_destroy(props);
    return type;
}

static void status_warns_about_problems_only(void)
{
    struct c64_source *context = calloc(1, sizeof(*context));
    assert(status_type(context) == OBS_TEXT_INFO_NORMAL);
    context->link_status = C64_LINK_STATUS_ETHERNET;
    assert(status_type(context) == OBS_TEXT_INFO_NORMAL);
    context->link_status = C64_LINK_STATUS_WIFI;
    assert(status_type(context) == OBS_TEXT_INFO_NORMAL);
    context->wifi_lossy = true;
    assert(status_type(context) == OBS_TEXT_INFO_WARNING);
    context->link_status = C64_LINK_STATUS_WIFI_UNSUPPORTED;
    assert(status_type(context) == OBS_TEXT_INFO_WARNING);
    free(context);
}

static void take_over_is_offered_on_a_conflict_only(void)
{
    struct c64_source *context = calloc(1, sizeof(*context));
    obs_properties_t *props = obs_properties_create();
    g_can_take_over = false;
    c64_link_properties_add(props, context);
    assert(!obs_property_visible(obs_properties_get(props, "wifi_take_over")));
    obs_properties_destroy(props);

    props = obs_properties_create();
    g_can_take_over = true;
    c64_link_properties_add(props, context);
    obs_property_t *button = obs_properties_get(props, "wifi_take_over");
    assert(obs_property_visible(button) && g_take_overs == 0);
    assert(obs_property_button_clicked(button, NULL));
    assert(!obs_property_enabled(button));
    obs_properties_destroy(props);
    free(context);
}

static void ini_values_are_read(void)
{
    obs_data_t *data = obs_data_create();
    assert(read_setting(data, "connection", "wifi") && obs_data_get_int(data, "connection") == C64_CONNECTION_WIFI);
    assert(read_setting(data, "connection", "ethernet"));
    assert(obs_data_get_int(data, "connection") == C64_CONNECTION_ETHERNET);
    assert(read_setting(data, "connection", "automatic"));
    assert(obs_data_get_int(data, "connection") == C64_CONNECTION_AUTOMATIC);
    assert(read_setting(data, "wifi_channel_mode", "mono"));
    assert(strcmp(obs_data_get_string(data, "wifi_channel_mode"), "mono") == 0);
    assert(read_setting(data, "wifi_sample_rate", "24000") && obs_data_get_int(data, "wifi_sample_rate") == 24000);
    assert(read_setting(data, "wifi_frame_interval", "255") && obs_data_get_int(data, "wifi_frame_interval") == 255);
    assert(read_setting(data, "wifi_palette", "true") && obs_data_get_bool(data, "wifi_palette"));
    assert(read_setting(data, "wifi_palette", "0") && !obs_data_get_bool(data, "wifi_palette"));
    assert(!read_setting(data, "c64_host", "c64u"));
    obs_data_release(data);
}

static void ini_values_that_are_not_allowed_change_nothing(void)
{
    static const char *const bad[][2] = {
        {"connection", "3"},
        {"connection", ""},
        {"wifi_channel_mode", "surround"},
        {"wifi_channel_mode", ""},
        {"wifi_sample_rate", "44100"},
        {"wifi_sample_rate", "48000x"},
        {"wifi_frame_interval", "0"},
        {"wifi_frame_interval", "256"},
        {"wifi_frame_interval", "-1"},
        {"wifi_frame_interval", ""},
        {"wifi_palette", "maybe"},
    };
    obs_data_t *data = obs_data_create();
    c64_link_properties_set_defaults(data);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        // The key is known, so nothing else may try to read it.
        assert(c64_link_properties_read_ini(data, bad[i][0], bad[i][1], true, true));
        assert(!obs_data_has_user_value(data, bad[i][0]));
    }
    assert(strcmp(obs_data_get_string(data, "wifi_channel_mode"), "auto") == 0);
    assert(obs_data_get_int(data, "wifi_frame_interval") == 1);
    obs_data_release(data);
}

static void ini_defaults_leave_the_choice_of_the_user(void)
{
    obs_data_t *data = obs_data_create();
    obs_data_set_int(data, "connection", C64_CONNECTION_WIFI);
    assert(c64_link_properties_read_ini(data, "connection", "ethernet", true, false));
    assert(c64_link_properties_read_ini(data, "wifi_channel_mode", "stereo", true, false));
    assert(c64_link_properties_read_ini(data, "wifi_palette", "1", true, false));
    assert(obs_data_get_int(data, "connection") == C64_CONNECTION_WIFI);
    assert(obs_data_get_default_int(data, "connection") == C64_CONNECTION_ETHERNET);
    assert(strcmp(obs_data_get_string(data, "wifi_channel_mode"), "stereo") == 0);
    assert(obs_data_get_bool(data, "wifi_palette") && !obs_data_has_user_value(data, "wifi_palette"));
    obs_data_release(data);
}

// Reads the entries of an INI file and returns how many were these settings.
static int read_file(FILE *file, obs_data_t *data, bool as_default)
{
    char line[512];
    int count = 0;
    rewind(file);
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *value = strchr(line, '=');
        if (!value || line[0] == '#') {
            continue;
        }
        *value++ = '\0';
        count += c64_link_properties_read_ini(data, line, value, as_default, !as_default);
    }
    return count;
}

static void export_can_be_imported(void)
{
    obs_data_t *data = obs_data_create();
    obs_data_set_int(data, "connection", C64_CONNECTION_WIFI);
    obs_data_set_string(data, "wifi_channel_mode", "stereo");
    obs_data_set_int(data, "wifi_sample_rate", 24000);
    obs_data_set_int(data, "wifi_frame_interval", 3);
    obs_data_set_bool(data, "wifi_palette", true);
    FILE *file = fopen("link_properties_test.ini", "w+");
    assert(file);
    c64_link_properties_write_ini(data, file);
    obs_data_t *copy = obs_data_create();
    assert(read_file(file, copy, false) == 5);
    fclose(file);
    remove("link_properties_test.ini");
    assert(strcmp(obs_data_get_json(data), obs_data_get_json(copy)) == 0);
    obs_data_release(copy);
    obs_data_release(data);
}

static void shipped_properties_ini_has_the_defaults(void)
{
    FILE *file = fopen(C64_PROPERTIES_INI, "r");
    assert(file);
    obs_data_t *data = obs_data_create();
    assert(read_file(file, data, true) == 5);
    fclose(file);
    obs_data_t *defaults = obs_data_create();
    c64_link_properties_set_defaults(defaults);
    assert(strcmp(obs_data_get_json_with_defaults(data), obs_data_get_json_with_defaults(defaults)) == 0);
    obs_data_release(defaults);
    obs_data_release(data);
}

int main(void)
{
    RUN_TEST(defaults_are_those_of_the_rest_api);
    RUN_TEST(lists_offer_every_choice);
    RUN_TEST(wifi_options_are_hidden_for_ethernet);
    RUN_TEST(status_warns_about_problems_only);
    RUN_TEST(take_over_is_offered_on_a_conflict_only);
    RUN_TEST(ini_values_are_read);
    RUN_TEST(ini_values_that_are_not_allowed_change_nothing);
    RUN_TEST(ini_defaults_leave_the_choice_of_the_user);
    RUN_TEST(export_can_be_imported);
    RUN_TEST(shipped_properties_ini_has_the_defaults);
    printf("All link properties tests passed\n");
    return 0;
}
