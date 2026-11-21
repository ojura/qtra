#pragma once

// ELF files and the functions of loaded objects.
//
// One reader for every ELF file the agent opens: the interface record of a
// module (module_interface.cpp) is one of its sections, and the functions the
// planner relocates are found in its symbol tables. One resolver from a name
// to a function, with one rule: the dynamic symbol table first, then the
// object's .symtab, which also holds local functions (static ones, those in
// an anonymous namespace, and those a version script hides).
//
// The .symtab is not mapped by the loader, so it is read from the file the
// object was mapped from. That file is found from the mapping that contains
// the address (/proc/self/maps), opened through /proc/self/map_files where
// the process may (an unprivileged process lacks CAP_CHECKPOINT_RESTORE, and
// the kernel then refuses with EPERM), through /proc/self/exe for the main
// program, and otherwise by the path on the maps line. What was opened is
// used only when its device and inode are the mapping's and its build-id note
// is the one in the loaded image's memory, so a file replaced by a rebuild,
// by copy and rename or by a write in place is refused, never read for the
// symbols of another build. An object whose .symtab was stripped could have
// it supplied by its detached debug file, which debuggers find by build id
// (/usr/lib/debug/.build-id/<2 hex>/<rest>.debug): reading that file instead
// is a lookup by the build id this file already reads, and is not built.
//
// Plain C++ and libc, so a module built for a host that predates this file
// compiles it in. The readers of a request's JSON at the end of this header
// are inline and compiled only where Qt Core is (QT_CORE_LIB), so the
// selftests that build elf_object.cpp without Qt keep building.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace runtime_agent {

struct ElfSymbol {
    std::string name;
    // The value in the file: for a function, its virtual address in the file,
    // to which the object's load bias is added.
    std::uint64_t value = 0;
    std::uint64_t size = 0;
    unsigned char type = 0;     // STT_*
    unsigned char binding = 0;  // STB_*
    std::uint16_t section = 0;  // st_shndx
};

class ElfFile {
public:
    // The whole file, read from an open descriptor; name is for messages.
    [[nodiscard]] static ElfFile fromDescriptor(int descriptor, const std::string& name);
    [[nodiscard]] static ElfFile fromPath(const std::string& path);

    [[nodiscard]] bool valid() const noexcept { return m_error.empty(); }
    [[nodiscard]] const std::string& error() const noexcept { return m_error; }
    [[nodiscard]] const std::string& name() const noexcept { return m_name; }

    // The bytes of the first section of this name, or false when there is none.
    [[nodiscard]] bool section(const char* name, std::string& bytes) const;
    [[nodiscard]] bool hasSection(const char* name) const;

    // Every symbol of the symbol table section of this name (".symtab" or
    // ".dynsym"), empty when there is none.
    [[nodiscard]] std::vector<ElfSymbol> symbols(const char* table) const;

    // The GNU build-id note as lowercase hex, empty when the file has none.
    [[nodiscard]] std::string buildId() const;

private:
    struct Section {
        std::uint32_t nameOffset = 0;
        std::uint32_t type = 0;
        std::uint64_t offset = 0;
        std::uint64_t size = 0;
        std::uint32_t link = 0;
        std::uint64_t entrySize = 0;
    };
    [[nodiscard]] const Section* find(const char* name) const;
    [[nodiscard]] std::string sectionName(const Section& section) const;
    void parse();

    std::string m_name;
    std::string m_error;
    std::string m_data;
    std::vector<Section> m_sections;
    std::size_t m_names = 0;
};

// A loaded object, and what was read from the file it is mapped from.
struct LoadedObject {
    // The path on the maps line, or the main program's file.
    std::string path;
    bool mainProgram = false;
    // Added to a symbol's value to give its address in this process.
    std::uintptr_t bias = 0;
    // The build id in the loaded image's memory, as hex.
    std::string buildId;
    // How the file was opened: "map_files", "exe" or "path"; empty when it
    // could not be read, and readError then says why.
    std::string openedBy;
    std::string readError;
    bool hasSymtab = false;
    // The defined functions of its .symtab.
    std::vector<ElfSymbol> functions;
};

// The loaded object an address is in, with its .symtab read once and kept
// (objects are never unloaded). Null with error set when the address is in
// no loaded object. A file that could not be read gives an object whose
// readError says why; that object is not kept, so the next lookup reads again.
[[nodiscard]] std::shared_ptr<const LoadedObject> loadedObjectAt(const void* address,
                                                                std::string& error);

// A function found by address or by name.
struct FunctionSymbol {
    const void* entry = nullptr;
    std::size_t size = 0;
    std::string name;
    // ".dynsym" or ".symtab": where the name and extent came from.
    std::string table;
    // The symbol's value in the file, which is how a request names one of
    // several local functions of the same name.
    std::uint64_t offset = 0;
    std::shared_ptr<const LoadedObject> object;
    // Other functions of the object's .symtab that are copies of this one
    // made by the compiler (name.constprop.N, name.isra.N, name.part.N,
    // name.lto_priv.N, or the function this one is a copy of). Calls into
    // them do not pass through this entry.
    std::vector<std::string> clones;
};

