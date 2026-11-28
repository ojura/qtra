#include "agent/got_site.h"

#include "agent/elf_object.h"
#include "agent/errno_text.h"
#include "agent/page_span.h"
#include "agent/patch_site.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

namespace runtime_agent {
namespace {

// One object's relocation tables, read from its own dynamic section.
//
// There are two tables, because a caller reaches a function in two ways. A
// call through the procedure linkage table uses the jump slots. The ordinary
// data relocations hold the rest, and in an object built without stubs, its
// calls go straight through slots among these relocations.
struct DynamicTables {
    const ElfW(Rela)* jumpSlots = nullptr;
    std::size_t jumpSlotBytes = 0;
    const ElfW(Rela)* data = nullptr;
    std::size_t dataBytes = 0;
    std::size_t dataEntryBytes = sizeof(ElfW(Rela));
    // Relative relocations packed into a bitmap (DT_RELR). A linker writes
    // these in place of R_X86_64_RELATIVE entries in the table above.
    const ElfW(Relr)* packed = nullptr;
    std::size_t packedBytes = 0;
    const ElfW(Sym)* symbols = nullptr;
    const char* strings = nullptr;

    [[nodiscard]] bool usable() const noexcept
    {
        return symbols != nullptr && strings != nullptr;
    }
};

// Converts a dynamic entry's pointer to an address in this process.
//
// For most objects the loader relocates these pointers, and for some it
// leaves the link-time values. Both happen in practice, so the base is added
// only when the value is clearly not an address in the process yet. An
// object's load address is the lowest address inside it, so a value below the
// load address has not been relocated.
const void* asLoadedAddress(const ElfW(Addr) value, const ElfW(Addr) base)
{
    const ElfW(Addr) resolved = value < base ? value + base : value;
    return reinterpret_cast<const void*>(resolved);
}

DynamicTables tablesOf(const dl_phdr_info& object)
{
    DynamicTables tables;
    const ElfW(Dyn)* dynamic = nullptr;
    for (int i = 0; i < object.dlpi_phnum; ++i) {
        if (object.dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dynamic = reinterpret_cast<const ElfW(Dyn)*>(object.dlpi_addr
                                                         + object.dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (dynamic == nullptr) {
        return tables;
    }

    bool jumpSlotsAreRela = false;
    for (const ElfW(Dyn)* entry = dynamic; entry->d_tag != DT_NULL; ++entry) {
        switch (entry->d_tag) {
        case DT_JMPREL:
            tables.jumpSlots = static_cast<const ElfW(Rela)*>(
                asLoadedAddress(entry->d_un.d_ptr, object.dlpi_addr));
            break;
        case DT_PLTRELSZ:
            tables.jumpSlotBytes = entry->d_un.d_val;
            break;
        case DT_PLTREL:
            jumpSlotsAreRela = entry->d_un.d_val == DT_RELA;
            break;
        case DT_RELA:
            tables.data = static_cast<const ElfW(Rela)*>(
                asLoadedAddress(entry->d_un.d_ptr, object.dlpi_addr));
            break;
        case DT_RELASZ:
            tables.dataBytes = entry->d_un.d_val;
            break;
        case DT_RELAENT:
            tables.dataEntryBytes = entry->d_un.d_val;
            break;
        case DT_RELR:
            tables.packed = static_cast<const ElfW(Relr)*>(
                asLoadedAddress(entry->d_un.d_ptr, object.dlpi_addr));
            break;
        case DT_RELRSZ:
            tables.packedBytes = entry->d_un.d_val;
            break;
        case DT_SYMTAB:
            tables.symbols = static_cast<const ElfW(Sym)*>(
                asLoadedAddress(entry->d_un.d_ptr, object.dlpi_addr));
            break;
        case DT_STRTAB:
            tables.strings = static_cast<const char*>(
                asLoadedAddress(entry->d_un.d_ptr, object.dlpi_addr));
            break;
        default:
            break;
        }
    }

    if (!jumpSlotsAreRela) {
        // x86-64 objects use relocations with addends (DT_RELA). This code
        // does not handle jump slots in the other format (DT_REL), and reading
        // them as Rela entries would read a different struct through the same
        // pointer.
        tables.jumpSlots = nullptr;
        tables.jumpSlotBytes = 0;
    }
    if (tables.dataEntryBytes != sizeof(ElfW(Rela))) {
        tables.data = nullptr;
        tables.dataBytes = 0;
    }
    return tables;
}

// The address range of an object's executable segments. The object's
// resolver stubs are inside this range.
struct Span {
    ElfW(Addr) lowest = ~ElfW(Addr){0};
    ElfW(Addr) highest = 0;

    [[nodiscard]] bool contains(const void* address) const noexcept
    {
        const auto value = reinterpret_cast<ElfW(Addr)>(address);
        return value >= lowest && value < highest;
    }
};

Span executableSpanOf(const dl_phdr_info& object)
{
    Span span;
    for (int i = 0; i < object.dlpi_phnum; ++i) {
        const ElfW(Phdr)& header = object.dlpi_phdr[i];
        if (header.p_type != PT_LOAD || (header.p_flags & PF_X) == 0) {
            continue;
        }
        const ElfW(Addr) from = object.dlpi_addr + header.p_vaddr;
        span.lowest = from < span.lowest ? from : span.lowest;
        const ElfW(Addr) to = from + header.p_memsz;
        span.highest = to > span.highest ? to : span.highest;
    }
    return span;
}

bool namesObject(const dl_phdr_info& object, const CallerQuery& query)
{
    if (query.identity.known()) {
        return reinterpret_cast<const void*>(object.dlpi_addr) == query.identity.base;
    }
    const std::string name = object.dlpi_name != nullptr ? object.dlpi_name : "";
    if (query.nameSuffix.empty()) {
        // dl_iterate_phdr reports the main executable with an empty name.
        return name.empty();
    }
    return name.size() >= query.nameSuffix.size()
        && name.compare(name.size() - query.nameSuffix.size(), query.nameSuffix.size(),
                        query.nameSuffix)
            == 0;
}

CallerIdentity identityOf(const dl_phdr_info& object)
{
    CallerIdentity who;
    who.name = object.dlpi_name != nullptr ? object.dlpi_name : "";
    who.base = reinterpret_cast<const void*>(object.dlpi_addr);
    return who;
}

// A request for the words that hold a function's address
// (got_site.h, resolveGotSlots): "&name" or "&0x<address>", and "@0x<offset>"
// after either to select the one word at that offset from the object's base.
struct AddressWords {
    bool requested = false;
    std::string name;
    std::uintptr_t address = 0;
    bool hasOffset = false;
    std::uintptr_t offset = 0;
};

bool hexNumber(const std::string& text, std::uintptr_t& value)
{
    if (text.size() <= address_word::hexPrefix.size() || !text.starts_with(address_word::hexPrefix)) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    value = static_cast<std::uintptr_t>(std::strtoull(text.c_str() + address_word::hexPrefix.size(), &end, 16));
    return errno == 0 && end != nullptr && *end == '\0';
}

bool parseAddressWords(const std::string& symbol, AddressWords& words, std::string& error)
{
    if (symbol.empty() || symbol[0] != address_word::prefix) {
        return true;
    }
    words.requested = true;
    std::string named = symbol.substr(1);
    if (const std::size_t at = named.find(address_word::offsetSeparator); at != std::string::npos) {
        if (!hexNumber(named.substr(at + 1), words.offset)) {
            error = "'" + symbol + "': the offset after '@' has to be 0x and hex digits";
            return false;
        }
        words.hasOffset = true;
        named.resize(at);
    }
    if (named.empty()) {
        error = "'" + symbol + "' does not refer to a function: give &name or &0x<address>";
        return false;
    }
    if (named.starts_with(address_word::hexPrefix) && !hexNumber(named, words.address)) {
        error = "'" + symbol + "': the address has to be 0x and hex digits";
        return false;
    }
    words.name = named;
    return true;
}

struct Search {
    const CallerQuery* caller = nullptr;
    const std::string* symbol = nullptr;
    const AddressWords* words = nullptr;
    std::vector<GotSite>* sites = nullptr;
    std::vector<CallableSymbol>* names = nullptr;
    bool sawObject = false;
    bool sawUnbound = false;
    std::string failure;
};

// Returns the address of the function referred to by a name in this object:
// the function defined by the object under that dynamic symbol, and otherwise
// the process's resolution of the name (dlsym with RTLD_DEFAULT), because the
// object's relocations that refer to the name were bound to that function.
// Returns 0 when neither lookup finds the name.
std::uintptr_t addressFor(const dl_phdr_info& object, const std::string& name)
{
    const bool main = object.dlpi_name == nullptr || object.dlpi_name[0] == '\0';
    if (void* const handle = ::dlopen(main ? nullptr : object.dlpi_name, RTLD_LAZY | RTLD_NOLOAD)) {
        void* const found = ::dlsym(handle, name.c_str());
        Dl_info info{};
        const bool here = found != nullptr && ::dladdr(found, &info) != 0
            && reinterpret_cast<ElfW(Addr)>(info.dli_fbase) == object.dlpi_addr;
        (void)::dlclose(handle);
        if (here) {
            return reinterpret_cast<std::uintptr_t>(found);
        }
    }
    return reinterpret_cast<std::uintptr_t>(::dlsym(RTLD_DEFAULT, name.c_str()));
}

// Records one word that held the function's address when the loader
// relocated it.
void considerWord(const dl_phdr_info& object, const ElfW(Addr) offset, const std::uintptr_t target,
                  Search& search)
{
    const AddressWords& words = *search.words;
    if (words.hasOffset && offset != words.offset) {
        return;
    }
    auto** slot = reinterpret_cast<void**>(object.dlpi_addr + offset);
    GotSite site;
    site.caller = identityOf(object);
    site.symbol = words.name;
    site.kind = CallKind::AddressWord;
    site.slot = slot;
    // The function's address, as written there by the loader, whatever the
    // word holds now: a binding already on the word has put its replacement
    // there. GotRegistry::bind refuses a first binding on a word that holds
    // any other value.
    site.resolved = reinterpret_cast<void*>(target);
    if (!pageProtectionOf(slot, site.pageProtection, search.failure)) {
        return;
    }
    search.sites->push_back(std::move(site));
}

// Finds every data word of the object relocated by the loader to hold target:
// a relative relocation whose result is target (in the relocation table or
// packed), or an absolute or GOT relocation that refers to the function by its
// symbol.
void visitWords(const dl_phdr_info& object, const DynamicTables& tables, Search& search)
{
    const AddressWords& words = *search.words;
    const std::uintptr_t target = words.address != 0 ? words.address : addressFor(object, words.name);
    if (target == 0) {
        search.failure = "this process does not have a dynamic symbol called '" + words.name
            + "'; refer to a local function by its address, &0x<address>";
        return;
    }
    const std::size_t dataEntries = tables.data != nullptr
        ? tables.dataBytes / sizeof(ElfW(Rela))
        : 0;
    for (std::size_t i = 0; i < dataEntries && search.failure.empty(); ++i) {
        const ElfW(Rela)& relocation = tables.data[i];
        const auto type = ELF64_R_TYPE(relocation.r_info);
        if (type == R_X86_64_RELATIVE) {
            if (object.dlpi_addr + static_cast<ElfW(Addr)>(relocation.r_addend) == target) {
                considerWord(object, relocation.r_offset, target, search);
            }
            continue;
        }
        if ((type == R_X86_64_64 || type == R_X86_64_GLOB_DAT) && relocation.r_addend == 0
            && tables.usable() && words.address == 0) {
            const ElfW(Sym)& symbol = tables.symbols[ELF64_R_SYM(relocation.r_info)];
            if (words.name == tables.strings + symbol.st_name) {
                considerWord(object, relocation.r_offset, target, search);
            }
        }
    }
    // In a packed list, an even entry is the offset of a word to relocate, and
    // the word after it is where the next bitmap entry starts; an odd entry is
    // a bitmap of the 63 words that follow the position, with bit n set for
    // the word n - 1 words after it. A packed relocation does not have its own
    // addend: the loader adds the load bias to the word's value in the file.
    // So the word's link-time content is read from the file. A binding's store
    // into the word does not change the file, so a word is found like any
    // other even while it holds a binding's replacement.
    const std::size_t packedEntries = tables.packed != nullptr
        ? tables.packedBytes / sizeof(ElfW(Relr))
        : 0;
    std::vector<std::uintptr_t> packed;
    ElfW(Addr) position = 0;
    for (std::size_t i = 0; i < packedEntries; ++i) {
        const ElfW(Relr) entry = tables.packed[i];
        if ((entry & 1U) == 0) {
            packed.push_back(object.dlpi_addr + entry);
            position = entry + sizeof(ElfW(Addr));
            continue;
        }
        for (unsigned bit = 1; bit < 64; ++bit) {
            if (((entry >> bit) & 1U) != 0) {
                packed.push_back(object.dlpi_addr + position + (bit - 1) * sizeof(ElfW(Addr)));
            }
        }
        position += 63 * sizeof(ElfW(Addr));
    }
    if (packed.empty() || !search.failure.empty()) {
        return;
    }
    std::vector<std::uint64_t> linked;
    std::string why;
    if (!fileWordsAt(reinterpret_cast<const void*>(object.dlpi_addr), packed, linked, why)) {
        search.failure = "the object's relative relocations are packed (DT_RELR), and the words' "
                         "link-time content could not be read from its file: " + why;
        return;
    }
    for (std::size_t i = 0; i < packed.size() && search.failure.empty(); ++i) {
        if (object.dlpi_addr + linked[i] == target) {
            considerWord(object, packed[i] - object.dlpi_addr, target, search);
        }
    }
}

// Offers one relocation to the search. The search collects either the
// matching slots or every callable symbol.
void consider(const dl_phdr_info& object,
              const DynamicTables& tables,
              const Span& code,
              const ElfW(Rela)& relocation,
              const CallKind kind,
              Search& search)
{
    const ElfW(Sym)& symbol = tables.symbols[ELF64_R_SYM(relocation.r_info)];
    const char* name = tables.strings + symbol.st_name;
    if (name == nullptr || name[0] == '\0') {
        return;
    }

    if (search.names != nullptr) {
        search.names->push_back(CallableSymbol{identityOf(object), name, kind});
        return;
    }
    if (*search.symbol != name) {
        return;
    }

    auto** slot = reinterpret_cast<void**>(object.dlpi_addr + relocation.r_offset);

    GotSite site;
    site.caller = identityOf(object);
    site.symbol = name;
    site.kind = kind;
    site.slot = slot;
    site.resolved = *slot;

    // The page's permissions are recorded at resolve time, so a restore puts
    // back the permissions chosen by the loader. When they cannot be read, the
    // resolve fails: assuming read-only would downgrade the permissions of a
    // lazily bound object's table, and this field exists to prevent that. A
    // site whose restore would set the wrong permissions is not handed to a
    // caller.
    if (!pageProtectionOf(slot, site.pageProtection, search.failure)) {
        return;
    }

    // A jump slot that still points into its own object's code holds that
    // object's resolver stub, so the loader has not bound it yet and will
    // write the function's address there on the first call. A slot reached
    // without a stub is filled before any code runs, so this check applies
    // only to jump slots.
    //
    // The jump slot of an object that resolves a symbol to its own definition
    // looks the same, and it is refused although a redirect would have worked.
    // That is the safer error: the refusal tells the caller what was found, and
    // the caller can then make a more specific request.
    if (kind == CallKind::ProcedureLinkageTable && code.contains(site.resolved)) {
        search.sawUnbound = true;
        return;
    }

    search.sites->push_back(std::move(site));
}

int visit(dl_phdr_info* object, std::size_t, void* opaque)
{
    auto& search = *static_cast<Search*>(opaque);
    if (!namesObject(*object, *search.caller)) {
        return 0;
    }
    search.sawObject = true;

    const DynamicTables tables = tablesOf(*object);
    if (search.words != nullptr && search.words->requested) {
        visitWords(*object, tables, search);
        return 0;
    }
    if (!tables.usable()) {
        return 0;
    }
    const Span code = executableSpanOf(*object);

    const std::size_t jumpSlots = tables.jumpSlots != nullptr
        ? tables.jumpSlotBytes / sizeof(ElfW(Rela))
        : 0;
    for (std::size_t i = 0; i < jumpSlots; ++i) {
        const ElfW(Rela)& relocation = tables.jumpSlots[i];
        if (ELF64_R_TYPE(relocation.r_info) != R_X86_64_JUMP_SLOT) {
            continue;
        }
        consider(*object, tables, code, relocation, CallKind::ProcedureLinkageTable, search);
    }

    // Then the same object's ordinary data relocations: a build without stubs
    // puts the slots for its calls there. Only the relocations whose symbol is
    // a function are considered: this table also holds slots for data, and
    // storing a function address into one of those would redirect something
    // that is not a call.
    const std::size_t dataEntries = tables.data != nullptr
        ? tables.dataBytes / sizeof(ElfW(Rela))
        : 0;
    for (std::size_t i = 0; i < dataEntries; ++i) {
        const ElfW(Rela)& relocation = tables.data[i];
        if (ELF64_R_TYPE(relocation.r_info) != R_X86_64_GLOB_DAT) {
            continue;
        }
        const ElfW(Sym)& symbol = tables.symbols[ELF64_R_SYM(relocation.r_info)];
        if (ELF64_ST_TYPE(symbol.st_info) != STT_FUNC
            && ELF64_ST_TYPE(symbol.st_info) != STT_GNU_IFUNC) {
            continue;
        }
        consider(*object, tables, code, relocation, CallKind::DirectLoad, search);
    }
    return 0;
}

bool slotPage(void** slot, std::uintptr_t& base, std::size_t& span, std::string& error)
{
    const auto address = reinterpret_cast<std::uintptr_t>(slot);
    if (address % std::atomic_ref<void*>::required_alignment != 0) {
        error = "the slot is not aligned for an atomic store";
        return false;
    }
    if (!pageSpan(address, sizeof(void*), pageSize(), base, span)) {
        error = "the pages holding the slot cannot be determined";
        return false;
    }
    return true;
}

// Writes one pointer and leaves the mapping as the loader had it.
//
// A page that is already writable is not made writable again, and not made
// read-only afterwards. That is the common case for a lazily bound object, and
// making its page read-only would break the next lazy resolution on that
// page.
SlotWriteResult storeIntoSlot(void** slot, void* value, const int protection,
                              SlotProtectFunction protect)
{
    if (protect == nullptr) {
        protect = &::mprotect;
    }
    SlotWriteResult result;
    std::uintptr_t base = 0;
    std::size_t span = 0;
    if (!slotPage(slot, base, span, result.error)) {
        return result;
    }
    auto* page = reinterpret_cast<void*>(base);
    const bool alreadyWritable = (protection & PROT_WRITE) != 0;

    if (!alreadyWritable && protect(page, span, protection | PROT_WRITE) != 0) {
        result.error = std::string("could not make the slot writable: ")
            + errnoText(errno);
        return result;
    }

    // One aligned pointer word, stored atomically, so a caller loading it gets
    // either the old destination or the new one.
    static_assert(std::atomic_ref<void*>::is_always_lock_free);
    std::atomic_ref<void*>(*slot).store(value, std::memory_order_release);
    result.outcome = SlotWriteOutcome::Written;

    if (!alreadyWritable && protect(page, span, protection) != 0) {
        result.outcome = SlotWriteOutcome::WrittenProtectionNotRestored;
        result.error = std::string("the slot now holds the new destination and the mapping "
                                   "could not be given back the permissions set by the "
                                   "loader: ")
            + errnoText(errno);
    }
    return result;
}

} // namespace

const char* describe(const CallKind kind) noexcept
{
    switch (kind) {
    case CallKind::ProcedureLinkageTable:
        return "through the procedure linkage table";
    case CallKind::DirectLoad:
        return "straight through the slot";
    case CallKind::AddressWord:
        return "a word holding the function's address";
    }
    return "unknown";
}

// Reads the kernel's record of the mapping that holds an address.
//
// The permissions are read because they differ between objects: the loader
// maps the table of an eagerly bound object read-only when it has finished,
// and keeps the table of a lazily bound object writable because it still has
// symbols to resolve into it. Making a lazily bound object's table read-only
// would make the loader fault when it resolves the next call.
bool pageProtectionOf(const void* address, int& protection, std::string& error)
{
    std::FILE* maps = std::fopen("/proc/self/maps", "re");
    if (maps == nullptr) {
        error = std::string("could not read this process's mappings: ") + errnoText(errno);
        return false;
    }
    const auto wanted = reinterpret_cast<std::uintptr_t>(address);
    char line[512];
    bool found = false;
    while (std::fgets(line, sizeof(line), maps) != nullptr) {
        std::uintptr_t from = 0;
        std::uintptr_t to = 0;
        char flags[5] = {};
        if (std::sscanf(line, "%lx-%lx %4s", &from, &to, flags) != 3) {
            continue;
        }
        if (wanted < from || wanted >= to) {
            continue;
        }
        protection = 0;
        if (flags[0] == 'r') { protection |= PROT_READ; }
        if (flags[1] == 'w') { protection |= PROT_WRITE; }
        if (flags[2] == 'x') { protection |= PROT_EXEC; }
        found = true;
        break;
    }
    (void)std::fclose(maps);
    if (!found) {
        error = "the slot is not in any mapping this process reports";
    }
    return found;
}

bool hasLandingPad(const void* destination) noexcept
{
    if (destination == nullptr) {
        return false;
    }
    // ENDBR64 is the instruction where an indirect branch is permitted to
    // arrive.
    const auto* bytes = static_cast<const std::uint8_t*>(destination);
    return std::memcmp(bytes, endbr64Bytes, sizeof(endbr64Bytes)) == 0;
}

bool resolveGotSlots(const CallerQuery& caller,
                     const std::string& symbol,
                     std::vector<GotSite>& sites,
                     std::string& error)
{
    sites.clear();
    error.clear();
    if (symbol.empty()) {
        error = "a symbol name is required";
        return false;
    }

    AddressWords words;
    if (!parseAddressWords(symbol, words, error)) {
        return false;
    }
    Search search;
    search.caller = &caller;
    search.symbol = &symbol;
    search.words = &words;
    search.sites = &sites;
    ::dl_iterate_phdr(&visit, &search);

    if (!search.sawObject) {
        error = caller.identity.known()
            ? "the address is no longer inside a loaded object"
            : "there is no loaded object called '" + caller.nameSuffix
                + "'; the name has to be a suffix of the loader's name for the object, and that name ends in the "
                  "version, so give the soname used by the loader";
        return false;
    }
    if (!search.failure.empty()) {
        error = words.requested
            ? "'" + symbol + "': " + search.failure
            : "the slot for '" + symbol + "' was found, but the permissions set by the loader on its "
              "page could not be read, so a later restore could not reinstate them: "
                + search.failure;
        sites.clear();
        return false;
    }
    // An unbound slot is refused whether or not bound slots were found.
    //
    // Answering with the bound slots alone would report a partial redirect as
    // a complete one: the caller redirects the slots it was given, the
    // resolver later writes the function's address into the slots that were
    // left out, and those calls reach the original without the caller being
    // told why. A caller that asks for every slot could not tell that answer
    // apart from the answer for an object that has only the bound slots.
    if (search.sawUnbound) {
        error = sites.empty()
            ? "'" + symbol + "' is not bound yet in that object, so its slot holds the "
              "loader's own stub. Storing a replacement there works until some thread "
              "takes that path, and the resolver then writes the real function over it. "
              "Load the object with its symbols bound before redirecting it"
            : "'" + symbol + "' is reached through " + std::to_string(sites.size())
              + " slot(s) that are bound and at least one that is not. Redirecting only "
                "the bound ones leaves the rest reaching the original as soon as the "
                "resolver runs, and the tools do not report that afterwards. Load the object with "
                "its symbols bound before redirecting it";
        sites.clear();
        return false;
    }
    if (sites.empty() && words.requested) {
        error = "the data words of that object do not hold '" + words.name + "''s address"
            + (words.hasOffset ? std::string(" at that offset") : std::string())
            + ": the loader did not relocate a word to it, so the address is not stored there";
        return false;
    }
    if (sites.empty()) {
        error = "'"
            + (caller.identity.known()
                   ? (caller.identity.name.empty() ? std::string("the main executable")
                                                   : caller.identity.name)
                   : (caller.nameSuffix.empty() ? std::string("the main executable")
                                                : caller.nameSuffix))
            + "' does not call '" + symbol
            + "' through a slot. Either it never calls it, or the call is inside the object "
              "that defines it, where there is no relocation to redirect";
        return false;
    }
    return true;
}

bool resolveGotSlot(const CallerQuery& caller,
                    const std::string& symbol,
                    GotSite& site,
                    std::string& error)
{
    site = GotSite{};
    std::vector<GotSite> found;
    if (!resolveGotSlots(caller, symbol, found, error)) {
        return false;
    }
    if (found.size() != 1) {
        error = "'" + symbol + "' is reached through " + std::to_string(found.size())
            + " slots matching that caller, so this request is ambiguous. Ask for all "
              "of them, or give one object exactly";
        if (found.front().kind == CallKind::AddressWord) {
            // List each word by its offset, so a caller can bind every one of
            // them by name, or none of them.
            error += "; the words are at offsets";
            for (const GotSite& each : found) {
                char text[32];
                std::snprintf(text, sizeof text, " 0x%lx",
                              static_cast<unsigned long>(reinterpret_cast<ElfW(Addr)>(each.slot)
                                                         - reinterpret_cast<ElfW(Addr)>(each.caller.base)));
                error += text;
            }
            error += ", named as " + symbol + "@0x<offset>";
        }
        return false;
    }
    site = found.front();
    return true;
}

std::vector<CallableSymbol> callableSymbols(const CallerQuery& caller, std::string& error)
{
    std::vector<CallableSymbol> names;
    error.clear();
    Search search;
    search.caller = &caller;
    search.names = &names;
    ::dl_iterate_phdr(&visit, &search);
    if (!search.sawObject) {
        error = "there is no matching loaded object";
    }
    return names;
}

SlotWriteResult redirectGotSlot(const GotSite& site, void* const replacement,
                                const SlotProtectFunction protect)
{
    SlotWriteResult result;
    if (!site.valid()) {
        result.error = "the site was never resolved";
        return result;
    }
    if (replacement == nullptr) {
        result.error = "a replacement is required";
        return result;
    }
    return storeIntoSlot(site.slot, replacement, site.pageProtection, protect);
}

SlotWriteResult restoreGotSlot(const GotSite& site, const SlotProtectFunction protect)
{
    SlotWriteResult result;
    if (!site.valid()) {
        result.error = "the site was never resolved";
        return result;
    }
    return storeIntoSlot(site.slot, site.resolved, site.pageProtection, protect);
}

bool writeSlotReleases(std::vector<SlotReleaseWrite>& writes, std::string& error, SlotProtectFunction protect)
{
    if (protect == nullptr) {
        protect = &::mprotect;
    }
    struct Page {
        std::uintptr_t base;
        std::size_t span;
        int protection;
        bool writable;
    };
    std::vector<Page> pages;
    std::vector<std::size_t> pageOf;
    error.clear();
    for (SlotReleaseWrite& write : writes) {
        write.leftReleased = false;
        write.leftWritable = false;
        std::uintptr_t base = 0;
        std::size_t span = 0;
        if (!slotPage(write.slot, base, span, error)) {
            return false;
        }
        auto page = std::find_if(pages.begin(), pages.end(), [base](const Page& item) { return item.base == base; });
        if (page == pages.end()) {
            pageOf.push_back(pages.size());
            int protection = 0;
            if (!pageProtectionOf(write.slot, protection, error)) {
                return false;
            }
            if ((protection & PROT_READ) == 0) {
                error = "the slot page is not readable";
                return false;
            }
            pages.push_back({base, span, protection, (protection & PROT_WRITE) != 0});
        } else {
            pageOf.push_back(static_cast<std::size_t>(page - pages.begin()));
        }
        if (std::atomic_ref<void*>(*write.slot).load(std::memory_order_acquire) != write.before) {
            error = "a slot does not hold the binding the registry selected";
            return false;
        }
    }

    const auto change = [&](Page& page, bool writable, const char* reason) {
        const int flags = writable ? page.protection | PROT_WRITE : page.protection;
        if (protect(reinterpret_cast<void*>(page.base), page.span, flags) == 0) {
            page.writable = writable;
            return true;
        }
        const int why = errno;
        char address[32];
        std::snprintf(address, sizeof address, "%p", reinterpret_cast<void*>(page.base));
        if (!error.empty()) {
            error += "; ";
        }
        error += std::string(reason) + " at " + address + ": " + errnoText(why);
        return false;
    };
    const auto restore = [&](const char* reason, bool stopOnFailure) {
        bool restored = true;
        for (Page& page : pages) {
            if ((page.protection & PROT_WRITE) == 0 && page.writable && !change(page, false, reason)) {
                restored = false;
                if (stopOnFailure) {
                    break;
                }
            }
        }
        return restored;
    };

    bool prepared = true;
    for (Page& page : pages) {
        if (!page.writable && !change(page, true, "could not make the slot page writable")) {
            prepared = false;
            break;
        }
    }
    if (prepared) {
        for (const SlotReleaseWrite& write : writes) {
            std::atomic_ref<void*>(*write.slot).store(write.after, std::memory_order_release);
        }
        if (restore("could not restore slot page protection", true)) {
            return true;
        }
        // Some pages may already have been restored and must be reopened.
        for (Page& page : pages) {
            if (!page.writable) {
                (void)change(page, true, "recovery could not reopen the slot page to restore its selections");
            }
        }
        for (std::size_t i = 0; i < writes.size(); ++i) {
            SlotReleaseWrite& write = writes[i];
            if (pages[pageOf[i]].writable) {
                std::atomic_ref<void*>(*write.slot).store(write.before, std::memory_order_release);
            } else {
                write.leftReleased = true;
            }
        }
    }
    (void)restore("recovery left the slot page writable", false);
    for (std::size_t i = 0; i < writes.size(); ++i) {
        const Page& page = pages[pageOf[i]];
        writes[i].leftWritable = page.writable && (page.protection & PROT_WRITE) == 0;
    }
    return false;
}

} // namespace runtime_agent
