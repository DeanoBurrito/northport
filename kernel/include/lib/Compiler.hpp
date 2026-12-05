#pragma once

/* This header was written with c++17 in mind, so there are no macros for 
 * langauge features like no-return, fallthrough or deprecated attribs.
 */

#ifdef __GNUC__
    #ifdef __OPTIMIZE__
        #define SL_ALWAYS_INLINE [[gnu::always_inline]] inline
    #else
        #define SL_ALWAYS_INLINE inline
    #endif
    #define SL_COLD_PATH [[gnu::noinline, gnu::cold]]
    #define SL_PACKED(x) [[gnu::packed]] x
    #define SL_PRINTF_FUNC(fmt, args) [[gnu::format(printf, fmt, args)]]
    #define SL_NAKED_FUNC [[gnu::naked]]
    #define SL_UNREACHABLE()  __builtin_unreachable()
    #define SL_NO_PROFILE [[gnu::no_instrument_function]]
    #define SL_NO_KASAN [[gnu::no_sanitize_address]]
    #define SL_USED [[gnu::used]]
    #define SL_HIDDEN [[gnu::visibility("hidden")]]

    #ifdef __SIZEOF_INT128__
        #define SL_HAS_UINT128
        #define uint128_t __uint128_t
    #endif

    #ifdef __ELF__
        #define SL_TAGGED(id, variable) [[gnu::section(".sl_tagged." #id)]] variable
        #define SL_SECTION(S, F) [[gnu::section(S)]] F
    #else
        #error "Unknown executable format"
    #endif

    #define SL_FILENAME_MACRO __FILE_NAME__
    #define SL_RETURN_ADDR __builtin_extract_return_addr(__builtin_return_address(0))
    
    #define SL_LIKELY(x) __builtin_expect(!!(x), 1)
    #define SL_UNLIKELY(x) __builtin_expect(!!(x), 0)

    #define SL_TRAILING_ZEROS(x) __builtin_ctzl(x)
    #define SL_POPCOUNT(x) __builtin_popcountl(x)

    #define SL_TRAILING_ZEROS_32(x) __builtin_ctz(static_cast<uint32_t>(x))
    #define SL_TRAILING_ZEROS_64(x) __builtin_ctzll(static_cast<uint64_t>(x))
    #define SL_LEADING_ZEROS_32(x) __builtin_clz(static_cast<uint32_t>(x))
    #define SL_LEADING_ZEROS_64(x) __builtin_clzll(x)

    #define SL_ATOMIC_ALWAYS_LOCK_FREE(s) __atomic_always_lock_free(s, 0)
    #define SL_IS_EMPTY(type) __is_empty(type)
    #define SL_IS_TRIVIALLY_COPYABLE(type) __is_trivially_copyable(type)
    #define SL_LAUNDER(ptr) __builtin_launder(ptr)

    #define SL_ASSERT_OFFSET(type, member, offset) \
        static_assert(__is_standard_layout(type), \
            #type " must be standard-layout to assert a member offset"); \
        static_assert(__builtin_offsetof(type, member) == (offset), \
            #type "::" #member " is not at offset " #offset)
#else
    #error "Failed to detect compiler."
#endif

#define SL_UNUSED_ARG(x) (void)(x)

namespace sl
{
    SL_ALWAYS_INLINE
    void HintSpinloop()
    {
#if defined(__x86_64__)
        asm("pause");
#elif defined(__aarch64__)
        asm("yield");
#elif defined(__m68k__)
        asm("nop");
#elif defined(__riscv)
        asm(".insn i 0x0F, 0, x0, x0, 0x010"); //pause, risc-v style
#else
    #error "Unsupported architecture"
#endif
    }
}
