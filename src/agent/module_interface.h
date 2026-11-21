#pragma once

// Whether a module was compiled against the interface this host was built from.
//
// tools/module_interface.py writes a record into both: every header the
// compiler read, with a digest of its declarations, and a digest of the
// options that decide type layout. A module agrees with the host when every
// header both read has the same digest and the layouts are equal. Headers only
// one side read decide nothing about the other's types.
//
// The record is a section the loader never maps, so a module's is read from
// its file before anything in it runs, and the host's from /proc/self/exe,
// which names the file the process was started from even after a rebuild has
// replaced it.

#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace runtime_agent {

struct InterfaceRecord {
    bool present = false;
    QJsonObject headers;
    QString layout;
    // How the header digests were made; records made differently do not compare.
    QString digestMethod;
    // Why there is no record, when there is none.
    QString absence;
};

// Reads the record in an ELF file without loading it.
[[nodiscard]] InterfaceRecord readInterfaceRecord(const QString& path);

// This process's own record, read once.
[[nodiscard]] const InterfaceRecord& hostInterface();

struct InterfaceVerdict {
    bool agrees = false;
    int compared = 0;
    QStringList differing;
    QString reason;
};

[[nodiscard]] InterfaceVerdict compareInterfaces(const InterfaceRecord& module,
                                                 const InterfaceRecord& host);

} // namespace runtime_agent
