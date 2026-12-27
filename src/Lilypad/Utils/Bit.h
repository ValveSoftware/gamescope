#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/Likely.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>

#if (defined(__x86_64__) && !defined(__arm64ec__)) || (defined(_M_X64) && !defined(_M_ARM64EC)) || defined(__i386__) || defined(_M_IX86) || defined(__e2k__)
#define LILYPAD_ARCH_X86
#if defined(__x86_64__) || defined(_M_X64) || defined(__e2k__)
#define LILYPAD_ARCH_X86_64
#endif
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#define LILYPAD_ARCH_ARM64
#else
#error "Unknown CPU Architecture"
#endif

#ifdef LILYPAD_ARCH_X86
#ifndef _MSC_VER
#if defined(__WINE__) && defined(__clang__)
#pragma push_macro("_WIN32")
#undef _WIN32
#endif
#include <x86intrin.h>
#if defined(__WINE__) && defined(__clang__)
#pragma pop_macro("_WIN32")
#endif
#else
#include <intrin.h>
#endif
#endif

namespace lilypad::bit
{

    template <typename T, typename J>
    constexpr T cast(const J &src)
    {
        static_assert(sizeof(T) == sizeof(J));
        static_assert(std::is_trivially_copyable<J>::value && std::is_trivial<T>::value);

        T dst;
        std::memcpy(&dst, &src, sizeof(T));
        return dst;
    }

    template <typename T>
    constexpr T extract(T value, u32 fst, u32 lst)
    {
        return (value >> fst) & ~(~T(0) << (lst - fst + 1));
    }

    constexpr u32 popcntStep(u32 n, u32 mask, u32 shift)
    {
        return (n & mask) + ((n & ~mask) >> shift);
    }

    constexpr u32 popcnt(u32 n)
    {
        n = popcntStep(n, 0x55555555, 1);
        n = popcntStep(n, 0x33333333, 2);
        n = popcntStep(n, 0x0F0F0F0F, 4);
        n = popcntStep(n, 0x00FF00FF, 8);
        n = popcntStep(n, 0x0000FFFF, 16);
        return n;
    }

    inline u32 tzcnt(u32 n)
    {
#if defined(_MSC_VER) && !defined(__clang__)
        return _tzcnt_u32(n);
#elif defined(__BMI__)
        return __tzcnt_u32(n);
#elif defined(LILYPAD_ARCH_X86) && (defined(__GNUC__) || defined(__clang__))
        // tzcnt is encoded as rep bsf, so we can use it on all
        // processors, but the behaviour of zero inputs differs:
        // - bsf:   zf = 1, cf = ?, result = ?
        // - tzcnt: zf = 0, cf = 1, result = 32
        // We'll have to handle this case manually.
        u32 res;
        u32 tmp;
        asm(
            "tzcnt %2, %0;"
            "mov  $32, %1;"
            "test  %2, %2;"
            "cmovz %1, %0;"
            : "=&r"(res), "=&r"(tmp)
            : "r"(n)
            : "cc");
        return res;
#elif defined(__GNUC__) || defined(__clang__)
        return n != 0 ? __builtin_ctz(n) : 32;
#else
        u32 r = 31;
        n &= -n;
        r -= (n & 0x0000FFFF) ? 16 : 0;
        r -= (n & 0x00FF00FF) ? 8 : 0;
        r -= (n & 0x0F0F0F0F) ? 4 : 0;
        r -= (n & 0x33333333) ? 2 : 0;
        r -= (n & 0x55555555) ? 1 : 0;
        return n != 0 ? r : 32;
#endif
    }

