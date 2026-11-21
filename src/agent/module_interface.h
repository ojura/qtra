#pragma once

// Whether a module was compiled against the interface this host was built from.
//
// tools/module_interface.py writes a record into both, and its docstring
// describes the record: every header the compiler read, keyed by its place in
// the source tree (or its absolute path outside it), with a digest of its
// declarations, its git blob id, and how the source spelled it when a search
// directory found it; and a digest of the options that decide type layout. A
// module agrees with the host when every header both read has the same digest
// and the layouts are equal. Both read a header when they name the same file by
// its place or by a spelling in common. Headers only one side read decide
// nothing about the other's types. admits() in that file is the same rule for
// tools; tests/test_module_interface.py checks the two agree.
//
// The record is a section the loader never maps, so a module's is read from
// its file before anything in it runs, and the host's from /proc/self/exe,
// which names the file the process was started from even after a rebuild has
// replaced it.

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace runtime_agent {

struct InterfaceRecord {
    bool present = false;
    // Place of each header -> {digest, blob?, as?, compared?}.
    QJsonObject headers;
    QString layout;
    // How the header digests were made; records made differently do not compare.
    QString digestMethod;
    // The translation units, named like headers, and the build directory they
    // were compiled in: what a refusal needs to say how to rebuild the module.
    QStringList sources;
    QString buildDir;
    // The translation unit whose options a build oracle module was compiled
    // with, when it is not the module's own.
    QString context;
    // Why there is no record, when there is none.
    QString absence;
};

// Reads the record in an ELF file without loading it.
[[nodiscard]] InterfaceRecord readInterfaceRecord(const QString& path);

// A record from its JSON text, as a module that brings a host's record into it
// holds it.
[[nodiscard]] InterfaceRecord parseInterfaceRecord(const QByteArray& json);

// This process's own record, read once.
[[nodiscard]] const InterfaceRecord& hostInterface();

// What a binary's record says it was built from (the record's "revision"):
// {"commit": the source tree's HEAD, "differsFromCommit": the recorded files
// whose content was not HEAD's}, or an empty object when the file or its record
// has none. The comparison does not read it, so it is kept out of
// InterfaceRecord. The record also holds each translation unit's blob id
// ("sourceBlobs"), which tools read from the file.
[[nodiscard]] QJsonObject builtFromRecord(const QString& path);

// This process's, read once; the host's hello reports it as builtFrom.
[[nodiscard]] const QJsonObject& hostBuiltFrom();

struct InterfaceVerdict {
    bool agrees = false;
    int compared = 0;
    // Headers whose digests differ, by the host's name for them, and those of
    // them the load accepted.
    QStringList differing;
    QStringList accepted;
    // Whether the refusal is about the layout options or the digest method,
    // which no list of headers accepts.
    bool layoutDiffers = false;
    QString reason;
};

// Compares a module's record with a host's. A differing header named in
// `accept`, by its place or the module's, is accepted; the verdict agrees when
// every differing header is accepted and the layouts and methods agree.
[[nodiscard]] InterfaceVerdict compareInterfaces(const InterfaceRecord& module,
                                                 const InterfaceRecord& host,
                                                 const QStringList& accept = {});

// The refusal of a module whose record does not agree with this process's, with
// the two ways to let it in while the process runs: build it against this
// process's interface (the command, from the module's record), or accept the
// named headers' difference at load.
[[nodiscard]] QString interfaceRefusal(const InterfaceRecord& module,
                                       const InterfaceVerdict& verdict,
                                       const QString& modulePath);

} // namespace runtime_agent
