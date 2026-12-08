/*
 * doom_math64.c - 64-bit division helpers for the kernel-side Doom port
 *
 * Purpose: the kernel links no libgcc, so GCC's calls to __divdi3 and
 *          friends have no implementation.  Doom's fixed-point code widens
 *          to int64_t for slope and angle math, and the SHA-1/WAD checksum
 *          paths do the same, so the engine needs them.
 *
 * Design: a plain shift-and-subtract long division over uint32_t halves.
 *          It is not fast, but it only runs on Doom's fixed-point paths and
 *          keeps the kernel free of a compiler runtime dependency.
 */

#include <stdint.h>

static uint64_t unsigned_divide(uint64_t numerator, uint64_t denominator,
                                uint64_t* remainder)
{
    uint64_t quotient = 0;
    uint64_t rem = 0;
    int64_t bit;

    if (denominator == 0) {
        /* Division by zero is undefined in C; return the saturation values
         * the fixed-point callers already check for instead of trapping. */
        if (remainder)
            *remainder = 0;
        return UINT64_MAX;
    }

    for (bit = 63; bit >= 0; bit--) {
        rem = (rem << 1) | ((numerator >> bit) & 1u);
        if (rem >= denominator) {
            rem -= denominator;
            quotient |= (uint64_t)1 << bit;
        }
    }

    if (remainder)
        *remainder = rem;
    return quotient;
}

uint64_t __udivdi3(uint64_t numerator, uint64_t denominator)
{
    return unsigned_divide(numerator, denominator, 0);
}

uint64_t __umoddi3(uint64_t numerator, uint64_t denominator)
{
    uint64_t remainder;
    (void)unsigned_divide(numerator, denominator, &remainder);
    return remainder;
}

int64_t __divdi3(int64_t numerator, int64_t denominator)
{
    int negative = (numerator < 0) != (denominator < 0);
    uint64_t left = numerator < 0 ? (uint64_t)(-numerator) : (uint64_t)numerator;
    uint64_t right = denominator < 0 ? (uint64_t)(-denominator) : (uint64_t)denominator;
    uint64_t result = unsigned_divide(left, right, 0);

    return negative ? -(int64_t)result : (int64_t)result;
}

int64_t __moddi3(int64_t numerator, int64_t denominator)
{
    int negative = numerator < 0;
    uint64_t left = numerator < 0 ? (uint64_t)(-numerator) : (uint64_t)numerator;
    uint64_t right = denominator < 0 ? (uint64_t)(-denominator) : (uint64_t)denominator;
    uint64_t remainder;

    (void)unsigned_divide(left, right, &remainder);
    return negative ? -(int64_t)remainder : (int64_t)remainder;
}