    inline u32 tzcnt(uint64_t n)
    {
#if defined(LILYPAD_ARCH_X86_64) && defined(_MSC_VER) && !defined(__clang__)
        return (u32)_tzcnt_u64(n);
#elif defined(LILYPAD_ARCH_X86_64) && defined(__BMI__)
        return __tzcnt_u64(n);
#elif defined(LILYPAD_ARCH_X86_64) && (defined(__GNUC__) || defined(__clang__))
        uint64_t res;
        uint64_t tmp;
        asm(
            "tzcnt %2, %0;"
            "mov  $64, %1;"
            "test  %2, %2;"
            "cmovz %1, %0;"
            : "=&r"(res), "=&r"(tmp)
            : "r"(n)
            : "cc");
        return res;
#elif defined(__GNUC__) || defined(__clang__)
        return n != 0 ? __builtin_ctzll(n) : 64;
#else
        u32 lo = u32(n);
        if (lo)
        {
            return tzcnt(lo);
        }
        else
        {
            u32 hi = u32(n >> 32);
            return tzcnt(hi) + 32;
        }
#endif
    }

    inline u32 lzcnt(u32 n)
    {
#if (defined(_MSC_VER) && !defined(__clang__)) || defined(__LZCNT__)
        return _lzcnt_u32(n);
#elif defined(__GNUC__) || defined(__clang__)
        return n != 0 ? __builtin_clz(n) : 32;
#else
        u32 r = 0;

        if (n == 0)
            return 32;

        if (n <= 0x0000FFFF)
        {
            r += 16;
            n <<= 16;
        }
        if (n <= 0x00FFFFFF)
        {
            r += 8;
            n <<= 8;
        }
        if (n <= 0x0FFFFFFF)
        {
            r += 4;
            n <<= 4;
        }
        if (n <= 0x3FFFFFFF)
        {
            r += 2;
            n <<= 2;
        }
        if (n <= 0x7FFFFFFF)
        {
            r += 1;
            n <<= 1;
        }

        return r;
#endif
    }

    inline u32 lzcnt(uint64_t n)
    {
#if defined(LILYPAD_ARCH_X86_64) && ((defined(_MSC_VER) && !defined(__clang__)) || defined(__LZCNT__))
        return _lzcnt_u64(n);
#elif defined(LILYPAD_ARCH_X86_64) && (defined(__GNUC__) || defined(__clang__))
        return n != 0 ? __builtin_clzll(n) : 64;
#else
        u32 lo = u32(n);
        u32 hi = u32(n >> 32u);
        return hi ? lzcnt(hi) : lzcnt(lo) + 32u;
#endif
    }

    template <typename T>
    constexpr u32 pack(T &dst, u32 &shift, T src, u32 count)
    {
        constexpr u32 Bits = 8 * sizeof(T);
        if (likely(shift < Bits))
            dst |= src << shift;
        shift += count;
        return shift > Bits ? shift - Bits : 0;
    }

    template <typename T>
    constexpr u32 unpack(T &dst, T src, u32 &shift, u32 count)
    {
        constexpr u32 Bits = 8 * sizeof(T);
        if (likely(shift < Bits))
            dst = (src >> shift) & ((T(1) << count) - 1);
        shift += count;
        return shift > Bits ? shift - Bits : 0;
    }

    template <typename T, typename U = T>
    constexpr T align(T what, U to)
    {
        return (what + to - 1) & ~(to - 1);
    }

    template <size_t Bits>
    class bitset
    {
        static constexpr size_t Dwords = align(Bits, 32) / 32;

    public:
        constexpr bitset()
            : m_dwords()
        {
        }

        constexpr bool get(u32 idx) const
        {
            u32 dword = 0;
            u32 bit = idx;

            // Compiler doesn't remove this otherwise.
            if constexpr (Dwords > 1)
            {
                dword = idx / 32;
                bit = idx % 32;
            }

            return m_dwords[dword] & (1u << bit);
        }

        constexpr void set(u32 idx, bool value)
        {
            u32 dword = 0;
            u32 bit = idx;

            // Compiler doesn't remove this otherwise.
            if constexpr (Dwords > 1)
            {
                dword = idx / 32;
                bit = idx % 32;
            }

            if (value)
                m_dwords[dword] |= 1u << bit;
            else
                m_dwords[dword] &= ~(1u << bit);
        }

