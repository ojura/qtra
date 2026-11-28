#pragma once

// The pages covered by a write.
//
// Every part of the agent that writes into mapped text or into a GOT slot, or
// maps pages near a function, takes the page size and the page arithmetic
// from here, so sysconf is asked once and its answer is checked once. sysconf
// reports failure as -1. When -1 is cast straight to an unsigned type, it
// becomes SIZE_MAX, the mask built from it becomes 1 and the page base 0, and
// mprotect then fails on a null address with an error about its arguments
// instead of one about sysconf. pageSize() returns 0 in that case, and
// pageSpan and roundUpToPages refuse a page size of 0.

#include <cstddef>
#include <cstdint>

#include <unistd.h>

namespace runtime_agent {

// The system page size, or 0 when sysconf fails or reports a size that is not
// a power of two.
//
// sysconf is called once: the page size does not change while the process
// runs, and the callers are on paths that are about to write into live code.
[[nodiscard]] inline std::size_t pageSize() noexcept
{
    static const std::size_t size = [] {
        const long reported = ::sysconf(_SC_PAGESIZE);
        // A page size that is not a power of two would make the mask in
        // pageBase wrong, and every caller depends on that mask, so such a size
        // is reported as 0 as well.
        if (reported <= 0) {
            return std::size_t{0};
        }
        const auto value = static_cast<std::size_t>(reported);
        return (value & (value - 1U)) == 0U ? value : std::size_t{0};
    }();
    return size;
}

// The first byte of the page holding this address.
[[nodiscard]] inline std::uintptr_t pageBase(const std::uintptr_t address,
                                             const std::size_t page) noexcept
{
    return address & ~(static_cast<std::uintptr_t>(page) - 1U);
}

// The pages covering [address, address + bytes), as a base and a length.
//
// Returns false for a page size of 0, and when the range or its end rounded up
// to a page would wrap past the top of the address space: a wrapped end is the
// only way for the rounding below to produce a span that does not cover the
// range.
[[nodiscard]] inline bool pageSpan(const std::uintptr_t address,
                                   const std::size_t bytes,
                                   const std::size_t page,
                                   std::uintptr_t& base,
                                   std::size_t& span) noexcept
{
    if (page == 0) {
        return false;
    }
    const auto stride = static_cast<std::uintptr_t>(page);
    if (bytes > UINTPTR_MAX - address) {
        return false;
    }
    const std::uintptr_t end = address + bytes;
    if (end > UINTPTR_MAX - (stride - 1U)) {
        return false;
    }
    base = pageBase(address, page);
    span = static_cast<std::size_t>(pageBase(end + stride - 1U, page) - base);
    return true;
}

// Rounds a byte count up to whole pages. Returns false for a page size of 0 and
// when the rounded count would overflow.
[[nodiscard]] inline bool roundUpToPages(const std::size_t bytes,
                                         const std::size_t page,
                                         std::size_t& rounded) noexcept
{
    if (page == 0 || bytes > SIZE_MAX - (page - 1U)) {
        return false;
    }
    rounded = (bytes + page - 1U) / page * page;
    return true;
}

} // namespace runtime_agent
