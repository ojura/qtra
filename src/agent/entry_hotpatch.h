#pragma once

#include "agent/errno_text.h"
#include "agent/patch_site.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace runtime_agent {

// The outcome of a write into mapped text. A write that failed can still have
// changed the bytes: writing runs in three steps (make the mapping writable,
// copy the bytes, put the permissions back), and a failure in the third step
// leaves the bytes changed. A caller told only "false" would continue as
// though the process still ran its earlier code.
enum class TextWriteOutcome {
    NotWritten,
    Written,
    WrittenProtectionNotRestored,
};

struct TextWriteResult {
    TextWriteOutcome outcome = TextWriteOutcome::NotWritten;

    // The failure, recorded without allocating.
    //
    // A write into live text happens while every other thread is parked, and
    // one of them can be inside the allocator, holding its lock. Building a
    // message here would wait for that lock, and its holder cannot run until
    // the caller releases the threads, so the caller would deadlock. A failure
    // is therefore kept as a string literal and an errno, and message() turns
    // it into a sentence after the caller has released the threads.
    //
    // failedOperation always points to a string literal, so it is never freed.
    const char* failedOperation = nullptr;
    int failureErrno = 0;

    [[nodiscard]] std::string message() const
    {
        if (failedOperation == nullptr) {
            return {};
        }
        if (failureErrno == 0) {
            return std::string(failedOperation);
        }
        return std::string(failedOperation) + " failed: " + errnoText(failureErrno);
    }

    [[nodiscard]] bool complete() const noexcept
    {
        return outcome == TextWriteOutcome::Written;
    }

    // Whether the bytes at the address may differ from what was there before.
    [[nodiscard]] bool changedBytes() const noexcept
    {
        return outcome != TextWriteOutcome::NotWritten;
    }
};

// The function that changes page permissions. It is a parameter so that a test
// can make the call after the copy fail. A real mprotect does not fail on
// demand, and the test needs that failure: it is the only path that leaves the
// process changed while the caller is told that the write failed.
using ProtectFunction = int (*)(void* address, std::size_t length, int protection);

// Copies bytes over mapped executable text. It does not interpret the bytes, so
// gateway installation and entry redirection both use it unchanged.
[[nodiscard]] TextWriteResult writeText(void* address,
                                        const std::uint8_t* bytes,
                                        std::size_t size,
                                        ProtectFunction protect = nullptr);

// The interface for writing code into the process. The owner of an installer
// chooses the writer, and the installer's type does not fix it.
//
// A test needs to reach one state: a copy that happened, followed by a mapping
// whose protection could not be restored. It is the only state that leaves the
// process changed while the caller is told that the write failed. A real
// mprotect does not fail on demand, so a test reaches that state by supplying
// a writer that reports it.
//
// A writer is an object and not a function pointer, so it can own whatever
// state it needs to answer differently on different calls. A test that counts
// its own writes keeps that count in its own writer, and two tests running in
// one process do not share it.
//
// Writers are held by shared_ptr, because the memory written by a writer
// outlives most of the code that asks for a write. A gateway's storage is
// never reclaimed, and an install that could not finish keeps its saved bytes
// until something recovers them, so the writer used by that recovery has to
// exist after the code that installed the gateway is gone. Shared ownership
// keeps the writer alive for as long as any holder of the pointer may use it,
// so callers do not have to arrange the order of destruction.
class TextWriter {
public:
    TextWriter() = default;
    TextWriter(const TextWriter&) = delete;
    TextWriter& operator=(const TextWriter&) = delete;
    virtual ~TextWriter() = default;

    // An owner keeps the same writer for its whole life, and the writer may
    // answer each call differently.
    [[nodiscard]] virtual TextWriteResult write(void* address,
                                                const std::uint8_t* bytes,
                                                std::size_t size) = 0;
};

// Writes into this process's own mapped text. An owner that was not given a
// writer uses this one.
class MappedTextWriter final : public TextWriter {
public:
    [[nodiscard]] TextWriteResult write(void* address,
                                        const std::uint8_t* bytes,
                                        std::size_t size) override;
};

// The MappedTextWriter shared by every owner that was not given another writer.
[[nodiscard]] std::shared_ptr<TextWriter> processTextWriter();


// How a gateway is laid out inside a prepared area.
//
// The gateway loads its destination from a slot and jumps through it, so its
// bytes are written once, and every later change is a store into the slot.
// The continuation is an ENDBR64 immediately after the jump, and the slot
// points there at first, so until a replacement is selected, a call runs the
// gateway, the landing pad, the remaining NOPs and then the original body. The
// ENDBR64 is a valid target for an indirect branch, and under CET the jump
// requires one.
//
//   prepared[0..9]    movabs r11, <slot address>
//   prepared[10..12]  jmp qword ptr [r11]
//   prepared[13..16]  endbr64, the original continuation
//   prepared[17..]    NOPs, falling through to the function's own instructions
struct GatewayLayout {
    static constexpr std::size_t jumpBytes = 13;
    static constexpr std::size_t continuationBytes = 4;
    static constexpr std::size_t totalBytes = jumpBytes + continuationBytes;

    // The address in the slot until a replacement is selected.
    [[nodiscard]] static void* continuationAddress(void* patchAddress) noexcept
    {
        return static_cast<std::uint8_t*>(patchAddress) + jumpBytes;
    }
};

// Builds the bytes for a gateway that jumps through the given slot. The bytes
// cover the whole area, with NOPs after the continuation, so the write
// replaces every byte between the continuation and the function body.
[[nodiscard]] std::vector<std::uint8_t> encodeGateway(void* slotAddress,
                                                      std::size_t areaBytes);

// Whether a gateway can go at this site, checked against the bytes present
// now. The site was measured earlier, and this check confirms that the
// measurement still holds.
//
// There are two overloads, and the caller picks one by whether threads are
// stopped. The overload that returns only the answer does not allocate, so it
// is the one called while every other thread is parked: a parked thread may
// hold the allocator's lock, and building a message then would make the
// caller wait for a thread that is waiting for the caller. The overload with
// an error string says why, and it is called again once the threads run.
[[nodiscard]] bool siteAcceptsGateway(const PatchSite& site) noexcept;
[[nodiscard]] bool siteAcceptsGateway(const PatchSite& site, std::string& error);

// Whether this build was compiled with indirect branch tracking
// (-fcf-protection=branch or =full), and so whether every destination of the
// gateway's jump needs a landing pad.
//
// The answer comes from the build and not from the target's bytes. A
// function's own prologue shows how that one function was compiled, and
// nocf_check leaves a function without a pad in a process that still tracks
// branches. The loader may still have switched tracking off for the process;
// replacementIsReachable in entry_hotpatch.cpp describes that case.
[[nodiscard]] bool processRequiresLandingPads() noexcept;

// Whether the gateway's indirect jump may go to this replacement. Under CET, an
// indirect branch may only reach an ENDBR64.
[[nodiscard]] bool replacementIsReachable(const PatchSite& site,
                                          const void* replacement,
                                          std::string& error);

} // namespace runtime_agent
