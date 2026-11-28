#include "agent/entry_hotpatch.h"
#include "agent/got_site.h"
#include "agent/patch_registry.h"
#include "agent/prologue_relocation.h"
#include "tests/prologue_fixtures.h"
#include "agent/quiescence_providers.h"
#include "agent/patch_area.h"
#include "agent/patch_site.h"
#include "demo/cube_step_abi.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cerrno>
#include <dlfcn.h>
#include <sys/mman.h>
#include <iostream>
#include <string>
#include <chrono>
#include <fstream>
#include <thread>
#include <atomic>

namespace {

bool approximatelyEqual(float a, float b)
{
    return std::abs(a - b) < 0.0001F;
}

// Returns the number of bytes of address space mapped by this process.
//
// The test compares it before and after an install that refuses, to check that
// the pages taken by the install were returned. A count of mappings would not
// do: a returned mapping can leave the count unchanged by splitting or merging
// a neighbour. Returns 0 if the file cannot be read, and the caller treats 0
// as a missing measurement, not as an empty address space.
std::size_t mappedByteCount()
{
    std::ifstream maps("/proc/self/maps");
    if (!maps) {
        return 0;
    }
    std::size_t total = 0;
    std::string line;
    while (std::getline(maps, line)) {
        const std::size_t dash = line.find('-');
        const std::size_t space = line.find(' ');
        if (dash == std::string::npos || space == std::string::npos || dash > space) {
            continue;
        }
        const auto from = std::stoull(line.substr(0, dash), nullptr, 16);
        const auto to = std::stoull(line.substr(dash + 1, space - dash - 1), nullptr, 16);
        if (to > from) {
            total += static_cast<std::size_t>(to - from);
        }
    }
    return total;
}

// Lets the mapping be made writable and refuses to put it back. The bytes are
// then changed although the write reports that it did not finish.
int failRestoreProtect(void* address, std::size_t length, int protection)
{
    if ((protection & PROT_WRITE) != 0) {
        return ::mprotect(address, length, protection);
    }
    errno = EACCES;
    return -1;
}

class FailRestoreWriter final : public runtime_agent::TextWriter {
public:
    [[nodiscard]] runtime_agent::TextWriteResult write(void* address,
                                                       const std::uint8_t* bytes,
                                                       const std::size_t count) override
    {
        return runtime_agent::writeText(address, bytes, count, &failRestoreProtect);
    }
};

int replacementMemcpyCalls = 0;
char gotScratch[64] = {};

// The fixtures reach these functions once their prologues have been moved.
// Each returns a distinct answer, so a test does not pass when the original
// ran.
extern "C" int replacementAddsOne(int value)
{
    return value * 101;
}

extern "C" int replacementCounter()
{
    return -1;
}

// Copies without calling memcpy: a call to memcpy would come straight back
// through the slot replaced by this function.
extern "C" void* countingMemcpy(void* destination, const void* source, std::size_t count)
{
    ++replacementMemcpyCalls;
    auto* to = static_cast<unsigned char*>(destination);
    const auto* from = static_cast<const unsigned char*>(source);
    for (std::size_t i = 0; i < count; ++i) {
        to[i] = from[i];
    }
    return destination;
}

// Out of line, with both the length and the destination read through
// volatiles, so the compiler knows neither.
//
// Without that, two things would keep this from reaching memcpy, and the test
// would report that the redirect did not work. A constant length lets the
// compiler expand the copy in place. A destination whose size is visible lets
// _FORTIFY_SOURCE call __memcpy_chk instead, and __memcpy_chk is a different
// symbol with a different slot.
__attribute__((noinline)) void copyThroughTheTable(char* to, const char* from,
                                                   const std::size_t count)
{
    volatile std::size_t opaqueCount = count;
    char* volatile opaqueDestination = to;
    std::memcpy(opaqueDestination, from, opaqueCount);
}

// Installs the gateway and binds the replacement, the two operations performed
// by a caller who wants "make this run". They are composed here so every use
// below reads the same and the admission is written down once.
//
// AlreadyQuiescent is true here: this runs before anything else in the process
// can reach the target, and a manifest is not involved. An admission based on
// a manifest would make a claim without evidence in the self-test.
bool installAndBind(runtime_agent::PatchManager& manager,
                    const runtime_agent::PatchSite& site,
                    void* replacement,
                    const std::uint64_t owner,
                    runtime_agent::Quiescer& quiescer,
                    runtime_agent::PatchBinding& binding,
                    std::string& error)
{
    // Checked before anything is written, so a replacement that will be
    // refused does not leave a permanent gateway behind. bind checks again
    // against the site the gateway was installed at.
    if (!replacementIsReachable(site, replacement, error)) {
        return false;
    }

    if (manager.state() == runtime_agent::PatchState::NoGateway) {
        const runtime_agent::LiveTextWriteAdmission admission(
            runtime_agent::WriteAdmissionBasis::AlreadyQuiescent,
            quiescer.name(),
            site.name.empty() ? std::string("cube_step_builtin") : site.name,
            "the self-test writes before anything can reach the target");
        if (!manager.installGateway(site, admission, quiescer, error)) {
            return false;
        }
    }
    return manager.bind(replacement, owner, binding, error);
}

} // namespace

