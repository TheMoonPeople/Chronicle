#pragma once

/**
 * The PS2 SDK's integer type names. port.h includes this first, renaming u_long and size_t so the
 * host's own definitions stay in force.
 */

using u8 = unsigned char;
using u16 = unsigned short;
using u32 = unsigned int;
using u64 = unsigned long long;

using s8 = char;
using s16 = short;
using s32 = int;
using s64 = long long;

using u_char = unsigned char;
using u_short = unsigned short;
using u_int = unsigned int;
using u_long = unsigned long;
#if defined(__SIZEOF_INT128__)
using u_long128 = unsigned __int128;
#else
/**
 * A PS2 quadword on hosts with no 128-bit integer (32-bit ARM, the PS Vita). The game mostly holds
 * these as pointers into 16-byte-aligned buffers, so size, alignment and pointer arithmetic are what
 * matter; the few values built from integers (GIF tags) keep their low and high halves.
 */
struct alignas(16) u_long128 {
    unsigned long long lo = 0, hi = 0;
    constexpr u_long128() = default;
    constexpr u_long128(unsigned long long low) : lo(low) {}
    constexpr u_long128(unsigned long long low, unsigned long long high) : lo(low), hi(high) {}
    constexpr explicit operator unsigned long long() const { return lo; }
    constexpr explicit operator bool() const { return lo || hi; }
    friend constexpr u_long128 operator|(u_long128 a, u_long128 b) { return {a.lo | b.lo, a.hi | b.hi}; }
    friend constexpr u_long128 operator&(u_long128 a, u_long128 b) { return {a.lo & b.lo, a.hi & b.hi}; }
    friend constexpr bool operator==(u_long128 a, u_long128 b) { return a.lo == b.lo && a.hi == b.hi; }
    friend constexpr u_long128 operator<<(u_long128 a, int n) {
        if (n <= 0) return a;
        if (n >= 128) return {};
        if (n >= 64) return {0, a.lo << (n - 64)};
        return {a.lo << n, (a.hi << n) | (a.lo >> (64 - n))};
    }
    friend constexpr u_long128 operator>>(u_long128 a, int n) {
        if (n <= 0) return a;
        if (n >= 128) return {};
        if (n >= 64) return {a.hi >> (n - 64), 0};
        return {(a.lo >> n) | (a.hi << (64 - n)), a.hi >> n};
    }
    constexpr u_long128 &operator|=(u_long128 b) { return *this = *this | b; }
    constexpr u_long128 &operator&=(u_long128 b) { return *this = *this & b; }
    constexpr u_long128 &operator<<=(int n) { return *this = *this << n; }
    constexpr u_long128 &operator>>=(int n) { return *this = *this >> n; }
};
static_assert(sizeof(u_long128) == 16 && alignof(u_long128) == 16);
#endif

using size_t = unsigned int;
#define NULL 0