        constexpr bool exchange(u32 idx, bool value)
        {
            bool oldValue = get(idx);
            set(idx, value);
            return oldValue;
        }

        constexpr void flip(u32 idx)
        {
            u32 dword = 0;
            u32 bit = idx;

            // Compiler doesn't remove this otherwise.
            if constexpr (Dwords > 1)
            {
                dword = idx / 32;
                bit = idx % 32;
            }

            m_dwords[dword] ^= 1u << bit;
        }

        constexpr void setAll()
        {
            if constexpr (Bits % 32 == 0)
            {
                for (size_t i = 0; i < Dwords; i++)
                    m_dwords[i] = std::numeric_limits<u32>::max();
            }
            else
            {
                for (size_t i = 0; i < Dwords - 1; i++)
                    m_dwords[i] = std::numeric_limits<u32>::max();

                m_dwords[Dwords - 1] = (1u << (Bits % 32)) - 1;
            }
        }

        constexpr void clearAll()
        {
            for (size_t i = 0; i < Dwords; i++)
                m_dwords[i] = 0;
        }

        constexpr bool any() const
        {
            for (size_t i = 0; i < Dwords; i++)
            {
                if (m_dwords[i] != 0)
                    return true;
            }

            return false;
        }

        constexpr u32 &dword(u32 idx)
        {
            return m_dwords[idx];
        }

        constexpr size_t bitCount()
        {
            return Bits;
        }

        constexpr size_t dwordCount()
        {
            return Dwords;
        }

        constexpr bool operator[](u32 idx) const
        {
            return get(idx);
        }

        constexpr void setN(u32 bits)
        {
            u32 fullDwords = bits / 32;
            u32 offset = bits % 32;

            for (size_t i = 0; i < fullDwords; i++)
                m_dwords[i] = std::numeric_limits<u32>::max();

            if (offset > 0)
                m_dwords[fullDwords] = (1u << offset) - 1;
        }

    private:
        u32 m_dwords[Dwords];
    };

    class bitvector
    {
    public:
        bool get(u32 idx) const
        {
            u32 dword = idx / 32;
            u32 bit = idx % 32;

            return m_dwords[dword] & (1u << bit);
        }

        void ensureSize(u32 bitCount)
        {
            u32 dword = bitCount / 32;
            if (unlikely(dword >= m_dwords.size()))
            {
                m_dwords.resize(dword + 1);
            }
            m_bitCount = std::max(m_bitCount, bitCount);
        }

        void set(u32 idx, bool value)
        {
            ensureSize(idx + 1);

            u32 dword = 0;
            u32 bit = idx;

            if (value)
                m_dwords[dword] |= 1u << bit;
            else
                m_dwords[dword] &= ~(1u << bit);
        }

        bool exchange(u32 idx, bool value)
        {
            ensureSize(idx + 1);

            bool oldValue = get(idx);
            set(idx, value);
            return oldValue;
        }

        void flip(u32 idx)
        {
            ensureSize(idx + 1);

            u32 dword = idx / 32;
            u32 bit = idx % 32;

            m_dwords[dword] ^= 1u << bit;
        }

        void setAll()
        {
            if (m_bitCount % 32 == 0)
            {
                for (size_t i = 0; i < m_dwords.size(); i++)
                    m_dwords[i] = std::numeric_limits<u32>::max();
            }
            else
            {
                for (size_t i = 0; i < m_dwords.size() - 1; i++)
                    m_dwords[i] = std::numeric_limits<u32>::max();

                m_dwords[m_dwords.size() - 1] = (1u << (m_bitCount % 32)) - 1;
            }
        }

        void clearAll()
        {
            for (size_t i = 0; i < m_dwords.size(); i++)
                m_dwords[i] = 0;
        }

