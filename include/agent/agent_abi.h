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

// The interface between the host and a module is a small C ABI. A snippet may
// include all of the application's C++ headers, but its entry point and the
// host's callbacks are plain C structs and functions, and each struct begins
// with abi_version and struct_size, so each side can check the version and
// the size of the other side's struct before it reads any further field.

// RUNTIME_AGENT_ABI is 1 (0x0001'0000), and it stays at 1.
//
// A version number is useful when the host may be given a module compiled
// against an older copy of this header, because the host can then refuse that
// module. Every module in this tree (the snippets, the patch modules and the
// test fixtures) is compiled from this file by the cmake build that compiles
// the host, and modules are not released or distributed, so the host is not
// given such a module. Raising the number would only refuse modules that would
// otherwise load, until a full rebuild.
//
// A stale module is caught by the comparison of interface records described
// below: a module compiled against one build of the application reads the
// application's types at the offsets of that build, and the next build may
// have moved them.
//
// The field remains because the descriptor and RuntimeAgentHost have it, and
// the loader refuses a descriptor whose abi_version differs from this value.
// When a struct below changes in any way other than an appended field, rebuild
// the host and every module, as for a change to any other header in the tree.
// The comparison of interface records leaves this header out, so a host built
// before the change does not refuse a module compiled after it.
inline constexpr std::uint32_t RUNTIME_AGENT_ABI = 0x0001'0000u;

// RUNTIME_AGENT_ABI covers only this interface. A module compiled with
// -fno-access-control reads the members of the application's own classes
// directly: each member access resolves to a byte offset when the module is
// compiled, and no constant in this header describes those classes. A module
// built after a change that moved those members would load into a process
// built before the change, pass the abi_version check, and write to whatever
// data is now at the offsets it was compiled with.
//
// So every module records the host interface it was compiled against, and the
// host compares that record with its own before it loads the module
// (tools/module_interface.py, src/agent/module_interface.h). This header is
// left out of that comparison, because its structs are versioned by their
// struct_size fields: a module that uses a field appended after the oldest
// host it targets checks struct_size first.

enum RuntimeAgentLogLevel : std::int32_t {
    RUNTIME_AGENT_LOG_DEBUG = 0,
    RUNTIME_AGENT_LOG_INFO = 1,
    RUNTIME_AGENT_LOG_WARNING = 2,
    RUNTIME_AGENT_LOG_ERROR = 3,
};

// A flag for the bind calls: bind the replacement even when the build did not
// establish that replacing the target reaches every call. A module that passes
// it accepts a wrong effect: some callers may keep running the original.
// Coverage is also unknown when the build's coverage manifest is missing,
// describes another build or does not mention the target, and the flag
// accepts that case as well (admitsReplacementEffect,
// src/agent/coverage_manifest.h).
//
// The flag affects only the coverage check. Whether the entry's bytes may be
// written while the process runs is decided separately
// (src/agent/write_admission.h), and the flag does not change that decision:
// accepting that some callers run the original does not make an unverified
// write safe.
inline constexpr std::uint32_t RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE = 1u << 0;

// For patch_bind_trap: the caller states that the function is entered only on
// the thread that makes the bind, the agent's thread. A trap gateway's INT3
// ends the process when a thread that blocks SIGTRAP enters the function, so
// while any thread of the process blocks SIGTRAP, the trap bind requires this
// statement or a coverage manifest showing that every caller runs on that
// thread. The statement is the caller's decision, as accepting incomplete
// coverage is. It also covers threads started after the bind, and the host
// does not see those threads when it checks the bind; when the statement is
// wrong, the process ends. The other bind calls ignore this flag.
inline constexpr std::uint32_t RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD = 1u << 1;

// For patch_bind_trap: the caller accepts an indirect jump in the function's
// body. The destination of an indirect jump is computed when the jump runs, so
// a jump through a table could arrive at the first instruction, and each such
// arrival would trap and enter the replacement as a new call. Without this
// flag, a body with an indirect jump is refused. The other bind calls ignore
// this flag.
inline constexpr std::uint32_t RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS = 1u << 2;

