/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/

#include "c64-link-properties.h"

#include "c64-link-control.h"
#include "c64-logging.h"
#include "c64-stream-link.h"
#include "c64-types.h"

#include <stdlib.h>
#include <string.h>

#define C64_WIFI_FRAME_INTERVAL_MAX 255

// Names of the connections in INI files, by c64_connection_t.
static const char *const connection_names[] = {"automatic", "ethernet", "wifi"};
static const char *const channel_modes[] = {"auto", "stereo", "mono"};

static bool connection_changed(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
    UNUSED_PARAMETER(property);
    static const char *const wifi_options[] = {"wifi_channel_mode", "wifi_sample_rate", "wifi_frame_interval",
                                               "wifi_palette"};
    const bool wifi = obs_data_get_int(settings, "connection") != C64_CONNECTION_ETHERNET;
    for (size_t i = 0; i < sizeof(wifi_options) / sizeof(wifi_options[0]); i++) {
        obs_property_set_visible(obs_properties_get(props, wifi_options[i]), wifi);
    }
    return true;
}

static bool take_over_clicked(obs_properties_t *props, obs_property_t *property, void *data)
{
    UNUSED_PARAMETER(props);
    c64_link_take_over(data);
    obs_property_set_enabled(property, false);
    return true;
}

static void add_status(obs_properties_t *props, struct c64_source *context)
{
    char status[512];
    char label[768];
    snprintf(label, sizeof(label), "%s: %s", obs_module_text("LinkStatus"),
             c64_link_status_text(context, status, sizeof(status)));
    obs_property_t *prop = obs_properties_add_text(props, "link_status", label, OBS_TEXT_INFO);
    const long link_status = os_atomic_load_long(&context->link_status);
    const bool good = link_status == C64_LINK_STATUS_IDLE ||
                      ((link_status == C64_LINK_STATUS_ETHERNET ||
                        (link_status == C64_LINK_STATUS_WIFI && !os_atomic_load_bool(&context->wifi_lossy))) &&
                       !os_atomic_load_bool(&context->sound_sender_unknown) &&
                       !os_atomic_load_bool(&context->sound_format_unknown));
    obs_property_text_set_info_type(prop, good ? OBS_TEXT_INFO_NORMAL : OBS_TEXT_INFO_WARNING);

    prop = obs_properties_add_button2(props, "wifi_take_over", obs_module_text("WifiTakeOver"), take_over_clicked,
                                      context);
    obs_property_set_long_description(prop, obs_module_text("WifiTakeOver.Description"));
    obs_property_set_visible(prop, c64_link_can_take_over(context));
}

