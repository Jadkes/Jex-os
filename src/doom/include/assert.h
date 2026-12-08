/*
 * assert.h - assert for the kernel-side Doom port
 *
 * Doom's SHA-1 helper asserts internal invariants.  A failed assertion in
 * the kernel cannot unwind, so trap into the kernel panic path instead of
 * silently continuing.
 */

#ifndef JEXOS_DOOM_ASSERT_H
#define JEXOS_DOOM_ASSERT_H

#ifdef NDEBUG
#define assert(expr) ((void)0)
#else
void doom_assert_fail(const char* expr, const char* file, int line)
    __attribute__((noreturn));
#define assert(expr) \
    ((expr) ? (void)0 : doom_assert_fail(#expr, __FILE__, __LINE__))
#endif

#endif /* JEXOS_DOOM_ASSERT_H */
