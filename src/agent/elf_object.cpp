#include "agent/elf_object.h"

#include "agent/elf_note.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace runtime_agent {
namespace {

std::string hex(const unsigned char* bytes, const std::size_t size)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (std::size_t index = 0; index < size; ++index) {
        out.push_back(digits[bytes[index] >> 4U]);
        out.push_back(digits[bytes[index] & 0x0FU]);
    }
    return out;
}

std::string hexNumber(const std::uint64_t value)
{
    char text[24];
    std::snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

// Returns the GNU build id in a run of note records, as hex, or an empty
// string.
std::string buildIdInNotes(const char* cursor, const char* const end)
{
    const unsigned char* id = nullptr;
    std::size_t size = 0;
    return findGnuBuildId(cursor, end, id, size) ? hex(id, size) : std::string();
}

bool isHexText(const std::string_view text)
{
    return text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
}

// Parses "0x<hex>" or decimal, and fails unless every character is part of
// the number.
bool parseNumber(std::string_view text, std::uint64_t& value)
{
    int base = 10;
    if (isHexText(text)) {
        text.remove_prefix(2);
        base = 16;
    }
    if (text.empty()) {
        return false;
    }
    const char* const end = text.data() + text.size();
    const auto [stopped, failure] = std::from_chars(text.data(), end, value, base);
    return failure == std::errc() && stopped == end;
}

} // namespace

bool parseFunctionRequest(const std::string_view symbol, const std::string_view object,
                          const std::string_view offset, FunctionRequest& request,
                          std::string& error)
{
    request = FunctionRequest{};
    if (symbol.empty()) {
        error = "a symbol name is required";
        return false;
    }
    std::uint64_t number = 0;
    if (isHexText(symbol)) {
        if (!parseNumber(symbol, number) || number == 0) {
            error = "symbol " + std::string(symbol)
                + " is not an address: an address is 0x and hexadecimal digits, other than 0";
            return false;
        }
        request.address = reinterpret_cast<const void*>(number);
        return true;
    }
    request.query.name = std::string(symbol);
    if (isHexText(object)) {
        if (!parseNumber(object, number) || number == 0) {
            error = "object " + std::string(object)
                + " is not an address: identify the object by 0x and the hexadecimal digits of an address "
                  "inside it, or by the path it was loaded from";
            return false;
        }
        request.query.inObject = reinterpret_cast<const void*>(number);
    } else {
        request.query.path = std::string(object);
    }
    if (!offset.empty()) {
        if (!parseNumber(offset, number)) {
            error = "offset " + std::string(offset)
                + " is not a number: give it as \"0x<hex>\", as a status reports it, or in decimal";
            return false;
        }
        request.query.offset = number;
    }
    return true;
}

ElfFile ElfFile::fromDescriptor(const int descriptor, const std::string& name)
{
    ElfFile file;
    file.m_name = name;
    char buffer[1 << 16];
    for (;;) {
        const ssize_t got = ::read(descriptor, buffer, sizeof buffer);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            file.m_error = name + " could not be read: " + std::strerror(errno);
            return file;
        }
        if (got == 0) {
            break;
        }
        file.m_data.append(buffer, static_cast<std::size_t>(got));
    }
    file.parse();
    return file;
}

ElfFile ElfFile::fromPath(const std::string& path)
{
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) {
        ElfFile file;
        file.m_name = path;
        file.m_error = path + " cannot be opened: " + std::strerror(errno);
        return file;
    }
    ElfFile file = fromDescriptor(descriptor, path);
    ::close(descriptor);
    return file;
}

void ElfFile::parse()
{
    Elf64_Ehdr header{};
    if (m_data.size() < sizeof header) {
        m_error = m_name + " is too short to be an ELF file";
        return;
    }
    std::memcpy(&header, m_data.data(), sizeof header);
    if (std::memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 || header.e_ident[EI_CLASS] != ELFCLASS64
        || header.e_ident[EI_DATA] != ELFDATA2LSB || header.e_shoff == 0
        || header.e_shstrndx == SHN_UNDEF || header.e_shentsize < sizeof(Elf64_Shdr)) {
        m_error = m_name + " is not a 64-bit ELF file with section headers";
        return;
    }
    if (header.e_shoff > m_data.size()
        || header.e_shnum > (m_data.size() - header.e_shoff) / header.e_shentsize) {
        m_error = m_name + "'s section headers run past the end of the file";
        return;
    }
    for (std::size_t index = 0; index < header.e_shnum; ++index) {
        const std::uint64_t at = header.e_shoff + index * header.e_shentsize;
        Elf64_Shdr raw{};
        std::memcpy(&raw, m_data.data() + at, sizeof raw);
        m_sections.push_back(Section{raw.sh_name, raw.sh_type, raw.sh_offset, raw.sh_size, raw.sh_link,
                                     raw.sh_entsize});
    }
    if (header.e_shstrndx >= m_sections.size()) {
        m_error = m_name + " does not have readable section names";
        m_sections.clear();
        return;
    }
    m_names = header.e_shstrndx;
}