void c64_link_properties_add(obs_properties_t *props, struct c64_source *context)
{
    obs_property_t *connection = obs_properties_add_list(props, "connection", obs_module_text("Connection"),
                                                         OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_set_long_description(connection, obs_module_text("Connection.Description"));
    obs_property_list_add_int(connection, obs_module_text("Connection.Automatic"), C64_CONNECTION_AUTOMATIC);
    obs_property_list_add_int(connection, obs_module_text("Connection.Ethernet"), C64_CONNECTION_ETHERNET);
    obs_property_list_add_int(connection, obs_module_text("Connection.Wifi"), C64_CONNECTION_WIFI);
    obs_property_set_modified_callback(connection, connection_changed);

    if (context) {
        add_status(props, context);
    }

    obs_property_t *prop = obs_properties_add_list(props, "wifi_channel_mode", obs_module_text("WifiChannelMode"),
                                                   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    obs_property_set_long_description(prop, obs_module_text("WifiChannelMode.Description"));
    obs_property_list_add_string(prop, obs_module_text("WifiChannelMode.Auto"), "auto");
    obs_property_list_add_string(prop, obs_module_text("WifiChannelMode.Stereo"), "stereo");
    obs_property_list_add_string(prop, obs_module_text("WifiChannelMode.Mono"), "mono");

    prop = obs_properties_add_list(props, "wifi_sample_rate", obs_module_text("WifiSampleRate"), OBS_COMBO_TYPE_LIST,
                                   OBS_COMBO_FORMAT_INT);
    obs_property_set_long_description(prop, obs_module_text("WifiSampleRate.Description"));
    obs_property_list_add_int(prop, obs_module_text("WifiSampleRate.48000"), 48000);
    obs_property_list_add_int(prop, obs_module_text("WifiSampleRate.24000"), 24000);

    prop = obs_properties_add_int(props, "wifi_frame_interval", obs_module_text("WifiFrameInterval"), 1,
                                  C64_WIFI_FRAME_INTERVAL_MAX, 1);
    obs_property_set_long_description(prop, obs_module_text("WifiFrameInterval.Description"));

    prop = obs_properties_add_bool(props, "wifi_palette", obs_module_text("WifiPalette"));
    obs_property_set_long_description(prop, obs_module_text("WifiPalette.Description"));
}

void c64_link_properties_set_defaults(obs_data_t *settings)
{
    obs_data_set_default_int(settings, "connection", C64_CONNECTION_AUTOMATIC);
    obs_data_set_default_string(settings, "wifi_channel_mode", "auto");
    obs_data_set_default_int(settings, "wifi_sample_rate", 48000);
    obs_data_set_default_int(settings, "wifi_frame_interval", 1);
    obs_data_set_default_bool(settings, "wifi_palette", false);
}

// The position of value in names, or -1.
static int find_name(const char *const *names, size_t count, const char *value)
{
    for (size_t i = 0; i < count; i++) {
        if (strcmp(names[i], value) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void set_int(obs_data_t *settings, const char *key, long value, bool as_default, bool as_setting)
{
    if (as_default) {
        obs_data_set_default_int(settings, key, value);
    }
    if (as_setting) {
        obs_data_set_int(settings, key, value);
    }
}

bool c64_link_properties_read_ini(obs_data_t *settings, const char *key, const char *value, bool as_default,
                                  bool as_setting)
{
    bool valid = false;
    char *end = NULL;
    const long number = strtol(value, &end, 10);
    const bool is_number = end != value && *end == '\0';

    if (strcmp(key, "connection") == 0) {
        const int connection = find_name(connection_names, 3, value);
        valid = connection >= 0;
        if (valid) {
            set_int(settings, key, connection, as_default, as_setting);
        }
    } else if (strcmp(key, "wifi_channel_mode") == 0) {
        valid = find_name(channel_modes, 3, value) >= 0;
        if (valid && as_default) {
            obs_data_set_default_string(settings, key, value);
        }
        if (valid && as_setting) {
            obs_data_set_string(settings, key, value);
        }
    } else if (strcmp(key, "wifi_sample_rate") == 0) {
        valid = is_number && (number == 48000 || number == 24000);
        if (valid) {
            set_int(settings, key, number, as_default, as_setting);
        }
    } else if (strcmp(key, "wifi_frame_interval") == 0) {
        valid = is_number && number >= 1 && number <= C64_WIFI_FRAME_INTERVAL_MAX;
        if (valid) {
            set_int(settings, key, number, as_default, as_setting);
        }
    } else if (strcmp(key, "wifi_palette") == 0) {
        const bool on = strcmp(value, "true") == 0 || strcmp(value, "1") == 0;
        valid = on || strcmp(value, "false") == 0 || strcmp(value, "0") == 0;
        if (valid && as_default) {
            obs_data_set_default_bool(settings, key, on);
        }
        if (valid && as_setting) {
            obs_data_set_bool(settings, key, on);
        }
    } else {
        return false;
    }

    if (!valid) {
        C64_LOG_WARNING("Config: %s = %s is not allowed", key, value);
    }
    return true;
}

void c64_link_properties_write_ini(obs_data_t *settings, FILE *file)
{
    const c64_connection_t connection = c64_connection_from_int((long)obs_data_get_int(settings, "connection"));
    fprintf(file, "connection=%s\n", connection_names[connection]);
    fprintf(file, "wifi_channel_mode=%s\n", obs_data_get_string(settings, "wifi_channel_mode"));
    fprintf(file, "wifi_sample_rate=%d\n", (int)obs_data_get_int(settings, "wifi_sample_rate"));
    fprintf(file, "wifi_frame_interval=%d\n", (int)obs_data_get_int(settings, "wifi_frame_interval"));
    fprintf(file, "wifi_palette=%s\n", obs_data_get_bool(settings, "wifi_palette") ? "true" : "false");
}
