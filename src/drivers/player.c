/**
 * @file player.c - Background MP3 transport for the music app
 *
 * Purpose: Keep the decoder off the UI task.  mp3_decode_file() feeds the
 *          AC'97 ring under real-time backpressure and needs ~24 KB of
 *          stack, so running it on the shell task would freeze drawing and
 *          input for the length of a track.
 *
 * Design: A single kernel task owns every decode.  The caller and the task
 *          share one control block guarded by a short spinlock; commands
 *          are consumed either by the task's idle loop or by the per-frame
 *          stop callback.  That callback is also the pause point, so pause
 *          is a sleep loop rather than a decoder feature.  A seek aborts
 *          the current decode and restarts it from a byte offset, which
 *          costs one resync instead of decoding the whole prefix.
 *
 *          The task targets CPU 1 so the shell/UI task on CPU 0 keeps
 *          rendering; kernel_fork_on() falls back to load placement on a
 *          single-CPU machine.  ac97_tick() stays on the BSP PIT, so only
 *          one CPU ever advances the descriptor list.
 *
 * Thread-safety: The control block is the only shared state.  It is never
 *          held across a blocking call: the sink drops the lock before
 *          ac97_write(), and the pause loop drops it before sleep().
 *          mp3.c still enforces one decode at a time.
 */

#define pr_fmt(fmt) "[PLAYER] " fmt

#include "player.h"
#include "ac97.h"
#include "mp3.h"
#include "task.h"
#include "smp.h"
#include "timer.h"
#include "spinlock.h"
#include "kernel/printk.h"
#include "string.h"
#include <jexos/errno.h>
#include <stdint.h>

#define PLAYER_POLL_MS 10

typedef enum {
    PLAYER_CMD_NONE = 0,
    PLAYER_CMD_PLAY,
    PLAYER_CMD_PAUSE,
    PLAYER_CMD_RESUME,
    PLAYER_CMD_STOP,
    PLAYER_CMD_SEEK,
    PLAYER_CMD_QUIT,
} player_cmd_t;

typedef struct {
    spinlock_t     lock;
    player_state_t state;
    player_cmd_t   command;
    int            should_exit;
    int            restart;
    int            error;

    uint32_t       position_ms;
    uint32_t       duration_ms;
    uint32_t       start_ms;
    uint32_t       seek_ms;
    uint32_t       seek_byte;
    uint32_t       size_bytes;
    uint32_t       bitrate_kbps;
    uint32_t       decoded_ms;      /* whole ms produced by this decode */
    uint32_t       ms_remainder;    /* fractional frame carry, < 44100 */

    char           path[PLAYER_PATH_MAX];
} player_t;

static player_t player = {
    .lock = SPINLOCK_INIT,
    .state = PLAYER_STATE_IDLE,
};

static int player_pid;
static int player_ready;

static void copy_path(char* dst, const char* src)
{
    int index = 0;

    while (src[index] && index < PLAYER_PATH_MAX - 1) {
        dst[index] = src[index];
        index++;
    }
    dst[index] = '\0';
}

static void player_set_state(player_state_t state)
{
    uint32_t flags;

    spin_lock_irqsave(&player.lock, &flags);
    player.state = state;
    spin_unlock_irqrestore(&player.lock, flags);
}

static void player_request_exit(void)
{
    uint32_t flags;

    spin_lock_irqsave(&player.lock, &flags);
    player.should_exit = 1;
    player.state = PLAYER_STATE_IDLE;
    spin_unlock_irqrestore(&player.lock, flags);
}

/* Sink for decoded PCM.  Drop the frame when a command is pending so a
 * pause/stop does not sneak one more buffer into the ring after the flush. */
