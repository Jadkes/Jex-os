/*
 * doom_sound.c - AC'97 sound effects backend for doomgeneric
 *
 * Purpose: Give Doom its sound effects without an SDL or OPL stack.  DMX
 *          lumps are cached as 8-bit unsigned PCM and mixed on demand into
 *          the AC'97 ring, which is fixed at signed 16-bit stereo 44.1 kHz.
 *
 * Design: Doom calls sound_module->Update() from S_UpdateSounds() once per
 *          frame.  Update() mixes exactly the wall-clock time that has
 *          elapsed since the previous call, so the game's variable frame
 *          rate cannot flood or starve the audio ring.  Resampling is a
 *          16.16 fixed-point nearest-neighbour step; the source lumps are
 *          only 11 kHz, so linear interpolation would buy nothing.
 *
 *          Music is absent: Doom's shareware soundtrack is MUS, which needs
 *          an OPL2 synthesiser.  The music module is a no-op so the engine
 *          still initialises and plays effects.
 *
 * Thread-safety: Doom's task is the only caller; ac97_write() blocks while
 *          the codec ring is full, which is also what paces the mixer.
 */

#define pr_fmt(fmt) "[DOOM] " fmt
#include "kernel/printk.h"

#include "i_sound.h"

#include "ac97.h"
#include "doomgeneric.h"
#include "doomtype.h"
#include "w_wad.h"
#include "z_zone.h"

#define MINIMP3_ONLY_MP3
#include "minimp3.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SFX_MAX_CHANNELS 16
#define MIX_MAX_FRAMES   2048   /* ~46 ms: bounds one Update() burst */

/* i_sound.c binds these when FEATURE_SOUND is defined; normally they live
 * in i_sdlsound.c, which this port does not build. */
int use_libsamplerate = 0;
float libsamplerate_scale = 1.0f;

typedef struct {
    const uint8_t* samples;  /* 8-bit unsigned mono, header stripped */
    uint32_t length;
    uint32_t step;           /* 16.16 source phase increment */
} sfx_cache_t;

typedef struct {
    const sfx_cache_t* sfx;
    uint32_t pos;            /* 16.16 position in sfx->samples */
    int gain_left;           /* 0..256 */
    int gain_right;
    int active;
} sfx_channel_t;

static sfx_channel_t channels[SFX_MAX_CHANNELS];
static boolean sound_ready;
static boolean use_prefix;
static uint32_t mix_budget_us;
static uint32_t last_update_ms;
static int32_t mix_buffer[MIX_MAX_FRAMES * 2];
static int16_t mix_output[MIX_MAX_FRAMES * 2];
static int start_logs;

/* Cache one lump.  The DMX layout matches what the SDL port accepts: a
 * 8-byte header (format, rate, sample count), then 16 leading and 16
 * trailing bytes the DMX library itself ignores. */
static sfx_cache_t* cache_lump(int lumpnum)
{
    if (lumpnum < 0)
        return NULL;

    unsigned int lumplen = W_LumpLength((unsigned int)lumpnum);
    if (lumplen < 8)
        return NULL;

    const uint8_t* data = W_CacheLumpNum(lumpnum, PU_STATIC);
    if (!data || data[0] != 0x03 || data[1] != 0x00) {
        W_ReleaseLumpNum(lumpnum);
        return NULL;
    }

    unsigned int rate = (unsigned int)data[2] | ((unsigned int)data[3] << 8);
    unsigned int length = (unsigned int)data[4] | ((unsigned int)data[5] << 8) |
                          ((unsigned int)data[6] << 16) |
                          ((unsigned int)data[7] << 24);

    if (rate == 0 || length > lumplen - 8 || length <= 32 + 48) {
        W_ReleaseLumpNum(lumpnum);
        return NULL;
    }

    const uint8_t* source = data + 24;
    uint32_t count = length - 32;

    sfx_cache_t* sfx = Z_Malloc(sizeof(*sfx), PU_STATIC, NULL);
    uint8_t* copy = Z_Malloc(count, PU_STATIC, NULL);
    memcpy(copy, source, count);
    sfx->samples = copy;
    sfx->length = count;
    /* 16.16 keeps the 11025 -> 44100 ratio exact (0.25). */
    sfx->step = (uint32_t)(((uint64_t)rate << 16) / AC97_RATE_HZ);

    W_ReleaseLumpNum(lumpnum);
    return sfx;
}