int main(int argc, char** argv)
{
#if !defined(__linux__) || !defined(__x86_64__)
    std::cout << "SKIP: raw hotpatch self-test only runs on Linux/x86-64\n";
    return 0;
#else
    if (argc != 2) {
        std::cerr << "usage: hotpatch_selftest /absolute/path/to/patch.so\n";
        return 2;
    }

    // The loader knows this object by its file name, and the GOT lookup below
    // matches that name by suffix.
    const std::string patchModulePath = argv[1];
    const std::string patchModuleName =
        patchModulePath.substr(patchModulePath.find_last_of('/') + 1);

    void* module = ::dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (module == nullptr) {
        std::cerr << "dlopen failed: " << ::dlerror() << '\n';
        return 3;
    }
    auto init = reinterpret_cast<CubeStepPatchInit>(::dlsym(module, "cube_step_patch_init"));
    if (init == nullptr) {
        std::cerr << "dlsym failed: " << ::dlerror() << '\n';
        return 4;
    }
    const CubeStepPatch* patch = init();
    if (patch == nullptr || patch->abi_version != CUBE_STEP_ABI || patch->step == nullptr) {
        std::cerr << "invalid patch descriptor\n";
        return 5;
    }

    const CubeStepInput input{10.0F, 90.0F, 0.5F, 1.25F, 77};
    const CubeStepOutput before = cube_step_builtin(&input);
    if (!approximatelyEqual(before.angle_degrees, 55.0F)
        || !approximatelyEqual(before.scale, 1.0F)) {
        std::cerr << "unexpected builtin result before patch\n";
        return 6;
    }

    // The site where the compiler says this function may be patched.
    runtime_agent::PatchSite site;
    std::string resolveError;
    if (!runtime_agent::resolvePatchSite(reinterpret_cast<void*>(&cube_step_builtin),
                                         runtime_agent::patchAreaBytes,
                                         site,
                                         resolveError)) {
        std::cerr << "resolving the recorded patch site failed: " << resolveError << '\n';
        return 7;
    }

    const auto* targetBytes = reinterpret_cast<const std::uint8_t*>(
        reinterpret_cast<void*>(&cube_step_builtin));
    const bool cetTarget = std::equal(std::begin(runtime_agent::endbr64Bytes),
                                      std::end(runtime_agent::endbr64Bytes), targetBytes);
    const auto expectedPatchAddress = reinterpret_cast<std::uintptr_t>(targetBytes)
        + (cetTarget ? sizeof(runtime_agent::endbr64Bytes) : 0U);
    if (reinterpret_cast<std::uintptr_t>(site.patchAddress) != expectedPatchAddress
        || site.availableBytes != runtime_agent::patchAreaBytes
        || site.requiresEndbr64 != cetTarget) {
        std::cerr << "the resolved site does not describe the prepared area\n";
        return 8;
    }

    runtime_agent::PatchSite unprepared;
    std::string refusal;
    if (runtime_agent::resolvePatchSite(reinterpret_cast<void*>(&approximatelyEqual),
                                        runtime_agent::patchAreaBytes,
                                        unprepared,
                                        refusal)
        || refusal.empty()) {
        std::cerr << "an unprepared function resolved to a patch site\n";
        return 9;
    }

    // An area that holds anything other than its reserved NOPs does not take a
    // gateway.
    std::array<std::uint8_t, 20> occupied{};
    occupied.fill(0xCCU);
    runtime_agent::PatchSite occupiedSite;
    occupiedSite.entry = occupied.data();
    occupiedSite.patchAddress = occupied.data();
    occupiedSite.availableBytes = occupied.size();
    refusal.clear();
    if (runtime_agent::siteAcceptsGateway(occupiedSite, refusal) || refusal.empty()) {
        std::cerr << "an occupied area accepted a gateway\n";
        return 10;
    }

    // Behind a CET landing pad the jump is indirect, so its destination has to
    // begin with a landing pad too.
    runtime_agent::PatchSite cetSite;
    cetSite.entry = occupied.data();
    cetSite.patchAddress = occupied.data();
    cetSite.availableBytes = occupied.size();
    cetSite.requiresEndbr64 = true;
    std::array<std::uint8_t, 4> notALandingPad{0x90U, 0x90U, 0x90U, 0x90U};
    refusal.clear();
    if (runtime_agent::replacementIsReachable(cetSite, notALandingPad.data(), refusal)
        || refusal.empty()) {
        std::cerr << "a CET site accepted a replacement without ENDBR64\n";
        return 11;
    }

    // A site whose own function does not have a landing pad, as nocf_check
    // produces, in a build that tracks indirect branches. The gateway still
    // reaches the replacement through an indirect jump, so the requirement
    // comes from the build and not from the target's first four bytes.
    runtime_agent::PatchSite padlessSite = cetSite;
    padlessSite.requiresEndbr64 = false;
    refusal.clear();
    const bool reachable =
        runtime_agent::replacementIsReachable(padlessSite, notALandingPad.data(), refusal);
    if (runtime_agent::processRequiresLandingPads()) {
        if (reachable || refusal.find("indirect branch tracking") == std::string::npos) {
            std::cerr << "a build that tracks indirect branches accepted a replacement "
                         "without ENDBR64 at a site that does not have a landing pad of its own: "
                      << refusal << '\n';
            return 116;
        }
    } else if (!reachable) {
        std::cerr << "a build that does not track indirect branches refused a replacement "
                     "for want of a landing pad: " << refusal << '\n';
        return 117;
    }

    // A call into a library not produced by this build, redirected without a
    // prepared area and without writing anyone's code.
    //
    // The entry patcher does not serve this case: reserving space at a
    // function's entry means building the object that defines the function,
    // and this build does not build libc. The relocation is under the caller's
    // control, because it belongs to the calling object.
    {
        std::string gotError;
        runtime_agent::GotSite site;
        if (!runtime_agent::resolveGotSlot(runtime_agent::CallerQuery::byName(""), "memcpy",
                                           site, gotError)) {
            std::cerr << "could not find the slot memcpy is called through: " << gotError << '\n';
            return 40;
        }
        if (site.resolved != ::dlsym(RTLD_DEFAULT, "memcpy")) {
            std::cerr << "the slot does not hold the loader's resolved address\n";
            return 41;
        }

        const int before = replacementMemcpyCalls;
        copyThroughTheTable(gotScratch, "unredirected", 13);
        if (replacementMemcpyCalls != before) {
            std::cerr << "the replacement ran before anything was redirected\n";
            return 42;
        }

        if (!runtime_agent::redirectGotSlot(
                 site, reinterpret_cast<void*>(&countingMemcpy)).complete()) {
            std::cerr << "could not redirect the slot\n";
            return 43;
        }
        copyThroughTheTable(gotScratch, "redirected", 11);
        if (replacementMemcpyCalls != before + 1) {
            std::cerr << "the redirect did not reach the caller\n";
            return 44;
        }
        if (std::strcmp(gotScratch, "redirected") != 0) {
            std::cerr << "the replacement did not perform the requested copy\n";
            return 45;
        }

        if (!runtime_agent::restoreGotSlot(site).complete()) {
            std::cerr << "could not put the slot back\n";
            return 46;
        }
        if (*site.slot != site.resolved) {
            std::cerr << "restoring did not put back the loader's resolved address\n";
            return 47;
        }
        const int after = replacementMemcpyCalls;
        copyThroughTheTable(gotScratch, "restored", 9);
        if (replacementMemcpyCalls != after) {
            std::cerr << "the replacement still ran after the slot was restored\n";
            return 48;
        }

        // The page's permissions chosen by the loader come back, whatever they
        // were.
        //
        // This executable is bound eagerly, so its table is read-only once the
        // loader has finished. A module bound lazily keeps its table writable
        // because the loader still has symbols to resolve into it, and a table
        // left read-only would make the loader fault when it resolves the next
        // call. The patch module under test is bound lazily.
        {
            runtime_agent::GotSite inModule;
            std::string moduleError;
            if (runtime_agent::resolveGotSlot(
                    runtime_agent::CallerQuery::byName(patchModuleName), "fmodf", inModule,
                    moduleError)) {
                const int chosen = inModule.pageProtection;
                if (!runtime_agent::redirectGotSlot(
                         inModule, reinterpret_cast<void*>(&countingMemcpy)).complete()
                    || !runtime_agent::restoreGotSlot(inModule).complete()) {
                    std::cerr << "the module's slot could not be redirected and put back\n";
                    return 50;
                }
                int nowIs = 0;
                if (!runtime_agent::pageProtectionOf(inModule.slot, nowIs, moduleError)
                    || nowIs != chosen) {
                    std::cerr << "the round trip changed the permissions the loader chose\n";
                    return 51;
                }
            }
        }

        // A request for a function not called by the caller has to be refused
        // with an error, not answered with a guess.
        runtime_agent::GotSite absent;
        gotError.clear();
        if (runtime_agent::resolveGotSlot(runtime_agent::CallerQuery::byName(""),
                                          "no_such_function_anywhere", absent, gotError)
            || gotError.empty()) {
            std::cerr << "an uncalled symbol resolved anyway\n";
            return 49;
        }
    }

    runtime_agent::SingleThreadQuiescer quiet;

    // A function without space reserved at its entry, redirected by moving the
    // instructions that were there.
    //
    // The entry patcher needs an area set aside by the compiler, so it reaches
    // only the functions prepared by this build. A redirect through the table
    // needs the call to cross an object boundary, so it reaches only the
    // functions called from outside their object. A function called from
    // inside its own object and built without the flag is reached by neither,
    // and these fixtures are such functions.
    {
        std::string why;
        runtime_agent::ProloguePlan plan;
        const auto writer = runtime_agent::processTextWriter();

        // Each refusal is checked before anything writes, because a refusal
        // that arrives after the bytes changed would not prevent the change.
        if (runtime_agent::planPrologueRelocation(
                reinterpret_cast<void*>(&fixtureUndecodable), plan, why)
            || why.find("not one this decoder reads") == std::string::npos) {
            std::cerr << "a prologue opening with an instruction the decoder cannot read "
                         "was planned anyway: " << why << '\n';
            return 50;
        }

        why.clear();
        if (runtime_agent::planPrologueRelocation(
                reinterpret_cast<void*>(&fixtureKnownButUnapproved), plan, why)
            || why.find("known length") == std::string::npos
            || why.find("not been approved for relocation") == std::string::npos) {
            std::cerr << "a prologue opening with a decoded but unapproved instruction was "
                         "planned anyway: " << why << '\n';
            return 79;
        }

        // A direct jump in the opening is re-encoded, so this one is refused
        // because its destination is strictly inside the bytes taken.
        why.clear();
        if (runtime_agent::planPrologueRelocation(
                reinterpret_cast<void*>(&fixtureOpensWithABranch), plan, why)
            || why.find("inside the") == std::string::npos) {
            std::cerr << "a prologue opening with a jump into its own opening bytes was planned "
                         "anyway: " << why << '\n';
            return 51;
        }

        why.clear();
        if (runtime_agent::planPrologueRelocation(
                reinterpret_cast<void*>(&fixtureOpensWithJrcxz), plan, why)
            || why.find("branches to a target given as a distance") == std::string::npos
            || why.find("four-byte form") == std::string::npos) {
            std::cerr << "a prologue opening with JRCXZ, a branch without a four-byte form, was "
                         "planned anyway: " << why << '\n';
            return 128;
        }

        why.clear();
        if (runtime_agent::planPrologueRelocation(
                reinterpret_cast<void*>(&fixtureBranchesIntoItsPrologue), plan, why)
            || why.find("inside the") == std::string::npos) {
            std::cerr << "a function looping back into its own opening bytes was planned "
                         "anyway: " << why << '\n';
            return 52;
        }

        // An address inside a function is not that function's entry.
        //
        // dladdr answers with the nearest symbol at or before an address, so a
        // question about a byte partway into a function gets that function
        // back, and the answer does not show that the caller pointed
        // elsewhere. A plan built on that answer would sweep the right body,
        // take bytes from the entry and write the jump there, and the request
        // did not ask for any of that. One byte in is enough to tell the two
        // apart.
        why.clear();
        {
            auto* const inside = reinterpret_cast<std::uint8_t*>(&fixtureAddsOne) + 1;
            if (runtime_agent::planPrologueRelocation(inside, plan, why)
                || why.find("bytes past its entry") == std::string::npos) {
                std::cerr << "an address inside a function was planned as though it were the "
                             "entry: " << why << '\n';
                return 106;
            }
        }

        // A data symbol does not hold instructions either.
        why.clear();
        if (runtime_agent::planPrologueRelocation(
                reinterpret_cast<void*>(&fixtureNotAFunction), plan, why)
            || why.find("is not a function") == std::string::npos) {
            std::cerr << "a data symbol was planned as though it held a prologue: "
                      << why << '\n';
            return 107;
        }

        // A function that leaves a value in r11 among the bytes being moved
        // still returns that value.
        //
        // r11 is caller-saved, so a gateway at an entry may use it. The jump
        // back at the end of a copy is not at an entry: the instructions just
        // copied are the function's own, and this fixture's copied
        // instructions put a value in r11 that the rest of the function reads.
        // A jump through r11 there would return a different number, and the
        // process would not crash, so only the returned value shows the fault.
        {
            const int expected = fixtureKeepsAValueInR11();
            runtime_agent::ProloguePlan r11Plan;
            std::string r11Why;
            // The plan is required to succeed, not just tried. This fixture is
            // written so that it can be planned, so a refusal here is a
            // regression in the planner and not a reason to skip this
            // fixture's check.
            if (!runtime_agent::planPrologueRelocation(
                    reinterpret_cast<void*>(&fixtureKeepsAValueInR11), r11Plan, r11Why)) {
                std::cerr << "the r11 fixture could not be planned: " << r11Why << '\n';
                return 70;
            }
            {
                runtime_agent::RelocatedPrologue moved;
                runtime_agent::SingleThreadQuiescer alone;
                if (!runtime_agent::installRelocatedPrologue(
                        r11Plan, reinterpret_cast<void*>(&replacementAddsOne), alone,
                        *runtime_agent::processTextWriter(), moved, r11Why)) {
                    std::cerr << "the r11 fixture could not be relocated: " << r11Why << '\n';
                    return 71;
                }
                const auto original =
                    reinterpret_cast<int (*)()>(moved.original);
                const int throughCopy = original();
                if (!runtime_agent::restoreRelocatedPrologue(
                        moved, alone, *runtime_agent::processTextWriter(), r11Why)) {
                    std::cerr << "the r11 fixture could not be put back: " << r11Why << '\n';
                    return 72;
                }
                if (throughCopy != expected) {
                    std::cerr << "a value the function left in r11 did not survive the jump "
                                 "back from the copy: expected " << expected << ", got "
                              << throughCopy << '\n';
                    return 73;
                }
                if (fixtureKeepsAValueInR11() != expected) {
                    std::cerr << "the r11 fixture no longer returns its earlier result\n";
                    return 74;
                }
            }
        }

        // A call through a register in the opening bytes has to be refused.
        {
            runtime_agent::ProloguePlan callPlan;
            std::string callWhy;
            if (runtime_agent::planPrologueRelocation(
                    reinterpret_cast<void*>(&fixtureCallsThroughARegister), callPlan,
                    callWhy)) {
                std::cerr << "a prologue calling through a register was accepted\n";
                return 75;
            }
            // The reason has to be the one that applies to a call, and not a
            // sentence true of some other refused form.
            if (callWhy.find("calls another function and returns") == std::string::npos
                || callWhy.find("return address inside") == std::string::npos) {
                std::cerr << "refused for the wrong reason: " << callWhy << '\n';
                return 76;
            }
        }

        // Forms that decode to a known length and still must not be moved.
        //
        // A length known for certain by the decoder does not make an
        // instruction movable. XBEGIN is the case that matters: it shares its
        // opcode with an ordinary move, and it contains a distance to the
        // place where the processor goes if the region aborts, so moving it
        // sends an abort somewhere else.
        {
            struct Form {
                const char* name;
                std::vector<std::uint8_t> bytes;
                bool controlTransfer;
            };
            const std::vector<Form> immovable{
                {"cpuid", {0x0FU, 0xA2U}, false},
                {"xbegin", {0xC7U, 0xF8U, 0x00U, 0x00U, 0x00U, 0x00U}, true},
                {"sysret", {0x0FU, 0x07U}, true},
                {"ud2", {0x0FU, 0x0BU}, true},
                {"hlt", {0xF4U}, true},
                {"rsm", {0x0FU, 0xAAU}, true},
                {"xabort", {0xC6U, 0xF8U, 0x00U}, true},
            };
            for (const Form& form : immovable) {
                std::uint8_t buffer[16] = {};
                std::memcpy(buffer, form.bytes.data(), form.bytes.size());
                runtime_agent::DecodedInstruction decoded;
                std::string why;
                if (!runtime_agent::decodeInstruction(buffer, sizeof(buffer), decoded, why)) {
                    std::cerr << form.name << " could not be decoded at all: " << why << '\n';
                    return 77;
                }
                if (decoded.movable) {
                    std::cerr << form.name
                              << " was approved for relocation merely because its length is "
                                 "known\n";
                    return 78;
                }
                const bool classifiedAsControl =
                    decoded.transfersControl || decoded.relativeBranch;
                if (classifiedAsControl != form.controlTransfer) {
                    std::cerr << form.name << " has the wrong control-transfer classification\n";
                    return 80;
                }
            }
        }

        // Group opcodes are approved by their ModR/M extension, not as one
        // indivisible opcode. These forms share opcodes with refused forms above
        // and must remain usable in ordinary compiler prologues.
        {
            struct Form {
                const char* name;
                std::vector<std::uint8_t> bytes;
            };
            const std::vector<Form> movable{
                {"mov immediate", {0xC7U, 0xC0U, 0x01U, 0x00U, 0x00U, 0x00U}},
                {"push through ff", {0xFFU, 0xF0U}},
                {"test from the unary group", {0xF7U, 0xC0U, 0x01U, 0x00U, 0x00U, 0x00U}},
                {"bit test from 0f ba", {0x0FU, 0xBAU, 0xE0U, 0x01U}},
                {"vector xor", {0x66U, 0x0FU, 0xEFU, 0xC0U}},
            };
            for (const Form& form : movable) {
                runtime_agent::DecodedInstruction decoded;
                std::string why;
                if (!runtime_agent::decodeInstruction(form.bytes.data(), form.bytes.size(),
                                                       decoded, why)) {
                    std::cerr << form.name << " could not be decoded: " << why << '\n';
                    return 81;
                }
                if (!decoded.movable || decoded.transfersControl || decoded.relativeBranch) {
                    std::cerr << form.name << " was not approved as a straight-line form\n";
                    return 82;
                }
            }
        }

        // A plan that succeeds, and its report about the site.
        why.clear();
        if (!runtime_agent::planPrologueRelocation(
                reinterpret_cast<void*>(&fixtureAddsOne), plan, why)) {
            std::cerr << "a plain prologue could not be planned: " << why << '\n';
            return 53;
        }
        if (plan.takenBytes < runtime_agent::entryJumpBytes) {
            std::cerr << "the plan takes fewer bytes than a jump needs\n";
            return 54;
        }
        // A landing pad exists to be kept only where the build emits one. The
        // fixtures have one exactly when the build emits landing pads, so the
        // plan must keep a landing pad exactly when the build emits them.
        const bool fixtureHasLandingPad = runtime_agent::processRequiresLandingPads();
        if (plan.keepsLandingPad != fixtureHasLandingPad) {
            std::cerr << "the plan disagrees with the build about whether this entry has a "
                         "landing pad\n";
            return 55;
        }
        if (fixtureHasLandingPad
            && plan.patchAddress != static_cast<std::uint8_t*>(plan.entry) + 4) {
            std::cerr << "the plan would write over the landing pad, leaving every indirect "
                         "call to this function faulting\n";
            return 126;
        }
        if (!fixtureHasLandingPad && plan.patchAddress != plan.entry) {
            std::cerr << "without a landing pad the plan should start at the entry itself\n";
            return 127;
        }

        if (fixtureAddsOne(10) != 11) {
            std::cerr << "the fixture's result differs from its description before any instruction is moved\n";
            return 56;
        }

        runtime_agent::RelocatedPrologue moved;
        if (!runtime_agent::installRelocatedPrologue(
                plan, reinterpret_cast<void*>(&replacementAddsOne), quiet, *writer, moved,
                why)) {
            std::cerr << "moving a plain prologue failed: " << why << '\n';
            return 57;
        }
        if (fixtureAddsOne(10) != 1010) {
            std::cerr << "the redirect did not reach the replacement\n";
            return 58;
        }

        // The copy runs the instructions that were at the entry and then
        // continues into the rest of the body, so calling the copy behaves
        // like calling the function before the move.
        const auto original = reinterpret_cast<int (*)(int)>(moved.original);
        if (original(10) != 11) {
            std::cerr << "the copy of the prologue does not run the original behaviour\n";
            return 59;
        }

        if (!runtime_agent::restoreRelocatedPrologue(moved, quiet, *writer, why)) {
            std::cerr << "putting the prologue back failed: " << why << '\n';
            return 60;
        }
        if (fixtureAddsOne(10) != 11) {
            std::cerr << "restoring did not put the original bytes back\n";
            return 61;
        }

        // The same record, used a second time.
        //
        // After the restore above, the entry holds the function's own bytes
        // and not the bytes written by the install, so this record does not
        // describe the entry. A restore that only checked its own fields would
        // write the saved bytes over the entry's current contents and report
        // success. Here the current contents are the original, so the damage
        // would not show; it would show when something else had claimed the
        // entry in between, and the check that refuses this case also refuses
        // that one.
        why.clear();
        if (runtime_agent::restoreRelocatedPrologue(moved, quiet, *writer, why)
            || why.find("has changed since the install wrote it") == std::string::npos) {
            std::cerr << "a record whose entry had already been restored was used again: "
                      << why << '\n';
            return 108;
        }
        if (fixtureAddsOne(10) != 11) {
            std::cerr << "the refused second restore wrote anyway\n";
            return 109;
        }

        // A restore that puts the bytes back and fails to put the permission
        // back.
        //
        // The entry holds the function's own instructions again, so calling it
        // runs the original. Reporting that as a failure would say that the
        // restore did not happen, while the only thing left to do is to make a
        // page read-only again.
        why.clear();
        {
            runtime_agent::ProloguePlan againPlan;
            if (!runtime_agent::planPrologueRelocation(
                    reinterpret_cast<void*>(&fixtureAddsOne), againPlan, why)) {
                std::cerr << "the fixture could not be planned again: " << why << '\n';
                return 118;
            }
            runtime_agent::RelocatedPrologue partial;
            if (!runtime_agent::installRelocatedPrologue(
                    againPlan, reinterpret_cast<void*>(&replacementAddsOne), quiet, *writer,
                    partial, why)) {
                std::cerr << "installing again failed: " << why << '\n';
                return 119;
            }
            if (fixtureAddsOne(10) != 1010) {
                std::cerr << "the reinstalled replacement does not run\n";
                return 120;
            }

            FailRestoreWriter awkward;
            why.clear();
            const bool restored =
                runtime_agent::restoreRelocatedPrologue(partial, quiet, awkward, why);
            if (!restored) {
                std::cerr << "a restore that changed the bytes reported failure: "
                          << why << '\n';
                return 121;
            }
            if (why.find("still writable") == std::string::npos) {
                std::cerr << "it did not say the page was left writable: " << why << '\n';
                return 122;
            }
            if (fixtureAddsOne(10) != 11) {
                std::cerr << "the bytes were not actually put back\n";
                return 123;
            }

            // Put the permission back, so the rest of the test does not run
            // with writable text.
            const std::uint8_t* const entry =
                static_cast<const std::uint8_t*>(againPlan.patchAddress);
            std::vector<std::uint8_t> asFound(entry, entry + againPlan.takenBytes);
            if (!runtime_agent::writeText(againPlan.patchAddress, asFound.data(),
                                          asFound.size())
                     .complete()) {
                std::cerr << "the page could not be made read-only again\n";
                return 124;
            }
        }

        // An install that maps pages and then refuses gives them back.
        //
        // The copy is mapped before the entry is revalidated, so every refusal
        // after that point has pages to return. The pages are not reclaimed
        // later: once an install succeeds, the mapping is kept for the life of
        // the process, because a replacement was handed the copy's address and
        // a thread can be inside the copy. So only the failure paths give
        // pages back, and a leak there would go unnoticed.
        //
        // The case is staged by writing a byte into the body between planning
        // and installing; the body digest is compared to detect such a change.
        why.clear();
        {
            runtime_agent::ProloguePlan stalePlan;
            if (!runtime_agent::planPrologueRelocation(
                    reinterpret_cast<void*>(&fixtureAddsOne), stalePlan, why)) {
                std::cerr << "the fixture could not be planned for the leak check: "
                          << why << '\n';
                return 110;
            }

            const std::size_t mappedBefore = mappedByteCount();
            if (mappedBefore == 0) {
                std::cerr << "this process's mappings could not be measured\n";
                return 111;
            }

            // The byte is late in the body, past the bytes taken by the plan,
            // so the change affects the digest and not the opening.
            auto* const body = static_cast<std::uint8_t*>(stalePlan.entry)
                + stalePlan.functionBytes - 1U;
            const std::uint8_t was = *body;
            const std::uint8_t scribble = static_cast<std::uint8_t>(was ^ 0xFFU);
            if (!runtime_agent::writeText(body, &scribble, 1, nullptr).complete()) {
                std::cerr << "the body could not be changed to stage the refusal\n";
                return 112;
            }

            runtime_agent::RelocatedPrologue refused;
            const bool installed = runtime_agent::installRelocatedPrologue(
                stalePlan, nullptr, quiet, *writer, refused, why);
            (void)runtime_agent::writeText(body, &was, 1, nullptr);

            if (installed || why.find("Plan again") == std::string::npos) {
                std::cerr << "an install against a changed body was not refused: "
                          << why << '\n';
                return 113;
            }
            const std::size_t mappedAfter = mappedByteCount();
            if (mappedAfter != mappedBefore) {
                std::cerr << "a refused install kept its pages: " << mappedBefore
                          << " bytes mapped before, " << mappedAfter << " after\n";
                return 114;
            }
            if (fixtureAddsOne(10) != 11) {
                std::cerr << "staging the refusal left the fixture changed\n";
                return 115;
            }
        }

        // An operand that gives its address as a distance has to give the same
        // address once moved. The copy is somewhere else entirely, so an
        // uncorrected distance would read whatever happens to be near the
        // copy.
        why.clear();
        runtime_agent::ProloguePlan counterPlan;
        if (!runtime_agent::planPrologueRelocation(
                reinterpret_cast<void*>(&fixtureCounter), counterPlan, why)) {
            std::cerr << "a prologue reading through a distance could not be planned: "
                      << why << '\n';
            return 62;
        }
        if (!counterPlan.adjustedRipRelative) {
            std::cerr << "the plan did not notice the operand that gives its address as a "
                         "distance, so this test does not exercise the case\n";
            return 63;
        }

        fixtureCounterStorage = 41;
        if (fixtureCounter() != 42) {
            std::cerr << "the counter fixture's result differs from its description\n";
            return 64;
        }

        runtime_agent::RelocatedPrologue movedCounter;
        if (!runtime_agent::installRelocatedPrologue(
                counterPlan, reinterpret_cast<void*>(&replacementCounter), quiet, *writer,
                movedCounter, why)) {
            std::cerr << "moving a prologue that reads through a distance failed: " << why
                      << '\n';
            return 65;
        }
        const auto originalCounter = reinterpret_cast<int (*)()>(movedCounter.original);
        fixtureCounterStorage = 100;
        if (originalCounter() != 101) {
            std::cerr << "the copy read the wrong place, so the distance was not corrected "
                         "for where the copy sits\n";
            return 66;
        }
        if (!runtime_agent::restoreRelocatedPrologue(movedCounter, quiet, *writer, why)) {
            std::cerr << "putting the counter's prologue back failed: " << why << '\n';
            return 67;
        }
        fixtureCounterStorage = 41;
        if (fixtureCounter() != 42) {
            std::cerr << "restoring the counter did not put the original bytes back\n";
            return 68;
        }

        // A replacement in a module placed by the loader, the case this
        // backend exists for.
        //
        // The entry reads its destination from a word placed near the entry,
        // so the replacement can be anywhere: a thirty-two bit distance in the
        // jump itself could not reach a module mapped terabytes away.
#if defined(FAR_REPLACEMENT_MODULE)
        {
            void* const far = ::dlopen(FAR_REPLACEMENT_MODULE, RTLD_NOW | RTLD_LOCAL);
            if (far == nullptr) {
                std::cerr << "the far module would not load: " << ::dlerror() << '\n';
                return 80;
            }
            auto* const farAddsOne =
                reinterpret_cast<int (*)(int)>(::dlsym(far, "farAddsOne"));
            auto* const farCalls = static_cast<int*>(::dlsym(far, "farReplacementCalls"));
            if (farAddsOne == nullptr || farCalls == nullptr) {
                std::cerr << "the far module does not export the symbols needed by this test\n";
                return 81;
            }

            // The distance is the reason for this test, so the test measures
            // it and does not assume it. A module close enough for a
            // thirty-two bit distance would make everything below pass without
            // exercising the far case.
            const auto entryAt =
                reinterpret_cast<std::intptr_t>(&fixtureAddsOne);
            const auto replacementAt = reinterpret_cast<std::intptr_t>(farAddsOne);
            const std::intptr_t distance = replacementAt - entryAt;
            const std::intptr_t reach = 0x7FFFFFFF;
            if (distance <= reach && distance >= -reach) {
                std::cerr << "the far module was mapped within a thirty-two bit jump of the "
                             "target, so this test would not exercise the far case\n";
                return 82;
            }

            why.clear();
            runtime_agent::ProloguePlan farPlan;
            if (!runtime_agent::planPrologueRelocation(
                    reinterpret_cast<void*>(&fixtureAddsOne), farPlan, why)) {
                std::cerr << "planning for the far replacement failed: " << why << '\n';
                return 83;
            }
            runtime_agent::RelocatedPrologue farMoved;
            if (!runtime_agent::installRelocatedPrologue(
                    farPlan, reinterpret_cast<void*>(farAddsOne), quiet, *writer, farMoved,
                    why)) {
                std::cerr << "a replacement in a loaded module was refused: " << why << '\n';
                return 84;
            }

            const int before = *farCalls;
            if (fixtureAddsOne(10) != 1010) {
                std::cerr << "the entry did not reach the replacement in the loaded "
                             "module\n";
                return 85;
            }
            if (*farCalls != before + 1) {
                std::cerr << "the answer was right and the module's own counter did not "
                             "move, so something else produced it\n";
                return 86;
            }

            const auto farOriginal = reinterpret_cast<int (*)(int)>(farMoved.original);
            if (farOriginal(10) != 11) {
                std::cerr << "the copy does not behave as the function did\n";
                return 87;
            }

            if (!runtime_agent::restoreRelocatedPrologue(farMoved, quiet, *writer, why)) {
                std::cerr << "putting the entry back after a far install failed: " << why
                          << '\n';
                return 88;
            }
            const int after = *farCalls;
            if (fixtureAddsOne(10) != 11 || *farCalls != after) {
                std::cerr << "restoring did not stop the entry reaching the module\n";
                return 89;
            }

            // PatchManager manages the same entry: it owns generations, checks
            // which owner releases which binding, and allows a release out of
            // order. An entry without a prepared area ends up with the same
            // arrangement as a prepared entry, so all of that runs the same
            // code, and this case shows that the code runs.
            auto* const farCounter = reinterpret_cast<int (*)(void)>(::dlsym(far, "farCounter"));
            auto* const farChained =
                reinterpret_cast<int (*)(void)>(::dlsym(far, "farCounterChained"));
            auto** const farChainTo =
                static_cast<int (**)(void)>(::dlsym(far, "farChainTo"));
            if (farCounter == nullptr || farChained == nullptr || farChainTo == nullptr) {
                std::cerr << "the far module does not export the symbols needed by the "
                             "ownership test\n";
                return 90;
            }

            why.clear();
            runtime_agent::ProloguePlan counterPlan;
            if (!runtime_agent::planPrologueRelocation(
                    reinterpret_cast<void*>(&fixtureCounter), counterPlan, why)) {
                std::cerr << "planning the counter fixture failed: " << why << '\n';
                return 91;
            }

            runtime_agent::PatchManager relocated;
            const runtime_agent::LiveTextWriteAdmission admission(
                runtime_agent::WriteAdmissionBasis::AlreadyQuiescent,
                quiet.name(),
                "fixtureCounter",
                "the self-test writes before anything can reach the target");
            if (!relocated.installRelocatedGateway(counterPlan, admission, quiet, why)) {
                std::cerr << "installing a gateway on an entry without a prepared area "
                             "failed: " << why << '\n';
                return 92;
            }
            if (relocated.state() != runtime_agent::PatchState::GatewayOriginal) {
                std::cerr << "installing selected something other than the original\n";
                return 93;
            }
            if (fixtureCounter() != 42) {
                std::cerr << "the entry does not reach the original after installing\n";
                return 94;
            }

            // The jump written at the entry reads its destination from a word,
            // so it is an indirect branch. Where the build asks for landing
            // pads, a replacement that does not begin with one faults on a
            // machine that enforces them, so the planner refuses such a
            // replacement before it runs.
            if (counterPlan.keepsLandingPad) {
                runtime_agent::PatchBinding padless;
                std::string padError;
                auto* const notAFunction =
                    reinterpret_cast<void*>(&fixtureCounterStorage);
                if (relocated.bind(notAFunction, 7, padless, padError)
                    || padError.empty()) {
                    std::cerr << "a replacement without a landing pad was accepted for an "
                                 "entry reached indirectly\n";
                    return 105;
                }
            }

            // Selecting is a store into the word the entry reads.
            runtime_agent::PatchBinding farBinding;
            if (!relocated.bind(reinterpret_cast<void*>(farCounter), 7, farBinding, why)) {
                std::cerr << "binding a replacement in a loaded module failed: " << why
                          << '\n';
                return 95;
            }
            if (fixtureCounter() != 4200) {
                std::cerr << "the entry did not reach the bound replacement\n";
                return 96;
            }

            // A binding reports the copy of the moved instructions as the
            // original, and the copy behaves like the original function.
            if (reinterpret_cast<int (*)(void)>(farBinding.original)() != 42) {
                std::cerr << "the original recorded by a binding does not run the function\n";
                return 104;
            }

            // A replacement bound over another chains by calling the displaced
            // binding: the one underneath it, not the copy.
            runtime_agent::PatchBinding chainedBinding;
            if (!relocated.bind(reinterpret_cast<void*>(farChained), 8, chainedBinding, why)) {
                std::cerr << "binding over an existing replacement failed: " << why << '\n';
                return 97;
            }
            *farChainTo = reinterpret_cast<int (*)(void)>(chainedBinding.previous);
            if (fixtureCounter() != 4300) {
                std::cerr << "the newest replacement did not reach the one underneath "
                             "it\n";
                return 98;
            }

            // The bindings are released out of the order of binding, and the
            // first attempt comes from an owner that does not hold the
            // binding.
            if (relocated.unbind(chainedBinding.id, 7, why) || why.empty()) {
                std::cerr << "an owner released a binding it does not hold\n";
                return 99;
            }
            why.clear();
            if (!relocated.unbind(farBinding.id, 7, why)) {
                std::cerr << "releasing a binding underneath the selected one failed: "
                          << why << '\n';
                return 100;
            }
            if (fixtureCounter() != 4300) {
                std::cerr << "releasing an unselected binding changed what runs\n";
                return 101;
            }
            if (!relocated.unbind(chainedBinding.id, 8, why)) {
                std::cerr << "releasing the last binding failed: " << why << '\n';
                return 102;
            }
            if (relocated.state() != runtime_agent::PatchState::GatewayOriginal
                || fixtureCounter() != 42) {
                std::cerr << "releasing every binding did not return to the original\n";
                return 103;
            }
        }
#endif
    }

    // A replacement that cannot be reached must leave the entry as it was. The
    // gateway is permanent, so installing one for a request that then fails
    // would mean a refusal had written into the process's text.
    {
        runtime_agent::PatchRegistry registry;
        runtime_agent::PatchManager& refusedTarget = registry.forEntry(site.entry);
        runtime_agent::PatchBinding unused;
        std::string reachError;

        if (installAndBind(refusedTarget, site, nullptr, 1, quiet, unused, reachError)) {
            std::cerr << "a null replacement was accepted\n";
            return 30;
        }
        if (refusedTarget.state() != runtime_agent::PatchState::NoGateway) {
            std::cerr << "a refused replacement installed a gateway anyway\n";
            return 31;
        }

        // Only under CET is a destination without a landing pad unreachable.
        // Where the site does not require one, any address is a valid target,
        // so the case is not refused.
        if (site.requiresEndbr64) {
            std::array<std::uint8_t, 8> notALandingPad{};
            notALandingPad.fill(0x90U);
            reachError.clear();
            if (installAndBind(refusedTarget, site, notALandingPad.data(), 1, quiet, unused,
                               reachError)) {
                std::cerr << "a destination without a landing pad was accepted\n";
                return 32;
            }
            if (refusedTarget.state() != runtime_agent::PatchState::NoGateway) {
                std::cerr << "a destination without a landing pad installed a gateway\n";
                return 33;
            }
        }

        // The refusal did not write anything, so the function is unchanged.
        const CubeStepOutput untouched = cube_step_builtin(&input);
        if (!approximatelyEqual(untouched.angle_degrees, before.angle_degrees)) {
            std::cerr << "a refused replacement changed the function's behavior\n";
            return 34;
        }
    }

    // When a thread cannot be accounted for, the install refuses, and the
    // entry has to be exactly as it was afterwards. A caller acts on the
    // refusal by installing earlier, so a refusal is more useful than a write.
    {
        std::atomic<bool> keepRunning{true};
        std::thread worker([&keepRunning] {
            while (keepRunning.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        });

        std::array<std::uint8_t, runtime_agent::patchAreaBytes> beforeRefusal{};
        std::memcpy(beforeRefusal.data(), site.patchAddress, beforeRefusal.size());

        const auto observed = runtime_agent::observedThreadCount();
        if (!observed.has_value() || *observed < 2) {
            std::cerr << "the worker thread was not observed, so the refusal does not test the case\n";
            keepRunning.store(false, std::memory_order_release);
            worker.join();
            return 33;
        }

        runtime_agent::SingleThreadQuiescer counted;
        std::string countedError;
        if (counted.acquire(runtime_agent::WriteRegion{site.patchAddress, 20}, countedError) != nullptr || countedError.empty()) {
            std::cerr << "a second thread did not stop the single-thread policy\n";
            keepRunning.store(false, std::memory_order_release);
            worker.join();
            return 34;
        }

        runtime_agent::PatchManager refused;
        runtime_agent::RefusingQuiescer refusing;
        runtime_agent::PatchBinding unused;
        std::string refusedError;
        if (installAndBind(refused, site, reinterpret_cast<void*>(patch->step), 1, refusing,
                         unused, refusedError)
            || refusedError.empty()) {
            std::cerr << "a refusing policy still bound a replacement\n";
            keepRunning.store(false, std::memory_order_release);
            worker.join();
            return 35;
        }
        if (refused.state() != runtime_agent::PatchState::NoGateway) {
            std::cerr << "a refused install left state behind\n";
            keepRunning.store(false, std::memory_order_release);
            worker.join();
            return 36;
        }

        std::array<std::uint8_t, runtime_agent::patchAreaBytes> afterRefusal{};
        std::memcpy(afterRefusal.data(), site.patchAddress, afterRefusal.size());
        keepRunning.store(false, std::memory_order_release);
        worker.join();
        if (beforeRefusal != afterRefusal) {
            std::cerr << "a refused install changed the entry\n";
            return 37;
        }

        // Joining means the thread has finished, and its /proc/self/task entry
        // can outlive that by a moment. Everything below counts threads, so it
        // waits for the count to settle instead of racing the kernel tearing
        // the entry down.
        bool settled = false;
        for (int attempt = 0; attempt < 200 && !settled; ++attempt) {
            const auto now = runtime_agent::observedThreadCount();
            settled = now.has_value() && *now == 1;
            if (!settled) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        if (!settled) {
            std::cerr << "the worker's task entry did not go away, so a thread count "
                         "cannot be trusted here\n";
            return 38;
        }
    }

    // The gateway proper.
    runtime_agent::PatchManager patches;
    runtime_agent::PatchBinding first;
    std::string error;
    if (!installAndBind(patches, site, reinterpret_cast<void*>(patch->step), 1, quiet, first, error)) {
        std::cerr << "activate failed: " << error << '\n';
        return 17;
    }
    if (patches.state() != runtime_agent::PatchState::GatewayReplacement) {
        std::cerr << "activate did not select a replacement\n";
        return 18;
    }
    if (cetTarget && !std::equal(std::begin(runtime_agent::endbr64Bytes),
                                 std::end(runtime_agent::endbr64Bytes), targetBytes)) {
        std::cerr << "the CET landing pad was overwritten\n";
        return 19;
    }

    const CubeStepOutput during = cube_step_builtin(&input);
    if (approximatelyEqual(during.angle_degrees, before.angle_degrees)
        && approximatelyEqual(during.scale, before.scale)) {
        std::cerr << "the selected replacement did not run\n";
        return 20;
    }

    // The gateway stays. Rolling back stores the continuation's address, and
    // the original runs again through an entry that is still rewritten.
    if (!patches.unbind(first.id, 1, error)) {
        std::cerr << "unbind failed: " << error << '\n';
        return 21;
    }
    if (patches.state() != runtime_agent::PatchState::GatewayOriginal) {
        std::cerr << "rollback did not leave the gateway pointing at its continuation\n";
        return 22;
    }
    const CubeStepOutput after = cube_step_builtin(&input);
    if (!approximatelyEqual(after.angle_degrees, before.angle_degrees)
        || !approximatelyEqual(after.scale, before.scale)) {
        std::cerr << "the continuation did not run the original function\n";
        return 23;
    }

    // Selecting again does not write any code.
    runtime_agent::PatchBinding second;
    if (!installAndBind(patches, site, reinterpret_cast<void*>(patch->step), 1, quiet, second, error)) {
        std::cerr << "rebinding failed: " << error << '\n';
        return 24;
    }
    if (second.original != first.original) {
        std::cerr << "the continuation moved between bindings\n";
        return 27;
    }
    const CubeStepOutput again = cube_step_builtin(&input);
    if (approximatelyEqual(again.angle_degrees, before.angle_degrees)) {
        std::cerr << "reselecting did not reach the replacement\n";
        return 25;
    }
    // A binding released out of order leaves the slot alone, because it is not
    // the one selected.
    runtime_agent::PatchBinding third;
    if (!installAndBind(patches, site, reinterpret_cast<void*>(patch->step), 2, quiet, third, error)) {
        std::cerr << "third bind failed: " << error << '\n';
        return 26;
    }
    if (!patches.unbind(second.id, 1, error)) {
        std::cerr << "releasing a binding underneath the selected one failed: " << error << '\n';
        return 28;
    }
    if (patches.status().selectedBinding != third.id) {
        std::cerr << "releasing an unselected binding changed the selection\n";
        return 29;
    }
    std::string ownership;
    if (patches.unbind(third.id, 1, ownership) || ownership.empty()) {
        std::cerr << "a module released a binding it does not own\n";
        return 30;
    }
    if (!patches.unbind(third.id, 2, error)) {
        std::cerr << "final unbind failed: " << error << '\n';
        return 31;
    }
    if (patches.state() != runtime_agent::PatchState::GatewayOriginal) {
        std::cerr << "releasing the last binding did not return to the original\n";
        return 32;
    }

    std::cout << "PASS: " << patch->name_utf8
              << " selected and deselected through a permanent gateway; the GOT and"
                 " relocated-prologue checks passed; an unaccounted-thread refusal left"
                 " the code unchanged\n";
    // Intentionally do not dlclose: the running application does not unload
    // modules either.
    return 0;
#endif
}