static int player_sink(const int16_t* pcm, uint32_t bytes)
{
    uint32_t flags;
    player_state_t state;
    player_cmd_t command;

    spin_lock_irqsave(&player.lock, &flags);
    state = player.state;
    command = player.command;
    spin_unlock_irqrestore(&player.lock, flags);

    if (state != PLAYER_STATE_PLAYING || command != PLAYER_CMD_NONE)
        return 0;

    if (ac97_write(pcm, bytes) != 0)
        return -EIO;

    /* Convert a frame count to milliseconds without a 64-bit divide:
     * a chunk is at most 1152 frames, so frames * 1000 fits comfortably
     * in 32 bits, and keeping the remainder avoids drift over a track. */
    uint32_t frames = bytes / 4u;
    spin_lock_irqsave(&player.lock, &flags);
    uint32_t scaled = frames * 1000u + player.ms_remainder;
    player.decoded_ms += scaled / AC97_RATE_HZ;
    player.ms_remainder = scaled % AC97_RATE_HZ;
    player.position_ms = player.start_ms + player.decoded_ms;
    spin_unlock_irqrestore(&player.lock, flags);
    return 0;
}

/* Settle the transport after a stop, which can land in three places: the
 * idle loop, the per-frame callback, or the pause wait.  Resetting the
 * position makes the bar snap back to zero, and resetting the seek byte
 * makes the next play start from the beginning instead of the last seek. */
static void player_finish_stop(void)
{
    uint32_t flags;

    spin_lock_irqsave(&player.lock, &flags);
    player.state = PLAYER_STATE_IDLE;
    player.position_ms = 0;
    player.start_ms = 0;
    player.seek_byte = 0;
    player.decoded_ms = 0;
    player.ms_remainder = 0;
    spin_unlock_irqrestore(&player.lock, flags);

    ac97_flush();
    pr_serial("PLAYER stopped\n");
}

/* Wait inside the decode for a resume/stop/seek/play request.  Returns 0
 * to keep decoding, 1 when the decode should unwind (restart or stop). */
static int player_wait_while_paused(void)
{
    for (;;) {
        uint32_t flags;
        player_cmd_t command;

        sleep(PLAYER_POLL_MS);

        spin_lock_irqsave(&player.lock, &flags);
        command = player.command;
        if (command == PLAYER_CMD_NONE) {
            spin_unlock_irqrestore(&player.lock, flags);
            continue;
        }
        player.command = PLAYER_CMD_NONE;
        spin_unlock_irqrestore(&player.lock, flags);

        switch (command) {
        case PLAYER_CMD_RESUME:
            player_set_state(PLAYER_STATE_PLAYING);
            pr_serial("PLAYER resumed\n");
            return 0;

        case PLAYER_CMD_STOP:
            player_finish_stop();
            return 1;

        case PLAYER_CMD_QUIT:
            player_request_exit();
            ac97_flush();
            return 1;

        case PLAYER_CMD_SEEK:
            spin_lock_irqsave(&player.lock, &flags);
            player.restart = 1;
            player.state = PLAYER_STATE_PLAYING;
            player.start_ms = player.seek_ms;
            player.position_ms = player.seek_ms;
            spin_unlock_irqrestore(&player.lock, flags);
            ac97_flush();
            return 1;

        case PLAYER_CMD_PLAY:
            spin_lock_irqsave(&player.lock, &flags);
            player.restart = 1;
            player.state = PLAYER_STATE_PLAYING;
            player.start_ms = 0;
            player.position_ms = 0;
            player.seek_byte = 0;
            spin_unlock_irqrestore(&player.lock, flags);
            ac97_flush();
            return 1;

        default:
            break;
        }
    }
}