// Providers and modules compare a result with these constants, so they do not
// have to match the text of an error message to learn what happened. Bind and
// unbind have separate constants because -1 and -2 mean different things for
// the two operations.
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_OK = 0;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE = -1;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_BIND_REPLACEMENT_UNREACHABLE = -2;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_BIND_REFUSED = -3;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE = -1;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER = -2;
inline constexpr std::int32_t RUNTIME_AGENT_PATCH_UNBIND_REFUSED = -3;

// The result of binding a replacement, filled in by the bind calls.
struct RuntimeAgentPatchBinding {
    std::uint64_t id;

    // The original function. A call through this pointer does not enter the
    // redirection again, so a replacement may call it. Valid as an indirect
    // branch target under CET.
    void* original;

    // The destination replaced by this binding: the original when no other
    // replacement was bound. A replacement that chains to the earlier
    // replacement calls this.
    void* previous;
};

// One target and its replacement in the array passed to patch_bind_set.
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

    // Each field of this struct has one of the two lifetimes below, and a
    // field added later must be assigned one of them.
    //
    // Process lifetime: agent_context and every function pointer below. The
    // callbacks are the host's own functions. agent_context identifies the
    // calling module while the module is loaded, and the host does not unload
    // modules, so agent_context stays valid until the process ends.
    //
    // Invocation lifetime: invocation_context only. It belongs to the call in
    // progress and is invalid once run() or release() returns.
    //
    // A snippet that installs a callback to run after the invocation returns,
    // such as a draw hook or a menu handler, should keep a copy of this struct
    // by value with invocation_context set to nullptr, and use the copy
    // afterwards. The copy is valid because every other field has process
    // lifetime. Do not fill in a partial struct by hand instead. A partial
    // struct leaves callbacks null while its struct_size says that they are
    // present, so code that checks struct_size before a call calls a null
    // pointer and crashes the host; with a struct_size that left those
    // callbacks out, the same code would have refused.
    //
    // A field with invocation lifetime that is added later must be cleared in
    // that copy as well.
    void* agent_context;
    void* invocation_context;

    void (*log)(void* agent_context, std::int32_t level, const char* message_utf8);
    void (*emit_event_json)(void* agent_context,
                            const char* event_name_utf8,
                            const char* object_json_utf8);

    // Returns, as void*, the registered QObject with this objectName, or the
    // application object when its objectName matches, and null when the name
    // matches neither. The caller casts it to the right type, and is
    // responsible for following (or deliberately breaking) Qt's rules on
    // thread affinity and object lifetime.
    void* (*find_qobject)(void* agent_context, const char* object_name_utf8);

    // Returns the dynamic symbol of this name (dlsym(RTLD_DEFAULT, ...)), and
    // otherwise the main program's function of this name in its .symtab when
    // exactly one function there has the name. A module that refers to a
    // local function of another object, or to one of several functions with
    // the same name, resolves it with resolveFunction (src/agent/elf_object.h),
    // and a module can compile resolveFunction into itself.
    void* (*find_symbol)(void* agent_context, const char* symbol_name_utf8);

    // Returns the request's JSON text, valid until the invocation returns.
    const char* (*request_json)(void* invocation_context);

    // Both callbacks copy their strings synchronously.
    void (*complete_json)(void* invocation_context, const char* result_json_utf8);
    void (*fail)(void* invocation_context, const char* error_utf8);

    std::uint64_t (*monotonic_time_ns)(void* agent_context);

    // Byte stash.
    //
    // The host keeps byte strings under keys chosen by the callers and does
    // not interpret them. A module that overwrites host state puts the
    // original here, outside its own memory, so that code written later can
    // restore it, including a module written after this one misbehaved. A
    // copy kept in the module's own memory is hard for such code to find:
    // every symbol of a module except its entry point is local
    // (include/agent/agent_module.map), so the later code would have to find
    // the copy by its address.
    //
    // Keys are not scoped to the module that wrote them, because the stash
    // exists for a later repair module, and that module has to read this
    // module's entries.
    // By convention a key is "<module-name>/<what>". An entry stays after the
    // module that wrote it is released, until it is dropped explicitly,
    // because whether a restore worked is judged by observing the application,
    // outside the module. Every stash callback copies its data synchronously
    // and may be called from any thread, also outside an invocation.

    // Returns 1 if the key was already present, 0 if it was new, and a negative
    // value on failure: -1 when the key exists and overwrite is 0, and -2 when
    // the entry belongs to a module with a different descriptor name, for an
    // invalid argument (an empty key, a negative size, or null bytes with a
    // positive size), or when agent_context does not identify a loaded module.
    //
    // Overwriting has to be requested, because the harmful collision is a
    // later generation saving corrupt data over its predecessor's good copy.
    // The host decides who owns an entry: it records the descriptor name of
    // the module that put the entry there and compares a later writer's name
    // with it. The host uses the name and not the module id, because a reload
    // gives the same source a new id, and a rule based on the id would refuse
    // a generation access to its own predecessor's entry. Reads are not
    // restricted, so a module written later to repair this one can still read
    // the entries that this one saved.
    std::int32_t (*stash_put)(void* agent_context,
                              const char* key_utf8,
                              const void* bytes,
                              std::int64_t size,
                              std::int32_t overwrite);

    // Returns the total size of the entry and copies min(size, capacity) bytes.
    // A capacity of 0 queries the size without copying. Returns -1 when the
    // key is absent or an argument is invalid, and 0 for an empty entry.
    std::int64_t (*stash_get)(void* agent_context,
                              const char* key_utf8,
                              void* buffer,
                              std::int64_t capacity);

    // Returns 1 if an entry was removed, 0 if the key was absent or null, and
    // -2 if the entry belongs to a module with a different descriptor name or
    // agent_context does not identify a loaded module. Dropping follows the
    // ownership rule of stash_put, because otherwise a module could get around
    // that rule by dropping an entry and putting it back as a new one. The
    // protocol's stash.drop command is not restricted this way, because the
    // driver, and not a module, judges whether a restore worked.
    std::int32_t (*stash_drop)(void* agent_context, const char* key_utf8);

    // Writes a JSON array of {key, size, monotonicNs, moduleId, moduleName,
    // persisted, restored} as UTF-8 and returns its total length, with the
    // same convention as stash_get: a capacity of 0 queries the length. The
    // host records the time and the writing module in each entry itself, so
    // the record does not depend on the writing module's own account.
    // moduleName is the writer's descriptor name, and the host compares it
    // with a later writer's name to decide whether that writer may overwrite
    // or drop the entry.
    std::int64_t (*stash_list)(void* agent_context, char* buffer, std::int64_t capacity);

    // Replacing a function in the host.
    //
    // A module compiled against the host's headers can define a function with
    // the target's signature, and with the calls below it asks the host to
    // redirect calls of the target to that function. The host installs the
    // redirection that the target needs when the first replacement is bound,
    // so a caller does not need to know how the entry is laid out or whether
    // a redirection is already installed.
    //
    // The bindings of a target are kept as generations. Releasing them out of
    // order is safe: releasing a binding that is not selected leaves the
    // selection as it is, and releasing the selected one selects the newest
    // binding that is still live. The owner of a binding is the module
    // identified by agent_context, and a module can release only its own
    // bindings.
    //
    // The host does not unload modules, so the code of a bound replacement
    // stays mapped until the process ends, also after its binding is released.

    // target may be any function of the host. The host redirects its entry
    // through a prepared area where the build reserved one, and otherwise by
    // moving its opening instructions. A replacement calls out->original to
    // run the function as it was, so a replacement that adds a printf, a
    // counter or a timer does its work and then calls the original.
    //
    // Call it from the gui executor: patching runs on the agent's thread, the
    // thread that answers requests, whichever thread runs the target. The host
    // makes its write at the entry safe for threads that may be executing the
    // entry at that moment.
    //
    // *out is filled before the replacement is selected, so a replacement may
    // read its original from *out from its first call.
    //
    // Returns RUNTIME_AGENT_PATCH_OK on success and fills *out.
    // RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE means that the host found no
    // way to redirect the target: it has no prepared area, and its opening
    // instructions could not be moved.
    // RUNTIME_AGENT_PATCH_BIND_REPLACEMENT_UNREACHABLE means that the jump from
    // the prepared area does not reach the replacement, and
    // RUNTIME_AGENT_PATCH_BIND_REFUSED means that the host refused for another
    // reason, such as a call from the wrong thread. The reason is published as
    // a patch.bindRefused event.
    //
    // flags is zero or RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE. With zero, the
    // host decides by its build's record about this target, as it does for a
    // request over the socket, so a module is refused every write that the
    // protocol would refuse.
    std::int32_t (*patch_bind)(void* agent_context,
                               void* target,
                               void* replacement,
                               std::uint32_t flags,
                               RuntimeAgentPatchBinding* out);

    // Returns RUNTIME_AGENT_PATCH_OK on success.
    // RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE means that the id is unknown or was
    // already released, RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER means that
    // another module owns the binding, and RUNTIME_AGENT_PATCH_UNBIND_REFUSED
    // means that the host did not finish the release, for example because the
    // call came from the wrong thread or the publication failed.
    std::int32_t (*patch_unbind)(void* agent_context, std::uint64_t binding_id);

    // Keeps a stash entry in the application's stash file as well as in
    // memory (persist nonzero), or in memory only (zero, the state of every new
    // entry). The application chooses the file with the stash.persist command.
    // A host started after a crash and given the same file with restore set
    // takes the persisted entries back, so a handover survives the crash. The
    // host writes the file at most once every
    // RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS while persisted entries change, and
    // also when a release completes and when the host exits cleanly, so a
    // crash loses at most the changes of one interval. Returns 0, -1 when the
    // key is not in the stash, and -2 when the entry belongs to a module with a
    // different descriptor name, the key is null, or agent_context does not
    // identify a loaded module.
    std::int32_t (*stash_persist)(void* agent_context, const char* key_utf8, std::int32_t persist);

    // Binds several targets as one set: the host selects all of the set's
    // redirections together, or leaves every selection as it was. A call that
    // reads its destination before the publication goes to the previous
    // selection, and a call that reads it afterwards goes to the new one, so
    // two separate calls can fall on opposite sides of that point. A set is
    // for a change that has to reach a function and the callers that inlined
    // it at the same time. out has count elements and is filled before any
    // replacement is selected. On a refusal, *failed_index is the index of the
    // refused request. Returns the same codes as patch_bind.
    std::int32_t (*patch_bind_set)(void* agent_context,
                                   const RuntimeAgentPatchRequest* requests,
                                   std::uint32_t count,
                                   std::uint32_t flags,
                                   RuntimeAgentPatchBinding* out,
                                   std::uint32_t* failed_index);

    // Releases a set of bindings. The host checks every binding before it
    // changes any selection. A host that has patch_unbind_set_report also
    // restores the selections and the page permissions when an ordinary write
    // to a GOT slot fails. When the set includes slot bindings, the writes to
    // their slots and the changes to the gateways' selections do not take
    // effect at one common point. Refusals are published as
    // patch.unbindRefused events. Returns the same codes as patch_unbind.
    std::int32_t (*patch_unbind_set)(void* agent_context,
                                     const std::uint64_t* binding_ids,
                                     std::uint32_t count);

    // Returns the name of this invocation's executor ("gui", "render", or a
    // name registered by an application) as UTF-8, valid during the
    // invocation, and null outside an invocation. The host chooses
    // the executor. A module that must refuse an executor (a module that
    // builds widgets refuses "render") reads the name here and does not have
    // to guess the executor from what is being drawn.
    const char* (*invocation_executor)(void* invocation_context);

    // A module can add protocol commands or wrap existing ones.
    // command_install puts a handler on top of the command `name`. When the
    // host or another module already provides that command, the new handler
    // is asked first and may pass the request on to the handler below it
    // (command_continue), and parameters_json is ignored. Otherwise
    // command_install adds a new command, and parameters_json must be a JSON
    // array with the names of the command's parameters ("[]" for a command
    // without parameters). The handler is called on the agent's thread with
    // the request's parameters as JSON, and answers before it returns, through
    // command_answer or command_continue; when a handler returns without
    // doing either, the host answers the request with the error
    // command_unanswered. help with {"detail": true} lists every command with
    // its layers and their owners.
    //
    // command_install returns 0 and stores the layer's id in *layer_id. It
    // returns -1 for a missing argument, -2 when it is called off the agent's
    // thread or outside a module, -3 when parameters_json is not an array of
    // parameter names, and -4 when the command is new and parameters_json is
    // null. command_remove removes a layer and returns 0, or -1 for an id that
    // does not belong to one of this module's layers and for a call off the
    // agent's thread or outside a module. A module removes its layers in its
    // release.
    std::int32_t (*command_install)(void* agent_context,
                                    const char* name_utf8,
                                    const char* parameters_json_utf8,
                                    void (*handler)(void* user,
                                                    void* request_context,
                                                    const char* parameters_json_utf8),
                                    void* user,
                                    std::uint64_t* layer_id);
    std::int32_t (*command_remove)(void* agent_context, std::uint64_t layer_id);
    // Answers the request passed to a handler: with result_json (an object,
    // or null for an answer without a result) when error_code is null, and
    // otherwise as a failure with error_code and error_message.
    void (*command_answer)(void* request_context,
                           const char* result_json_utf8,
                           const char* error_code_utf8,
                           const char* error_message_utf8);
    // Passes the request to the handler below this layer, with the given
    // parameters (null keeps the request's own parameters).
    void (*command_continue)(void* request_context, const char* parameters_json_utf8);

    // Redirects one slot of the global offset table. The loaded object whose
    // path ends in caller_utf8 calls symbol_utf8 through that slot, and after
    // the bind those calls go to replacement. The redirection is one aligned
    // store and writes no code, so the rules about a function's first
    // instructions do not apply; it reaches the calls of that one object, not
    // every caller of the function. out is filled before the slot holds the
    // replacement's address: out->original is the slot's value as the loader
    // wrote it, the function itself, and out->previous is the destination
    // replaced by this binding, as for patch_bind. A slot binding is released
    // with patch_unbind, in any order, and listed in patch.entries with kind
    // "slot". When symbol_utf8 has the form "&name" (or "&0x<address>"), the
    // call redirects a data word of that object instead: a word that holds the
    // function's address, and code loads the address from that word to make
    // the call ("&name@0x<offset>" selects one of several such words;
    // src/agent/got_site.h). Returns the same codes as patch_bind.
    std::int32_t (*patch_bind_slot)(void* agent_context,
                                    const char* caller_utf8,
                                    const char* symbol_utf8,
                                    void* replacement,
                                    RuntimeAgentPatchBinding* out);

    // Redirects a function by writing one INT3 over its first instruction. It
    // is for functions whose entry is refused by the jump redirection: a
    // function with a one-byte first instruction, with an indirect jump in its
    // body (with RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS), or with a branch
    // into the bytes that a jump would overwrite. A jump back to the first
    // instruction itself is refused here as well. Every call then goes through
    // the kernel (the host handles the SIGTRAP) and costs a few microseconds,
    // so a trap suits a counter or a printf but not a function that runs on
    // every frame. A thread that blocks SIGTRAP and enters the function ends
    // the process, so while any thread blocks SIGTRAP the bind is refused,
    // with a list of those threads, unless flags has
    // RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD or the build's
    // coverage manifest shows that every caller runs on the agent's thread.
    // The bind is also refused while a tracer is attached. Otherwise flags and
    // the result codes are those of patch_bind. A trap binding is released
    // with patch_unbind and listed in patch.entries with kind "trap" and the
    // evidence for its install.
    std::int32_t (*patch_bind_trap)(void* agent_context,
                                    void* target,
                                    void* replacement,
                                    std::uint32_t flags,
                                    RuntimeAgentPatchBinding* out);

    // Releases a set that may mix entry, trap and slot bindings, after the
    // host has checked every binding in it. The report gives the IDs that were
    // actually released, also when recovery failed, and the reason for a
    // refusal. A host that has this callback (check struct_size first)
    // restores a mixed set when an ordinary write fails.
    std::int32_t (*patch_unbind_set_report)(void* agent_context,
                                           const std::uint64_t* binding_ids,
                                           std::uint32_t count,
                                           RuntimeAgentPatchReleaseReport report,
                                           void* report_context);

};

