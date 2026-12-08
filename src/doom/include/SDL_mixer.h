/*
 * SDL_mixer.h - empty shim for the vendored i_sound.c
 *
 * i_sound.c includes SDL_mixer.h only to reach the mixer's channel constant,
 * but this port supplies its own sound_module (doom_sound.c), so nothing from
 * SDL is referenced.  The engine header stays unpatched.
 */
#ifndef DOOM_SHIM_SDL_MIXER_H
#define DOOM_SHIM_SDL_MIXER_H
#endif