/* Called once per decoded frame by mp3.c.  Nonzero aborts the decode. */
static int player_stop_cb(void)
{
    uint32_t flags;
    player_cmd_t command;

    spin_lock_irqsave(&player.lock, &flags);
    command = player.command;
    if (command == PLAYER_CMD_NONE) {
        spin_unlock_irqrestore(&player.lock, flags);
        return 0;
    }
    player.command = PLAYER_CMD_NONE;
    spin_unlock_irqrestore(&player.lock, flags);

    switch (command) {
    case PLAYER_CMD_PAUSE:
        player_set_state(PLAYER_STATE_PAUSED);
        ac97_flush();
        pr_serial("PLAYER paused\n");
        return player_wait_while_paused();

    case PLAYER_CMD_STOP:
        player_finish_stop();
        return 1;

    case PLAYER_CMD_QUIT:
        player_request_exit();
        ac97_flush();
        pr_serial("PLAYER quit\n");
        return 1;

    case PLAYER_CMD_SEEK:
        spin_lock_irqsave(&player.lock, &flags);
        player.restart = 1;
        player.state = PLAYER_STATE_PLAYING;
        player.start_ms = player.seek_ms;
        player.position_ms = player.seek_ms;
        spin_unlock_irqrestore(&player.lock, flags);
        ac97_flush();
        pr_serial("PLAYER seek ms=%d byte=%d\n", (int)player.seek_ms,
                  (int)player.seek_byte);
        return 1;

    case PLAYER_CMD_PLAY:
        spin_lock_irqsave(&player.lock, &flags);
        player.restart = 1;
        player.state = PLAYER_STATE_PLAYING;
        player.start_ms = 0;
        player.position_ms = 0;
        player.seek_byte = 0;
        spin_unlock_irqrestore(&player.lock, flags);
        ac97_flush();
        return 1;

    case PLAYER_CMD_RESUME:
    default:
        return 0;   /* already playing */
    }
}

static void player_task(void* arg)
{
    (void)arg;

    /* Proves the pin took effect: 1 on an SMP machine, 0 when the fork
     * fell back to the only CPU.  The test greps this line. */
    pr_serial("PLAYER decode cpu=%d\n", cpu_id());

    for (;;) {
        uint32_t flags;
        player_cmd_t command;
        int restart;
        int exit_now;
        uint32_t seek_byte;
        uint32_t start_ms;
        char path[PLAYER_PATH_MAX];

        spin_lock_irqsave(&player.lock, &flags);
        command = player.command;
        player.command = PLAYER_CMD_NONE;
        restart = player.restart;
        player.restart = 0;
        exit_now = player.should_exit;
        seek_byte = player.seek_byte;
        start_ms = player.start_ms;
        copy_path(path, player.path);
        spin_unlock_irqrestore(&player.lock, flags);

        if (exit_now || command == PLAYER_CMD_QUIT)
            break;

        if (!restart) {
            if (command == PLAYER_CMD_NONE) {
                sleep(PLAYER_POLL_MS);
                continue;
            }
            if (command == PLAYER_CMD_STOP) {
                player_finish_stop();
                continue;
            }
            if (command == PLAYER_CMD_SEEK) {
                /* Idle seek: move the marker without starting audio. */
                spin_lock_irqsave(&player.lock, &flags);
                player.start_ms = player.seek_ms;
                player.position_ms = player.seek_ms;
                spin_unlock_irqrestore(&player.lock, flags);
                pr_serial("PLAYER seek ms=%d (idle)\n", (int)player.seek_ms);
                continue;
            }
            if (command != PLAYER_CMD_PLAY) {
                /* PAUSE/RESUME outside a decode have no state to change. */
                continue;
            }
        }

        if (!path[0]) {
            spin_lock_irqsave(&player.lock, &flags);
            player.state = PLAYER_STATE_ERROR;
            player.error = -ENOENT;
            spin_unlock_irqrestore(&player.lock, flags);
            continue;
        }

        spin_lock_irqsave(&player.lock, &flags);
        player.state = PLAYER_STATE_PLAYING;
        player.start_ms = start_ms;
        player.position_ms = start_ms;
        player.decoded_ms = 0;
        player.ms_remainder = 0;
        player.error = 0;
        spin_unlock_irqrestore(&player.lock, flags);

        pr_serial("PLAYER start path=%s byte=%d\n", path, (int)seek_byte);

        mp3_info_t info;
        int rc = mp3_decode_file_at(path, seek_byte, player_sink,
                                    player_stop_cb, &info);

        spin_lock_irqsave(&player.lock, &flags);
        if (player.restart) {
            /* A seek or a new track asked for a restart; the next loop
             * iteration rereads path/seek_byte/start_ms. */
        } else if (player.should_exit) {
            player.state = PLAYER_STATE_IDLE;
        } else if (rc == 0) {
            player.state = PLAYER_STATE_IDLE;
            player.position_ms = player.duration_ms;
        } else if (rc == -EINTR) {
            /* The callback already chose the next state. */
        } else {
            player.state = PLAYER_STATE_ERROR;
            player.error = rc;
        }
        spin_unlock_irqrestore(&player.lock, flags);

        pr_serial("PLAYER decode end rc=%d\n", rc);
    }

    pr_serial("PLAYER task exiting\n");
}

