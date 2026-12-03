/**
 * @file player.h
 * @brief Background MP3 transport: play, pause, resume, stop, seek.
 *
 * Purpose: the MP3 decoder blocks for real time (it feeds the AC'97 ring)
 *          and needs ~24 KB of stack, so it cannot run on the UI task
 *          without freezing input.  This service owns a kernel task that
 *          does the decoding while the caller keeps drawing.
 *
 * Design: one shared control block, guarded by a short-lived spinlock.
 *          Commands are latched by the caller and consumed either by the
 *          task's idle loop or by the per-frame stop callback, so a stop
 *          or seek lands within one MP3 frame (~26 ms) instead of waiting
 *          for the whole file.  ac97_flush() kills the queued tail so the
 *          reaction is audible immediately.
 *
 *          The task is placed on CPU 1 when the machine has one, so the
 *          shell/UI task on CPU 0 keeps rendering while audio decodes.
 *          On a single-CPU machine kernel_fork_on() falls back to load
 *          placement and the two tasks time-share.
 *
 * Thread-safety: every function here may be called from the UI task.
 *          The decoder itself stays task-context only (one playback at a
 *          time, enforced by mp3.c).
 */

#ifndef PLAYER_H
#define PLAYER_H

#include <stdint.h>

#define PLAYER_PATH_MAX 80

typedef enum {
    PLAYER_STATE_IDLE = 0,   /**< Nothing playing; a track may be loaded. */
    PLAYER_STATE_PLAYING,
    PLAYER_STATE_PAUSED,
    PLAYER_STATE_ERROR,      /**< See player_status_t.error. */
} player_state_t;

typedef struct {
    player_state_t state;
    uint32_t position_ms;
    uint32_t duration_ms;
    uint32_t bitrate_kbps;
    int      error;                    /**< Negative errno when ERROR. */
    char     path[PLAYER_PATH_MAX];
} player_status_t;

/**
 * player_init - Spawn the decoding task.
 *
 * Idempotent.  Call once before player_open(); player_shutdown() reverses
 * it so a later app launch gets a fresh task.
 *
 * @return 0, or a negative errno if the task could not be created.
 */
int player_init(void);

/**
 * player_shutdown - Stop playback, ask the task to exit and reap it.
 */
void player_shutdown(void);

/**
 * player_open - Load a track and begin playing it from the start.
 *
 * @param path         Absolute or cwd-relative path the MP3 decoder can open.
 * @param size_bytes   File size, used to estimate duration.
 * @param bitrate_kbps Nominal bitrate for the duration estimate; 0 uses 96.
 * @return 0, or a negative errno.
 */
int player_open(const char* path, uint32_t size_bytes, uint32_t bitrate_kbps);

/** @brief Pause the current track. No-op when nothing is playing. */
int player_pause(void);

/** @brief Resume a paused track. No-op when not paused. */
int player_resume(void);

/**
 * player_toggle_pause - Pause while playing, resume while paused.
 * @return 0, or -EINVAL when idle/error.
 */
int player_toggle_pause(void);

/** @brief Stop and rewind the current track. */
int player_stop(void);

/**
 * player_seek_ms - Move to a position in the current track.
 *
 * Uses a byte-offset restart, so the jump costs one decoder resync rather
 * than decoding the whole prefix.  Ignored when no track is loaded.
 *
 * @param position_ms Target position, clamped to the estimated duration.
 * @return 0, or -ENODEV when no track is loaded.
 */
int player_seek_ms(uint32_t position_ms);

/**
 * player_status - Copy a consistent snapshot for the UI.
 * @param out Destination; untouched when NULL.
 */
void player_status(player_status_t* out);

#endif /* PLAYER_H */
