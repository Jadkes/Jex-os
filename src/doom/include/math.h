/*
 * math.h - Minimal math declarations for the kernel-side Doom port
 *
 * Doom is fixed-point except for a handful of camera/FPS calculations, so
 * only fabs() is required.  The Doom objects are built with -m80387, which
 * matches the per-task FPU save/restore already used by the MP3 decoder.
 */

#ifndef JEXOS_DOOM_MATH_H
#define JEXOS_DOOM_MATH_H

#define fabs(x) __builtin_fabs(x)

#endif /* JEXOS_DOOM_MATH_H */
