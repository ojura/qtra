// This test reaches a function in a library not produced by this build, and
// keeps the redirect under the registry's control once the function is
// reached.
//
// The entry patcher needs space reserved at a function's entry, and reserving
// it means building the object that defines the function. This build does not
// build Qt's libraries, so a mechanism that needs that preparation does not
// reach them.
//
// A call from one object into another loads its destination from a slot in the
// caller's own table, and the relocation that fills the slot belongs to the
// caller. So this test redirects Qt's calls without involving Qt, without
// changing a byte of anybody's code, and without stopping a thread.
//
// The claim is narrower than replacing an entry: the test redirects the calls
// made by one object. Calls made inside the library that defines the function,
// or from a third object, still reach the original.

#include "agent/got_registry.h"
#include "agent/got_site.h"

#include "no_plt_caller.h"

extern "C" void* relrWordsTarget();
extern "C" int relrWordsCall(int index, int x);
extern "C" int namedWordTarget(int x);
extern "C" int namedWordCall(int x);

#include <QByteArray>

#include <sys/mman.h>

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(const bool condition, const char* what)
{
    if (!condition) {
        std::printf("  FAIL %s\n", what);
        ++failures;
        return;
    }
    std::printf("  ok   %s\n", what);
}

int replacementCalls = 0;

// The slot's value from before the redirect. A replacement is given this value
// to chain to.
using Allocator = void* (*)(std::size_t);
Allocator originalAllocator = nullptr;

// Forwards to the function captured from the slot, not to malloc by name.
//
// Those need not be the same function. Another library may have interposed on
// the allocator called by this object, or the allocator may be resolved in a
// different namespace, so a call by name would forward to the executable's own
// resolution and test something else. The backend promises that a replacement
// can chain through the slot's original value.
extern "C" void* countingMalloc(const std::size_t bytes)
{
    ++replacementCalls;
    return originalAllocator != nullptr ? originalAllocator(bytes) : nullptr;
}

int secondReplacementCalls = 0;

extern "C" void* alsoCountingMalloc(const std::size_t bytes)
{
    ++secondReplacementCalls;
    return originalAllocator != nullptr ? originalAllocator(bytes) : nullptr;
}

// Built on purpose without the landing pad for indirect branches. The rest of
// this file is built with branch protection and has landing pads.
extern "C" __attribute__((nocf_check)) void* unmarkedMalloc(const std::size_t bytes)
{
    return originalAllocator != nullptr ? originalAllocator(bytes) : nullptr;
}

// A function reached only through stored addresses: the two words of
// word_table. In a position-independent executable, the loader relocates both
// words to hold the function's address. The function is called through the
// table, so the calls read the words each time.
__attribute__((noinline)) int wordTarget(const int x)
{
    return x + 1;
}

__attribute__((noinline)) int otherWordTarget(const int x)
{
    return x + 2;
}

int (*volatile wordTable[2])(int) = {&wordTarget, &wordTarget};

// A replacement on a packed word chains to this function, taken from its
// binding.
using WordFunction = int (*)(int);
WordFunction packedOriginal = nullptr;
WordFunction stackedOriginal = nullptr;

extern "C" int packedReplacement(const int x)
{
    return packedOriginal(x) + 1000;
}

extern "C" int stackedPackedReplacement(const int x)
{
    return stackedOriginal(x) + 10000;
}

int wordReplacementCalls = 0;

extern "C" int wordReplacement(const int x)
{
    ++wordReplacementCalls;
    return wordTarget(x) + 100;
}

int measureCalls = 0;

extern "C" std::size_t countingStrlen(const char* text)
{
    ++measureCalls;
    std::size_t length = 0;
    while (text[length] != '\0') {
        ++length;
    }
    return length;
}

// Lets the page be made writable and refuses to put it back. In that order,
// the slot holds the replacement's address after the caller has been told that
// the write did not finish.
int failRestoreProtect(void* address, std::size_t length, int protection)
{
    if ((protection & PROT_WRITE) != 0) {
        return ::mprotect(address, length, protection);
    }
    errno = EACCES;
    return -1;
}

// Refuses to make the page writable while refusingWrites is set.
//
// A registry keeps its permission call for life, so the switch is here: the
// binding is made while this call works, and the release is attempted while it
// refuses. In that order, the slot still holds the replacement's address after
// the registry was asked to release the replacement.
std::atomic<bool> refusingWrites{false};