std::string ElfFile::sectionName(const Section& section) const
{
    const Section& names = m_sections[m_names];
    if (names.offset > m_data.size() || names.size > m_data.size() - names.offset
        || section.nameOffset >= names.size) {
        return {};
    }
    const char* begin = m_data.data() + names.offset + section.nameOffset;
    return std::string(begin, ::strnlen(begin, names.size - section.nameOffset));
}

const ElfFile::Section* ElfFile::find(const char* name) const
{
    for (const Section& candidate : m_sections) {
        if (sectionName(candidate) == name) {
            return &candidate;
        }
    }
    return nullptr;
}

bool ElfFile::hasSection(const char* name) const
{
    return find(name) != nullptr;
}

bool ElfFile::section(const char* name, std::string& bytes) const
{
    const Section* found = find(name);
    if (found == nullptr || found->type == SHT_NOBITS || found->offset > m_data.size()
        || found->size > m_data.size() - found->offset) {
        return false;
    }
    bytes.assign(m_data.data() + found->offset, found->size);
    return true;
}

std::vector<ElfSymbol> ElfFile::symbols(const char* table) const
{
    std::vector<ElfSymbol> out;
    const Section* found = find(table);
    if (found == nullptr || (found->type != SHT_SYMTAB && found->type != SHT_DYNSYM)
        || found->link >= m_sections.size() || found->entrySize < sizeof(Elf64_Sym)
        || found->offset > m_data.size() || found->size > m_data.size() - found->offset) {
        return out;
    }
    const Section& strings = m_sections[found->link];
    if (strings.offset > m_data.size() || strings.size > m_data.size() - strings.offset) {
        return out;
    }
    const std::uint64_t count = found->size / found->entrySize;
    out.reserve(count);
    for (std::uint64_t index = 0; index < count; ++index) {
        Elf64_Sym raw{};
        std::memcpy(&raw, m_data.data() + found->offset + index * found->entrySize, sizeof raw);
        std::string name;
        if (raw.st_name < strings.size) {
            const char* begin = m_data.data() + strings.offset + raw.st_name;
            name.assign(begin, ::strnlen(begin, strings.size - raw.st_name));
        }
        out.push_back(ElfSymbol{std::move(name), raw.st_value, raw.st_size,
                                static_cast<unsigned char>(ELF64_ST_TYPE(raw.st_info)),
                                static_cast<unsigned char>(ELF64_ST_BIND(raw.st_info)), raw.st_shndx});
    }
    return out;
}

std::string ElfFile::buildId() const
{
    for (const Section& candidate : m_sections) {
        if (candidate.type != SHT_NOTE || candidate.offset > m_data.size()
            || candidate.size > m_data.size() - candidate.offset) {
            continue;
        }
        const char* begin = m_data.data() + candidate.offset;
        std::string found = buildIdInNotes(begin, begin + candidate.size);
        if (!found.empty()) {
            return found;
        }
    }
    return {};
}

std::uint32_t ElfFile::debugLinkCrc() const
{
    static constexpr auto table = [] {
        std::array<std::uint32_t, 256> values{};
        for (std::uint32_t index = 0; index < values.size(); ++index) {
            std::uint32_t crc = index;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc >> 1U) ^ ((crc & 1U) ? 0xedb88320U : 0);
            }
            values[index] = crc;
        }
        return values;
    }();
    std::uint32_t crc = 0xffffffffU;
    for (const unsigned char byte : m_data) {
        crc = (crc >> 8U) ^ table[(crc ^ byte) & 0xffU];
    }
    return crc ^ 0xffffffffU;
}

