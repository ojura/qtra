#pragma once

// The registry of loaded native modules: each module's identity, the loader
// that adopted it, and where it ran.
//
// Everything here holds for any application that loads code at run time. The
// caller interprets a module's descriptor. The registry opens the object,
// refuses a module built against a different host, gives the module an id that
// is not reused while the process runs, and records where the module ran so
// that its release can run in the same place. The registry does not deal with
// patched entries or gateways.
//
// The state behind a patched entry has a separate owner (PatchRegistry,
// src/agent/patch_registry.h). That state is keyed by the patched function and
// lives for the whole process, because code in the process's text refers to
// it. A module's lifetime depends on a different question, namely which code
// may still call into the module, and one object for both would tie each
// lifetime to the other's rules.

#include "agent/agent_abi.h"
#include "agent/module_admission.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <memory>
#include <mutex>
#include <unordered_map>

namespace runtime_agent {

// The exceptions accepted by a load besides an agreeing record: a module
// without a record (unchecked), and a difference in the listed headers, judged
// harmless by an operator. A load does not accept a difference in the layout
// options.
struct ModuleAcceptance {
    bool unchecked = false;
    QStringList headers;
};

// The record of how a module was admitted is ModuleAdmission, in
// module_admission.h.

class ModuleRegistry final {
public:
    struct LoadedModule {
        quint64 id = 0;
        QString path;
        QString name;

        // The kind given to the module by the loader that adopted it, as free
        // text: the registry does not interpret descriptors, and a fixed set of
        // kinds here would have to grow for every application that adds one.
        QString kind;

        void* handle = nullptr;

        // The descriptor of the generic host ABI, when the module has one.
        const RuntimeAgentSnippet* snippet = nullptr;

        // Any other descriptor resolved by the adopting loader. Only that
        // loader interprets it.
        const void* descriptor = nullptr;

        // The executor and target of the module's last successful run. A
        // release runs under this executor when the descriptor does not declare
        // one and the request does not specify one. The host records it from the
        // run itself, so it follows the executor that the install actually used.
        //
        // The last success and not the first attempt: a snippet that needs a
        // GL context fails under gui with "use executor=render" and is retried,
        // and a release under the executor that already failed would fail the
        // same way. The target is held through a QPointer because it may be
        // gone by the time of the release, as a worker that finished or an
        // object that was destroyed. The release then reports that the target
        // is gone, and does not run on a different target.
        QString lastExecutor;
        QPointer<QObject> lastTarget;
        bool hadSuccessfulRun = false;

        // Where the module's code actually ran, recorded for every attempt
        // whether or not it completed. A run that installs something and then
        // fails leaves that state behind without a successful record, and this
        // record is then the only evidence of where the install happened.
        //
        // Releasing such a module under a guessed executor is worse than not
        // releasing it. A release that undoes a worker-thread install from the
        // GUI thread breaks Qt's thread rules: removeEventFilter must run on
        // the watched object's thread, a timer must be killed from its own
        // thread, and a QObject must not be deleted from another thread. The
        // host does not check thread affinity the way a module that needs a GL
        // context checks for the context, so such a release fails as a race
        // inside the process and not as a reported error. The executor of an
        // attempt is, by definition, one where the install code already ran.
        //
        // When the history mixes executors, either record can lead to the
        // wrong executor, and the consequence is the same for both. An old
        // success under one executor followed by a newer failed install under
        // another resolves to the old executor; an install under one executor
        // followed by a refused attempt under another resolves to the refused
        // one. Either way, a release that checks its context refuses with an
        // error and the handover stops, and an error that stops the handover
        // can be seen and handled, unlike a race.
        QString lastAttemptedExecutor;
        QPointer<QObject> lastAttemptedTarget;
        bool hadAttemptedRun = false;

        // How the module was admitted: "interface" when its record agreed with
        // this process's, "accepted" when it agreed except for headers accepted
        // by the load (acceptedHeaders), and "unchecked" when the load took it
        // without a record.
        QString admittedBy;
        int interfaceCompared = 0;
        QStringList acceptedHeaders;
        // The executor declared by the descriptor (executor_utf8), or empty
        // when the descriptor does not declare one. snippet.run and
        // snippet.release keep to it.
        QString declaredExecutor;

