/*
 * music.c - MP3 player app for JexOS
 *
 * Purpose: Prove the whole audio path end to end under a real UI: enumerate
 *          the current directory, list playable tracks, and drive the
 *          background player while the shell keeps rendering.
 *
 * Design: The app deliberately does not use lg_ui widgets for the list or the
 *          transport.  A scrolling list and a seekable progress bar have no
 *          widget yet, and inventing one before the behaviour is proven would
 *          freeze a half-understood API.  The drawing is direct libgfx
 *          primitives; the player service owns every blocking call.
 *
 *          Redraw strategy: a full render when something structural changes
 *          (selection, track, play state) and a small progress-only repaint on
 *          a timer, so a full-screen blit never competes with decoding.
 *
 * Thread-safety: Shell task only.  The decoder lives in the player task on
 *          CPU 1, so audio keeps flowing while this task draws or waits for
 *          input.
 */

#include "apps.h"

#ifdef JEXOS_GFX

#define pr_fmt(fmt) "[MUSIC] " fmt
#include "kernel/printk.h"
#include "libgfx.h"
#include "gfx.h"
#include "input.h"
#include "mouse.h"
#include "player.h"
#include "jexfs.h"
#include "timer.h"
#include "string.h"
#include <jexos/errno.h>

#define MUSIC_MAX_TRACKS 32

#define MUSIC_HEADER_H   40
#define MUSIC_MARGIN     12
#define MUSIC_LIST_X     12
#define MUSIC_LIST_Y     52
#define MUSIC_LIST_W     356
#define MUSIC_LIST_H     372
#define MUSIC_ROW_H      26
#define MUSIC_LIST_PAD   4
#define MUSIC_LIST_ROWS  ((MUSIC_LIST_H - MUSIC_LIST_PAD * 2) / MUSIC_ROW_H)

#define MUSIC_PANEL_X    380
#define MUSIC_PANEL_Y    52
#define MUSIC_PANEL_W    248
#define MUSIC_PANEL_H    372
#define MUSIC_PANEL_PAD  12

#define MUSIC_LABEL_Y    (MUSIC_PANEL_Y + 12)
#define MUSIC_TITLE_Y    (MUSIC_PANEL_Y + 36)
#define MUSIC_STATE_Y    (MUSIC_PANEL_Y + 60)
#define MUSIC_BAR_X      (MUSIC_PANEL_X + MUSIC_PANEL_PAD)
#define MUSIC_BAR_Y      (MUSIC_PANEL_Y + 116)
#define MUSIC_BAR_W      (MUSIC_PANEL_W - MUSIC_PANEL_PAD * 2)
#define MUSIC_BAR_H      18
#define MUSIC_TIME_Y     (MUSIC_BAR_Y + MUSIC_BAR_H + 6)

#define MUSIC_BTN_W      104
#define MUSIC_BTN_H      32
#define MUSIC_BTN_X1     (MUSIC_PANEL_X + MUSIC_PANEL_PAD)
#define MUSIC_BTN_X2     (MUSIC_BTN_X1 + MUSIC_BTN_W + 16)
#define MUSIC_BTN_Y1     (MUSIC_PANEL_Y + 200)
#define MUSIC_BTN_Y2     (MUSIC_BTN_Y1 + MUSIC_BTN_H + 14)

#define MUSIC_FOOTER_Y   440

#define MUSIC_NAME_CHARS 30
#define MUSIC_REDRAW_TICKS 20     /* 200 ms at the 100 Hz PIT */

#define MUSIC_DEFAULT_KBPS 96

typedef struct music_track {
    char     name[JEXFS_NAME_MAX];
    uint32_t size_bytes;
} music_track_t;

typedef struct music_state {
    const gfx_info_t* info;
    lg_surface_t surface;
    lg_theme_t theme;

    music_track_t tracks[MUSIC_MAX_TRACKS];
    int track_count;

    int selected;
    int scroll;
    int playing;
    int left_down;
    int running;

    player_status_t status;
    uint32_t last_redraw;
    uint32_t last_drawn_position;
    player_state_t last_drawn_state;
} music_state_t;