        bool any() const
        {
            for (size_t i = 0; i < m_dwords.size(); i++)
            {
                if (m_dwords[i] != 0)
                    return true;
            }

            return false;
        }

        u32 &dword(u32 idx)
        {
            return m_dwords[idx];
        }

        size_t bitCount() const
        {
            return m_bitCount;
        }

        size_t dwordCount() const
        {
            return m_dwords.size();
        }

        bool operator[](u32 idx) const
        {
            return get(idx);
        }

        void setN(u32 bits)
        {
            ensureSize(bits);

            u32 fullDwords = bits / 32;
            u32 offset = bits % 32;

            for (size_t i = 0; i < fullDwords; i++)
                m_dwords[i] = std::numeric_limits<u32>::max();

            if (offset > 0)
                m_dwords[fullDwords] = (1u << offset) - 1;
        }

    private:
        std::vector<u32> m_dwords;
        u32 m_bitCount = 0;
    };

    class BitMask
    {

    public:
        class iterator
        {
        public:
            using iterator_category = std::input_iterator_tag;
            using value_type = u32;
            using difference_type = u32;
            using pointer = const u32 *;
            using reference = u32;

            explicit iterator(u32 flags)
                : m_mask(flags) {}

            iterator &operator++()
            {
                m_mask &= m_mask - 1;
                return *this;
            }

            iterator operator++(int)
            {
                iterator retval = *this;
                m_mask &= m_mask - 1;
                return retval;
            }

            u32 operator*() const
            {
#if (defined(__GNUC__) || defined(__clang__)) && !defined(__BMI__) && defined(LILYPAD_ARCH_X86)
                u32 res;
                asm("tzcnt %1,%0"
                    : "=r"(res)
                    : "r"(m_mask)
                    : "cc");
                return res;
#else
                return tzcnt(m_mask);
#endif
            }

            bool operator==(iterator other) const { return m_mask == other.m_mask; }
            bool operator!=(iterator other) const { return m_mask != other.m_mask; }

        private:
            u32 m_mask;
        };

        BitMask()
            : m_mask(0) {}

        BitMask(u32 n)
            : m_mask(n) {}

        iterator begin()
        {
            return iterator(m_mask);
        }

        iterator end()
        {
            return iterator(0);
        }

    private:
        u32 m_mask;
    };

    /**
     * \brief Encodes float as fixed point
     *
     * Rounds away from zero. If this is not suitable for
     * certain use cases, implement round to nearest even.
     * \tparam T Integer type, may be signed
     * \tparam I Integer bits
     * \tparam F Fractional bits
     * \param n Float to encode
     * \returns Encoded fixed-point value
     */
    template <typename T, i32 I, i32 F>
    T encodeFixed(float n)
    {
        if (n != n)
            return 0u;

        n *= float(1u << F);

        if constexpr (std::is_signed_v<T>)
        {
            n = std::max(n, -float(1u << (I + F - 1u)));
            n = std::min(n, float(1u << (I + F - 1u)) - 1.0f);
            n += n < 0.0f ? -0.5f : 0.5f;
        }
        else
        {
            n = std::max(n, 0.0f);
            n = std::min(n, float(1u << (I + F)) - 1.0f);
            n += 0.5f;
        }

        T result = T(n);

        if constexpr (std::is_signed_v<T>)
            result &= ((T(1u) << (I + F)) - 1u);

        return result;
    }

    /**
     * \brief Decodes fixed-point integer to float
     *
     * \tparam T Integer type, may be signed
     * \tparam I Integer bits
     * \tparam F Fractional bits
     * \param n Number to decode
     * \returns Decoded  number
     */
    template <typename T, i32 I, i32 F>
    float decodeFixed(T n)
    {
        // Sign-extend as necessary
        if constexpr (std::is_signed_v<T>)
            n -= (n & (T(1u) << (I + F - 1u))) << 1u;

        return float(n) / float(1u << F);
    }

}
