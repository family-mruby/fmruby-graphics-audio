#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "audio_commands.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize audio handler
 * @return 0 on success, -1 on error
 */
int audio_handler_init(void);

/**
 * @brief Cleanup audio handler
 */
void audio_handler_cleanup(void);

/**
 * @brief Process audio command
 * @param data Command data
 * @param size Data size
 * @return 0 on success, -1 on error
 */
int audio_handler_process_command(const uint8_t *data, size_t size);

/**
 * @brief Get current audio status
 * @return Current audio status
 */
fmrb_audio_status_t audio_handler_get_status(void);

/**
 * @brief Set audio volume
 * @param volume Volume level (0-255)
 */
void audio_handler_set_volume(uint8_t volume);

void audio_check_impl(void);

/**
 * @brief Push APU samples to shared memory ring buffer (Linux SHM mode only).
 *        Called from audio_task's 60Hz loop to transfer samples to SDL2 process.
 *        No-op on ESP32 (SDL2 audio callback handles this directly).
 */
void audio_handler_push_samples(void);

/**
 * @brief Flush audio output buffer to minimize latency.
 *        Called on note_on/play to discard buffered silence so new sounds
 *        are heard immediately. No-op on ESP32.
 */
void audio_handler_flush(void);

/**
 * @brief Find loaded music track by ID
 * @param music_id Track ID to find
 * @param out_data Pointer to receive data pointer (not owned by caller)
 * @param out_size Pointer to receive data size
 * @return 0 on success, -1 if not found
 */
int audio_handler_get_track(uint32_t music_id, const uint8_t **out_data, uint32_t *out_size);

/**
 * @brief Start NSF playback from file path (called from audio command handler)
 * @param path NSF file path (relative to flash, e.g. "/data/test.nsf")
 * @return 0 on success, -1 on error
 */
int audio_task_nsf_play(const char *path, int track);

/**
 * @brief Where the NSF on MAIN is (FMRB_AUDIO_CMD_NSF_STATUS)
 *
 * Playing, fading out, or over by itself (silence, its loop heard enough
 * times, or the time limit; fmruby-core doc/nsf_player_v2), with the count of
 * play commands taken so far so the caller can tell its song from the last.
 */
void audio_task_nsf_status(fmrb_audio_nsf_status_t *st);

/**
 * @brief Stop every player and silence both APU instances
 *
 * What the "stop" command means: the caller wants the sound to end, whichever
 * player is making it. Stops the NSF and the FMSQ on both instances, and
 * clears 0x4015 on each so a held note does not keep sounding.
 */
void audio_task_stop_all(void);
/* Hold the song on MAIN where it is, or let it go on (pause / resume). */
void audio_task_hold_main(bool held);

/**
 * @brief Play FMSQ from a loaded slot
 * @param music_id Slot ID to play
 * @param instance APU instance (0=MAIN, shares with NSF; 1=SUB, shares
 *                 with note_on/off SE). Defaults to MAIN when callers
 *                 pass 0.
 * @return 0 on success, -1 on error
 */
int audio_task_fmsq_play_slot(uint32_t music_id, uint8_t instance);

/**
 * @brief Start a note on an APU channel
 * @param channel Channel (0=pulse1, 1=pulse2, 2=triangle, 3=noise)
 * @param freq Frequency in Hz
 * @param volume Volume (0-15)
 * @param duty Duty cycle (0-3, pulse only)
 * @return 0 on success, -1 on error
 */
int audio_task_note_on(uint8_t channel, uint16_t freq, uint8_t volume, uint8_t duty, uint8_t sweep);

/**
 * @brief Stop a note on an APU channel
 * @param channel Channel (0=pulse1, 1=pulse2, 2=triangle, 3=noise)
 * @return 0 on success, -1 on error
 */
int audio_task_note_off(uint8_t channel);

/**
 * @brief Mute and volume at the output stage (FMRB_AUDIO_CMD_SET_OUTPUT)
 *
 * Players, notes and WAVs keep running; every frame written to the output
 * (I2S on the ESP32, the SHM ring on Linux) is scaled by the level's gain, or
 * is silence while muted or at volume 0. The settings are kept in a small
 * file on this board's flash, so after a reboot the boot beep obeys them
 * before the core has said anything. Written only when they change.
 */
void audio_task_set_output(const fmrb_audio_output_cmd_t *out);

/**
 * @brief The MAIN instance's volume (FMRB_AUDIO_CMD_SET_MAIN_VOLUME)
 *
 * NSF and an FMSQ on MAIN are scaled before they are mixed with SUB, so a
 * BGM can sit under the effects. Percent, 0-100 (above is 100). Not saved:
 * 100 after a reboot, and the core puts it back when the app ends.
 */
void audio_task_set_main_volume(uint8_t percent);

/**
 * @brief Play a WAV file on top of the APU
 *
 * PCM 16-bit mono, 8-48 kHz, up to FMRB_WAV_MAX_BYTES, read whole from this
 * side's filesystem and resampled to the APU's mono rate. Starting one while
 * another plays replaces it. Every refusal (missing file, wrong format, too
 * large) logs one line and leaves the current sound alone.
 *
 * @param path Path on this side's filesystem
 * @return 0 when playback started, -1 otherwise
 */
int audio_task_play_wav(const char *path);

/**
 * @brief Stop the WAV started by audio_task_play_wav
 * @return 0 (stopping when nothing plays is not an error)
 */
int audio_task_stop_wav(void);

#ifdef __cplusplus
}
#endif