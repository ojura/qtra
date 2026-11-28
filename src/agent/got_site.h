#pragma once

// A call from one loaded object into another can be redirected through a slot
// of the calling object, without changing the code of either object.
//
// A call from one object to a function in another loads its destination from a
// slot in the calling object's global offset table. A store into that slot
// makes the caller reach a replacement, and the callee's bytes stay as they
// are.
//
// A prepared entry does not help in this case. It needs the object that
// defines the function to be built with space reserved at its function
// entries, and the Qt libraries in the process are the system's, built
// without that space. The relocations are in the calling object, so a
// redirect through them works without rebuilding the library.
//
// A slot redirect reaches every call made through the resolved object's own
// table, that is, every call from that object's code to that symbol. Calls
// made inside the defining library, or from a third object through its own
// table, keep reaching the original. Say so wherever a slot redirect is
// offered: it replaces a function for one calling object and not for the
// whole process, so it does less than replacing the function's entry.
//
// The redirect is one aligned store into a slot that the loader has already
// resolved. A thread reading the slot gets the old address or the new one, so
// the other threads keep running. The loader normally maps the slot read-only
// when it has finished, so the store first needs a permission change, and
// that change does not affect the threads that read the slot.

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace runtime_agent {

// How a caller reaches the symbol. This determines which table holds its
// slot.
enum class CallKind {
    // Through the procedure linkage table: a call arrives at a stub, and the
    // stub jumps through the slot. The relocation is a jump slot, in the
    // object's table of jump slot relocations (DT_JMPREL).
    ProcedureLinkageTable,

    // Straight through the slot, without a stub in between, as code built
    // with -fno-plt calls. The relocation is among the object's ordinary data
    // relocations, and the loader fills it in before any of the object's code
    // runs, so the slot holds the function's address from the start.
    DirectLoad,

    // A data word relocated by the loader to hold the function's address.
    // Code reads the word and calls through it. Examples are the global offset
    // table entry of a function that the object defines (an
    // R_X86_64_RELATIVE relocation, without a symbol), and a table or vtable
    // slot initialized with the address. A caller asks for these words as
    // "&name" (resolveGotSlots).
    AddressWord,
};

[[nodiscard]] const char* describe(CallKind kind) noexcept;

// Identifies the loaded object that holds a slot, so that a later call can
// refer to the same object.
//
// A name alone does not identify an object. The names of two objects can end
// with the same characters, and a suffix does not say which of them the
// caller meant. The loader tells loaded objects apart by their load address,
// so a resolve returns the load address, and a later call gives it in place
// of the name.
struct CallerIdentity {
    // The loader's name for the object. Empty for the main executable.
    std::string name;

    // The load address. Each loaded object has a different one.
    const void* base = nullptr;

    [[nodiscard]] bool known() const noexcept { return base != nullptr; }

    [[nodiscard]] bool operator==(const CallerIdentity& other) const noexcept
    {
        return base == other.base;
    }
};

// One resolved slot, valid while the object holding it stays loaded.
struct GotSite {
    CallerIdentity caller;

    // The symbol being called, spelled as in the dynamic string table: a bare
    // name without a version.
    std::string symbol;

    CallKind kind = CallKind::ProcedureLinkageTable;

    // The slot. A redirect stores into it.
    void** slot = nullptr;

    // The permissions of the page holding the slot, as the loader mapped it,
    // so that a restore puts back the permissions chosen by the loader. An
    // object bound lazily keeps its table writable on purpose, and making the
    // table read-only would make the loader fault when it resolves the
    // object's next symbol.
    int pageProtection = 0;

    // The function's address, kept so that a release can put exactly that
    // value back. For a slot it is the value read from the slot at resolve
    // time; a slot that still holds a resolver stub is refused, and
    // resolveGotSlots explains why. For an address word it is the address
    // written by the loader, even while a binding's replacement is in the
    // word.
    void* resolved = nullptr;

    [[nodiscard]] bool valid() const noexcept { return slot != nullptr; }
};

// The outcome of a store into a slot. A write can change the slot and still
// fail.
//
// Writing runs as three steps: make the page writable where it is not, store,
// and put the permission back. A failure in the third step leaves the slot
// holding the new destination, so a caller told only "false" would report the
// call as not redirected while it is redirected.
enum class SlotWriteOutcome {
    NotWritten,
    Written,
    WrittenProtectionNotRestored,
};

struct SlotWriteResult {
    SlotWriteOutcome outcome = SlotWriteOutcome::NotWritten;
    std::string error;

    [[nodiscard]] bool complete() const noexcept
    {
        return outcome == SlotWriteOutcome::Written;
    }

    // Whether the slot may now hold a different address than before. Code
    // that reports the write to a caller has to report a change here even
    // when it also reports an error.
    [[nodiscard]] bool changedSlot() const noexcept
    {
        return outcome != SlotWriteOutcome::NotWritten;
    }
};

// The objects to look in.
//
// An empty name means the main executable; dl_iterate_phdr reports the main
// executable with an empty name too. A non-empty name has to be a suffix of
// the loader's name for the object, so "libQt6Core.so.6" matches
// "/lib/x86_64-linux-gnu/libQt6Core.so.6", and "libQt6Core.so" does not match
// it, because the loaded name ends in the version.
//
// To select exactly one object, give the identity from an earlier resolve;
// the query then does not depend on the objects matched by a suffix.
struct CallerQuery {
    std::string nameSuffix;
    CallerIdentity identity;

    [[nodiscard]] static CallerQuery byName(std::string suffix)
    {
        return CallerQuery{std::move(suffix), CallerIdentity{}};
    }

    [[nodiscard]] static CallerQuery exactly(CallerIdentity who)
    {
        return CallerQuery{std::string{}, std::move(who)};
    }
};

namespace address_word {
inline constexpr char prefix = '&';
inline constexpr char offsetSeparator = '@';
inline constexpr std::string_view hexPrefix = "0x";
} // namespace address_word

// Builds the selector of one address word: "&name" or "&0x<address>",
// followed by "@0x<offset>". The function is given by its dynamic symbol in
// the caller's object, or by its address in the running process, and the word
// by its offset from the caller object's base. The address tells apart local
// functions that have the same name.
[[nodiscard]] inline std::string addressWordSelector(const std::uintptr_t function,
                                                     const std::uintptr_t offset,
                                                     const std::string_view dynamicName = {})
{
    std::string selector(1, address_word::prefix);
    const auto appendHex = [&selector](std::uintptr_t value) {
        char digits[2 * sizeof value];
        const auto converted = std::to_chars(digits, digits + sizeof digits, value, 16);
        selector.append(address_word::hexPrefix).append(digits, converted.ptr);
    };
    if (dynamicName.empty()) {
        appendHex(function);
    } else {
        selector.append(dynamicName);
    }
    selector.push_back(address_word::offsetSeparator);
    appendHex(offset);
    return selector;
}

// Finds every slot that matches the query, ordered as dl_iterate_phdr lists
// the objects.
//
// It returns all of them, because a suffix can match two loaded objects and a
// symbol can have more than one relocation in one object. Returning only the
// first would pick one without anyone deciding, and the caller would not see
// that there was a choice.
//
// A slot that the loader has not bound yet is refused, and the whole call
// then fails. Until the symbol is bound, the slot holds the address of a stub
// that resolves the symbol on the first call and then writes the result into
// the slot, so the loader becomes a second writer of the same word. A
// replacement stored there works until some thread takes that path, and the
// resolver then overwrites it. The atomic store keeps the word from tearing
// and does not prevent the overwrite. To redirect such an object, a caller
// has to get its symbols bound first; loading the object with RTLD_NOW does
// that.
//
// symbol is matched against the dynamic string table, and that table holds
// bare names: the "@GLIBC_2.14" shown by a disassembler comes from separate
// version tables, and this function does not read them. So it does not tell
// two versions of one symbol apart. When an object calls both versions, both
// slots are returned, and the caller sees that it has to choose.
//
// "&name" asks instead for every data word of the object relocated by the
// loader to hold the function's address (CallKind::AddressWord). These are
// relative relocations whose result is the address, in the relocation table
// or packed (DT_RELR), and absolute or GOT relocations that refer to the
// function by its symbol. For a packed relocation the word's link-time
// content is read from the object's file, so a word is found even while a
// binding's replacement is in it. Such a redirect reaches a function through
// the address read by its callers. It can redirect a function when the patch
// service refuses to redirect the function's entry and the function is
// reached only through stored addresses, such as a host callback: the host
// copies the callback's address into every module's struct. The name is
// looked up as the object's own dynamic symbol, and otherwise as the
// process's; "&0x<hex>" gives the address itself, for a local function.
// "@0x<hex>" after either selects the one word at that offset from the
// object's base. A caller that has to redirect every word binds each one by
// its offset, and when several words match, resolveGotSlot's refusal lists
// their offsets. A word's resolved value is the address written by the
// loader. GotRegistry::bind refuses a first binding on a word that holds any
// other value, because something other than the loader wrote that value.
// Such a redirect does not reach a value already read out of a word: a copy
// taken earlier still holds the function's address.
[[nodiscard]] bool resolveGotSlots(const CallerQuery& caller,
                                   const std::string& symbol,
                                   std::vector<GotSite>& sites,
                                   std::string& error);

// Finds the one slot that matches, or refuses with the number of slots that
// match.
//
// A caller that expects exactly one slot calls resolveGotSlot to get a
// refusal, and not a guess, when several match.
[[nodiscard]] bool resolveGotSlot(const CallerQuery& caller,
                                  const std::string& symbol,
                                  GotSite& site,
                                  std::string& error);

// callableSymbols lists every symbol called through a slot by the matching
// objects, and how each one is reached.
struct CallableSymbol {
    CallerIdentity caller;
    std::string symbol;
    CallKind kind = CallKind::ProcedureLinkageTable;
};

[[nodiscard]] std::vector<CallableSymbol> callableSymbols(const CallerQuery& caller,
                                                          std::string& error);

// Reads the permissions of the mapping that holds an address, as the kernel
// reports them in /proc/self/maps, as PROT_ flags. Callers and tests use
// pageProtectionOf to check that a redirect and a restore left the mapping as
// the loader had it.
[[nodiscard]] bool pageProtectionOf(const void* address, int& protection, std::string& error);

// Whether the code at an address begins with ENDBR64, the instruction where
// an indirect branch may arrive when the processor enforces indirect branch
// tracking.
//
// Every way of reaching a slot's destination is an indirect branch: through
// the procedure linkage table it is a jump through the slot, and without a
// stub it is a call through the slot. So a destination without ENDBR64
// faults where indirect branch tracking is enforced, and works where it is
// not. Whether a process enforces it is decided when the process starts, and
// the host does not have a portable way to read that back from inside the
// process.
//
// So a replacement without ENDBR64 is refused by default, and a caller that
// knows its process does not enforce branch tracking can say so. With the
// refusal, a replacement built without ENDBR64 fails in every process, and not
// only in a process that enforces tracking. Building the replacement with
// branch protection (-fcf-protection) fixes it.
[[nodiscard]] bool hasLandingPad(const void* destination) noexcept;

// The permission call, passed as a parameter so that a test can make the
// call after the store fail.
//
// A real mprotect does not fail on demand, and a test has to reach that
// failure: it is the only path that leaves the slot holding the replacement
// while the caller is told that the write did not finish. Code that reports
// to a caller has to tell the two outcomes apart, and a path is checked only
// when a test reaches it.
using SlotProtectFunction = int (*)(void* address, std::size_t length, int protection);

// Points the caller's slot at the replacement and reports the outcome of the
// store.
//
// The write is one aligned store, so a call in flight reads the old
// destination or the new one, and the other threads keep running. The loader
// normally maps the slot read-only once it has finished resolving, so the
// store is wrapped in a permission change. While the page is writable, other
// threads read the slot as before; the permission change only allows this
// thread's store.
//
// This function does not check that the replacement is a sensible thing to
// call. The slot's type comes from the symbol's declaration, and this function
// sees only addresses, so a replacement with the wrong signature makes the
// redirected calls crash, and that is the caller's error.
[[nodiscard]] SlotWriteResult redirectGotSlot(const GotSite& site,
                                              void* replacement,
                                              SlotProtectFunction protect = nullptr);

// Puts back exactly site.resolved, the function's address: for a slot, the
// value it held when it was resolved (resolveGotSlots refuses a slot that
// still holds a stub), and for an address word, the address written by the
// loader.
[[nodiscard]] SlotWriteResult restoreGotSlot(const GotSite& site,
                                             SlotProtectFunction protect = nullptr);

// One store of a release, for a slot registered in GotRegistry. The registry
// records the release only when the write succeeded, or when recovery left
// after in the slot (leftReleased).
struct SlotReleaseWrite {
    void** slot;
    void* before;
    void* after;
    bool leftReleased = false;
    bool leftWritable = false;
};

// Makes every affected page writable before it changes any slot. When a
// protection change fails, it restores the slots' earlier values and the
// pages' permissions where it can. On failure it records the state left
// behind in each write (leftReleased, leftWritable) and in error.
[[nodiscard]] bool writeSlotReleases(std::vector<SlotReleaseWrite>& writes, std::string& error,
                                     SlotProtectFunction protect = nullptr);

} // namespace runtime_agent