namespace {

// The loaded object that contains an address: its bias, its name, and the
// build id in its memory.
struct ImageSearch {
    std::uintptr_t address = 0;
    bool found = false;
    bool mainProgram = false;
    std::uintptr_t bias = 0;
    std::string name;
    std::string buildId;
};

int visitImage(dl_phdr_info* info, std::size_t, void* data)
{
    auto* search = static_cast<ImageSearch*>(data);
    bool contains = false;
    for (int index = 0; index < info->dlpi_phnum; ++index) {
        const ElfW(Phdr)& header = info->dlpi_phdr[index];
        const std::uintptr_t from = info->dlpi_addr + header.p_vaddr;
        if (header.p_type == PT_LOAD && search->address >= from
            && search->address < from + header.p_memsz) {
            contains = true;
        }
    }
    if (!contains) {
        return 0;
    }
    search->found = true;
    search->bias = info->dlpi_addr;
    search->name = info->dlpi_name != nullptr ? info->dlpi_name : "";
    for (int index = 0; index < info->dlpi_phnum && search->buildId.empty(); ++index) {
        const ElfW(Phdr)& header = info->dlpi_phdr[index];
        if (header.p_type == PT_NOTE) {
            const auto* begin = reinterpret_cast<const char*>(info->dlpi_addr + header.p_vaddr);
            search->buildId = buildIdInNotes(begin, begin + header.p_memsz);
        }
    }
    return 1;
}

// The /proc/self/maps line of the mapping that contains an address.
struct Mapping {
    bool found = false;
    std::uintptr_t start = 0;
    std::uintptr_t end = 0;
    dev_t device = 0;
    ino_t inode = 0;
    std::string path;
};

Mapping mappingAt(const std::uintptr_t address)
{
    Mapping mapping;
    std::FILE* maps = std::fopen("/proc/self/maps", "re");
    if (maps == nullptr) {
        return mapping;
    }
    char line[4096];
    while (std::fgets(line, sizeof line, maps) != nullptr) {
        unsigned long long start = 0;
        unsigned long long end = 0;
        unsigned int major = 0;
        unsigned int minor = 0;
        unsigned long long inode = 0;
        int consumed = 0;
        char permissions[8] = {};
        unsigned long long offset = 0;
        if (std::sscanf(line, "%llx-%llx %7s %llx %x:%x %llu %n", &start, &end, permissions, &offset,
                        &major, &minor, &inode, &consumed)
            < 7) {
            continue;
        }
        if (address < start || address >= end) {
            continue;
        }
        mapping.found = true;
        mapping.start = static_cast<std::uintptr_t>(start);
        mapping.end = static_cast<std::uintptr_t>(end);
        mapping.device = makedev(major, minor);
        mapping.inode = static_cast<ino_t>(inode);
        std::string path = line + consumed;
        while (!path.empty() && (path.back() == '\n' || path.back() == ' ')) {
            path.pop_back();
        }
        mapping.path = path;
        break;
    }
    std::fclose(maps);
    return mapping;
}

// Opens the file of a mapping and checks that it is the mapped file (the same
// device and inode). Returns the descriptor, or -1 with why set.
int openMappedFile(const Mapping& mapping, const bool mainProgram, std::string& openedBy,
                   std::string& why)
{
    std::vector<std::pair<std::string, std::string>> ways;
    char mapFile[96];
    std::snprintf(mapFile, sizeof mapFile, "/proc/self/map_files/%llx-%llx",
                  static_cast<unsigned long long>(mapping.start),
                  static_cast<unsigned long long>(mapping.end));
    ways.emplace_back("map_files", mapFile);
    if (mainProgram) {
        ways.emplace_back("exe", "/proc/self/exe");
    }
    const std::string deleted = " (deleted)";
    const bool unlinked = mapping.path.size() > deleted.size()
        && mapping.path.compare(mapping.path.size() - deleted.size(), deleted.size(), deleted) == 0;
    if (!unlinked && !mapping.path.empty() && mapping.path.front() == '/') {
        ways.emplace_back("path", mapping.path);
    }
    std::string tried;
    for (const auto& [way, path] : ways) {
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) {
            const int code = errno;
            tried += "; " + path + ": " + std::strerror(code)
                + (code == EPERM && way == "map_files"
                       ? " (opening a map_files link needs CAP_CHECKPOINT_RESTORE)"
                       : "");
            continue;
        }
        struct stat status {};
        if (::fstat(descriptor, &status) != 0 || status.st_dev != mapping.device
            || status.st_ino != mapping.inode) {
            tried += "; " + path + " is another file than the one mapped (inode "
                + std::to_string(static_cast<unsigned long long>(status.st_ino)) + ", mapped inode "
                + std::to_string(static_cast<unsigned long long>(mapping.inode))
                + "): it was replaced, by a rebuild or by copy and rename";
            ::close(descriptor);
            continue;
        }
        openedBy = way;
        return descriptor;
    }
    why = "the file this object was mapped from could not be opened"
        + (unlinked ? std::string(": its path was unlinked (") + mapping.path + ")" : std::string())
        + tried
        + ". CAP_CHECKPOINT_RESTORE for the process (which lets it open /proc/self/map_files) or "
          "a copy of the mapped file kept at its path would supply its symbols";
    return -1;
}