inline constexpr int RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS = 250;

using RuntimeAgentSnippetRun = void (*)(const RuntimeAgentHost* host);

// Optional: lets the next generation of a module take over the runtime
// retained by the installed generation, through the snippet.replace command.
// The host calls these functions on the GUI thread, between paints:
// active_runtime on both generations, between_frames on the outgoing one and
// select on the incoming one. They hand over a retained runtime, and they must
// not block, emit signals synchronously into user code, or run a nested event
// loop. Before it calls select, the host checks that both generations were
// compiled with the same runtime_identity and that each outgoing module is
// still the installed generation.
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

    // Optional: undoes the changes made by run(). It receives a host as run()
    // does and reports through complete_json or fail, so a failed release
    // reaches the caller as an error that a program can act on.
    //
    // A null release declares that the module does not need a release, and it
    // is the only way to declare that. A descriptor whose abi_version does not
    // match, or whose struct_size does not cover executor_utf8, is refused at
    // load, so a missing release field is not read as a null release. A
    // one-shot probe leaves the host as it found it once run() returns, and a
    // null release is the correct declaration for it.
    //
    // A null release does not make the module safe. The host does not check
    // whether a module with a null release installed something, so a module
    // whose author forgot its release looks the same as a module that does
    // not need one, and the checks at install time still apply.
    //
    // Release must not report completion before its effects are applied. A
    // caller that performs a handover releases the old generation and then
    // installs the new one, and relies on completion meaning that the release
    // is done; a release that defers its work and completes early leaves the
    // next install with state that should have been cleaned up.
    //
    // Release should be safe to call when the module's changes are not in
    // place, such as before the first run() or after an earlier release. The
    // module stays loaded after a release, and run() may be called again.
    RuntimeAgentSnippetRun release;

    // Optional: the executor required by run and release, "gui", "render" or
    // "object". The host runs and releases the module there when a request
    // does not specify an executor, refuses a request that specifies another
    // one, and reports the declared executor in module.list as
    // declaredExecutor. A module that builds widgets declares "gui". Null
    // declares no executor, and the request chooses one. The descriptor's
    // struct_size must cover this field, and the host refuses a shorter
    // descriptor at load.
    const char* executor_utf8;

    // Optional: the coordinated replacement described at
    // RuntimeAgentReplacement. The host reads it only when struct_size covers
    // it. An ordinary snippet leaves it null, and its run and release work
    // without coordinated replacement.
    const RuntimeAgentReplacement* replacement = nullptr;
};

using RuntimeAgentSnippetInit = const RuntimeAgentSnippet* (*)();

// Every snippet module exports this symbol, and the host looks it up by this
// exact name when it loads the module.
RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init();

} // extern "C"
