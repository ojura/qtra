#pragma once

// This file reads ELF files and finds the functions of loaded objects.
//
// ElfFile is the one reader for every ELF file the agent opens: a module's
// interface record (module_interface.cpp) is one of the module's sections, and
// the functions relocated by the planner are found in the symbol tables.
// resolveFunction is the one resolver from a name to a function, and it
// applies one rule: the dynamic symbol table first, then the object's .symtab.
// The .symtab also holds local functions: static functions, functions in an
// anonymous namespace, and functions hidden by a version script.
//
// The loader does not map the .symtab, so it is read from the file behind the
// object's mapping. The mapping that contains the address (/proc/self/maps)
// identifies that file. The file is opened through /proc/self/map_files when
// the process is allowed to (opening a map_files link needs
// CAP_CHECKPOINT_RESTORE, and an unprivileged process lacks it, so the kernel
// refuses with EPERM), through /proc/self/exe for the main program, and
// otherwise by the path on the maps line. The opened file is used only when
// its device and inode match the mapping's and its build-id note matches the
// one in the loaded image's memory. So a file replaced by a rebuild, by copy
// and rename or by a write in place is refused, and the symbols of one build
// are not read from the file of another. When the verified file lacks a
// .symtab, the GNU build-id path and the debuglink paths are searched for a
// separate debug file with the loaded build id. When the runtime ELF has a
// .gnu_debuglink section, the debug file must also match its CRC.
//
// The code uses only C++ and libc, so a module can compile it in to resolve a
// function when the host's find_symbol does not find it (a local function of
// another object, or one of several functions with the same name).
// function_json.h reads a request's JSON into a FunctionRequest, and it uses
// Qt Core.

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
    // The value in the file: for a function, its virtual address in the file.
    // Adding the object's load bias gives its address in the process.
    std::uint64_t value = 0;
    std::uint64_t size = 0;
    unsigned char type = 0;     // STT_*
    unsigned char binding = 0;  // STB_*
    std::uint16_t section = 0;  // st_shndx
};

class ElfFile {
public:
    // Reads the whole file from an open descriptor; name is used in messages.
    [[nodiscard]] static ElfFile fromDescriptor(int descriptor, const std::string& name);
    [[nodiscard]] static ElfFile fromPath(const std::string& path);

    [[nodiscard]] bool valid() const noexcept { return m_error.empty(); }
    [[nodiscard]] const std::string& error() const noexcept { return m_error; }
    [[nodiscard]] const std::string& name() const noexcept { return m_name; }

    // Copies the bytes of the first section with this name, and returns false
    // when the file lacks such a section.
    [[nodiscard]] bool section(const char* name, std::string& bytes) const;
    [[nodiscard]] bool hasSection(const char* name) const;

    // Returns every symbol of the symbol table section with this name
    // (".symtab" or ".dynsym"), or an empty list when the file lacks that
    // section.
    [[nodiscard]] std::vector<ElfSymbol> symbols(const char* table) const;

    // Returns the GNU build-id note as lowercase hex, or an empty string when
    // the file lacks one.
    [[nodiscard]] std::string buildId() const;

