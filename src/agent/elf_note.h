#pragma once

// The GNU build-id note in a run of ELF note records, as a loaded image's
// PT_NOTE segment or a file's SHT_NOTE section holds them. The one parser of
// that note: build_id.cpp reads the running executable's with it, and
// elf_object.cpp a loaded object's and its file's. It reads a byte range and
// needs nothing else.

#include <cstddef>
#include <cstring>

#include <link.h>

namespace runtime_agent {

// True with the note's descriptor, the id's bytes, when [cursor, end) holds a
// GNU build-id note.
inline bool findGnuBuildId(const char* cursor, const char* const end, const unsigned char*& id,
                           std::size_t& size)
{
    while (cursor + sizeof(ElfW(Nhdr)) <= end) {
        ElfW(Nhdr) note{};
        std::memcpy(&note, cursor, sizeof note);
        const char* name = cursor + sizeof note;
        const char* description = name + ((note.n_namesz + 3U) & ~3U);
        if (description + note.n_descsz > end) {
            return false;
        }
        if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 && std::memcmp(name, "GNU", 4) == 0) {
            id = reinterpret_cast<const unsigned char*>(description);
            size = note.n_descsz;
            return true;
        }
        cursor = description + ((note.n_descsz + 3U) & ~3U);
    }
    return false;
}

} // namespace runtime_agent
