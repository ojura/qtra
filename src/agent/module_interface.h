#pragma once

// Whether a module was compiled against the interface that this host was built
// from.
//
// tools/module_interface.py writes a record into both, and its docstring
// describes the record: every header read by the compiler, keyed by its place
// in the source tree (or by its absolute path outside it), with a digest of its
// declarations, its git blob id, and the source's spelling of it when a search
// directory found it; and the compiler version, the C++ ABI and the options
// that decide type layout. A module agrees with the host when every header
// read by both has the same digest and the layouts are equal. Both read a
// header when their records refer to the same file by its place or by a
// spelling in common. A header read by only one side does not affect the
// verdict about the other side's types. admits() in that file applies the same
// rule for tools, and tests/test_module_interface.py checks that the two agree.
//
// The record is in a section that the loader does not map, so a module's
// record is read from its file before any of its code runs, and the host's
// record is read from /proc/self/exe. /proc/self/exe refers to the process's
// original executable file, also after a rebuild has replaced the file at its
// path.

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace runtime_agent {

struct InterfaceRecord {
    bool present = false;
    // Place of each header -> {digest, blob?, as?, compared?}.
    QJsonObject headers;
    // The compiler family and version, the effective C++ ABI version and the
    // options that decide type layout.
    QJsonObject toolchain;
    // The method used to make the header digests. Records made with different
    // methods do not agree.
    QString digestMethod;
    // The translation units, keyed in the same form as headers, and the build
    // directory where they were compiled. A refusal uses them to say how to
    // rebuild the module.
    QStringList sources;
    QString buildDir;
    // For a module built by the build oracle, the translation unit whose
    // compile options were used, when it is not the module's own unit.
    QString context;
    // The reason, when the file does not contain a record.
    QString absence;
};

// Reads the record in an ELF file without loading it.
[[nodiscard]] InterfaceRecord readInterfaceRecord(const QString& path);

// Parses a record from its JSON text. A module that contains a copy of a host's
// record keeps the record as such text.
[[nodiscard]] InterfaceRecord parseInterfaceRecord(const QByteArray& json);

// This process's own record, read once.
[[nodiscard]] const InterfaceRecord& hostInterface();

// The revision and the actual source and build directories, recorded after
// linking. They describe where the binary was built, and admission does not
// use them.
[[nodiscard]] const QJsonObject& hostBuildMetadata();

// The record's revision, read once; the host's hello reports it as builtFrom.
[[nodiscard]] const QJsonObject& hostBuiltFrom();

struct InterfaceVerdict {
    bool agrees = false;
    int compared = 0;
    // The headers whose digests differ, under the host's keys for them, and
    // the subset of them accepted by the load.
    QStringList differing;
    QStringList accepted;
    // Whether the refusal is about the layout options or the digest method. A
    // list of accepted headers does not accept either difference.
    bool layoutDiffers = false;
    QString reason;
};

// Compares a module's record with a host's. A differing header that is listed
// in `accept`, under the host's key or the module's, is accepted. The verdict
// agrees when every differing header is accepted and the layouts and the
// digest methods agree.
[[nodiscard]] InterfaceVerdict compareInterfaces(const InterfaceRecord& module,
                                                 const InterfaceRecord& host,
                                                 const QStringList& accept = {});

// Returns the refusal for a module whose record does not agree with this
// process's record, with the two ways to admit the module while the process
// runs: build it against this process's interface (the command comes from the
// module's record), or accept the difference in the listed headers at load.
[[nodiscard]] QString interfaceRefusal(const InterfaceRecord& module,
                                       const InterfaceVerdict& verdict,
                                       const QString& modulePath);

} // namespace runtime_agent
