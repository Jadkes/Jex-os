/*
 * apps.h - Graphics application registry
 *
 * Purpose: Let the shell launch built-in graphics apps by name without
 *          growing another branch in execute_command().  Each app exports a
 *          descriptor; the registry owns name lookup and the text/graphics
 *          mode transition around the app entry point.
 *
 * Thread-safety: Lookup is read-only after boot.  app_launch() changes video
 *          mode and must run on the task that owns the shell.
 */

#ifndef APPS_H
#define APPS_H

#ifdef JEXOS_GFX

typedef struct app_desc {
    const char* name;
    const char* description;
    int needs_gfx;
    int (*run)(int argc, char** argv);
} app_desc_t;

/**
 * app_lookup - Find an app by exact name
 * @return Descriptor, or NULL when the name is not registered.
 */
const app_desc_t* app_lookup(const char* name);

/**
 * app_lookup_line - Find an app from the first token of a shell line
 *
 * Lets "paint" and "paint foo" both resolve while leaving the existing
 * command parser untouched for non-app commands.
 */
const app_desc_t* app_lookup_line(const char* line);

/**
 * app_launch - Run an app inside the required video mode
 *
 * Enters graphics mode when the descriptor asks for it, flushes stale input
 * on both sides, runs the entry point, and always restores the text console.
 */
int app_launch(const app_desc_t* app, int argc, char** argv);

/** Registry entries, in display order (used by help). */
const app_desc_t* app_at(int index);

extern const app_desc_t paint_app;
extern const app_desc_t demo_app;
extern const app_desc_t music_app;

#ifdef JEXOS_DOOM
extern const app_desc_t doom_app;
int doom_app_run(int argc, char** argv);
#endif

#endif /* JEXOS_GFX */

#endif /* APPS_H */
