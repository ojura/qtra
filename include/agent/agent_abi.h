#pragma once

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#  define RUNTIME_AGENT_EXPORT __declspec(dllexport)
#elif defined(__GNUC__)
#  define RUNTIME_AGENT_EXPORT __attribute__((visibility("default")))
#else
#  define RUNTIME_AGENT_EXPORT
#endif

extern "C" {

// One, and it stays one.
//
// A version number earns its keep by refusing a module built against a header
// the host no longer has. Nothing here is in that position: every module in this
// tree, the snippets, the patch modules and the test fixtures, is compiled by
// the same cmake run that compiles the host, from this file. There are no
// releases, nothing is distributed, and nobody holds a module built last week.
// Bumping it refuses nothing that would otherwise load and costs a full rebuild
// to get back to where it was.
//
// What does catch a stale module is the build id below, which the linker
// changes on every link without anyone deciding to. That is the check with a
// population to protect: a module compiled against one build of the application
// reads its types at offsets the next build may have moved.
//
// So this field exists because the descriptor has it and a loader should read
// something, not because it is maintained. If the structs below ever change
// shape, rebuilding is what fixes it, the same as any other header in the tree.
inline constexpr std::uint32_t RUNTIME_AGENT_ABI = 0x0001'0000u;

// RUNTIME_AGENT_ABI covers this interface. It says nothing about the
// application's own types, which a module compiled with -fno-access-control
// reads directly: widget->m_angleDegrees and its neighbours resolve to byte
// offsets when the module is compiled, and no constant here describes the class
// they address. A module built from source that moved those members loads into
// a process built before the move, passes every check above, and writes to
// whatever now lives at the offsets it remembers.
//
// So every module records the host interface it was compiled against, and the
// host compares that with its own record before loading it
// (tools/module_interface.py, src/agent/module_interface.h). This header is
// left out of that comparison: its structures are versioned by struct_size, so
// a module using a field appended after the oldest host it targets checks
// struct_size first.

enum RuntimeAgentLogLevel : std::int32_t {
    RUNTIME_AGENT_LOG_DEBUG = 0,
    RUNTIME_AGENT_LOG_INFO = 1,
    RUNTIME_AGENT_LOG_WARNING = 2,
    RUNTIME_AGENT_LOG_ERROR = 3,
};

// This is intentionally a small, stable C ABI. A snippet may include all of the
// application's C++ headers, but its entry point and host callbacks remain easy
// to validate and version.
// Proceed even when the build did not establish that replacing the target
// reaches every call. A module asking for this accepts that some callers may
// keep running the original, which is a wrong effect it has decided it can
// live with.
//
// It reaches that question and no other. Whether the entry's bytes may be
// written while the process runs is decided by what the build recorded about
// which threads reach the target, and nothing here overrides it: consenting to
// a wrong effect is not the same as consenting to a write nobody established
// was safe.
inline constexpr std::uint32_t RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE = 1u << 0;

// For patch_bind_trap: the caller states that the function is entered only on
// the thread the bind is made on, the agent's thread. A trap gateway's INT3
// ends the process when a thread that blocks SIGTRAP enters the function, so
// while any thread of the process blocks SIGTRAP the trap bind needs this
// statement, or a coverage manifest showing every caller runs on that thread.
// It is the caller's decision, as accepting incomplete coverage is: it also
// covers threads started after the bind, which the host cannot see then, and
// when it is wrong the process ends. Ignored by the other bind calls.
inline constexpr std::uint32_t RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD = 1u << 1;

// For patch_bind_trap: the caller accepts an indirect jump in the function's
// body. Where it goes is decided when it runs, so a jump through a table could
// arrive at the first instruction, and each such arrival would trap and enter
// the replacement as a new call. Without this a body with one is refused.
// Ignored by the other bind calls.
inline constexpr std::uint32_t RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS = 1u << 2;

// Named results keep providers and modules from assigning meaning by matching an
// error message. Bind and unbind use separate names because -1 and -2 describe
// different facts for the two operations.
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_OK = 0;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE = -1;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_BIND_REPLACEMENT_UNREACHABLE = -2;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_BIND_REFUSED = -3;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE = -1;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER = -2;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_UNBIND_REFUSED = -3;

// What a module gets back when it binds a replacement.
struct RuntimeAgentPatchBinding {
    std::uint64_t id;

    // The original function, reached without reentering the redirection, so a
    // replacement may call it. Valid as an indirect branch target under CET.
    void* original;

    // What this binding displaced, which is the original when nothing else was
    // bound. A replacement that wants to chain calls this.
    void* previous;
};

// One target of a set, for patch_bind_set.
struct RuntimeAgentPatchRequest {
    void* target;
    void* replacement;
};

// Called synchronously before patch_unbind_set_report returns. The error and
// released IDs are valid during the callback only.
using RuntimeAgentPatchReleaseReport = void (*)(void* context, const char* error_utf8,
                                                const std::uint64_t* released_ids,
                                                std::uint32_t released_count);

struct RuntimeAgentHost {
    std::uint32_t abi_version;
    std::uint32_t struct_size;

    // The fields of this struct fall into two lifetimes, and the split is the
    // rule to apply to any field added later, not a fact about these two in
    // particular.
    //
    // Process lifetime: agent_context and every function pointer below. The
    // callbacks are the host's own functions, and agent_context identifies the
    // calling module for as long as it is loaded, which is forever, since
    // modules are deliberately never unloaded.
    //
    // Invocation lifetime: invocation_context, and only that. It belongs to the
    // call in progress and is meaningless once run() or release() returns.
    //
    // A snippet that installs a callback outliving the invocation, such as a
    // draw hook or a menu handler, should keep a by-value copy of this struct
    // with invocation_context set to nullptr, and use that afterwards. Copying
    // the struct is sanctioned precisely because everything except that one
    // field is process-lifetime. Rebuilding a partial struct by hand instead is
    // a mistake worth naming: it leaves callbacks null while struct_size claims
    // they are present, which turns a missing field into a crash inside the
    // host instead of a refused load.
    //
    // Anything invocation-scoped added here in future must be cleared by that
    // same copy step, and the classification above is the rule for deciding
    // which of the two a new field is.
    void* agent_context;
    void* invocation_context;

    void (*log)(void* agent_context, std::int32_t level, const char* message_utf8);
    void (*emit_event_json)(void* agent_context,
                            const char* event_name_utf8,
                            const char* object_json_utf8);

    // Returns the actual QObject pointer as void*. The caller is responsible for
    // casting it to the right type and obeying (or deliberately violating) Qt's
    // thread-affinity and lifetime rules.
    void* (*find_qobject)(void* agent_context, const char* object_name_utf8);

    // A dynamic symbol of this name (dlsym(RTLD_DEFAULT, ...)), and otherwise
    // the main program's function of this name in its .symtab when there is
    // exactly one. A module that names a local function of another object, or
    // one of several of the same name, resolves it with resolveFunction
    // (src/agent/elf_object.h), which it can compile in.
    void* (*find_symbol)(void* agent_context, const char* symbol_name_utf8);

    // Valid until the invocation returns.
    const char* (*request_json)(void* invocation_context);

    // Both callbacks copy their strings synchronously.
    void (*complete_json)(void* invocation_context, const char* result_json_utf8);
    void (*fail)(void* invocation_context, const char* error_utf8);

    std::uint64_t (*monotonic_time_ns)(void* agent_context);

    // Byte stash.
    //
    // The host keeps opaque byte strings under caller-chosen keys and never
    // interprets them. Its purpose is that a module which overwrites host state
    // can put the original somewhere outside its own memory, so that code
    // written later, including a module written after this one misbehaved, can
    // restore it. A module's own private copy is unreachable to everything
    // else, which is what makes an undo written after the fact impossible.
    //
    // The namespace is flat and deliberately so: scoping keys to a module would
    // shut out exactly the later repair module the stash exists to serve. The
    // convention is "<module-name>/<what>". Entries outlive the module that
    // wrote them and are only removed by an explicit drop, because deciding
    // that a restore actually worked needs an observation the module cannot
    // make. All three copy synchronously and may be called from any thread,
    // including from outside an invocation.

    // Returns 1 if the key was already present, 0 if it was new, and a negative
    // value on failure: -1 means the key exists and overwrite was 0, and -2
    // means it exists and belongs to a different snippet.
    //
    // Overwriting is opt-in because the dangerous collision is a later
    // generation saving corrupt data over its predecessor's good copy. Whose
    // entry it is gets decided by the host, which stamps the depositing
    // module's descriptor name and compares against it; the name and not the
    // module id, because a reload gives the same source a new id and a
    // rule keyed on the id would refuse a generation its own predecessor's
    // record. Reads are not restricted, so a module written later to repair
    // this one can still fetch what it saved.
    std::int32_t (*stash_put)(void* agent_context,
                              const char* key_utf8,
                              const void* bytes,
                              std::int64_t size,
                              std::int32_t overwrite);

    // Returns the total size of the entry, copying min(size, capacity) bytes.
    // A capacity of 0 queries the size without copying. Returns -1 when the key
    // is absent, which an empty entry (0) is distinct from.
    std::int64_t (*stash_get)(void* agent_context,
                              const char* key_utf8,
                              void* buffer,
                              std::int64_t capacity);

    // Returns 1 if an entry was removed, 0 if the key was absent, and -2 if it
    // belongs to a different snippet. The same rule as stash_put, because
    // without it the rule is avoidable by dropping an entry and putting it
    // back as a new one. The protocol-level stash.drop is not restricted this
    // way: deciding a restore worked is the driver's judgement, not a
    // module's.
    std::int32_t (*stash_drop)(void* agent_context, const char* key_utf8);

    // Writes a JSON array of {key, size, monotonicNs, moduleId, moduleName} as
    // UTF-8 and returns its total length, following the same convention as
    // stash_get: a capacity of 0 queries the length. The host stamps each
    // entry, so provenance does not depend on the depositor reporting it
    // honestly; moduleName is the writer's descriptor name, which decides who
    // may overwrite or drop the entry.
    std::int64_t (*stash_list)(void* agent_context, char* buffer, std::int64_t capacity);

    // Replacing a function in the host.
    //
    // A module compiled against the host's headers can produce a function with
    // the right signature, and this is how it asks for that function to be what
    // the host reaches. The host installs whatever redirection the target needs
    // the first time one is bound, so a caller does not have to know how the
    // entry is arranged or whether anything is there already.
    //
    // Bindings are held as generations. Releasing one out of order is safe: a
    // binding that is not the selected one leaves the selection alone, and the
    // selected one falls back to the newest still live. Ownership comes from
    // agent_context, so a module can only release its own.
    //
    // Nothing is ever unloaded, so a bound replacement stays reachable for the
    // life of the process even after its binding is released.

    // target is any function of the host. The host redirects its entry through
    // a prepared area where the build reserved one, and otherwise by moving its
    // opening instructions; a replacement calls out->original to run the
    // function as it was, so a printf, a counter or a timer is a replacement
    // that does its work and calls the original.
    //
    // Call from the gui executor: patching runs on the thread the agent answers
    // requests on, whatever thread the target itself runs on. The host makes
    // the one write at the entry safe for threads that may be running it.
    //
    // *out is filled before the replacement is selected, so a replacement may
    // read its original from it from its first call.
    //
    // Returns RUNTIME_AGENT_PATCH_OK on success, filling *out.
    // RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE means the target cannot be
    // patched, RUNTIME_AGENT_PATCH_BIND_REPLACEMENT_UNREACHABLE means its gateway
    // cannot reach the replacement, and RUNTIME_AGENT_PATCH_BIND_REFUSED means
    // the host refused for another reason, including the calling thread. The
    // reason is published as a patch.bindRefused event.
    // flags is zero or RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE. Zero means the
    // host answers to whatever its build recorded about this target, the same
    // way a request over the socket does, so a module cannot reach a write the
    // protocol would have refused.
    std::int32_t (*patch_bind)(void* agent_context,
                               void* target,
                               void* replacement,
                               std::uint32_t flags,
                               RuntimeAgentPatchBinding* out);

    // Returns RUNTIME_AGENT_PATCH_OK on success.
    // RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE means the id is unknown or was already
    // released, RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER means another module owns
    // it, and RUNTIME_AGENT_PATCH_UNBIND_REFUSED means the host could not finish
    // the release, including a wrong-thread call or a failed publication.
    std::int32_t (*patch_unbind)(void* agent_context, std::uint64_t binding_id);

    // Keeps a stash entry in the application's stash file as well as in
    // memory (persist nonzero), or in memory only (zero, which is how every
    // entry starts). The application names the file (stash.persist); a host
    // started after a crash with the same file takes the persisted entries back,
    // so a handover survives the crash. The host writes the file at most every
    // RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS while persisted entries change, and
    // when a release completes and when it exits cleanly, so a crash loses at
    // most the changes of that interval. Returns 0, -1 when the key is not in
    // the stash, and -2 when the entry belongs to a different snippet.
    std::int32_t (*stash_persist)(void* agent_context, const char* key_utf8, std::int32_t persist);

    // Several targets bound as one set: every redirect is selected, or none
    // is. Calls that select their destination before publication see the
    // previous selection; calls that select it afterwards see the new one.
    // Two separate calls can be on opposite sides of that point. Used when a
    // change has to reach a function and the callers that inlined it together.
    // out has count elements and is filled before any
    // replacement is selected; on a refusal *failed_index names the request
    // that was refused. Returns the codes patch_bind does.
    std::int32_t (*patch_bind_set)(void* agent_context,
                                   const RuntimeAgentPatchRequest* requests,
                                   std::uint32_t count,
                                   std::uint32_t flags,
                                   RuntimeAgentPatchBinding* out,
                                   std::uint32_t* failed_index);

    // Checks every binding before changing any selection. Hosts with
    // patch_unbind_set_report also restore selections and permissions on an
    // ordinary slot write failure. A release including raw GOT-slot writes
    // does not promise one publication point across those writes and gateways.
    // Refusals are published as patch.unbindRefused.
    // Returns the codes patch_unbind does.
    std::int32_t (*patch_unbind_set)(void* agent_context,
                                     const std::uint64_t* binding_ids,
                                     std::uint32_t count);

    // The executor this invocation runs under ("gui", "render", or any name an
    // application registered), as UTF-8, valid for the invocation. The host
    // decides it, and a module that must refuse one executor (a module that
    // builds widgets refuses "render") reads it here instead of inferring it
    // from what is drawing. Null outside an invocation.
    const char* (*invocation_executor)(void* invocation_context);

    // Protocol commands a module adds or wraps. command_install puts a
    // handler on top of the command `name`: on a command the host or another
    // module already has, it is asked first and may hand the request on to
    // the handler below it (command_continue); on a name nothing has, it adds
    // the command, reading the parameters parameters_json lists (a JSON array
    // of names; null for none). The handler is called on the agent's thread
    // with the request's parameters as JSON, and answers before it returns,
    // through command_answer or command_continue; a handler that returns
    // without either is answered for with command_unanswered. help with
    // {"detail": true} lists every command with its layers and their owners.
    // Returns 0 and the layer's id, -1 for a missing argument, -2 when called
    // off the agent's thread or outside a module, -3 when parameters_json is
    // not an array of names, -4 when a name nothing has is given no
    // parameters_json and so cannot be a new command (pass "[]" for one that
    // reads nothing). command_remove takes a layer away (0, or -1 for an id
    // that is not this module's); a module removes its layers in its release.
    std::int32_t (*command_install)(void* agent_context,
                                    const char* name_utf8,
                                    const char* parameters_json_utf8,
                                    void (*handler)(void* user,
                                                    void* request_context,
                                                    const char* parameters_json_utf8),
                                    void* user,
                                    std::uint64_t* layer_id);
    std::int32_t (*command_remove)(void* agent_context, std::uint64_t layer_id);
    // Answers the request a handler was given: with result_json (an object,
    // or null for none) when error_code is null, or as a failure with
    // error_code and error_message.
    void (*command_answer)(void* request_context,
                           const char* result_json_utf8,
                           const char* error_code_utf8,
                           const char* error_message_utf8);
    // Hands the request to the handler below this layer, with the parameters
    // given (null keeps the request's own).
    void (*command_continue)(void* request_context, const char* parameters_json_utf8);

    // Redirects one slot of the global offset table: every call the loaded
    // object whose path ends in caller_utf8 makes to symbol_utf8 through that
    // slot goes to replacement. One aligned store and no code written, so the
    // rules about a function's first instructions do not apply; it reaches the
    // calls of that one object, not every caller of the function. out is filled
    // before the slot names the replacement: out->original is what the loader
    // put in the slot, the function itself, and out->previous what this
    // binding displaced, as for patch_bind. Released with patch_unbind, in any
    // order; listed in patch.entries with kind
    // "slot". symbol_utf8 spelled "&name" (or "&0x<address>") asks instead for
    // the data word of that object holding the function's address, which code
    // reads and calls through ("&name@0x<offset>" names one of several;
    // src/agent/got_site.h). Returns the codes patch_bind does.
    std::int32_t (*patch_bind_slot)(void* agent_context,
                                    const char* caller_utf8,
                                    const char* symbol_utf8,
                                    void* replacement,
                                    RuntimeAgentPatchBinding* out);

    // Redirects a function by one INT3 over its first instruction, where the
    // jump redirect refuses it: a one-byte first instruction, an indirect jump
    // in its body (with RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS), a branch
    // into the bytes a jump would take, except a jump to the first instruction
    // itself, which is refused. Every call then
    // goes through the kernel (a SIGTRAP the host handles), a few
    // microseconds, so it suits a counter or a printf and not a function on
    // every frame. A thread that blocks SIGTRAP and enters the function ends
    // the process, so while any thread blocks it the bind is refused, listing
    // those threads, unless flags has
    // RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD or the build's
    // coverage manifest shows every caller runs on the agent's thread; it is
    // refused while a tracer is attached. flags and the codes are patch_bind's
    // otherwise; released with patch_unbind; listed in patch.entries with kind
    // "trap" and what the install rested on.
    std::int32_t (*patch_bind_trap)(void* agent_context,
                                    void* target,
                                    void* replacement,
                                    std::uint32_t flags,
                                    RuntimeAgentPatchBinding* out);

    // Releases a checked set that may mix entry, trap and slot bindings. The
    // report gives the IDs actually released, even if recovery failed, and
    // the reason for a refusal. Presence of this callback (check struct_size
    // first) identifies hosts that restore mixed sets on ordinary failure.
    std::int32_t (*patch_unbind_set_report)(void* agent_context,
                                           const std::uint64_t* binding_ids,
                                           std::uint32_t count,
                                           RuntimeAgentPatchReleaseReport report,
                                           void* report_context);

};

inline constexpr int RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS = 250;

using RuntimeAgentSnippetRun = void (*)(const RuntimeAgentHost* host);

// Optional cooperative replacement. Both callbacks run on the host GUI thread,
// between paints. They transfer a retained runtime; they must not block, emit
// signals synchronously into user code, or run a nested event loop. The host
// checks the compiled runtime identity and every outgoing owner before select.
struct RuntimeAgentReplacement {
    const char* runtime_identity;
    void* (*active_runtime)() noexcept;
    void (*select)(void* runtime, const RuntimeAgentHost* incoming) noexcept;
    bool (*between_frames)() noexcept;
};

struct RuntimeAgentSnippet {
    std::uint32_t abi_version;
    std::uint32_t struct_size;
    const char* name_utf8;
    RuntimeAgentSnippetRun run;

    // Optional: undo whatever run() installed. It receives a host the same way
    // run() does and reports through complete_json/fail, so a failed release is
    // an error a program can act on, not a payload nobody checked.
    //
    // A null release means this module declares it has nothing to undo, and is
    // the only way to declare that: a descriptor whose version does not match is
    // refused at load and never read as releaseless. It is a real answer, not
    // a placeholder: a one-shot probe genuinely installs nothing.
    //
    // It does not mean the module is safe. Nothing can distinguish "nothing to
    // release" from "the author forgot", so the defences at install time still
    // matter.
    //
    // Release must not report completion before its effects are applied. A
    // caller sequencing a handover, releasing the old generation and then
    // installing the new one, relies on completion meaning done; a release that defers
    // its real work and completes early hands the next install the state it was
    // supposed to have cleaned up.
    //
    // Release should be safe to call when nothing is installed, and leaves the
    // module resident and runnable again afterwards.
    RuntimeAgentSnippetRun release;

    // Optional: the executor run and release need, "gui", "render" or
    // "object". The host runs and releases the module there when a request
    // names no executor, refuses a request that names another, and reports it
    // in module.list as declaredExecutor. A module that builds widgets
    // declares "gui". Null declares none, and the request decides. The
    // descriptor's struct_size covers this field, as it covers every field
    // the host reads; a shorter descriptor is refused at load.
    const char* executor_utf8;

    // Read only when struct_size covers it. Ordinary snippets keep run and
    // release independent of coordinated replacement.
    const RuntimeAgentReplacement* replacement = nullptr;
};

using RuntimeAgentSnippetInit = const RuntimeAgentSnippet* (*)();

// Every runtime-compiled snippet exports this exact symbol.
RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init();

} // extern "C"