    // Returns the CRC-32 of the bytes read from the file, computed as for a
    // GNU debuglink.
    [[nodiscard]] std::uint32_t debugLinkCrc() const;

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

// A loaded object, and the data read from its file.
struct LoadedObject {
    // The path on the maps line, or the main program's file.
    std::string path;
    bool mainProgram = false;
    // Added to a symbol's value to give its address in this process.
    std::uintptr_t bias = 0;
    // The build id in the loaded image's memory, as hex.
    std::string buildId;
    // How the file with the symbols was opened: "map_files", "exe" or "path",
    // or, for a separate debug file, how it was found and its path. Empty on
    // failure; readError gives the reason.
    std::string openedBy;
    std::string readError;
    bool hasSymtab = false;
    // The defined functions of its .symtab.
    std::vector<ElfSymbol> functions;
};

// Returns the loaded object that contains an address, with its .symtab read
// once and kept (the host does not unload objects). Returns null with error
// set when the address is outside every loaded object. When the file cannot
// be read, the returned object's readError holds the reason; that object is
// not kept, so the next lookup reads the file again.
[[nodiscard]] std::shared_ptr<const LoadedObject> loadedObjectAt(const void* address,
                                                                std::string& error);

// Reads the 8-byte words at each of `addresses` (addresses in this process,
// inside the loaded object that holds `object`) from that object's file, as
// the linker wrote them, before the loader relocated anything. A packed
// relative relocation (DT_RELR) stores only the word's position, and the
// loader adds the load bias to the word's value in the file. The file is
// opened and checked as for its symbols. Returns false with error set when
// the file cannot be read, or when an address is outside the part of a
// loadable segment stored in the file.
[[nodiscard]] bool fileWordsAt(const void* object, const std::vector<std::uintptr_t>& addresses,
                               std::vector<std::uint64_t>& words, std::string& error);

// Reads exactly size bytes at a loaded address from the object's verified
// file.
[[nodiscard]] bool fileBytesAt(std::uintptr_t address, std::size_t size,
                               std::vector<unsigned char>& bytes, std::string& error);

// A function found by address or by name.
struct FunctionSymbol {
    const void* entry = nullptr;
    std::size_t size = 0;
    std::string name;
    // ".dynsym" or ".symtab": the table that gave the name and the size.
    std::string table;
    // The symbol's value in the file. A request gives this offset to select
    // one of several local functions with the same name.
    std::uint64_t offset = 0;
    std::shared_ptr<const LoadedObject> object;
    // Other functions in the object's .symtab that are copies of this one
    // made by the compiler (name.constprop.N, name.isra.N, name.part.N,
    // name.lto_priv.N), or the original function when this one is itself such
    // a copy. Calls into them do not pass through this entry.
    std::vector<std::string> clones;
};

// Finds the function whose entry is at address: from the dynamic symbol table
// when a dynamic function symbol starts there, and otherwise from the .symtab
// of the object that contains the address. Returns false with error set to
// the reason when the address is not a function's entry: it is at a dynamic
// symbol that is not a function, inside a function and not at its entry,
// outside every function, in a function of size 0, in a part that the
// compiler moved out of line (.cold) and that is not an entry, or in an object
// whose .symtab is missing or could not be read.
[[nodiscard]] bool functionAt(const void* address, FunctionSymbol& function, std::string& error);

// A request for a function by name.
struct FunctionQuery {
    std::string name;
    // The object to look in, given by an address inside it, a dlopen handle,
    // or its load path. When all three are empty, the lookup
    // searches the dynamic symbols of the whole process and then the main
    // program's .symtab.
    const void* inObject = nullptr;
    void* handle = nullptr;
    std::string path;
    // Selects one of several functions with this name by its offset
    // (FunctionSymbol::offset).
    std::optional<std::uint64_t> offset;
};

// Finds the function requested by a query, by one rule: a dynamic symbol with
// that name first, then the .symtab of the object. A query that gives an
// offset skips the dynamic symbols and takes the .symtab function at that
// offset. When several .symtab functions have the name and the query does not
// give an offset, the query is refused with each candidate's offset and
// size.
[[nodiscard]] bool resolveFunction(const FunctionQuery& query, FunctionSymbol& function,
                                   std::string& error);

// The object's name for messages: its path, or "the main program" followed
// by the path in parentheses.
[[nodiscard]] std::string objectName(const LoadedObject& object);

// How a request identifies a function, by one rule for every reader of a
// request: the protocol's patch.check, patch.release and symbol.resolve, and
// modules such as the test tracer.
//   symbol  "0x<hex>" is the function's address, used as it is (object and
//           offset are then not read); any other text is a name;
//   object  where the name is looked up: "0x<hex>" is an address inside the
//           object, other text is the object's load path, and an empty
//           object means the process's dynamic symbols and then the main
//           program's .symtab;
//   offset  selects one of several local functions with that name, written
//           as a status reports it ("0x<hex>") or in decimal; it may be
//           empty.
struct FunctionRequest {
    // Set when symbol is an address.
    const void* address = nullptr;
    // Otherwise the query, for resolveFunction.
    FunctionQuery query;
};

// Parses the three fields of a request, given as text. Returns false with
// error set when the symbol is empty, or when an address, an object address
// or an offset is not a number. function_json.h reads the fields from a
// request's JSON.
[[nodiscard]] bool parseFunctionRequest(std::string_view symbol, std::string_view object,
                                        std::string_view offset, FunctionRequest& request,
                                        std::string& error);

} // namespace runtime_agent