// The function whose entry is at address: from the dynamic symbol table when
// it names a function there, and otherwise from the .symtab of the object
// the address is mapped from. False with error saying why there is none: the
// address is inside a function and not at its entry, in no function, in a
// function of size 0, in a compiler-made fragment (.cold) that is not an
// entry, or in an object whose .symtab is missing or could not be read.
[[nodiscard]] bool functionAt(const void* address, FunctionSymbol& function, std::string& error);

// A request for a function by name.
struct FunctionQuery {
    std::string name;
    // The object to look in, by an address inside it, a dlopen handle or the
    // path it was loaded from; none of them means the dynamic symbols of the
    // whole process and then the main program's .symtab.
    const void* inObject = nullptr;
    void* handle = nullptr;
    std::string path;
    // Which of several functions of this name, by offset (FunctionSymbol::offset).
    std::optional<std::uint64_t> offset;
};

// The function a query names, by one rule: a dynamic symbol of that name
// first, then the .symtab of the object. Several .symtab functions of one
// name are refused with each candidate's offset and size, and a query with
// an offset takes the one at that offset.
[[nodiscard]] bool resolveFunction(const FunctionQuery& query, FunctionSymbol& function,
                                   std::string& error);

// The object's name for messages: its path, or "the main program".
[[nodiscard]] std::string objectName(const LoadedObject& object);

// How a request names a function, by one rule for every reader of a request:
// the protocol's patch.check, patch.release and symbol.resolve, the
// patch-service module's check and release, and modules such as the test
// tracer.
//   symbol  "0x<hex>" is the function's address, taken as it is (object and
//           offset are then not read); any other text is a name;
//   object  where the name is looked up: "0x<hex>" is an address inside the
//           object, other text the path it was loaded from, and empty the
//           process's dynamic symbols and then the main program's .symtab;
//   offset  which of several local functions of that name, as a status
//           reports it ("0x<hex>"), or decimal; empty for none.
struct FunctionRequest {
    // Set when symbol is an address.
    const void* address = nullptr;
    // Otherwise the query resolveFunction answers.
    FunctionQuery query;
};

// The request the three fields make. False with error set when the symbol is
// empty, or an address, an object address or an offset is not a number.
[[nodiscard]] bool parseFunctionRequest(std::string_view symbol, std::string_view object,
                                        std::string_view offset, FunctionRequest& request,
                                        std::string& error);

} // namespace runtime_agent

#ifdef QT_CORE_LIB
#include <QFile>
#include <QJsonObject>
#include <QJsonValue>

namespace runtime_agent {

// The same rule, read from a request's JSON values: symbol and object are
// text, and offset is text or a whole number.
[[nodiscard]] inline bool functionRequestFrom(const QJsonValue& symbol, const QJsonValue& object,
                                              const QJsonValue& offset, FunctionRequest& request,
                                              std::string& error)
{
    const auto absent = [](const QJsonValue& value) { return value.isUndefined() || value.isNull(); };
    if (!symbol.isString() && !absent(symbol)) {
        error = "symbol must be text: a name or \"0x<hex>\"";
        return false;
    }
    if (!object.isString() && !absent(object)) {
        error = "object must be text: the path a module was loaded from or \"0x<hex>\"";
        return false;
    }
    std::string offsetText;
    if (offset.isDouble()) {
        const double number = offset.toDouble();
        if (!(number >= 0 && number < 18446744073709551616.0)
            || number != static_cast<double>(static_cast<std::uint64_t>(number))) {
            error = "offset " + QString::number(number).toStdString() + " is not a whole number";
            return false;
        }
        offsetText = std::to_string(static_cast<std::uint64_t>(number));
    } else if (offset.isString()) {
        offsetText = offset.toString().toStdString();
    } else if (!absent(offset)) {
        error = "offset must be \"0x<hex>\", decimal text or a whole number";
        return false;
    }
    return parseFunctionRequest(symbol.toString().toStdString(),
                                QFile::encodeName(object.toString()).toStdString(), offsetText,
                                request, error);
}

// A value that names a function on its own: the symbol as text, or an object
// {symbol, object, offset}.
[[nodiscard]] inline bool functionRequestFrom(const QJsonValue& named, FunctionRequest& request,
                                              std::string& error)
{
    if (!named.isObject()) {
        return functionRequestFrom(named, QJsonValue(), QJsonValue(), request, error);
    }
    const QJsonObject fields = named.toObject();
    return functionRequestFrom(fields.value(QStringLiteral("symbol")),
                               fields.value(QStringLiteral("object")),
                               fields.value(QStringLiteral("offset")), request, error);
}

} // namespace runtime_agent
#endif