int switchableProtect(void* address, std::size_t length, int protection)
{
    if ((protection & PROT_WRITE) != 0 && refusingWrites.load(std::memory_order_acquire)) {
        errno = EACCES;
        return -1;
    }
    return ::mprotect(address, length, protection);
}

const runtime_agent::CallerQuery qtCore =
    runtime_agent::CallerQuery::byName("libQt6Core.so.6");

} // namespace

int main()
{
    runtime_agent::GotRegistry& registry = runtime_agent::GotRegistry::instance();
    std::string error;

    std::printf("a call Qt makes, redirected without rebuilding Qt\n");

    // The allocator is called before anything is resolved. A slot not yet
    // bound by the loader holds its resolver stub, and resolving refuses that
    // stub, so resolving first would skip this test for a reason unrelated to
    // whether the mechanism works.
    QByteArray warm = QByteArray("warm the allocator").toBase64();
    check(!warm.isEmpty(), "QtCore works before anything is touched");

    runtime_agent::GotSite site;
    if (!runtime_agent::resolveGotSlot(qtCore, "malloc", site, error)) {
        // A skip is right only where this Qt does not call malloc through a
        // slot at all. Any other failure is a failure of this test, because
        // treating the two alike would let a test report success without
        // having run.
        std::string listing;
        const std::vector<runtime_agent::CallableSymbol> callable =
            runtime_agent::callableSymbols(qtCore, listing);
        const bool callsMalloc =
            std::any_of(callable.begin(), callable.end(),
                        [](const runtime_agent::CallableSymbol& one) {
                            return one.symbol == "malloc";
                        });
        if (!callsMalloc && listing.empty()) {
            std::printf("  skip  this Qt does not call malloc through a slot\n");
            return 0;
        }
        std::printf("  FAIL QtCore calls malloc and the slot could not be resolved: %s\n",
                    error.c_str());
        return 1;
    }
    check(site.caller.name.find("libQt6Core.so") != std::string::npos,
          "the slot belongs to QtCore, given by the soname used by the loader");
    check(site.caller.known(), "and the resolve returned an identity for later use");

    // The input is built before the redirect, so the count measures only the
    // encoding afterwards and does not include the setup.
    const QByteArray input(4096, 'x');
    const int before = replacementCalls;

    originalAllocator = reinterpret_cast<Allocator>(site.resolved);
    check(originalAllocator != nullptr, "the slot handed back something to chain to");

    runtime_agent::GotBinding bound;
    if (!registry.bind(site, reinterpret_cast<void*>(&countingMalloc), 1,
                       runtime_agent::LandingPadRule::Required, bound, error)) {
        std::printf("  FAIL could not bind: %s\n", error.c_str());
        return 1;
    }
    check(bound.original == site.resolved, "the binding's original is the loader's value");

    // This executable's allocations go through its own table, and the test did
    // not change that table, so they must still reach the real malloc. This
    // measures the limitation: the redirect belongs to one caller, and a
    // report that it replaced the function for the whole process would be
    // wrong.
    //
    // The size is volatile and the allocation is written to, because a
    // compiler may delete an allocation whose result is not used, and the
    // check would then pass without a call.
    volatile std::size_t wanted = 64;
    auto* mine = static_cast<char*>(std::malloc(wanted));
    check(mine != nullptr, "this executable can still allocate");
    if (mine != nullptr) {
        mine[0] = 'a';
        check(mine[0] == 'a' && replacementCalls == before,
              "and its own allocation is not redirected");
        std::free(mine);
    }

    const QByteArray encoded = input.toBase64();
    check(encoded.size() > input.size(), "QtCore still does its work");
    const int inside = replacementCalls;
    check(inside > before, "and QtCore's allocation did reach the replacement");

    std::printf("the registry's report of the slot\n");
    {
        runtime_agent::GotSlotStatus status;
        check(registry.statusOf(site.slot, status), "the slot is one the registry knows");
        check(status.selectedBinding == bound.id, "and it reports this binding as selected");
        check(status.selectedOwner == 1, "under the owner that made it");
        check(status.original == site.resolved, "with the loader's value kept as original");
        check(status.liveBindings == 1, "and one binding live");
        check(!status.mappingLeftWritable,
              "and the page given back the permissions set by the loader");
    }

    std::printf("a second binding on the same slot, released out of order\n");
    {
        // Resolving again now reads the replacement. The registry captured the
        // original on the first bind and does not read the slot again, so a
        // restore puts back the original and not the replacement.
        runtime_agent::GotSite second;
        check(runtime_agent::resolveGotSlot(qtCore, "malloc", second, error),
              "the slot resolves again while it is redirected");
        check(second.resolved == reinterpret_cast<void*>(&countingMalloc),
              "and reads the replacement; for that reason the original is captured once");

        runtime_agent::GotBinding stacked;
        const bool stackedBound =
            registry.bind(second, reinterpret_cast<void*>(&alsoCountingMalloc), 2,
                          runtime_agent::LandingPadRule::Required, stacked, error);
        check(stackedBound, stackedBound ? "a second owner can bind on top" : error.c_str());
        check(stacked.original == site.resolved,
              "and is still told the loader's value, not the first replacement");
        check(stacked.previous == reinterpret_cast<void*>(&countingMalloc),
              "and told the value it displaced");

        const int firstBefore = replacementCalls;
        const int secondBefore = secondReplacementCalls;
        const QByteArray whileStacked = input.toBase64();
        check(!whileStacked.isEmpty(), "QtCore still works with two bound");
        check(secondReplacementCalls > secondBefore && replacementCalls == firstBefore,
              "and reaches the newest binding only");

        // The binding underneath is not selected, so releasing it must leave
        // the slot's value as it is.
        const bool buriedReleased = registry.unbind(bound.id, 1, error);
        check(buriedReleased,
              buriedReleased ? "the binding below the newest one releases" : error.c_str());
        const int stillSecond = secondReplacementCalls;
        const QByteArray afterBuried = input.toBase64();
        check(!afterBuried.isEmpty(), "QtCore still works after that");
        check(secondReplacementCalls > stillSecond,
              "and the slot still reaches the newest binding");

        check(!registry.unbind(bound.id, 1, error) && !error.empty(),
              "releasing it twice is refused");
        check(!registry.unbind(stacked.id, 99, error)
                  && error.find("another owner") != std::string::npos,
              "and releasing somebody else's is refused by owner");

        // Releasing the last binding restores the loader's value.
        const bool lastReleased = registry.unbind(stacked.id, 2, error);
        check(lastReleased, lastReleased ? "the last binding releases" : error.c_str());
        const int quiet = secondReplacementCalls;
        const int alsoQuiet = replacementCalls;
        const QByteArray afterAll = input.toBase64();
        check(afterAll == encoded, "QtCore gives the same answer as before any of it");
        check(secondReplacementCalls == quiet && replacementCalls == alsoQuiet,
              "and reaches neither replacement");

        runtime_agent::GotSlotStatus status;
        check(registry.statusOf(site.slot, status), "the slot is still known");
        check(status.selectedBinding == 0 && status.liveBindings == 0,
              "without a selected binding or a live binding");
        check(*site.slot == site.resolved, "and holds exactly the loader's value");
    }

    std::printf("a replacement without the marker required at an indirect branch's target\n");
    {
        runtime_agent::GotSite again;
        check(runtime_agent::resolveGotSlot(qtCore, "malloc", again, error),
              "the slot resolves once more");
        runtime_agent::GotBinding refused;
        check(!registry.bind(again, reinterpret_cast<void*>(&unmarkedMalloc), 3,
                             runtime_agent::LandingPadRule::Required, refused, error),
              "is refused where the marker is required");
        check(error.find("indirect branch") != std::string::npos,
              error.empty() ? "with a reason" : error.c_str());
        check(*again.slot == again.resolved, "and the slot is untouched");

        runtime_agent::GotBinding accepted;
        check(registry.bind(again, reinterpret_cast<void*>(&unmarkedMalloc), 3,
                            runtime_agent::LandingPadRule::NotChecked, accepted, error),
              "and accepted where the caller says the process is not checking");
        check(registry.unbind(accepted.id, 3, error), "then released");
    }

    std::printf("a redirect spanning a bound slot and an unbound one\n");
    {
        // Three of this process's libraries have names that end in
        // "caller.so". Two reach malloc through a slot filled in by the loader
        // before anything ran. The third reaches malloc through a call not
        // made yet in this process, so its slot still holds the resolver stub.
        //
        // An answer with only the two would report a partial redirect as a
        // whole one, and the third library would reach the original as soon as
        // something calls it.
        std::vector<runtime_agent::GotSite> spanning;
        std::string spanError;
        const bool resolved = runtime_agent::resolveGotSlots(
            runtime_agent::CallerQuery::byName("caller.so"), "malloc", spanning, spanError);
        check(!resolved, "resolving across them is refused");
        check(spanError.find("bound and at least one that is not") != std::string::npos,
              spanError.empty() ? "with a reason" : spanError.c_str());
        check(spanning.empty(), "and returns an empty list of sites to redirect");
    }

    std::printf("a caller built without stubs, with its slots in the other table\n");
    {
        const runtime_agent::CallerQuery noPlt =
            runtime_agent::CallerQuery::byName("libno_plt_caller.so");

        std::string listing;
        const std::vector<runtime_agent::CallableSymbol> callable =
            runtime_agent::callableSymbols(noPlt, listing);
        check(listing.empty(), "the object is loaded");

        const bool anyDirect =
            std::any_of(callable.begin(), callable.end(),
                        [](const runtime_agent::CallableSymbol& one) {
                            return one.kind == runtime_agent::CallKind::DirectLoad;
                        });
        check(anyDirect, "and reaches at least one function straight through a slot");

        runtime_agent::GotSite measure;
        if (runtime_agent::resolveGotSlot(noPlt, "strlen", measure, error)) {
            check(measure.kind == runtime_agent::CallKind::DirectLoad,
                  "its strlen is reached without a stub in between");

            const char* text = "twelve chars";
            check(noPltCallerMeasures(text) == std::strlen(text),
                  "it measures correctly before anything is bound");

            runtime_agent::GotBinding measured;
            const bool measureBound =
                registry.bind(measure, reinterpret_cast<void*>(&countingStrlen), 4,
                              runtime_agent::LandingPadRule::Required, measured, error);
            check(measureBound, measureBound ? "and the slot binds" : error.c_str());
            const int was = measureCalls;
            check(noPltCallerMeasures(text) == std::strlen(text),
                  "it still measures correctly through the replacement");
            check(measureCalls > was, "and the call reached the replacement");
            check(std::strlen(text) == 12, "while this executable's own strlen is untouched");
            check(measureCalls == was + 1, "and did not count that one");

            check(registry.unbind(measured.id, 4, error), "then releases");
            const int done = measureCalls;
            check(noPltCallerMeasures(text) == std::strlen(text), "and measures as before");
            check(measureCalls == done, "and the call no longer reaches the replacement");
        } else {
            std::printf("  FAIL a no-stub object's strlen slot was not found: %s\n",
                        error.c_str());
            ++failures;
        }
    }

    std::printf("a store that succeeds and a permission that is not restored\n");
    {
        // The slot holds the replacement's address and the page is still
        // writable. A caller told only that the write failed would report the
        // call as not redirected while it is redirected, so the result tells
        // the two apart.
        //
        // The case uses a registry of its own, because this registry's
        // permission call fails on purpose when it puts the permission back,
        // and the shared registry must not be left that way.
        runtime_agent::GotRegistry awkward(&failRestoreProtect);
        runtime_agent::GotSite site3;
        std::string protectError;
        if (runtime_agent::resolveGotSlot(qtCore, "malloc", site3, protectError)
            && (site3.pageProtection & PROT_WRITE) == 0) {
            runtime_agent::GotBinding partial;
            const bool bound3 =
                awkward.bind(site3, reinterpret_cast<void*>(&countingMalloc), 7,
                             runtime_agent::LandingPadRule::Required, partial, protectError);
            check(bound3, "the binding is reported as made, because the slot holds it");
            check(*site3.slot == reinterpret_cast<void*>(&countingMalloc),
                  "and the slot really does hold it");

            runtime_agent::GotSlotStatus awkwardStatus;
            check(awkward.statusOf(site3.slot, awkwardStatus), "the slot is known");
            check(awkwardStatus.mappingLeftWritable,
                  "and the page is recorded as left writable");

            int nowIs = 0;
            std::string readError;
            check(runtime_agent::pageProtectionOf(site3.slot, nowIs, readError)
                      && (nowIs & PROT_WRITE) != 0,
                  "and the kernel agrees");

            // Restored with a working permission call, so the rest of the test
            // does not run with a writable table.
            check(runtime_agent::restoreGotSlot(site3).complete(),
                  "and a working restore puts both the value and the page back");
            check(runtime_agent::pageProtectionOf(site3.slot, nowIs, readError)
                      && (nowIs & PROT_WRITE) == 0,
                  "leaving the page as the loader had it");
        } else {
            std::printf("  skip  this slot's page is already writable, so there is no "
                        "permission to fail to put back\n");
        }
    }

    std::printf("a release that cannot be published leaves the binding live\n");
    {
        // The slot has to hold the replacement's address for the release to
        // need a store at all, so the slot is bound with a working permission
        // call and released through a registry whose permission call refuses
        // to make the page writable.
        runtime_agent::GotSite site4;
        std::string why;
        if (runtime_agent::resolveGotSlot(qtCore, "malloc", site4, why)
            && (site4.pageProtection & PROT_WRITE) == 0) {
            runtime_agent::GotRegistry stubborn(&switchableProtect);
            runtime_agent::GotBinding held;
            check(stubborn.bind(site4, reinterpret_cast<void*>(&countingMalloc), 11,
                                runtime_agent::LandingPadRule::Required, held, why),
                  why.empty() ? "a binding is made through a working permission call"
                              : why.c_str());
            check(*site4.slot == reinterpret_cast<void*>(&countingMalloc),
                  "and the slot holds it");

            refusingWrites.store(true, std::memory_order_release);
            why.clear();
            check(!stubborn.unbind(held.id, 11, why),
                  "releasing it is refused when the page cannot be made writable");
            check(*site4.slot == reinterpret_cast<void*>(&countingMalloc),
                  "and the slot still holds the replacement, the code that runs");

            runtime_agent::GotSlotStatus after;
            check(stubborn.statusOf(site4.slot, after), "the slot is still known");
            check(after.selected == reinterpret_cast<void*>(&countingMalloc),
                  "and status reports the destination the process actually reaches");
            check(after.selectedBinding == held.id,
                  "under the binding that still owns it");

            // The release is not committed, so it can be asked for again once
            // the permission call works.
            refusingWrites.store(false, std::memory_order_release);
            why.clear();
            check(stubborn.unbind(held.id, 11, why),
                  why.empty() ? "and the same release succeeds once it can be published"
                              : why.c_str());
            check(*site4.slot == site4.resolved,
                  "putting the loader's own value back");
        } else {
            std::printf("  skip  this slot's page is already writable, so a store into it "
                        "cannot be made to fail\n");
        }
    }

    std::printf("a caller given ambiguously\n");
    {
        // Two loaded objects have names that end in the same characters, and
        // both call malloc through a slot. A query by that suffix has to
        // report that it is ambiguous, because taking the first object would
        // make a choice for the caller, and the caller could not see that a
        // choice was made.
        const runtime_agent::CallerQuery ambiguous =
            runtime_agent::CallerQuery::byName("no_plt_caller.so");

        std::vector<runtime_agent::GotSite> many;
        std::string ambiguousError;
        const bool listed =
            runtime_agent::resolveGotSlots(ambiguous, "malloc", many, ambiguousError);
        check(listed, listed ? "both objects' slots are found" : ambiguousError.c_str());
        check(many.size() == 2, "and there are two of them");

        runtime_agent::GotSite one;
        check(!runtime_agent::resolveGotSlot(ambiguous, "malloc", one, ambiguousError),
              "asking for one is refused where two match");
        check(ambiguousError.find("this request is ambiguous") != std::string::npos,
              "with a reason that says the request is ambiguous");

        if (many.size() == 2) {
            check(!(many[0].caller == many[1].caller),
                  "the two are told apart by where they are loaded, not by name");

            // A query with one object's exact name gets that object, and an
            // identity from an earlier resolve is used for such a query.
            const runtime_agent::CallerQuery exact =
                runtime_agent::CallerQuery::exactly(many.front().caller);
            runtime_agent::GotSite named;
            const bool namedOk =
                runtime_agent::resolveGotSlot(exact, "malloc", named, ambiguousError);
            check(namedOk, namedOk ? "giving one exactly resolves" : ambiguousError.c_str());
            check(named.caller == many.front().caller, "and is the one that was given");
            check(named.slot == many.front().slot, "with the slot that belongs to it");
        }
    }

    std::printf("the words that hold a function's address, found and redirected\n");
    {
        // The main executable, by the loader's empty name.
        const runtime_agent::CallerQuery main = runtime_agent::CallerQuery::byName("");
        char spelled[64];
        std::snprintf(spelled, sizeof spelled, "&0x%lx",
                      static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(&wordTarget)));
        std::vector<runtime_agent::GotSite> words;
        std::string wordError;
        const bool found = runtime_agent::resolveGotSlots(main, spelled, words, wordError);
        void** const first = reinterpret_cast<void**>(
            reinterpret_cast<std::uintptr_t>(&wordTable[0]));
        void** const second = reinterpret_cast<void**>(
            reinterpret_cast<std::uintptr_t>(&wordTable[1]));
        const bool both = words.size() == 2
            && std::all_of(words.begin(), words.end(), [](const runtime_agent::GotSite& word) {
                   return word.kind == runtime_agent::CallKind::AddressWord;
               })
            && ((words[0].slot == first && words[1].slot == second)
                || (words[0].slot == second && words[1].slot == first));
        check(found && both, found ? "the table's two words are the words that hold its address"
                                   : wordError.c_str());

        runtime_agent::GotSite one;
        check(!runtime_agent::resolveGotSlot(main, spelled, one, wordError)
                  && wordError.find("@0x<offset>") != std::string::npos,
              "asking for one of two is refused, listing each word's offset");

        // Every word, each by its offset, so the calls through both reach the
        // replacement.
        std::vector<runtime_agent::GotBinding> bound;
        for (const runtime_agent::GotSite& word : words) {
            const std::string named = runtime_agent::addressWordSelector(
                reinterpret_cast<std::uintptr_t>(&wordTarget),
                reinterpret_cast<std::uintptr_t>(word.slot) - reinterpret_cast<std::uintptr_t>(word.caller.base));
            runtime_agent::GotSite site;
            runtime_agent::GotBinding binding;
            std::string why;
            if (runtime_agent::resolveGotSlot(main, named, site, why)
                && registry.bind(site, reinterpret_cast<void*>(&wordReplacement), 23,
                                 runtime_agent::LandingPadRule::Required, binding, why)) {
                bound.push_back(binding);
            } else {
                std::printf("  FAIL binding %s: %s\n", named.c_str(), why.c_str());
                ++failures;
            }
        }
        wordReplacementCalls = 0;
        check(bound.size() == 2 && wordTable[0](1) == 102 && wordTable[1](2) == 103
                  && wordReplacementCalls == 2,
              "each word, given by its offset, is redirected, and a call through either reaches "
              "the replacement");
        bool released = true;
        for (const runtime_agent::GotBinding& binding : bound) {
            std::string why;
            released = registry.unbind(binding.id, 23, why) && released;
        }
        check(released && wordTable[0] == &wordTarget && wordTable[1] == &wordTarget
                  && wordTable[0](1) == 2,
              "released, both words hold the function's address again");

        // A word written by something other than the loader is refused at the
        // first binding on it; otherwise the binding would take that value as
        // the original.
        wordTable[1] = &otherWordTarget;
        std::vector<runtime_agent::GotSite> again;
        runtime_agent::GotBinding refused;
        std::string why;
        const bool resolvedAgain = runtime_agent::resolveGotSlots(main, spelled, again, wordError);
        const auto written = std::find_if(again.begin(), again.end(),
                                          [second](const runtime_agent::GotSite& word) {
                                              return word.slot == second;
                                          });
        check(resolvedAgain && written != again.end()
                  && !registry.bind(*written, reinterpret_cast<void*>(&wordReplacement), 23,
                                    runtime_agent::LandingPadRule::Required, refused, why)
                  && why.find("something other than the loader wrote it") != std::string::npos
                  && wordTable[1] == &otherWordTarget,
              "a first binding on a word that no longer holds the address is refused, and the word is "
              "left as it was");
        wordTable[1] = &wordTarget;

        // A request by dynamic symbol: wordTarget does not have a dynamic
        // symbol, so the name is refused, and the refusal says how to give its
        // address.
        check(!runtime_agent::resolveGotSlots(main, "&_Z10wordTargeti", again, wordError)
                  && wordError.find("&0x<address>") != std::string::npos,
              "a function without a dynamic symbol is asked for by its address");
    }

    std::printf("the words holding a function's address in an object whose relocations are packed\n");
    {
        // librelr_words.so, linked with -z pack-relative-relocs, keeps its two
        // words in DT_RELR. The relocation does not contain an addend; the
        // addend is in the file.
        const runtime_agent::CallerQuery packed = runtime_agent::CallerQuery::byName("librelr_words.so");
        char spelled[64];
        std::snprintf(spelled, sizeof spelled, "&0x%lx",
                      static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(relrWordsTarget())));
        std::vector<runtime_agent::GotSite> words;
        std::string why;
        const bool found = runtime_agent::resolveGotSlots(packed, spelled, words, why);
        check(found && words.size() == 2, found ? "both packed words are found" : why.c_str());
        if (words.size() == 2) {
            const std::string named = runtime_agent::addressWordSelector(
                reinterpret_cast<std::uintptr_t>(relrWordsTarget()),
                reinterpret_cast<std::uintptr_t>(words[0].slot) - reinterpret_cast<std::uintptr_t>(words[0].caller.base));
            runtime_agent::GotSite site;
            runtime_agent::GotBinding first;
            const int index = reinterpret_cast<std::uintptr_t>(words[0].slot)
                    < reinterpret_cast<std::uintptr_t>(words[1].slot)
                ? 0
                : 1;
            const bool bound = runtime_agent::resolveGotSlot(packed, named, site, why)
                && registry.bind(site, reinterpret_cast<void*>(&packedReplacement), 24,
                                 runtime_agent::LandingPadRule::Required, first, why,
                                 [](const runtime_agent::GotBinding& prepared) {
                                     packedOriginal = reinterpret_cast<WordFunction>(prepared.original);
                                 });
            check(bound && relrWordsCall(index, 1) == 1008,
                  bound ? "a packed word is redirected" : why.c_str());

            // The word now holds the replacement, and the word is found again
            // by the file's value at that place, so a second binding stacks on
            // it.
            runtime_agent::GotSite again;
            runtime_agent::GotBinding second;
            const bool stacked = runtime_agent::resolveGotSlot(packed, named, again, why)
                && registry.bind(again, reinterpret_cast<void*>(&stackedPackedReplacement), 25,
                                 runtime_agent::LandingPadRule::Required, second, why,
                                 [](const runtime_agent::GotBinding& prepared) {
                                     stackedOriginal = reinterpret_cast<WordFunction>(prepared.original);
                                 });
            check(stacked && again.slot == site.slot && relrWordsCall(index, 1) == 10008,
                  stacked ? "a packed word a binding holds is found and a second binding stacks on it"
                          : why.c_str());
            check(registry.unbind(first.id, 24, why) && relrWordsCall(index, 1) == 10008,
                  "the lower one released out of order, the upper one still reaches the original");
            check(registry.unbind(second.id, 25, why) && relrWordsCall(index, 1) == 8
                      && relrWordsCall(1 - index, 1) == 8,
                  "both released, the words hold the function's address again");
        }
    }

    std::printf("a word relocated by dynamic symbol name is selected by name and offset\n");
    {
        const auto caller = runtime_agent::CallerQuery::byName("librelr_words.so");
        runtime_agent::GotSite site;
        std::string why;
        const bool found = runtime_agent::resolveGotSlot(caller, "&namedWordTarget", site, why);
        check(found, found ? "the symbol refers to a relocated word" : why.c_str());
        if (found) {
            const auto offset = reinterpret_cast<std::uintptr_t>(site.slot)
                - reinterpret_cast<std::uintptr_t>(site.caller.base);
            const auto target = reinterpret_cast<std::uintptr_t>(&namedWordTarget);
            runtime_agent::GotSite selected;
            const std::string numeric = runtime_agent::addressWordSelector(target, offset);
            check(!runtime_agent::resolveGotSlot(caller, numeric, selected, why),
                  "the numeric form still does not select a relocation against a symbol");
            const std::string named = runtime_agent::addressWordSelector(target, offset, "namedWordTarget");
            runtime_agent::GotBinding binding;
            const bool bound = runtime_agent::resolveGotSlot(caller, named, selected, why)
                && selected.slot == site.slot
                && registry.bind(selected, reinterpret_cast<void*>(&wordReplacement), 24,
                                 runtime_agent::LandingPadRule::Required, binding, why);
            check(bound && namedWordCall(1) == 102, bound ? "the formatted selector redirects the word selected by symbol" : why.c_str());
            check(bound && registry.unbind(binding.id, 24, why) && namedWordCall(1) == 12,
                  "releasing restores the loader's relocation against the symbol");
        }
    }

    std::printf("%s\n", failures == 0 ? "the redirect reached unrebuilt library code and is "
                                        "owned"
                                      : "it did not");
    return failures == 0 ? 0 : 1;
}