int player_init(void)
{
    uint32_t flags;

    if (player_ready)
        return 0;

    spin_lock_irqsave(&player.lock, &flags);
    player.state = PLAYER_STATE_IDLE;
    player.command = PLAYER_CMD_NONE;
    player.should_exit = 0;
    player.restart = 0;
    player.error = 0;
    player.position_ms = 0;
    player.duration_ms = 0;
    player.start_ms = 0;
    player.seek_ms = 0;
    player.seek_byte = 0;
    player.size_bytes = 0;
    player.bitrate_kbps = 0;
    player.decoded_ms = 0;
    player.ms_remainder = 0;
    player.path[0] = '\0';
    spin_unlock_irqrestore(&player.lock, flags);

    int pid = kernel_fork_on(player_task, 0, 1);
    if (pid < 0)
        return pid;

    player_pid = pid;
    player_ready = 1;
    pr_serial("PLAYER task pid=%d\n", pid);
    return 0;
}

void player_shutdown(void)
{
    uint32_t flags;

    if (!player_ready)
        return;

    spin_lock_irqsave(&player.lock, &flags);
    player.command = PLAYER_CMD_QUIT;
    player.should_exit = 1;
    spin_unlock_irqrestore(&player.lock, flags);

    /* Let any blocked ac97_write() return promptly. */
    ac97_flush();

    if (player_pid > 0) {
        int status = 0;
        waitpid(player_pid, &status, 0);
    }

    player_pid = 0;
    player_ready = 0;

    spin_lock_irqsave(&player.lock, &flags);
    player.state = PLAYER_STATE_IDLE;
    player.command = PLAYER_CMD_NONE;
    player.should_exit = 0;
    player.restart = 0;
    player.error = 0;
    player.position_ms = 0;
    player.duration_ms = 0;
    player.path[0] = '\0';
    spin_unlock_irqrestore(&player.lock, flags);

    pr_serial("PLAYER task reaped\n");
}

int player_open(const char* path, uint32_t size_bytes, uint32_t bitrate_kbps)
{
    uint32_t flags;
    uint32_t rate;
    char opened[PLAYER_PATH_MAX];

    if (!player_ready)
        return -ENODEV;
    if (!path || !*path)
        return -EINVAL;

    rate = bitrate_kbps ? bitrate_kbps : 96u;

    spin_lock_irqsave(&player.lock, &flags);
    copy_path(player.path, path);
    copy_path(opened, player.path);
    player.size_bytes = size_bytes;
    player.bitrate_kbps = rate;
    /* size * 8 / rate would overflow 32 bits on a large file, so split
     * the division: bytes/ms is rate/8, and the remainder keeps it exact
     * for bitrates that are not a multiple of 8. */
    uint32_t whole = size_bytes / rate;
    uint32_t part = size_bytes % rate;
    player.duration_ms = whole * 8u + (part * 8u) / rate;
    player.position_ms = 0;
    player.start_ms = 0;
    player.seek_ms = 0;
    player.seek_byte = 0;
    player.decoded_ms = 0;
    player.ms_remainder = 0;
    player.error = 0;
    player.state = PLAYER_STATE_PLAYING;
    player.command = PLAYER_CMD_PLAY;
    player.restart = 0;
    spin_unlock_irqrestore(&player.lock, flags);

    ac97_flush();
    pr_serial("PLAYER open path=%s size=%d rate=%d\n",
              opened, (int)size_bytes, (int)rate);
    return 0;
}