struct DebugLink {
    std::string name;
    std::uint32_t crc = 0;
};

std::optional<DebugLink> debugLink(const ElfFile& file, std::string& refused)
{
    std::string bytes;
    if (!file.hasSection(".gnu_debuglink")) {
        return std::nullopt;
    }
    if (file.section(".gnu_debuglink", bytes)) {
        const std::size_t end = bytes.find('\0');
        if (end != std::string::npos && end > 0) {
            const std::size_t crcAt = (end + 4) & ~std::size_t{3};
            const std::string name = bytes.substr(0, end);
            if (crcAt <= bytes.size() && bytes.size() - crcAt == sizeof(std::uint32_t)
                && name != "." && name != ".." && name.find('/') == std::string::npos) {
                DebugLink link{name};
                std::memcpy(&link.crc, bytes.data() + crcAt, sizeof link.crc);
                return link;
            }
        }
    }
    refused = "; the runtime ELF has an invalid .gnu_debuglink (expected a basename and CRC)";
    return std::nullopt;
}

std::vector<ElfSymbol> separateSymbols(const ElfFile& runtime, const std::string& mappedPath,
                                       const std::string& buildId, std::string& openedBy,
                                       std::string& tried)
{
    const std::string debugRoot = "/usr/lib/debug";
    const auto link = debugLink(runtime, tried);
    std::vector<std::pair<std::string, std::string>> candidates;
    if (buildId.size() > 2) {
        candidates.emplace_back("build-id", debugRoot + "/.build-id/" + buildId.substr(0, 2)
                                            + "/" + buildId.substr(2) + ".debug");
    }
    if (link && !mappedPath.empty() && mappedPath.front() == '/') {
        const std::string directory = mappedPath.substr(0, mappedPath.rfind('/') + 1);
        candidates.emplace_back("debuglink", directory + link->name);
        candidates.emplace_back("debuglink", directory + ".debug/" + link->name);
        candidates.emplace_back("debuglink", debugRoot + directory + link->name);
    }
    for (const auto& [how, path] : candidates) {
        // An unexpected FIFO in a debug-file location must not block the host.
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            const int code = errno;
            tried += "; " + path + ": " + std::strerror(code);
            continue;
        }
        struct stat status {};
        if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
            ::close(fd);
            tried += "; " + path + ": not a readable regular file";
            continue;
        }
        const ElfFile companion = ElfFile::fromDescriptor(fd, path);
        ::close(fd);
        if (!companion.valid()) {
            tried += "; " + companion.error();
            continue;
        }
        const std::string companionId = companion.buildId();
        if (companionId != buildId) {
            tried += "; " + path + ": build ID mismatch (file "
                + (companionId.empty() ? "does not have a build ID" : companionId) + ", loaded " + buildId + ")";
            continue;
        }
        if (link && companion.debugLinkCrc() != link->crc) {
            tried += "; " + path + ": GNU debuglink CRC mismatch";
            continue;
        }
        auto symbols = companion.symbols(".symtab");
        if (symbols.empty()) {
            tried += "; " + path + ": the .symtab could not be read";
            continue;
        }
        openedBy = how + " debug file " + path;
        return symbols;
    }
    return {};
}

std::mutex objectsLock;
std::map<std::uintptr_t, std::shared_ptr<const LoadedObject>> objects;