static music_state_t music;

/* ------------------------------------------------------------------ */
/* Small text helpers (libgfx has no printf)                          */
/* ------------------------------------------------------------------ */

static void format_time(uint32_t ms, char* out)
{
    uint32_t seconds = ms / 1000u;
    uint32_t minutes = seconds / 60u;
    uint32_t rest = seconds % 60u;

    int pos = 0;
    if (minutes >= 10u)
        out[pos++] = (char)('0' + (minutes / 10u) % 10u);
    out[pos++] = (char)('0' + minutes % 10u);
    out[pos++] = ':';
    out[pos++] = (char)('0' + rest / 10u);
    out[pos++] = (char)('0' + rest % 10u);
    out[pos] = '\0';
}

static void format_size(uint32_t bytes, char* out)
{
    uint32_t kb = bytes / 1024u;
    uint32_t whole = kb;
    uint32_t part = 0;

    /* Show one decimal for sub-megabyte files, whole MB above, because a
     * track list only needs a rough idea of length. */
    if (kb >= 1024u) {
        whole = kb / 1024u;
        part = (kb % 1024u) * 10u / 1024u;
    }

    int pos = 0;
    char digits[12];
    int count = 0;

    if (whole == 0) {
        digits[count++] = '0';
    } else {
        while (whole && count < (int)sizeof(digits)) {
            digits[count++] = (char)('0' + whole % 10u);
            whole /= 10u;
        }
    }
    while (count > 0)
        out[pos++] = digits[--count];

    if (kb < 1024u) {
        out[pos++] = ' ';
        out[pos++] = 'K';
        out[pos++] = 'B';
    } else {
        out[pos++] = '.';
        out[pos++] = (char)('0' + part);
        out[pos++] = ' ';
        out[pos++] = 'M';
        out[pos++] = 'B';
    }
    out[pos] = '\0';
}

/* Copy at most max_chars into dst, adding an ellipsis when trimmed. */
static void fit_text(char* dst, const char* src, int max_chars)
{
    int len = 0;
    while (src[len] && len < JEXFS_NAME_MAX - 1)
        len++;

    if (len <= max_chars) {
        for (int index = 0; index < len; index++)
            dst[index] = src[index];
        dst[len] = '\0';
        return;
    }

    for (int index = 0; index < max_chars - 3; index++)
        dst[index] = src[index];
    dst[max_chars - 3] = '.';
    dst[max_chars - 2] = '.';
    dst[max_chars - 1] = '.';
    dst[max_chars] = '\0';
}

static int has_mp3_suffix(const char* name)
{
    int len = 0;
    while (name[len])
        len++;
    if (len < 4)
        return 0;

    char a = name[len - 3];
    char b = name[len - 2];
    char c = name[len - 1];
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return name[len - 4] == '.' && a == 'm' && b == 'p' && c == '3';
}

/* ------------------------------------------------------------------ */
/* Enumeration                                                        */
/* ------------------------------------------------------------------ */

