/*
 * apps.c - Built-in graphics application registry
 *
 * Purpose: Map shell command names to app entry points and own the graphics
 *          mode transition, so individual apps only draw and read input.
 *
 * Design: A static descriptor table keeps lookup allocation-free.  Apps are
 *          compiled only in JEXOS_GFX flavors; the text-only kernel pays
 *          nothing for the registry.
 */

#include "apps.h"

#ifdef JEXOS_GFX

#define pr_fmt(fmt) "[APPS] " fmt
#include "kernel/printk.h"
#include "gfx_mode.h"
#include "input.h"
#include "keyboard.h"
#include "mouse.h"
#include <jexos/errno.h>

#define APP_NAME_MAX 32

static const app_desc_t* const app_table[] = {
    &paint_app,
    &demo_app,
    &music_app,
#ifdef JEXOS_DOOM
    &doom_app,
#endif
};

#define APP_COUNT ((int)(sizeof(app_table) / sizeof(app_table[0])))

const app_desc_t* app_at(int index)
{
    if (index < 0 || index >= APP_COUNT)
        return 0;
    return app_table[index];
}

const app_desc_t* app_lookup(const char* name)
{
    if (!name || !name[0])
        return 0;

    for (int index = 0; index < APP_COUNT; index++) {
        const char* candidate = app_table[index]->name;
        int offset = 0;
        while (candidate[offset] && candidate[offset] == name[offset])
            offset++;
        if (candidate[offset] == '\0' && name[offset] == '\0')
            return app_table[index];
    }
    return 0;
}

const app_desc_t* app_lookup_line(const char* line)
{
    char name[APP_NAME_MAX];
    int read = 0;
    int write = 0;

    if (!line)
        return 0;

    while (line[read] == ' ')
        read++;
    while (line[read] && line[read] != ' ' && write < APP_NAME_MAX - 1)
        name[write++] = line[read++];
    name[write] = '\0';

    return app_lookup(name);
}

int app_launch(const app_desc_t* app, int argc, char** argv)
{
    if (!app || !app->run)
        return -EINVAL;

    pr_serial("APP launch name=%s gfx=%d\n", app->name, app->needs_gfx);

    if (app->needs_gfx) {
        int ret = gfx_mode_enter();
        if (ret) {
            pr_serial("APP exit name=%s status=%d\n", app->name, ret);
            return ret;
        }

        /* The shell may have queued the newline that launched us. */
        mouse_suspend();
        input_flush();
        keyboard_flush();
    }

    int status = app->run(argc, argv);

    if (app->needs_gfx) {
        mouse_suspend();
        int ret = gfx_mode_leave();
        input_flush();
        keyboard_flush();
        if (ret && status == 0)
            status = ret;
    }

    pr_serial("APP exit name=%s status=%d\n", app->name, status);
    return status;
}

#endif /* JEXOS_GFX */