int player_pause(void)
{
    uint32_t flags;
    int allowed;

    if (!player_ready)
        return -ENODEV;

    spin_lock_irqsave(&player.lock, &flags);
    allowed = player.state == PLAYER_STATE_PLAYING;
    if (allowed)
        player.command = PLAYER_CMD_PAUSE;
    spin_unlock_irqrestore(&player.lock, flags);

    if (!allowed)
        return -EINVAL;

    ac97_flush();
    return 0;
}

int player_resume(void)
{
    uint32_t flags;
    int allowed;

    if (!player_ready)
        return -ENODEV;

    spin_lock_irqsave(&player.lock, &flags);
    allowed = player.state == PLAYER_STATE_PAUSED;
    if (allowed)
        player.command = PLAYER_CMD_RESUME;
    spin_unlock_irqrestore(&player.lock, flags);

    return allowed ? 0 : -EINVAL;
}

int player_toggle_pause(void)
{
    uint32_t flags;
    player_state_t state;

    if (!player_ready)
        return -ENODEV;

    spin_lock_irqsave(&player.lock, &flags);
    state = player.state;
    spin_unlock_irqrestore(&player.lock, flags);

    if (state == PLAYER_STATE_PLAYING)
        return player_pause();
    if (state == PLAYER_STATE_PAUSED)
        return player_resume();
    return -EINVAL;
}

int player_stop(void)
{
    uint32_t flags;

    if (!player_ready)
        return -ENODEV;

    spin_lock_irqsave(&player.lock, &flags);
    player.command = PLAYER_CMD_STOP;
    spin_unlock_irqrestore(&player.lock, flags);

    ac97_flush();
    return 0;
}

int player_seek_ms(uint32_t position_ms)
{
    uint32_t flags;

    if (!player_ready)
        return -ENODEV;

    spin_lock_irqsave(&player.lock, &flags);
    if (!player.path[0]) {
        spin_unlock_irqrestore(&player.lock, flags);
        return -ENODEV;
    }
    if (player.duration_ms && position_ms > player.duration_ms)
        position_ms = player.duration_ms;

    player.seek_ms = position_ms;
    player.seek_byte = 0;
    if (player.duration_ms) {
        /* bytes/ms from the real file size, not the nominal bitrate;
         * the product stays in 32 bits for any plausible track. */
        uint32_t bytes_per_ms = player.size_bytes / player.duration_ms;
        player.seek_byte = bytes_per_ms * position_ms;
    }
    if (player.seek_byte >= player.size_bytes)
        player.seek_byte = player.size_bytes > 2048u
            ? player.size_bytes - 2048u : 0;
    player.command = PLAYER_CMD_SEEK;
    spin_unlock_irqrestore(&player.lock, flags);

    ac97_flush();
    return 0;
}

void player_status(player_status_t* out)
{
    uint32_t flags;

    if (!out)
        return;

    spin_lock_irqsave(&player.lock, &flags);
    out->state = player.state;
    out->position_ms = player.position_ms;
    out->duration_ms = player.duration_ms;
    out->bitrate_kbps = player.bitrate_kbps;
    out->error = player.error;
    memcpy(out->path, player.path, sizeof(out->path));
    spin_unlock_irqrestore(&player.lock, flags);
}