static int music_scan(void)
{
    uint32_t offset = 0;
    uint32_t dir_inode = cwd_inode;
    jexfs_dirent_t entry;
    int rc;

    music.track_count = 0;

    while ((rc = jexfs_readdir(dir_inode, &offset, &entry)) == 1) {
        if (entry.type != JEXFS_DIRENT_FILE)
            continue;
        if (!has_mp3_suffix(entry.name))
            continue;
        if (music.track_count >= MUSIC_MAX_TRACKS)
            break;

        music_track_t* track = &music.tracks[music.track_count++];
        memcpy(track->name, entry.name, JEXFS_NAME_MAX);
        track->name[JEXFS_NAME_MAX - 1] = '\0';
        track->size_bytes = entry.size;
    }

    /* readdir order is on-disk order, which depends on how the image was
     * built.  Sort so the list is stable across images and the test can
     * point at a specific row by name. */
    for (int i = 1; i < music.track_count; i++) {
        music_track_t hold = music.tracks[i];
        int j = i - 1;
        while (j >= 0 && strcmp(music.tracks[j].name, hold.name) > 0) {
            music.tracks[j + 1] = music.tracks[j];
            j--;
        }
        music.tracks[j + 1] = hold;
    }

    pr_serial("MUSIC tracks=%d rc=%d\n", music.track_count, rc);
    for (int i = 0; i < music.track_count; i++)
        pr_serial("MUSIC track %d %s\n", i, music.tracks[i].name);

    return rc < 0 ? rc : music.track_count;
}

/* ------------------------------------------------------------------ */
/* Drawing                                                            */
/* ------------------------------------------------------------------ */

static int music_row_top(int row)
{
    return MUSIC_LIST_Y + MUSIC_LIST_PAD + (row - music.scroll) * MUSIC_ROW_H;
}

static void music_draw_header(void)
{
    lg_surface_fill_rect(&music.surface, 0, 0, music.info->width,
                         MUSIC_HEADER_H, music.theme.title);
    lg_surface_text(&music.surface, MUSIC_MARGIN, 12, "JexOS Music",
                    music.theme.title_text);

    char count[24];
    int pos = 0;
    char digits[8];
    int n = 0;
    int value = music.track_count;
    if (value == 0) {
        digits[n++] = '0';
    } else {
        while (value && n < (int)sizeof(digits)) {
            digits[n++] = (char)('0' + value % 10);
            value /= 10;
        }
    }
    while (n > 0)
        count[pos++] = digits[--n];
    count[pos++] = ' ';
    count[pos++] = 't';
    count[pos++] = 'r';
    count[pos++] = 'k';
    count[pos++] = '\0';

    int32_t width = lg_text_width(count);
    lg_surface_text(&music.surface, (int32_t)music.info->width - width - MUSIC_MARGIN,
                    12, count, music.theme.title_text);
}

static void music_draw_list(void)
{
    lg_surface_fill_rect(&music.surface, MUSIC_LIST_X, MUSIC_LIST_Y,
                         MUSIC_LIST_W, MUSIC_LIST_H, music.theme.field);
    lg_surface_rect(&music.surface, MUSIC_LIST_X, MUSIC_LIST_Y,
                    MUSIC_LIST_W, MUSIC_LIST_H, music.theme.border);

    if (music.track_count == 0) {
        lg_surface_text(&music.surface, MUSIC_LIST_X + 12,
                        MUSIC_LIST_Y + 16, "No MP3 files in this directory.",
                        music.theme.text);
        return;
    }

    for (int row = 0; row < MUSIC_LIST_ROWS; row++) {
        int index = music.scroll + row;
        if (index >= music.track_count)
            break;

        int top = music_row_top(index);
        int is_selected = index == music.selected;
        int is_playing = index == music.playing;

        if (is_selected) {
            lg_surface_fill_rect(&music.surface, MUSIC_LIST_X + 1, top,
                                 MUSIC_LIST_W - 2, MUSIC_ROW_H,
                                 music.theme.highlight);
        }

        lg_color_t name_color = is_selected ? music.theme.highlight_text
                                            : music.theme.text;
        lg_color_t size_color = is_selected ? music.theme.highlight_text
                                            : music.theme.text;

        int text_y = top + (MUSIC_ROW_H - LG_GLYPH_H) / 2;

        char marker[3];
        marker[0] = is_playing ? '>' : ' ';
        marker[1] = ' ';
        marker[2] = '\0';
        lg_surface_text(&music.surface, MUSIC_LIST_X + 8, text_y, marker,
                        name_color);

        char label[MUSIC_NAME_CHARS + 1];
        fit_text(label, music.tracks[index].name, MUSIC_NAME_CHARS);
        lg_surface_text(&music.surface, MUSIC_LIST_X + 24, text_y, label,
                        name_color);

        char size[16];
        format_size(music.tracks[index].size_bytes, size);
        int32_t width = lg_text_width(size);
        lg_surface_text(&music.surface,
                        MUSIC_LIST_X + MUSIC_LIST_W - width - 8,
                        text_y, size, size_color);
    }
}