std::shared_ptr<const LoadedObject> readObject(const ImageSearch& image, const std::uintptr_t address)
{
    auto object = std::make_shared<LoadedObject>();
    object->mainProgram = image.mainProgram;
    object->bias = image.bias;
    object->buildId = image.buildId;
    const Mapping mapping = mappingAt(address);
    object->path = mapping.found ? mapping.path : image.name;
    if (!mapping.found) {
        object->readError = "/proc/self/maps does not list a mapping that contains this address";
        return object;
    }
    std::string openedBy;
    std::string why;
    const int descriptor = openMappedFile(mapping, image.mainProgram, openedBy, why);
    if (descriptor < 0) {
        object->readError = why;
        return object;
    }
    const ElfFile file = ElfFile::fromDescriptor(descriptor, mapping.path);
    ::close(descriptor);
    if (!file.valid()) {
        object->readError = file.error();
        return object;
    }
    const std::string fileBuildId = file.buildId();
    if (image.buildId.empty() || fileBuildId != image.buildId) {
        object->readError = image.buildId.empty()
            ? mapping.path + " does not have a build-id note in its loaded image, so the file read cannot be "
                  "shown to be the one mapped; linking it with a build id (-Wl,--build-id) provides one"
            : mapping.path + " has build id " + (fileBuildId.empty() ? "(none)" : fileBuildId)
                  + " and the loaded image " + image.buildId
                  + ": the file was rewritten in place since it was mapped";
        return object;
    }
    object->hasSymtab = file.hasSection(".symtab");
    std::vector<ElfSymbol> symbols;
    if (object->hasSymtab) {
        symbols = file.symbols(".symtab");
    } else {
        std::string tried;
        symbols = separateSymbols(file, mapping.path, image.buildId, openedBy, tried);
        if (symbols.empty()) {
            object->readError = mapping.path + " does not have a .symtab. Separate debug lookup tried"
                + tried + ". Supply a matching debug file or build without stripping";
            return object;
        }
        object->hasSymtab = true;
    }
    object->openedBy = openedBy;
    for (ElfSymbol& symbol : symbols) {
        if (symbol.type == STT_FUNC && symbol.section != SHN_UNDEF) {
            object->functions.push_back(std::move(symbol));
        }
    }
    return object;
}

bool isColdPart(const std::string& name)
{
    const std::string cold = ".cold";
    return name.size() > cold.size() && (name.compare(name.size() - cold.size(), cold.size(), cold) == 0
                                         || name.find(".cold.") != std::string::npos);
}

// Returns the original function's name for a copy made by the compiler: the
// name up to the first of GCC's copy suffixes.
std::string cloneBase(const std::string& name)
{
    std::size_t cut = name.size();
    for (const char* suffix : {".constprop.", ".isra.", ".part.", ".lto_priv.", ".cold"}) {
        const std::size_t at = name.find(suffix);
        if (at != std::string::npos && at > 0) {
            cut = std::min(cut, at);
        }
    }
    return name.substr(0, cut);
}

void addClones(FunctionSymbol& function)
{
    if (function.object == nullptr) {
        return;
    }
    const std::string base = cloneBase(function.name);
    for (const ElfSymbol& symbol : function.object->functions) {
        if (symbol.name == function.name || isColdPart(symbol.name) || symbol.size == 0
            || symbol.value == function.offset || cloneBase(symbol.name) != base) {
            continue;
        }
        if (std::find(function.clones.begin(), function.clones.end(), symbol.name) == function.clones.end()) {
            function.clones.push_back(symbol.name);
        }
    }
}

std::string describeSymbol(const ElfSymbol& symbol)
{
    return symbol.name + " at offset " + hexNumber(symbol.value) + ", " + std::to_string(symbol.size)
        + " bytes";
}

// Ranks the symbols at one address, lower first: global before weak before
// local, and within each, a function's own name before a copy's.
int preference(const ElfSymbol& symbol)
{
    int rank = symbol.binding == STB_GLOBAL ? 0 : symbol.binding == STB_WEAK ? 1 : 2;
    return rank * 2 + (cloneBase(symbol.name) == symbol.name ? 0 : 1);
}

} // namespace

std::string objectName(const LoadedObject& object)
{
    return object.mainProgram ? "the main program (" + object.path + ")" : object.path;
}

