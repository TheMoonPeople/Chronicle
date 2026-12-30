#pragma once

#include <strings.h>

#if defined(__ANDROID__) && !defined(__ANDROID_ASSERT_RENAME)
#define __ANDROID_ASSERT_RENAME
#define __assert __android_libc_assert
#endif
#include <cassert>
#include <cstddef>
#include <new>
#ifdef __ANDROID__
#undef __assert
#undef __ANDROID_ASSERT_RENAME
#endif
#ifdef __APPLE__
#undef __assert
#endif
// Some game data is placed in .rodata by name but written at run time. Apple's linker rejects that,
// and the Vita's loader refuses a code segment it makes writable, so the placement is dropped there.
#if defined(__APPLE__) || defined(__vita__)
#define section(name)
#endif

#include "kazarov/port.h"

// A handheld console build (the Switch or the PS Vita): fixed 60 Hz, no window sizing, no desktop options.
#if defined(__SWITCH__) || defined(__vita__)
#define DC_CONSOLE 1
#endif

/**
 * The Metrowerks runtime's assertion failure.
 */
#if defined(__vita__)
// newlib declares __assert first, with GNU noreturn; a C++ [[noreturn]] may not follow it.
extern "C" __attribute__((noreturn)) void __assert(const char *file, int line, const char *expression);
#elif defined(__ANDROID__)
extern "C" [[noreturn]] void __assert(const char *file, int line, const char *expression);
#else
[[noreturn]] void __assert(const char *file, int line, const char *expression);
#endif

/**
 * The Metrowerks runtime's exit.
 */
extern "C" [[noreturn]] void exit__2(int status);

/**
 * Makes a temporary an lvalue, for the non-const reference parameters MWCC binds temporaries to.
 */
template <class T>
T &Ps2Lvalue(T &&value) {
    return static_cast<T &>(value);
}

// types.h gives the PS2's size_t and NULL. Included here under another name,
// the host's stay in force, and #pragma once keeps the game from including it again.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmacro-redefined"
#pragma push_macro("NULL")
#define size_t ps2_size_t
#if defined(__vita__)
// newlib's <sys/types.h> declares its own u_long (32-bit here); it must be read before the rename.
#pragma push_macro("size_t")
#undef size_t
#include <sys/types.h>
#pragma pop_macro("size_t")
#endif
#if defined(_WIN32) || defined(__vita__)
// Windows (LLP64) and the Vita (ILP32) have a 32-bit long; the GS register bitfields require the PS2's 64-bit u_long.
#define u_long ps2_native_u_long
#endif
#include "types.h"
#if defined(_WIN32) || defined(__vita__)
#undef u_long
#define u_long u64
#endif
#undef size_t
#pragma pop_macro("NULL")
#pragma clang diagnostic pop

// The layouts STATIC_ASSERT checks are the PS2's: 32-bit pointers and longs as
// MWCC lays them out. Once common.h is in, it checks nothing.
#include "common.h"
#undef STATIC_ASSERT
#define STATIC_ASSERT(expr)