static const char* music_state_label(void)
{
    switch (music.status.state) {
    case PLAYER_STATE_PLAYING:
        return "Playing";
    case PLAYER_STATE_PAUSED:
        return "Paused";
    case PLAYER_STATE_ERROR:
        return "Error";
    default:
        return "Stopped";
    }
}

static void music_draw_progress(void)
{
    /* Wipe the dynamic block only: state, bar and times.  The title above it
     * is static until a track change, which triggers a full render. */
    int32_t block_y = MUSIC_STATE_Y - 4;
    int32_t block_h = (MUSIC_TIME_Y + LG_GLYPH_H + 4) - block_y;
    lg_surface_fill_rect(&music.surface, MUSIC_PANEL_X + 1, block_y,
                         MUSIC_PANEL_W - 2, block_h, music.theme.window);

    lg_surface_text(&music.surface, MUSIC_PANEL_X + MUSIC_PANEL_PAD,
                    MUSIC_STATE_Y, music_state_label(), music.theme.title_text);

    lg_surface_fill_rect(&music.surface, MUSIC_BAR_X, MUSIC_BAR_Y,
                         MUSIC_BAR_W, MUSIC_BAR_H,
                         LG_RGB(0x18, 0x1C, 0x20));
    lg_surface_rect(&music.surface, MUSIC_BAR_X, MUSIC_BAR_Y,
                    MUSIC_BAR_W, MUSIC_BAR_H, music.theme.border);

    uint32_t duration = music.status.duration_ms;
    uint32_t position = music.status.position_ms;
    if (duration) {
        if (position > duration)
            position = duration;
        int32_t fill = (int32_t)((uint32_t)(MUSIC_BAR_W - 4) * position /
                                 duration);
        if (fill > 0)
            lg_surface_fill_rect(&music.surface, MUSIC_BAR_X + 2,
                                 MUSIC_BAR_Y + 2, fill, MUSIC_BAR_H - 4,
                                 LG_RGB(0x40, 0xB0, 0x60));
    }

    char elapsed[12];
    char total[12];
    format_time(position, elapsed);
    format_time(duration, total);
    lg_surface_text(&music.surface, MUSIC_BAR_X, MUSIC_TIME_Y, elapsed,
                    music.theme.title_text);
    int32_t width = lg_text_width(total);
    lg_surface_text(&music.surface, MUSIC_BAR_X + MUSIC_BAR_W - width,
                    MUSIC_TIME_Y, total, music.theme.title_text);
}

static void music_draw_button(int32_t x, int32_t y, const char* label,
                              int enabled)
{
    lg_surface_fill_rect(&music.surface, x, y, MUSIC_BTN_W, MUSIC_BTN_H,
                         enabled ? music.theme.face
                                 : LG_RGB(0x70, 0x78, 0x80));
    lg_surface_rect(&music.surface, x, y, MUSIC_BTN_W, MUSIC_BTN_H,
                    music.theme.border);
    int32_t width = lg_text_width(label);
    lg_surface_text(&music.surface, x + (MUSIC_BTN_W - width) / 2,
                    y + (MUSIC_BTN_H - LG_GLYPH_H) / 2, label,
                    enabled ? music.theme.text : music.theme.text_disabled);
}

