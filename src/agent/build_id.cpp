#include "agent/build_id.h"

#if defined(__linux__)

#include "agent/elf_note.h"

#include <link.h>

#include <string>

namespace {

struct NoteSearch {
    std::string buildId;
};

QString toHex(const unsigned char* bytes, const std::size_t size)
{
    static constexpr char digits[] = "0123456789abcdef";
    QString hex;
    hex.reserve(static_cast<int>(size) * 2);
    for (std::size_t index = 0; index < size; ++index) {
        hex.append(QLatin1Char(digits[bytes[index] >> 4]));
        hex.append(QLatin1Char(digits[bytes[index] & 0x0F]));
    }
    return hex;
}

int visitObject(dl_phdr_info* info, std::size_t, void* data)
{
    auto* search = static_cast<NoteSearch*>(data);
    // dl_iterate_phdr reports the main program first, and that is the build this
    // process is. Everything after it is a shared library it loaded, which
    // includes the snippet modules being checked. Returning non-zero stops the
    // walk, and every path here does, so only the main program is ever seen.

    for (int index = 0; index < info->dlpi_phnum; ++index) {
        const ElfW(Phdr)& header = info->dlpi_phdr[index];
        if (header.p_type != PT_NOTE) {
            continue;
        }
        const auto* cursor = reinterpret_cast<const char*>(info->dlpi_addr + header.p_vaddr);
        const unsigned char* id = nullptr;
        std::size_t size = 0;
        if (runtime_agent::findGnuBuildId(cursor, cursor + header.p_memsz, id, size)) {
            search->buildId = std::string(reinterpret_cast<const char*>(id), size);
            return 1;
        }
    }
    return 1;
}

} // namespace

QString runtime_agent::hostBuildId()
{
    // Read once. The value cannot change while the process runs.
    static const QString cached = [] {
        NoteSearch search;
        ::dl_iterate_phdr(&visitObject, &search);
        if (search.buildId.empty()) {
            return QString();
        }
        return toHex(reinterpret_cast<const unsigned char*>(search.buildId.data()),
                     search.buildId.size());
    }();
    return cached;
}

#else

QString runtime_agent::hostBuildId()
{
    return QString();
}

#endif