static void get_lump_name(sfxinfo_t* sfx, char* buffer, size_t size)
{
    while (sfx->link)
        sfx = sfx->link;

    if (use_prefix)
        snprintf(buffer, size, "ds%s", sfx->name);
    else
        snprintf(buffer, size, "%s", sfx->name);
}

static boolean dg_sfx_init(boolean use_sfx_prefix)
{
    if (!ac97_present()) {
        pr_err("no AC'97; sound effects disabled\n");
        return false;
    }

    pr_info("sound effects: AC'97 %u Hz\n", ac97_rate());
    use_prefix = use_sfx_prefix;
    memset(channels, 0, sizeof(channels));
    sound_ready = true;
    return true;
}

static void dg_sfx_shutdown(void)
{
    sound_ready = false;
    for (int i = 0; i < SFX_MAX_CHANNELS; i++)
        channels[i].active = 0;
}

static int dg_sfx_lump(sfxinfo_t* sfx)
{
    char name[9];
    get_lump_name(sfx, name, sizeof(name));
    return W_GetNumForName(name);
}

/* Resolve every effect once, so the first shotgun blast does not hitch on
 * a 40 KB lump read and rate conversion. */
static void dg_sfx_precache(sfxinfo_t* sounds, int num_sounds)
{
    if (!sound_ready)
        return;

    char name[9];
    int cached = 0;
    for (int i = 1; i < num_sounds; i++) {
        if (sounds[i].driver_data)
            continue;
        get_lump_name(&sounds[i], name, sizeof(name));
        int lump = W_CheckNumForName(name);
        if (lump >= 0) {
            sounds[i].driver_data = cache_lump(lump);
            if (sounds[i].driver_data)
                cached++;
        }
    }
    pr_info("cached %d of %d sound effects\n", cached, num_sounds - 1);

    for (int i = 1; i < num_sounds; i++)
        if (sounds[i].link && !sounds[i].driver_data)
            sounds[i].driver_data = sounds[i].link->driver_data;
}

static void dg_sfx_update_params(int channel, int vol, int sep)
{
    if (channel < 0 || channel >= SFX_MAX_CHANNELS)
        return;
    if (vol < 0) vol = 0;
    if (vol > 127) vol = 127;
    if (sep < 0) sep = 0;
    if (sep > 254) sep = 254;

    channels[channel].gain_left = ((254 - sep) * vol * 256) / (127 * 254);
    channels[channel].gain_right = (sep * vol * 256) / (127 * 254);
}

static int dg_sfx_start(sfxinfo_t* sfxinfo, int channel, int vol, int sep)
{
    if (!sound_ready || channel < 0 || channel >= SFX_MAX_CHANNELS)
        return -1;

    const sfx_cache_t* sfx = sfxinfo->driver_data;
    if (!sfx)
        return -1;

    channels[channel].sfx = sfx;
    channels[channel].pos = 0;
    channels[channel].active = 1;
    dg_sfx_update_params(channel, vol, sep);

    /* Proves the WAD lump, mixer and AC'97 path all met, which a headless
     * test can check without listening. */
    if (start_logs < 4)
        pr_info("sfx start %s\n", sfxinfo->name);
    start_logs++;
    return channel;
}

static void dg_sfx_stop(int channel)
{
    if (channel >= 0 && channel < SFX_MAX_CHANNELS)
        channels[channel].active = 0;
}

static boolean dg_sfx_playing(int channel)
{
    if (channel < 0 || channel >= SFX_MAX_CHANNELS)
        return false;
    return channels[channel].active;
}

/* ---- Music: build-time-rendered MP3 tracks ---------------------------
 * The IWAD only carries MUS scores, so the Makefile renders them through
 * fluidsynth into mono MP3s at /doom-<lump>.mp3.  Decoding is pull-based:
 * the mixer asks for samples and the decoder produces them, so music and
 * effects share one AC'97 writer with no second task and no ring of their
 * own.  The decoder state is static because minimp3's workspace is ~17 KB. */