static void music_draw_panel(void)
{
    lg_surface_fill_rect(&music.surface, MUSIC_PANEL_X, MUSIC_PANEL_Y,
                         MUSIC_PANEL_W, MUSIC_PANEL_H, music.theme.window);
    lg_surface_rect(&music.surface, MUSIC_PANEL_X, MUSIC_PANEL_Y,
                    MUSIC_PANEL_W, MUSIC_PANEL_H, music.theme.border);

    lg_surface_text(&music.surface, MUSIC_PANEL_X + MUSIC_PANEL_PAD,
                    MUSIC_LABEL_Y, "NOW PLAYING", LG_RGB(0xA0, 0xA8, 0xB0));

    const char* title = "(nothing selected)";
    if (music.playing >= 0 && music.playing < music.track_count)
        title = music.tracks[music.playing].name;
    else if (music.selected >= 0 && music.selected < music.track_count)
        title = music.tracks[music.selected].name;

    char fitted[MUSIC_NAME_CHARS + 1];
    fit_text(fitted, title, MUSIC_NAME_CHARS);
    lg_surface_text(&music.surface, MUSIC_PANEL_X + MUSIC_PANEL_PAD,
                    MUSIC_TITLE_Y, fitted, music.theme.title_text);

    music_draw_progress();

    int has_selection = music.selected >= 0 && music.selected < music.track_count;
    const char* toggle = "Play";
    if (music.status.state == PLAYER_STATE_PLAYING)
        toggle = "Pause";
    else if (music.status.state == PLAYER_STATE_PAUSED)
        toggle = "Resume";
    music_draw_button(MUSIC_BTN_X1, MUSIC_BTN_Y1, toggle, has_selection);
    music_draw_button(MUSIC_BTN_X2, MUSIC_BTN_Y1, "Stop",
                      music.status.state != PLAYER_STATE_IDLE);
    music_draw_button(MUSIC_BTN_X1, MUSIC_BTN_Y2, "-10s", has_selection);
    music_draw_button(MUSIC_BTN_X2, MUSIC_BTN_Y2, "+10s", has_selection);
}

static void music_draw_footer(void)
{
    lg_surface_text(&music.surface, MUSIC_MARGIN, MUSIC_FOOTER_Y,
                    "Up/Down select   Enter play   Space pause   "
                    "S stop   Esc quit",
                    LG_RGB(0xA0, 0xA8, 0xB0));
}

static void music_refresh_status(void)
{
    player_status(&music.status);
}

static void music_render(void)
{
    music_refresh_status();

    mouse_suspend();
    lg_surface_clear(&music.surface, music.theme.window);
    music_draw_header();
    music_draw_list();
    music_draw_panel();
    music_draw_footer();
    mouse_resume();

    music.last_drawn_position = music.status.position_ms;
    music.last_drawn_state = music.status.state;
}

/* Repaint only what a progress tick can change. */
static void music_render_tick(void)
{
    music_refresh_status();

    if (music.status.position_ms == music.last_drawn_position &&
        music.status.state == music.last_drawn_state)
        return;

    mouse_suspend();
    music_draw_progress();
    mouse_resume();

    music.last_drawn_position = music.status.position_ms;
    music.last_drawn_state = music.status.state;
}

/* ------------------------------------------------------------------ */
/* Commands                                                           */
/* ------------------------------------------------------------------ */

static void music_log_selection(void)
{
    if (music.selected < 0 || music.selected >= music.track_count)
        return;
    pr_serial("MUSIC select index=%d name=%s\n", music.selected,
              music.tracks[music.selected].name);
}

static void music_select(int index)
{
    if (index < 0 || index >= music.track_count)
        return;
    music.selected = index;
    if (index < music.scroll)
        music.scroll = index;
    if (index >= music.scroll + MUSIC_LIST_ROWS)
        music.scroll = index - MUSIC_LIST_ROWS + 1;
    music_log_selection();
}