        [[nodiscard]] const RuntimeAgentReplacement* replacement() const
        {
            return snippet && snippet->struct_size >= offsetof(RuntimeAgentSnippet, replacement) + sizeof(snippet->replacement)
                ? snippet->replacement : nullptr;
        }

        // Whether the module has a release entry point. The loader refuses a
        // descriptor whose abi_version differs from this host's or whose
        // struct_size does not cover executor_utf8, so the release field is
        // always present and only its value matters.
        [[nodiscard]] bool declaresRelease() const
        {
            return snippet != nullptr && snippet->release != nullptr;
        }
    };

    // Returns the registry shared by every adapter. It is allocated once and
    // never destroyed.
    //
    // The registry of patched entries is never destroyed either, for the same
    // reason (PatchRegistry::instance). A generation records the id of the
    // module that bound it, and generations outlive the modules that installed
    // them, so a registry destroyed with its adapter would leave a selected
    // binding whose owner id does not correspond to any record, and that
    // binding could not be released. The host does not unload the code of
    // those modules either, so destroying the registry would not free their
    // code.
    [[nodiscard]] static ModuleRegistry& instance();

    using IdSource = quint64 (*)();
    explicit ModuleRegistry(IdSource ids = &nextId) : m_ids(ids) {}
    ModuleRegistry(const ModuleRegistry&) = delete;
    ModuleRegistry& operator=(const ModuleRegistry&) = delete;

    // Deliberately does not dlclose. A module may have installed callbacks
    // whose machine code and static storage are in the module, and a patched
    // entry may still reach the module's code.
    ~ModuleRegistry() = default;

    // Loads a module that has the descriptor of the generic host ABI.
    using Acceptance = ModuleAcceptance;
    using Admission = ModuleAdmission;

    [[nodiscard]] LoadedModule* loadSnippet(const QString& path,
                                            QString& error,
                                            const Acceptance& accept = {});

    // Opens a module after checking, from its file, that it was compiled
    // against the interface that this process was built from
    // (module_interface.h), and leaves the interpretation of its descriptor to
    // the caller.
    //
    // On success the handle belongs to the caller until the caller either
    // adopts a module that holds it or gives it back through closeUnadopted.
    // A caller that does not find a usable descriptor must give the handle
    // back, because closing is right only for a handle that no record refers
    // to.
    [[nodiscard]] void* open(const QString& path,
                             QString& error,
                             const Acceptance& accept = {},
                             Admission* admission = nullptr);
    static void closeUnadopted(void* handle);

    // Takes ownership of a module that the caller has finished describing. If
    // the dynamic loader returned a handle already registered here, adopt()
    // closes the extra loader reference and returns the existing record, so
    // one loaded module does not get a second identity.
    [[nodiscard]] LoadedModule* adopt(std::unique_ptr<LoadedModule> module);

    // Returns an id that is not reused while the process runs. A binding
    // outlives the registry that made its module: the owner of a patched entry
    // keeps its generations whatever happens to the modules that installed
    // them, and a generation records the id of its owner. Numbering from one
    // again would give a new module the identity of a module whose binding is
    // still selected.
    [[nodiscard]] static quint64 nextId();
    [[nodiscard]] quint64 allocateId() const { return m_ids(); }

    // Records are only added. adopt() is the only function that writes either
    // map, nothing erases from them, and the host does not unload modules. Each
    // record is allocated once and held by its unique_ptr, so a pointer to a
    // record stays valid for the life of the registry, and a caller may keep
    // it. m_access guards the two maps while a record is added or looked up.
    [[nodiscard]] LoadedModule* module(quint64 id) const;
    [[nodiscard]] LoadedModule* moduleForHandle(void* handle) const;
    [[nodiscard]] QJsonArray list() const;

    [[nodiscard]] static QJsonObject describe(const LoadedModule& module);

private:
    const IdSource m_ids;
    std::unordered_map<quint64, std::unique_ptr<LoadedModule>> m_modules;
    std::unordered_map<void*, LoadedModule*> m_modulesByHandle;
    mutable std::mutex m_access;
};

} // namespace runtime_agent
