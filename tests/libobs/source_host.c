/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
/* Loads the built plugin into libobs without a frontend and runs one source.
 * Commands on stdin, one per line:
 *   set KEY string|int|bool VALUE   prepare a setting
 *   create                          create the source with the prepared settings
 *   update                          apply the prepared settings to it
 *   click KEY                       press a button in Properties
 *   settings                        print all settings as one line of JSON
 *   peak                            print the loudest sample since the last time
 *   mix FILE                        write what the mixer puts out, as float samples of one side
 *   close                           remove the source and wait until it is gone
 * Every command is answered with one line that starts with "= ". */
#include <obs.h>
#include <util/platform.h>
#include <util/threading.h>

#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool mutex_check_start(void); // mutex_check.c

struct ui_task {
    obs_task_t run;
    void *param;
    struct ui_task *next;
};

static struct ui_task *g_tasks;
static struct ui_task **g_tasks_end = &g_tasks;
static pthread_mutex_t g_tasks_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_ui_thread;
static volatile long g_peak;

// The main thread is the UI thread. The plugin never waits for a task.
static void queue_ui_task(obs_task_t run, void *param, bool wait)
{
    if (wait && pthread_equal(pthread_self(), g_ui_thread)) {
        run(param);
        return;
    }
    struct ui_task *task = calloc(1, sizeof(*task));
    task->run = run;
    task->param = param;
    pthread_mutex_lock(&g_tasks_mutex);
    *g_tasks_end = task;
    g_tasks_end = &task->next;
    pthread_mutex_unlock(&g_tasks_mutex);
}

static void run_ui_tasks(void)
{
    for (;;) {
        pthread_mutex_lock(&g_tasks_mutex);
        struct ui_task *task = g_tasks;
        if (task) {
            g_tasks = task->next;
            if (!g_tasks) {
                g_tasks_end = &g_tasks;
            }
        }
        pthread_mutex_unlock(&g_tasks_mutex);
        if (!task) {
            return;
        }
        task->run(task->param);
        free(task);
    }
}

static bool start_obs(const char *plugin, const char *data, const char *config)
{
    struct obs_video_info video = {
        .graphics_module = "libobs-opengl",
        .fps_num = 50,
        .fps_den = 1,
        .base_width = 640,
        .base_height = 480,
        .output_width = 640,
        .output_height = 480,
        .output_format = VIDEO_FORMAT_NV12,
        .gpu_conversion = true,
    };
    struct obs_audio_info audio = {48000, SPEAKERS_STEREO};
    obs_module_t *module = NULL;
    if (!obs_startup("en-US", config, NULL)) {
        return false;
    }
    obs_set_ui_task_handler(queue_ui_task);
    return obs_reset_video(&video) == OBS_VIDEO_SUCCESS && obs_reset_audio(&audio) &&
           obs_open_module(&module, plugin, data) == MODULE_SUCCESS && mutex_check_start() && obs_init_module(module);
}

static void set_value(obs_data_t *settings, const char *key, const char *type, const char *value)
{
    if (!strcmp(type, "int")) {
        obs_data_set_int(settings, key, atoll(value));
    } else if (!strcmp(type, "bool")) {
        obs_data_set_bool(settings, key, atoi(value) != 0);
    } else {
        obs_data_set_string(settings, key, value);
    }
}

// What the source hands to the mixer.
static void note_sound(void *param, obs_source_t *source, const struct audio_data *audio, bool muted)
{
    (void)param;
    (void)source;
    (void)muted;
    for (int side = 0; side < 2; side++) {
        const float *samples = (const float *)audio->data[side];
        for (uint32_t i = 0; samples && i < audio->frames; i++) {
            const long level = lrintf(fabsf(samples[i]) * 32768.0f);
            if (level > os_atomic_load_long(&g_peak)) {
                os_atomic_set_long(&g_peak, level);
            }
        }
    }
}

static void note_mix(void *param, size_t track, struct audio_data *audio)
{
    (void)track;
    fwrite(audio->data[0], sizeof(float), audio->frames, param);
}

static void click(obs_source_t *source, const char *key)
{
    obs_properties_t *properties = obs_source_properties(source);
    obs_property_t *button = obs_properties_get(properties, key);
    printf("= clicked %d\n", button ? (int)obs_property_button_clicked(button, source) : -1);
    obs_properties_destroy(properties);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stdin, NULL, _IONBF, 0);
    g_ui_thread = pthread_self();
    if (argc != 4 || !start_obs(argv[1], argv[2], argv[3])) {
        printf("= failed\n");
        return 1;
    }
    printf("= ready\n");
    obs_source_t *source = NULL;
    obs_data_t *prepared = obs_data_create();
    char line[1024];
    for (;;) {
        run_ui_tasks();
        struct pollfd input = {STDIN_FILENO, POLLIN, 0};
        if (poll(&input, 1, 20) <= 0) {
            continue;
        }
        if (!fgets(line, sizeof(line), stdin)) {
            break;
        }
        char command[16] = "";
        char key[64] = "";
        char type[16] = "";
        char value[512] = "";
        sscanf(line, "%15s %63s %15s %511s", command, key, type, value);
        if (!strcmp(command, "set")) {
            set_value(prepared, key, type, value);
            printf("= set\n");
        } else if (!strcmp(command, "create")) {
            source = obs_source_create("c64_source", "test", prepared, NULL);
            obs_source_add_audio_capture_callback(source, note_sound, NULL);
            obs_set_output_source(0, source); // in the mix; also makes it active
            obs_source_inc_showing(source);
            printf("= created\n");
        } else if (!strcmp(command, "update")) {
            obs_source_update(source, prepared);
            printf("= updated\n");
        } else if (!strcmp(command, "click")) {
            click(source, key);
        } else if (!strcmp(command, "peak")) {
            printf("= %ld\n", os_atomic_set_long(&g_peak, 0));
        } else if (!strcmp(command, "mix")) {
            FILE *file = fopen(key, "wb");
            setvbuf(file, NULL, _IONBF, 0);
            obs_add_raw_audio_callback(0, NULL, note_mix, file);
            printf("= mixing\n");
        } else if (!strcmp(command, "settings")) {
            obs_data_t *settings = obs_source_get_settings(source);
            printf("= %s\n", obs_data_get_json(settings));
            obs_data_release(settings);
        } else if (!strcmp(command, "close")) {
            const uint64_t started = os_gettime_ns();
            obs_source_remove_audio_capture_callback(source, note_sound, NULL);
            obs_source_dec_showing(source);
            obs_set_output_source(0, NULL);
            obs_source_remove(source);
            obs_source_release(source);
            source = NULL;
            while (obs_wait_for_destroy_queue()) {
                run_ui_tasks();
            }
            printf("= closed after %d ms\n", (int)((os_gettime_ns() - started) / 1000000));
        }
        if (!strcmp(command, "create") || !strcmp(command, "update")) {
            obs_data_release(prepared);
            prepared = obs_data_create();
        }
    }
    fflush(stdout);
    _Exit(0); // without the shutdown of the modules that OBS itself has loaded
}