namespace {
struct ImageRange {
    std::uintptr_t address;
    std::size_t size;
    void* output;
};

bool readImageRanges(const void* object, const std::vector<ImageRange>& ranges, std::string& error)
{
    ImageSearch search;
    search.address = reinterpret_cast<std::uintptr_t>(object);
    ::dl_iterate_phdr(&visitImage, &search);
    if (!search.found) {
        error = "the address " + hexNumber(search.address) + " is not inside any object mapped by the loader";
        return false;
    }
    // Find each address in the file: the loadable segment holding it, within
    // the part stored in the file (a segment's tail past p_filesz is zeroed
    // memory, and the file does not contain it).
    struct Segment {
        std::uintptr_t from = 0;
        std::uintptr_t fileEnd = 0;
        std::uint64_t offset = 0;
    };
    struct Segments {
        std::uintptr_t bias = 0;
        std::vector<Segment> loads;
    } segments;
    segments.bias = search.bias;
    ::dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* data) {
            auto* wanted = static_cast<Segments*>(data);
            if (info->dlpi_addr != wanted->bias) {
                return 0;
            }
            for (int index = 0; index < info->dlpi_phnum; ++index) {
                const ElfW(Phdr)& header = info->dlpi_phdr[index];
                if (header.p_type == PT_LOAD) {
                    const std::uintptr_t from = info->dlpi_addr + header.p_vaddr;
                    wanted->loads.push_back(Segment{from, from + header.p_filesz, header.p_offset});
                }
            }
            return 1;
        },
        &segments);
    ImageSearch first;
    ::dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* data) {
            static_cast<ImageSearch*>(data)->bias = info->dlpi_addr;
            return 1;
        },
        &first);
    const bool mainProgram = search.bias == first.bias && search.name.empty();
    const Mapping mapping = mappingAt(search.address);
    if (!mapping.found) {
        error = "/proc/self/maps does not list a mapping that contains " + hexNumber(search.address);
        return false;
    }
    std::string openedBy;
    const int descriptor = openMappedFile(mapping, mainProgram, openedBy, error);
    if (descriptor < 0) {
        return false;
    }
    // The file has to be the one loaded, as for its symbols: a file rewritten
    // in place since it was mapped has a different build id.
    const ElfFile file = ElfFile::fromDescriptor(descriptor, mapping.path);
    if (!file.valid() || search.buildId.empty() || file.buildId() != search.buildId) {
        error = !file.valid() ? file.error()
                              : mapping.path + " is not the file the loaded image was mapped from "
                                               "(its build id differs, or the image does not have one)";
        ::close(descriptor);
        return false;
    }
    for (const auto& [address, size, output] : ranges) {
        const auto held = std::find_if(segments.loads.begin(), segments.loads.end(),
                                       [address, size](const Segment& segment) {
                                           return address >= segment.from && address <= segment.fileEnd
                                               && size <= segment.fileEnd - address;
                                       });
        if (held == segments.loads.end()
            || ::pread(descriptor, output, size, static_cast<off_t>(held->offset + (address - held->from)))
                != static_cast<ssize_t>(size)) {
            error = "the file does not hold bytes for " + hexNumber(address);
            ::close(descriptor);
            return false;
        }
    }
    ::close(descriptor);
    return true;
}
} // namespace

bool fileWordsAt(const void* object, const std::vector<std::uintptr_t>& addresses,
                 std::vector<std::uint64_t>& words, std::string& error)
{
    words.resize(addresses.size());
    std::vector<ImageRange> ranges;
    ranges.reserve(addresses.size());
    for (std::size_t i = 0; i < addresses.size(); ++i) {
        ranges.push_back({addresses[i], sizeof words[i], &words[i]});
    }
    if (readImageRanges(object, ranges, error)) {
        return true;
    }
    words.clear();
    return false;
}

bool fileBytesAt(const std::uintptr_t address, const std::size_t size,
                 std::vector<unsigned char>& bytes, std::string& error)
{
    bytes.resize(size);
    if (readImageRanges(reinterpret_cast<const void*>(address), {{address, size, bytes.data()}}, error)) {
        return true;
    }
    bytes.clear();
    return false;
}

std::shared_ptr<const LoadedObject> loadedObjectAt(const void* address, std::string& error)
{
    ImageSearch search;
    search.address = reinterpret_cast<std::uintptr_t>(address);
    ::dl_iterate_phdr(&visitImage, &search);
    if (!search.found) {
        error = "the address " + hexNumber(search.address) + " is not inside any object mapped by the loader";
        return nullptr;
    }
    // dl_iterate_phdr reports the main program first and with an empty name.
    ImageSearch first;
    first.address = 0;
    ::dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* data) {
            static_cast<ImageSearch*>(data)->bias = info->dlpi_addr;
            return 1;
        },
        &first);
    search.mainProgram = search.bias == first.bias && search.name.empty();
    // Only an object whose file was read is kept: while a read fails, each
    // lookup tries again, so supplying the file (or the capability) takes
    // effect at the next request.
    const std::lock_guard<std::mutex> hold(objectsLock);
    const auto known = objects.find(search.bias);
    if (known != objects.end() && known->second->buildId == search.buildId) {
        return known->second;
    }
    auto object = readObject(search, search.address);
    if (object->readError.empty()) {
        objects[search.bias] = object;
    }
    return object;
}

