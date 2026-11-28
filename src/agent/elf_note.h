#pragma once

// Finds the GNU build-id note in a run of ELF note records, as they are held
// in a loaded image's PT_NOTE segment or in a file's SHT_NOTE section. This is
// the only parser of that note: build_id.cpp reads the running executable's
// build id with it, and elf_object.cpp reads the build id of a loaded object
// and the one in that object's file. It reads only the byte range it is
// given.

#include <cstddef>
#include <cstring>

#include <link.h>

namespace runtime_agent {

// Returns true when [cursor, end) contains a GNU build-id note, and then sets
// id and size to the note's descriptor: the bytes of the build id.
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