static void music_play_selected(void)
{
    if (music.selected < 0 || music.selected >= music.track_count)
        return;

    music_track_t* track = &music.tracks[music.selected];
    int rc = player_open(track->name, track->size_bytes, MUSIC_DEFAULT_KBPS);
    pr_serial("MUSIC play path=%s rc=%d\n", track->name, rc);
    if (rc == 0) {
        music.playing = music.selected;
        music.last_drawn_state = PLAYER_STATE_ERROR;   /* force a repaint */
    }
}

static void music_toggle_pause(void)
{
    int rc = player_toggle_pause();
    if (rc == 0) {
        music.status.state = (music.status.state == PLAYER_STATE_PAUSED)
            ? PLAYER_STATE_PLAYING : PLAYER_STATE_PAUSED;
        music.last_drawn_state = PLAYER_STATE_ERROR;   /* force a repaint */
        pr_serial("MUSIC toggle state=%d\n", music.status.state);
    }
}

static void music_stop(void)
{
    int rc = player_stop();
    if (rc == 0) {
        music.last_drawn_state = PLAYER_STATE_ERROR;   /* force a repaint */
        pr_serial("MUSIC stop\n");
    }
}

static void music_seek_relative(int32_t delta_ms)
{
    if (music.playing < 0)
        return;

    int32_t target = (int32_t)music.status.position_ms + delta_ms;
    if (target < 0)
        target = 0;

    int rc = player_seek_ms((uint32_t)target);
    if (rc == 0) {
        music.last_drawn_state = PLAYER_STATE_ERROR;   /* force a repaint */
        pr_serial("MUSIC seek ms=%d\n", target);
    }
}

/* ------------------------------------------------------------------ */
/* Input                                                              */
/* ------------------------------------------------------------------ */