#define MUSIC_IN_BYTES          16384
#define MUSIC_REFILL_THRESHOLD  4096

static FILE* music_file;
static mp3dec_t music_decoder;
static uint8_t music_input[MUSIC_IN_BYTES];
static int16_t music_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
static int music_input_bytes;
static int music_eof;
static int music_frames;
static int music_cursor;
static int music_looping;
static int music_paused;
static int music_active;
static int music_gain = 128;
static char music_name[16];

/* S_StartMusic() knows the lump name; the music-module API does not pass it
 * through RegisterSong(), so the engine calls this one-line hook first. */
void DG_SetMusicName(const char* name)
{
    if (!name) {
        music_name[0] = '\0';
        return;
    }
    snprintf(music_name, sizeof(music_name), "%s", name);
}

static void music_close(void)
{
    if (music_file)
        fclose(music_file);
    music_file = NULL;
    music_active = 0;
    music_input_bytes = 0;
    music_eof = 0;
    music_frames = music_cursor = 0;
}

static int music_next_frame(void)
{
    for (int restarts = 0; restarts <= (music_looping ? 1 : 0); restarts++) {
        for (;;) {
            if (music_input_bytes < MUSIC_REFILL_THRESHOLD && !music_eof) {
                size_t got = fread(music_input + music_input_bytes, 1,
                                   sizeof(music_input) - (size_t)music_input_bytes,
                                   music_file);
                if (got == 0)
                    music_eof = 1;
                else
                    music_input_bytes += (int)got;
            }

            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(&music_decoder, music_input,
                                              music_input_bytes, music_pcm,
                                              &info);

            if (info.frame_bytes > 0) {
                music_input_bytes -= info.frame_bytes;
                memmove(music_input, music_input + info.frame_bytes,
                        (size_t)music_input_bytes);
            }

            if (samples > 0) {
                if (info.channels == 1) {
                    for (int i = samples - 1; i >= 0; i--) {
                        music_pcm[i * 2] = music_pcm[i];
                        music_pcm[i * 2 + 1] = music_pcm[i];
                    }
                }
                music_frames = samples;
                music_cursor = 0;
                return 1;
            }

            if (info.frame_bytes == 0 && music_eof && music_input_bytes == 0)
                break;   /* clean end (or an unreadable tail) */

            /* A garbage tail with no sync word would spin forever: drop a
             * byte at a time once the file is exhausted, as mp3.c does. */
            if (info.frame_bytes == 0 && music_eof && music_input_bytes > 0) {
                music_input_bytes--;
                memmove(music_input, music_input + 1, (size_t)music_input_bytes);
            }
        }

        if (!music_looping || !music_file)
            break;

        if (fseek(music_file, 0, SEEK_SET) != 0)
            break;
        mp3dec_init(&music_decoder);
        music_input_bytes = 0;
        music_eof = 0;
    }

    music_active = 0;
    return 0;
}

static void music_mix(uint32_t frames)
{
    if (!music_active || music_paused)
        return;

    uint32_t done = 0;
    while (done < frames) {
        if (music_cursor >= music_frames && !music_next_frame())
            return;

        uint32_t take = frames - done;
        if (take > (uint32_t)(music_frames - music_cursor))
            take = (uint32_t)(music_frames - music_cursor);

        for (uint32_t i = 0; i < take; i++) {
            int32_t left = music_pcm[(music_cursor + (int)i) * 2];
            int32_t right = music_pcm[(music_cursor + (int)i) * 2 + 1];
            mix_buffer[(done + i) * 2] += (left * music_gain) >> 8;
            mix_buffer[(done + i) * 2 + 1] += (right * music_gain) >> 8;
        }
        done += take;
        music_cursor += (int)take;
    }
}