bool functionAt(const void* address, FunctionSymbol& function, std::string& error)
{
    function = FunctionSymbol{};
    if (address == nullptr) {
        error = "a function address is required";
        return false;
    }
    std::string objectError;
    function.object = loadedObjectAt(address, objectError);

    // First the dynamic symbol table, through the loader. dladdr returns the
    // nearest dynamic symbol at or before the address, and that symbol is the
    // function containing the address only when the address is within the
    // symbol's size.
    Dl_info info{};
    void* symbolPointer = nullptr;
    if (::dladdr1(address, &info, &symbolPointer, RTLD_DL_SYMENT) != 0 && symbolPointer != nullptr
        && info.dli_saddr != nullptr) {
        const auto* symbol = static_cast<const ElfW(Sym)*>(symbolPointer);
        const auto start = reinterpret_cast<std::uintptr_t>(info.dli_saddr);
        const auto at = reinterpret_cast<std::uintptr_t>(address);
        const std::string name = info.dli_sname != nullptr ? info.dli_sname : "?";
        if (info.dli_saddr == address) {
            if (ELF64_ST_TYPE(symbol->st_info) != STT_FUNC) {
                error = "'" + name + "' is not a function, so its bytes are not instructions to relocate";
                return false;
            }
            if (symbol->st_size == 0) {
                error = "the symbol '" + name + "' does not record a size, so the end of its body is unknown "
                        "and it cannot be swept for branches into the bytes that would be taken";
                return false;
            }
            function.entry = info.dli_saddr;
            function.size = static_cast<std::size_t>(symbol->st_size);
            function.name = name;
            function.table = ".dynsym";
            function.offset = function.object != nullptr ? start - function.object->bias : 0;
            addClones(function);
            return true;
        }
        if (ELF64_ST_TYPE(symbol->st_info) == STT_FUNC && at < start + symbol->st_size) {
            error = "this address is inside '" + name + "', " + hexNumber(at - start)
                + " bytes past its entry, and what would be patched is that entry and not what was asked for";
            return false;
        }
    }

    // Then the .symtab of the object's file.
    if (function.object == nullptr) {
        error = objectError;
        return false;
    }
    const LoadedObject& object = *function.object;
    if (!object.readError.empty()) {
        error = "the dynamic symbols do not include this address, and the .symtab of " + objectName(object)
            + " was not read: " + object.readError;
        return false;
    }
    if (!object.hasSymtab) {
        error = objectName(object) + " does not have a .symtab: it was stripped, and the dynamic symbols do not include this "
            "address. Building it without stripping provides the local functions' names and sizes";
        return false;
    }
    const std::uint64_t value = reinterpret_cast<std::uintptr_t>(address) - object.bias;
    const ElfSymbol* atEntry = nullptr;
    const ElfSymbol* sizeless = nullptr;
    const ElfSymbol* inside = nullptr;
    for (const ElfSymbol& symbol : object.functions) {
        if (symbol.value == value) {
            if (symbol.size == 0) {
                sizeless = &symbol;
            } else if (atEntry == nullptr || preference(symbol) < preference(*atEntry)
                       || (isColdPart(atEntry->name) && !isColdPart(symbol.name))) {
                atEntry = &symbol;
            }
        } else if (symbol.size != 0 && value > symbol.value && value < symbol.value + symbol.size) {
            inside = &symbol;
        }
    }
    if (atEntry == nullptr) {
        if (sizeless != nullptr) {
            error = "the symbol '" + sizeless->name + "' in the .symtab of " + objectName(object)
                + " does not record a size, so the end of its body is unknown and it cannot be swept";
        } else if (inside != nullptr) {
            error = "this address is inside '" + inside->name + "' (.symtab of " + objectName(object) + "), "
                + hexNumber(value - inside->value) + " bytes past its entry at offset "
                + hexNumber(inside->value) + ", and what would be patched is that entry and not what was asked for";
        } else {
            error = "this address, offset " + hexNumber(value) + " in " + objectName(object)
                + ", is not inside any function of its .symtab";
        }
        return false;
    }
    if (isColdPart(atEntry->name)) {
        error = "'" + atEntry->name + "' is a part of '" + cloneBase(atEntry->name)
            + "' the compiler moved out of line, entered only by jumps from that function's body; "
              "it is not an entry. Bind the function itself";
        return false;
    }
    function.entry = address;
    function.size = static_cast<std::size_t>(atEntry->size);
    function.name = atEntry->name;
    function.table = ".symtab";
    function.offset = atEntry->value;
    addClones(function);
    return true;
}

