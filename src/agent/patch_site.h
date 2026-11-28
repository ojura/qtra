#pragma once

// Where a function may be patched.
//
// GCC's -fpatchable-function-entry reserves an area at a function's entry and
// records the address of that area in a __patchable_function_entries section.
// The section's name is a valid C identifier, so the linker defines
// __start___patchable_function_entries and __stop___patchable_function_entries
// for anything that refers to them, and the addresses are relocated for the
// running image. Reading the section at run time does not need file access or
// section headers.
//
// The section gives the address to write at, but not the size of the area: it
// lists addresses without lengths. The size comes from the build that set the
// flag, and it is checked against the NOPs in the image.

#include <cstddef>
#include <cstdint>
#include <string>

namespace runtime_agent {

// ENDBR64. Where the build asks for landing pads, an indirect branch may only
// reach an ENDBR64.
//
// The bytes are declared here because the landing-pad requirement is a
// property of a site, recorded in requiresEndbr64 below.
inline constexpr std::uint8_t endbr64Bytes[]{0xF3U, 0x0FU, 0x1EU, 0xFAU};

// One resolved site. It is valid for the image that produced it, until
// something writes at the site.
//
// availableBytes is a measurement taken at resolve time: the number of
// unchanged NOPs starting at patchAddress. Any other byte there, including the
// 0xCC written by a uprobe over a measured instruction, shortens the count, and
// the site is refused. Installing a gateway replaces the NOPs that were
// counted, so a site describes the area only at the moment it was resolved.
// Resolve the site before writing, keep the result, and check it again under
// the quiescence lease (siteAcceptsGateway in entry_hotpatch.h).
struct PatchSite {
    void* entry = nullptr;
    void* patchAddress = nullptr;
    std::size_t availableBytes = 0;

    // The patch area follows a CET landing pad, so anything reached by an
    // indirect branch from here must itself begin with ENDBR64.
    bool requiresEndbr64 = false;

    // These two fields are only reported. The bytes at the address decide
    // whether a site is usable.
    std::string name;
    std::string preparedBy;

    [[nodiscard]] bool valid() const noexcept
    {
        return entry != nullptr && patchAddress != nullptr && availableBytes > 0;
    }
};

// Resolves the site for a function in the main executable, given the size of
// the area reserved for it by the build.
//
// declaredBytes comes from the build that set -fpatchable-function-entry
// (patchAreaBytes, generated from CMakeLists.txt), because the image does not
// record the size. The image is measured, and the two sizes are compared.
//
// Every failure is refused with its own message: an image without any prepared
// entry is reported differently from a function that is missing from an
// image's prepared entries. A function in a shared library is not covered: the
// bounds symbols delimit the section of the main executable, because this file
// is linked into it, and a shared library records its areas in its own
// section. Covering a library would need that section, for example read from
// the library's file.
[[nodiscard]] bool resolvePatchSite(void* function,
                                    std::size_t declaredBytes,
                                    PatchSite& site,
                                    std::string& error);

} // namespace runtime_agent
