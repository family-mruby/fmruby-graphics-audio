/**
 * @file audio_handler_shm.c
 * @brief Audio handler using shared memory ring buffer for Linux headless builds.
 *        APU samples are written to SHM; SDL2 display process reads and plays them.
 */
#include "audio_handler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "apu_if.h"
#include "shm_display.h"

static const char *TAG = "audio_handler";

typedef struct {
    uint32_t music_id;
    uint8_t *data;
    uint32_t size;
} music_track_t;

static fmrb_shm_t* g_shm = NULL;
static int g_shm_fd = -1;
static fmrb_audio_status_t current_status = FMRB_AUDIO_STATUS_STOPPED;
static uint8_t current_volume = 128;
static music_track_t music_tracks[FMRB_MAX_MUSIC_TRACKS];
static int track_count = 0;

int audio_handler_init(void) {
    /* Wait for shared memory to be created by display_shm.
     * Use vTaskDelay instead of usleep because FreeRTOS SIGALRM
     * interrupts usleep with EINTR. Also retry shm_open on EINTR. */
    ESP_LOGI(TAG, "Waiting for shared memory...");
    for (int i = 0; i < 300; i++) { /* Up to 30 seconds */
        do {
            g_shm_fd = shm_open(FMRB_SHM_NAME, O_RDWR, 0666);
        } while (g_shm_fd < 0 && errno == EINTR);
        if (g_shm_fd >= 0) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (g_shm_fd < 0) {
        ESP_LOGE(TAG, "shm_open timed out: %s", strerror(errno));
        return -1;
    }

    g_shm = (fmrb_shm_t*)mmap(NULL, sizeof(fmrb_shm_t),
                                PROT_READ | PROT_WRITE, MAP_SHARED,
                                g_shm_fd, 0);
    if (g_shm == MAP_FAILED) {
        ESP_LOGE(TAG, "mmap failed: %s", strerror(errno));
        g_shm = NULL;
        close(g_shm_fd);
        g_shm_fd = -1;
        return -1;
    }

    /* Clear music tracks */
    memset(music_tracks, 0, sizeof(music_tracks));
    track_count = 0;

    /* Initialize audio ring buffer positions */
    g_shm->audio_write_pos = 0;
    g_shm->audio_read_pos = 0;

    ESP_LOGI(TAG, "Audio handler initialized (SHM ring buffer mode)");
    return 0;
}

void audio_handler_cleanup(void) {
    /* Free music tracks */
    for (int i = 0; i < track_count; i++) {
        if (music_tracks[i].data) {
            free(music_tracks[i].data);
            music_tracks[i].data = NULL;
        }
    }
    track_count = 0;

    if (g_shm) {
        munmap(g_shm, sizeof(fmrb_shm_t));
        g_shm = NULL;
    }
    if (g_shm_fd >= 0) {
        close(g_shm_fd);
        g_shm_fd = -1;
    }

    ESP_LOGI(TAG, "Audio handler cleaned up");
}

/**
 * Called periodically from audio_task to transfer APU samples to SHM ring buffer.
 */
void audio_handler_push_samples(void) {
    if (!g_shm) return;

    /* Read mono samples from APU ring buffer */
    int16_t mono_buf[262];
    int chunk = 262; /* ~1 frame at NTSC rate (15720/60) */
    apuif_ring_read(mono_buf, chunk);

    /* Convert mono to stereo and write to SHM ring buffer */
    uint32_t ring_size = FMRB_SHM_AUDIO_RING_SIZE * 2;
    uint32_t wp = g_shm->audio_write_pos;

    for (int i = 0; i < chunk; i++) {
        uint32_t next_wp = (wp + 2) % ring_size;
        if (next_wp == g_shm->audio_read_pos) {
            break; /* Ring full, drop remaining samples */
        }
        g_shm->audio_ring[wp] = mono_buf[i];       /* L */
        g_shm->audio_ring[wp + 1] = mono_buf[i];   /* R */
        wp = next_wp;
    }
    g_shm->audio_write_pos = wp;
}

/**
 * Flush the SHM audio ring buffer.
 * Called on note_on/play to eliminate buffered silence and reduce latency.
 */
void audio_handler_flush(void) {
    if (!g_shm) return;
    g_shm->audio_read_pos = g_shm->audio_write_pos;
}

static int process_load_command(const fmrb_audio_load_cmd_t *cmd, const uint8_t *music_data) {
    if (track_count >= FMRB_MAX_MUSIC_TRACKS) {
        ESP_LOGE(TAG, "Maximum music tracks reached");
        return -1;
    }

    int track_idx = -1;
    for (int i = 0; i < track_count; i++) {
        if (music_tracks[i].music_id == cmd->music_id) {
            track_idx = i;
            break;
        }
    }

    if (track_idx == -1) {
        track_idx = track_count++;
    } else {
        if (music_tracks[track_idx].data) {
            free(music_tracks[track_idx].data);
        }
    }

    music_tracks[track_idx].music_id = cmd->music_id;
    music_tracks[track_idx].size = cmd->data_size;
    music_tracks[track_idx].data = malloc(cmd->data_size);

    if (!music_tracks[track_idx].data) {
        ESP_LOGE(TAG, "Failed to allocate music data");
        return -1;
    }

    memcpy(music_tracks[track_idx].data, music_data, cmd->data_size);

    ESP_LOGI(TAG, "Loaded music track %u (%u bytes)", cmd->music_id, cmd->data_size);
    return 0;
}

/* Chunked slot load (FMRB_AUDIO_CMD_LOAD_BINARY_CHUNK).
 *
 * BASIC's PLAY converts an MML string into an FMSQ sequence that is far larger
 * than the inline LOAD_BINARY payload, so it streams the bytes in order and
 * then plays the slot. One assembly at a time; anything out of sequence throws
 * the assembly away so a lost chunk cannot corrupt a slot. */
static uint8_t *chunk_buf = NULL;
static uint32_t chunk_id = 0;
static uint16_t chunk_total = 0;
static uint16_t chunk_have = 0;

static void chunk_reset(void) {
    if (chunk_buf) {
        free(chunk_buf);
        chunk_buf = NULL;
    }
    chunk_total = 0;
    chunk_have = 0;
}

static int process_load_chunk(const fmrb_audio_load_chunk_cmd_t *cmd, size_t size) {
    if (size < sizeof(*cmd) + cmd->chunk_len) {
        ESP_LOGE(TAG, "load_chunk: payload too short");
        chunk_reset();
        return -1;
    }
    if (cmd->total_size == 0 || cmd->total_size > FMRB_AUDIO_CHUNK_MAX_TOTAL ||
        cmd->chunk_len > FMRB_AUDIO_CHUNK_MAX_DATA) {
        ESP_LOGE(TAG, "load_chunk: bad sizes (total=%u chunk=%u)",
                 (unsigned)cmd->total_size, (unsigned)cmd->chunk_len);
        chunk_reset();
        return -1;
    }

    if (cmd->offset == 0) {
        chunk_reset();
        chunk_buf = (uint8_t *)malloc(cmd->total_size);
        if (!chunk_buf) {
            ESP_LOGE(TAG, "load_chunk: malloc %u failed", (unsigned)cmd->total_size);
            return -1;
        }
        chunk_id = cmd->music_id;
        chunk_total = cmd->total_size;
        chunk_have = 0;
    } else if (!chunk_buf || cmd->music_id != chunk_id ||
               cmd->total_size != chunk_total || cmd->offset != chunk_have) {
        ESP_LOGE(TAG, "load_chunk: out of sequence (offset=%u have=%u)",
                 (unsigned)cmd->offset, (unsigned)chunk_have);
        chunk_reset();
        return -1;
    }

    if ((uint32_t)cmd->offset + cmd->chunk_len > chunk_total) {
        chunk_reset();
        return -1;
    }
    memcpy(chunk_buf + cmd->offset, (const uint8_t *)cmd + sizeof(*cmd), cmd->chunk_len);
    chunk_have = (uint16_t)(cmd->offset + cmd->chunk_len);

    if (chunk_have < chunk_total) {
        return 0;  /* more to come */
    }

    /* Hand the finished sequence to the same path as an inline load. */
    fmrb_audio_load_cmd_t load = {
        .cmd_type = FMRB_AUDIO_CMD_LOAD_BINARY,
        .music_id = chunk_id,
        .data_size = chunk_total,
    };
    const int ret = process_load_command(&load, chunk_buf);
    ESP_LOGI(TAG, "load_chunk: slot %u complete (%u bytes)",
             (unsigned)chunk_id, (unsigned)chunk_total);
    chunk_reset();
    return ret;
}

static int process_play_command(const fmrb_audio_play_cmd_t *cmd, size_t total_size) {
    if (total_size < sizeof(fmrb_audio_play_cmd_t) + cmd->path_len) {
        ESP_LOGE(TAG, "Play command too short");
        return -1;
    }

    char path[128];
    int len = cmd->path_len < sizeof(path) - 1 ? cmd->path_len : sizeof(path) - 1;
    memcpy(path, cmd->path, len);
    path[len] = '\0';

    // Track number follows path (1 byte, 0-based). Default 0 if not present.
    int track = 0;
    if (total_size > sizeof(fmrb_audio_play_cmd_t) + cmd->path_len) {
        track = (int)((uint8_t)cmd->path[cmd->path_len]);
    }

    ESP_LOGI(TAG, "Play command: path=%s track=%d", path, track);

    int ret = audio_task_nsf_play(path, track);
    if (ret == 0) {
        current_status = FMRB_AUDIO_STATUS_PLAYING;
    }
    return ret;
}

/* Load an FMSQ slot by reading its bytes from LittleFS (host-side flash/
 * directory on Linux), then storing them in the same music_tracks[] table
 * that LOAD_BINARY uses. Lets us bypass the inline IPC payload limit
 * (~150 B) for larger BGM files. */
static int process_load_fmsq_file_command(const fmrb_audio_load_fmsq_file_cmd_t *cmd, size_t total_size) {
    if (total_size < sizeof(fmrb_audio_load_fmsq_file_cmd_t) + cmd->path_len) {
        ESP_LOGE(TAG, "Load FMSQ file command too short");
        return -1;
    }

    char path[128];
    int len = cmd->path_len < sizeof(path) - 1 ? (int)cmd->path_len : (int)(sizeof(path) - 1);
    memcpy(path, cmd->path, len);
    path[len] = '\0';

    char full_path[256];
    const char *sep = path[0] == '/' ? "" : "/";
#ifdef CONFIG_IDF_TARGET_LINUX
    snprintf(full_path, sizeof(full_path), "flash%s%s", sep, path);
#else
    snprintf(full_path, sizeof(full_path), "/flash%s%s", sep, path);
#endif

    ESP_LOGI(TAG, "Load FMSQ file: music_id=%u path=%s", cmd->music_id, full_path);

    FILE *f = fopen(full_path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open FMSQ %s", full_path);
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long sz = ftell(f);
    if (sz <= 0 || sz > 65536) {
        ESP_LOGE(TAG, "Invalid FMSQ size %ld for %s", sz, full_path);
        fclose(f);
        return -1;
    }
    fseek(f, 0, SEEK_SET);

    int track_idx = -1;
    for (int i = 0; i < track_count; i++) {
        if (music_tracks[i].music_id == cmd->music_id) {
            track_idx = i;
            break;
        }
    }
    if (track_idx == -1) {
        if (track_count >= FMRB_MAX_MUSIC_TRACKS) {
            ESP_LOGE(TAG, "Maximum music tracks reached");
            fclose(f);
            return -1;
        }
        track_idx = track_count++;
    } else if (music_tracks[track_idx].data) {
        free(music_tracks[track_idx].data);
        music_tracks[track_idx].data = NULL;
    }

    music_tracks[track_idx].music_id = cmd->music_id;
    music_tracks[track_idx].size = (uint32_t)sz;
    music_tracks[track_idx].data = malloc((size_t)sz);
    if (!music_tracks[track_idx].data) {
        ESP_LOGE(TAG, "Failed to allocate %ld bytes for FMSQ", sz);
        fclose(f);
        return -1;
    }

    size_t read_bytes = fread(music_tracks[track_idx].data, 1, (size_t)sz, f);
    fclose(f);
    if (read_bytes != (size_t)sz) {
        ESP_LOGE(TAG, "FMSQ short read: %zu of %ld bytes", read_bytes, sz);
        free(music_tracks[track_idx].data);
        music_tracks[track_idx].data = NULL;
        return -1;
    }

    ESP_LOGI(TAG, "Loaded FMSQ slot %u from %s (%ld bytes)", cmd->music_id, full_path, sz);
    return 0;
}

static int process_stop_command(void) {
    ESP_LOGI(TAG, "Stopping audio playback");
    audio_task_stop_all();
    current_status = FMRB_AUDIO_STATUS_STOPPED;
    return 0;
}

static int process_pause_command(void) {
    ESP_LOGI(TAG, "Pausing audio playback");
    audio_task_hold_main(true);
    current_status = FMRB_AUDIO_STATUS_PAUSED;
    return 0;
}

static int process_resume_command(void) {
    ESP_LOGI(TAG, "Resuming audio playback");
    audio_task_hold_main(false);
    current_status = FMRB_AUDIO_STATUS_PLAYING;
    return 0;
}

static int process_volume_command(const fmrb_audio_volume_cmd_t *cmd) {
    current_volume = cmd->volume;
    ESP_LOGI(TAG, "Set volume to %u", cmd->volume);
    return 0;
}

int audio_handler_process_command(const uint8_t *data, size_t size) {
    if (!data || size == 0) {
        return -1;
    }

    uint8_t cmd_type = data[0];

    switch (cmd_type) {
        case FMRB_AUDIO_CMD_LOAD_BINARY:
            if (size >= sizeof(fmrb_audio_load_cmd_t)) {
                const fmrb_audio_load_cmd_t *cmd = (const fmrb_audio_load_cmd_t*)data;
                const uint8_t *music_data = data + sizeof(fmrb_audio_load_cmd_t);
                if (size >= sizeof(fmrb_audio_load_cmd_t) + cmd->data_size) {
                    return process_load_command(cmd, music_data);
                }
            }
            break;

        case FMRB_AUDIO_CMD_LOAD_BINARY_CHUNK:
            if (size >= sizeof(fmrb_audio_load_chunk_cmd_t)) {
                return process_load_chunk((const fmrb_audio_load_chunk_cmd_t*)data, size);
            }
            break;

        case FMRB_AUDIO_CMD_PLAY:
            if (size >= sizeof(fmrb_audio_play_cmd_t)) {
                return process_play_command((const fmrb_audio_play_cmd_t*)data, size);
            }
            break;

        case FMRB_AUDIO_CMD_STOP:
            return process_stop_command();

        case FMRB_AUDIO_CMD_PAUSE:
            return process_pause_command();

        case FMRB_AUDIO_CMD_RESUME:
            return process_resume_command();

        case FMRB_AUDIO_CMD_SET_VOLUME:
            if (size >= sizeof(fmrb_audio_volume_cmd_t)) {
                return process_volume_command((const fmrb_audio_volume_cmd_t*)data);
            }
            break;

        case FMRB_AUDIO_CMD_PLAY_SLOT:
            if (size >= sizeof(fmrb_audio_play_slot_cmd_t)) {
                const fmrb_audio_play_slot_cmd_t *cmd = (const fmrb_audio_play_slot_cmd_t*)data;
                ESP_LOGI(TAG, "Play slot: music_id=%lu instance=%u",
                         (unsigned long)cmd->music_id, cmd->instance);
                return audio_task_fmsq_play_slot(cmd->music_id, cmd->instance);
            }
            if (size >= FMRB_AUDIO_PLAY_SLOT_CMD_LEGACY_SIZE) {
                /* Legacy payload without the instance byte: default to MAIN. */
                const fmrb_audio_play_slot_cmd_t *cmd = (const fmrb_audio_play_slot_cmd_t*)data;
                ESP_LOGI(TAG, "Play slot (legacy): music_id=%lu", (unsigned long)cmd->music_id);
                return audio_task_fmsq_play_slot(cmd->music_id, 0);
            }
            break;

        case FMRB_AUDIO_CMD_LOAD_FMSQ_FILE:
            if (size >= sizeof(fmrb_audio_load_fmsq_file_cmd_t)) {
                const fmrb_audio_load_fmsq_file_cmd_t *cmd = (const fmrb_audio_load_fmsq_file_cmd_t*)data;
                return process_load_fmsq_file_command(cmd, size);
            }
            break;

        case FMRB_AUDIO_CMD_PLAY_WAV:
            if (size >= sizeof(fmrb_audio_play_wav_cmd_t)) {
                const fmrb_audio_play_wav_cmd_t *cmd = (const fmrb_audio_play_wav_cmd_t*)data;
                if (size >= sizeof(*cmd) + cmd->path_len) {
                    char path[128];
                    int len = cmd->path_len < sizeof(path) - 1
                                  ? (int)cmd->path_len : (int)(sizeof(path) - 1);
                    memcpy(path, cmd->path, len);
                    path[len] = '\0';
                    return audio_task_play_wav(path);
                }
            }
            break;

        case FMRB_AUDIO_CMD_STOP_WAV:
            return audio_task_stop_wav();

        case FMRB_AUDIO_CMD_NOTE_ON:
            if (size >= sizeof(fmrb_audio_note_on_cmd_t)) {
                const fmrb_audio_note_on_cmd_t *cmd = (const fmrb_audio_note_on_cmd_t*)data;
                return audio_task_note_on(cmd->channel, cmd->freq, cmd->volume, cmd->duty, cmd->sweep);
            }
            break;

        case FMRB_AUDIO_CMD_SET_OUTPUT:
            if (size >= sizeof(fmrb_audio_output_cmd_t)) {
                fmrb_audio_output_cmd_t cmd;
                memcpy(&cmd, data, sizeof(cmd));
                audio_task_set_output(&cmd);
                return 0;
            }
            break;

        case FMRB_AUDIO_CMD_SET_MAIN_VOLUME:
            if (size >= sizeof(fmrb_audio_main_volume_cmd_t)) {
                const fmrb_audio_main_volume_cmd_t *cmd =
                    (const fmrb_audio_main_volume_cmd_t*)data;
                audio_task_set_main_volume(cmd->percent);
                return 0;
            }
            break;

        case FMRB_AUDIO_CMD_NOTE_OFF:
            if (size >= sizeof(fmrb_audio_note_off_cmd_t)) {
                const fmrb_audio_note_off_cmd_t *cmd = (const fmrb_audio_note_off_cmd_t*)data;
                return audio_task_note_off(cmd->channel);
            }
            break;

        default:
            ESP_LOGE(TAG, "Unknown audio command: 0x%02x", cmd_type);
            return -1;
    }

    ESP_LOGE(TAG, "Invalid command size for audio type 0x%02x", cmd_type);
    return -1;
}

fmrb_audio_status_t audio_handler_get_status(void) {
    return current_status;
}

void audio_handler_set_volume(uint8_t volume) {
    current_volume = volume;
}

int audio_handler_get_track(uint32_t music_id, const uint8_t **out_data, uint32_t *out_size) {
    for (int i = 0; i < track_count; i++) {
        if (music_tracks[i].music_id == music_id && music_tracks[i].data) {
            *out_data = music_tracks[i].data;
            *out_size = music_tracks[i].size;
            return 0;
        }
    }
    return -1;
}