bool resolveFunction(const FunctionQuery& query, FunctionSymbol& function, std::string& error)
{
    function = FunctionSymbol{};
    if (query.name.empty()) {
        error = "a function name is required";
        return false;
    }
    // The object, as a dlopen handle.
    void* handle = query.handle;
    bool opened = false;
    if (handle == nullptr && !query.path.empty()) {
        handle = ::dlopen(query.path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
        if (handle == nullptr) {
            error = query.path + " is not loaded in this process";
            return false;
        }
        opened = true;
    }
    const void* inObject = query.inObject;
    if (inObject == nullptr && handle != nullptr) {
        link_map* map = nullptr;
        if (::dlinfo(handle, RTLD_DI_LINKMAP, &map) != 0 || map == nullptr) {
            error = "the loader does not describe this handle";
            if (opened) {
                ::dlclose(handle);
            }
            return false;
        }
        inObject = map->l_ld;
    }
    const bool wholeProcess = inObject == nullptr;
    if (wholeProcess) {
        // Look in the main program: dl_iterate_phdr reports it first, and the
        // callback takes the address of its first loadable segment.
        ::dl_iterate_phdr(
            [](dl_phdr_info* info, std::size_t, void* data) {
                for (int index = 0; index < info->dlpi_phnum; ++index) {
                    if (info->dlpi_phdr[index].p_type == PT_LOAD) {
                        *static_cast<const void**>(data) =
                            reinterpret_cast<const void*>(info->dlpi_addr + info->dlpi_phdr[index].p_vaddr);
                        break;
                    }
                }
                return 1;
            },
            &inObject);
    }
    std::string objectError;
    std::shared_ptr<const LoadedObject> object = loadedObjectAt(inObject, objectError);

    // First a dynamic symbol with that name, unless the query selects by
    // offset.
    if (!query.offset.has_value()) {
        void* found = ::dlsym(wholeProcess ? RTLD_DEFAULT : handle, query.name.c_str());
        std::string ignored;
        const auto foundIn = found != nullptr ? loadedObjectAt(found, ignored) : nullptr;
        if (found != nullptr && (wholeProcess || (foundIn != nullptr && object != nullptr
                                                  && foundIn->bias == object->bias))) {
            if (opened) {
                ::dlclose(handle);
            }
            return functionAt(found, function, error);
        }
    }
    if (opened) {
        ::dlclose(handle);
    }
    if (object == nullptr) {
        error = objectError;
        return false;
    }
    if (!object->readError.empty()) {
        error = "there is no dynamic symbol called " + query.name + ", and the .symtab of " + objectName(*object)
            + " was not read: " + object->readError;
        return false;
    }
    if (!object->hasSymtab) {
        error = "there is no dynamic symbol called " + query.name + ", and " + objectName(*object)
            + " does not have a .symtab: it was stripped. Building it without stripping provides the local "
              "functions' names and sizes";
        return false;
    }
    std::vector<const ElfSymbol*> candidates;
    for (const ElfSymbol& symbol : object->functions) {
        if (symbol.name == query.name) {
            candidates.push_back(&symbol);
        }
    }
    if (candidates.empty()) {
        error = "neither the dynamic symbols nor the .symtab of " + objectName(*object)
            + " have a function called " + query.name
            + (wholeProcess ? ". A local function of a loaded module is found when the module is given as "
                              "the object: the path it was loaded from, its handle, or an address inside it"
                            : "");
        return false;
    }
    const ElfSymbol* chosen = nullptr;
    if (query.offset.has_value()) {
        for (const ElfSymbol* candidate : candidates) {
            if (candidate->value == *query.offset) {
                chosen = candidate;
            }
        }
    } else if (candidates.size() == 1) {
        chosen = candidates.front();
    }
    if (chosen == nullptr) {
        std::string list;
        for (const ElfSymbol* candidate : candidates) {
            list += (list.empty() ? "" : "; ") + describeSymbol(*candidate);
        }
        error = (query.offset.has_value()
                     ? "there is no function called " + query.name + " at offset " + hexNumber(*query.offset)
                     : std::to_string(candidates.size()) + " functions are called " + query.name)
            + " in the .symtab of " + objectName(*object) + ": " + list
            + ". Choose one of them by its offset";
        return false;
    }
    return functionAt(reinterpret_cast<const void*>(object->bias + chosen->value), function, error);
}

} // namespace runtime_agent
