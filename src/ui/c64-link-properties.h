/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#ifndef C64_LINK_PROPERTIES_H
#define C64_LINK_PROPERTIES_H

/*
 * The connection setting and the Wi-Fi options: their properties, their
 * defaults and their entries in properties.ini and exported settings.
 */

#include <obs-module.h>
#include <stdbool.h>
#include <stdio.h>

struct c64_source;

void c64_link_properties_add(obs_properties_t *props, struct c64_source *context);
void c64_link_properties_set_defaults(obs_data_t *settings);

/* Reads one entry of an INI file. Returns false when the key is not one of
 * these settings. A value that is not allowed is reported and left out. */
bool c64_link_properties_read_ini(obs_data_t *settings, const char *key, const char *value, bool as_default,
                                  bool as_setting);
void c64_link_properties_write_ini(obs_data_t *settings, FILE *file);

#endif /* C64_LINK_PROPERTIES_H */