static int in_rect(int32_t x, int32_t y, int32_t rx, int32_t ry,
                   int32_t rw, int32_t rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void music_click(int32_t x, int32_t y)
{
    if (x >= MUSIC_LIST_X && x < MUSIC_LIST_X + MUSIC_LIST_W &&
        y >= MUSIC_LIST_Y && y < MUSIC_LIST_Y + MUSIC_LIST_H) {
        int row = (y - (MUSIC_LIST_Y + MUSIC_LIST_PAD)) / MUSIC_ROW_H;
        int index = music.scroll + row;
        if (row >= 0 && index < music.track_count) {
            music_select(index);
            music_render();
        }
        return;
    }

    if (in_rect(x, y, MUSIC_BTN_X1, MUSIC_BTN_Y1, MUSIC_BTN_W, MUSIC_BTN_H)) {
        /* One button for both directions: clicking it while a track is
         * loaded pauses, and only a stopped/idle player starts anew.
         * Treating it as "Play" during playback silently restarted the
         * track from zero, which looked like a seek that lost its place. */
        if (music.status.state == PLAYER_STATE_PLAYING ||
            music.status.state == PLAYER_STATE_PAUSED)
            music_toggle_pause();
        else
            music_play_selected();
        music_render();
        return;
    }

    if (in_rect(x, y, MUSIC_BTN_X2, MUSIC_BTN_Y1, MUSIC_BTN_W, MUSIC_BTN_H)) {
        music_stop();
        music_render();
        return;
    }

    if (in_rect(x, y, MUSIC_BTN_X1, MUSIC_BTN_Y2, MUSIC_BTN_W, MUSIC_BTN_H)) {
        music_seek_relative(-10000);
        music_render();
        return;
    }

    if (in_rect(x, y, MUSIC_BTN_X2, MUSIC_BTN_Y2, MUSIC_BTN_W, MUSIC_BTN_H)) {
        music_seek_relative(10000);
        music_render();
        return;
    }

    if (x >= MUSIC_BAR_X && x < MUSIC_BAR_X + MUSIC_BAR_W &&
        y >= MUSIC_BAR_Y && y < MUSIC_BAR_Y + MUSIC_BAR_H &&
        music.status.duration_ms) {
        uint32_t fraction = (uint32_t)(x - MUSIC_BAR_X);
        uint32_t target = music.status.duration_ms * fraction /
                          (uint32_t)MUSIC_BAR_W;
        int rc = player_seek_ms(target);
        if (rc == 0) {
            music.last_drawn_state = PLAYER_STATE_ERROR;   /* repaint */
            pr_serial("MUSIC seek ms=%d\n", (int)target);
        }
        music_render();
    }
}

static void music_handle_key(const input_event_t* event)
{
    if (!event->pressed)
        return;

    switch (event->key) {
    case LG_KEY_ESCAPE:
    case 'q':
        music.running = 0;
        return;
    case LG_KEY_UP:
        if (music.selected > 0)
            music_select(music.selected - 1);
        music_render();
        return;
    case LG_KEY_DOWN:
        if (music.selected + 1 < music.track_count)
            music_select(music.selected + 1);
        music_render();
        return;
    case LG_KEY_ENTER:
        music_play_selected();
        music_render();
        return;
    case ' ':
        music_toggle_pause();
        music_render();
        return;
    case 's':
    case 'S':
        music_stop();
        music_render();
        return;
    case LG_KEY_LEFT:
        music_seek_relative(-10000);
        music_render();
        return;
    case LG_KEY_RIGHT:
        music_seek_relative(10000);
        music_render();
        return;
    default:
        return;
    }
}

static void music_handle_event(const input_event_t* event)
{
    if (event->type == INPUT_KEY) {
        music_handle_key(event);
    } else if (event->type == INPUT_MOUSE_BUTTON) {
        int left = (event->buttons & INPUT_BUTTON_LEFT) != 0;
        if (left && !music.left_down) {
            music.left_down = 1;
            pr_serial("MUSIC down x=%d y=%d\n", event->x, event->y);
            music_click(event->x, event->y);
        } else if (!left) {
            music.left_down = 0;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Entry point                                                        */
/* ------------------------------------------------------------------ */

static int music_run(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    music.info = gfx_get_info();
    if (!music.info)
        return -EIO;

    music.running = 1;
    music.selected = -1;
    music.playing = -1;
    music.scroll = 0;
    music.left_down = 0;
    music.last_redraw = 0;
    music.last_drawn_position = 0;
    music.last_drawn_state = PLAYER_STATE_IDLE;
    memset(&music.status, 0, sizeof(music.status));
    music.status.state = PLAYER_STATE_IDLE;

    lg_theme_default(&music.theme);

    lg_surface_init(&music.surface, (void*)music.info->lfb,
                    (int32_t)music.info->width, (int32_t)music.info->height,
                    (int32_t)(music.info->pitch >> 2), music.info->red_pos,
                    music.info->green_pos, music.info->blue_pos);

    int rc = music_scan();
    if (rc < 0)
        pr_serial("MUSIC scan failed rc=%d\n", rc);

    if (music.track_count > 0)
        music.selected = 0;

    rc = player_init();
    if (rc < 0) {
        pr_serial("MUSIC player_init failed rc=%d\n", rc);
        /* Still show the list; Play will just fail cleanly. */
    }

    music_refresh_status();
    music_render();
    music.last_redraw = get_ticks();

    pr_serial("MUSIC active\n");

    while (music.running) {
        input_event_t event;
        while (input_poll(&event) == 0)
            music_handle_event(&event);

        uint32_t now = get_ticks();
        if (now - music.last_redraw >= MUSIC_REDRAW_TICKS) {
            music.last_redraw = now;
            music_render_tick();
        }

        sleep(10);
    }

    player_shutdown();

    mouse_suspend();
    mouse_set_cursor(MOUSE_CURSOR_ARROW);
    pr_serial("MUSIC exit\n");
    return 0;
}

const app_desc_t music_app = {
    .name = "music",
    .description = "MP3 player with a scrolling track list",
    .needs_gfx = 1,
    .run = music_run,
};

#endif /* JEXOS_GFX */