/* Mix @p frames of every active channel into one stereophonic buffer. */
static void mix_and_queue(uint32_t frames)
{
    memset(mix_buffer, 0, frames * 2 * sizeof(int16_t));

    for (int c = 0; c < SFX_MAX_CHANNELS; c++) {
        sfx_channel_t* channel = &channels[c];
        if (!channel->active)
            continue;

        const sfx_cache_t* sfx = channel->sfx;
        uint32_t pos = channel->pos;

        for (uint32_t i = 0; i < frames; i++) {
            uint32_t index = pos >> 16;
            if (index >= sfx->length) {
                channel->active = 0;
                break;
            }

            int32_t sample = ((int32_t)sfx->samples[index] - 128) << 8;
            mix_buffer[i * 2] += (sample * channel->gain_left) >> 8;
            mix_buffer[i * 2 + 1] += (sample * channel->gain_right) >> 8;
            pos += sfx->step;
        }
        channel->pos = pos;
    }

    music_mix(frames);

    /* Two dozen effects plus a full-scale track can add past 16 bits; clamp
     * once here instead of letting the codec wrap the waveform. */
    for (uint32_t i = 0; i < frames * 2; i++) {
        int32_t sample = mix_buffer[i];
        if (sample > 32767)
            sample = 32767;
        else if (sample < -32768)
            sample = -32768;
        mix_output[i] = (int16_t)sample;
    }

    ac97_write(mix_output, frames * 2 * sizeof(int16_t));
}

static void dg_sfx_update(void)
{
    uint32_t now = DG_GetTicksMs();
    uint32_t elapsed = now - last_update_ms;
    last_update_ms = now;

    /* A pause longer than the codec ring can hold would otherwise be paid
     * back as one huge burst; drop it. */
    if (elapsed > 100)
        elapsed = 100;

    mix_budget_us += elapsed * 1000u;
    uint32_t frames = (uint32_t)(((uint64_t)mix_budget_us * AC97_RATE_HZ) / 1000000u);
    if (frames > MIX_MAX_FRAMES)
        frames = MIX_MAX_FRAMES;

    mix_budget_us -= (uint32_t)(((uint64_t)frames * 1000000u) / AC97_RATE_HZ);
    if (frames)
        mix_and_queue(frames);
}

sound_module_t DG_sound_module = {
    .sound_devices = (snddevice_t[]){ SNDDEVICE_SB },
    .num_sound_devices = 1,
    .Init = dg_sfx_init,
    .Shutdown = dg_sfx_shutdown,
    .GetSfxLumpNum = dg_sfx_lump,
    .Update = dg_sfx_update,
    .UpdateSoundParams = dg_sfx_update_params,
    .StartSound = dg_sfx_start,
    .StopSound = dg_sfx_stop,
    .SoundIsPlaying = dg_sfx_playing,
    .CacheSounds = dg_sfx_precache,
};

/* ---- Music module ------------------------------------------------- */

static boolean music_init(void) { return true; }
static void music_shutdown(void) { music_close(); }

static void music_volume(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 127) volume = 127;
    music_gain = (volume * 256) / 127;
}

static void music_pause(void) { music_paused = 1; }
static void music_resume(void) { music_paused = 0; }

static void* music_register(void* data, int len)
{
    (void)len;
    return data;   /* the name arrives through DG_SetMusicName() */
}

static void music_unregister(void* handle)
{
    (void)handle;
    /* The engine frees the MUS lump; the MP3 is reused via its name. */
}

static void music_play(void* handle, boolean looping)
{
    (void)handle;

    music_close();
    music_looping = looping ? 1 : 0;
    music_paused = 0;

    char path[32];
    snprintf(path, sizeof(path), "/doom-d_%s.mp3", music_name);
    music_file = fopen(path, "rb");
    if (!music_file) {
        pr_info("music missing %s\n", path);
        return;
    }

    mp3dec_init(&music_decoder);
    music_active = 1;
    pr_info("music %s\n", music_name);
}

static void music_stop(void) { music_close(); }
static boolean music_playing(void) { return music_active && music_file != NULL; }
static void music_poll(void) { }

music_module_t DG_music_module = {
    .sound_devices = (snddevice_t[]){ SNDDEVICE_SB },
    .num_sound_devices = 1,
    .Init = music_init,
    .Shutdown = music_shutdown,
    .SetMusicVolume = music_volume,
    .PauseMusic = music_pause,
    .ResumeMusic = music_resume,
    .RegisterSong = music_register,
    .UnRegisterSong = music_unregister,
    .PlaySong = music_play,
    .StopSong = music_stop,
    .MusicIsPlaying = music_playing,
    .Poll = music_poll,
};
