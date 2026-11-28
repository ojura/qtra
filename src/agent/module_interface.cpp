#include "agent/module_interface.h"

#include "agent/elf_object.h"

#include <QCoreApplication>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>


namespace runtime_agent {
namespace {

constexpr const char* sectionName = ".qtra_interface";

QStringList spellings(const QJsonObject& entry)
{
    QStringList out;
    for (const QJsonValue& value : entry.value(QStringLiteral("as")).toArray()) {
        out.append(value.toString());
    }
    return out;
}

bool compared(const QJsonObject& entry)
{
    return entry.value(QStringLiteral("compared")).toBool(true);
}

} // namespace

InterfaceRecord parseInterfaceRecord(const QByteArray& json)
{
    InterfaceRecord record;
    const QJsonObject object = QJsonDocument::fromJson(json).object();
    record.headers = object.value(QStringLiteral("headers")).toObject();
    record.layout = object.value(QStringLiteral("layout")).toString();
    record.toolchain = object.value(QStringLiteral("toolchain")).toObject();
    record.toolchainSpecified = object.contains(QStringLiteral("toolchain"));
    record.digestMethod = object.value(QStringLiteral("digest")).toString();
    for (const QJsonValue& value : object.value(QStringLiteral("sources")).toArray()) {
        record.sources.append(value.toString());
    }
    record.buildDir = object.value(QStringLiteral("buildDir")).toString();
    record.context = object.value(QStringLiteral("context")).toString();
    record.present = !record.headers.isEmpty() && !record.layout.isEmpty();
    return record;
}

// Reads the record's JSON text from an ELF file. Returns false, with the
// reason in `absence`, when the file does not contain a readable record.
bool recordText(const QString& path, QByteArray& bytes, QString& absence)
{
    const ElfFile file = ElfFile::fromPath(QFile::encodeName(path).toStdString());
    if (!file.valid()) {
        absence = QString::fromStdString(file.error());
        return false;
    }
    std::string text;
    if (!file.section(sectionName, text)) {
        absence = QStringLiteral("%1 does not contain an interface record").arg(path);
        return false;
    }
    bytes = QByteArray::fromStdString(text);
    while (bytes.endsWith('\0')) {
        bytes.chop(1);
    }
    return true;
}

InterfaceRecord readInterfaceRecord(const QString& path)
{
    InterfaceRecord record;
    QByteArray bytes;
    if (!recordText(path, bytes, record.absence)) {
        return record;
    }
    record = parseInterfaceRecord(bytes);
    if (!record.present) {
        record.absence = QStringLiteral("the interface record in %1 is unreadable").arg(path);
    }
    return record;
}

const InterfaceRecord& hostInterface()
{
    static const InterfaceRecord own = readInterfaceRecord(QStringLiteral("/proc/self/exe"));
    return own;
}

const QJsonObject& hostBuildMetadata()
{
    static const QJsonObject own = [] {
        QByteArray bytes;
        QString absence;
        if (!recordText(QStringLiteral("/proc/self/exe"), bytes, absence)) {
            return QJsonObject{};
        }
        const auto record = QJsonDocument::fromJson(bytes).object();
        QJsonObject fields;
        for (const auto& key : {QStringLiteral("revision"), QStringLiteral("sourceDir"), QStringLiteral("buildDir")}) {
            fields.insert(key, record.value(key));
        }
        return fields;
    }();
    return own;
}

const QJsonObject& hostBuiltFrom()
{
    static const QJsonObject own = hostBuildMetadata().value(QStringLiteral("revision")).toObject();
    return own;
}

InterfaceVerdict compareInterfaces(const InterfaceRecord& module,
                                   const InterfaceRecord& host,
                                   const QStringList& accept)
{
    InterfaceVerdict verdict;
    if (module.digestMethod != host.digestMethod) {
        verdict.layoutDiffers = true;
        verdict.reason = QStringLiteral("the two records were made by different versions of "
                                        "tools/module_interface.py (\"%1\" and \"%2\"), so their "
                                        "digests do not compare; record the module with the "
                                        "version this process was recorded with")
                             .arg(module.digestMethod, host.digestMethod);
        return verdict;
    }
    if (host.toolchainSpecified) {
        const auto identifiesToolchain = [](const QJsonObject& t) {
            for (const char* key : {"compiler", "version", "cxxAbi"}) {
                if (t.value(QLatin1String(key)).toString().isEmpty()) {
                    return false;
                }
            }
            const auto flags = t.value(QStringLiteral("layoutFlags"));
            if (!flags.isArray()) return false;
            for (const auto& flag : flags.toArray()) {
                if (!flag.isString()) return false;
            }
            return true;
        };
        const bool moduleIdentified = identifiesToolchain(module.toolchain);
        if (!moduleIdentified || !identifiesToolchain(host.toolchain)) {
            verdict.layoutDiffers = true;
            verdict.reason = QStringLiteral("the %1 interface record lacks the compiler version, C++ ABI version or layout options")
                                 .arg(moduleIdentified ? QStringLiteral("host") : QStringLiteral("module"));
            return verdict;
        }
        if (module.toolchain != host.toolchain) {
            verdict.layoutDiffers = true;
            verdict.reason = QStringLiteral("the compiler, C++ ABI or options that decide type layout "
                                            "differ (module %1, host %2)")
                                 .arg(QString::fromUtf8(QJsonDocument(module.toolchain).toJson(QJsonDocument::Compact)),
                                      QString::fromUtf8(QJsonDocument(host.toolchain).toJson(QJsonDocument::Compact)));
            return verdict;
        }
    } else if (module.layout != host.layout) {
        verdict.layoutDiffers = true;
        verdict.reason = QStringLiteral("the compiler or the options that decide type layout "
                                        "differ (module %1, this process %2)")
                             .arg(module.layout, host.layout);
        return verdict;
    }
    // Maps each spelling to the host's keys for the headers spelled that way,
    // so a header is found by its place or by its spelling.
    QHash<QString, QStringList> bySpelling;
    for (auto it = host.headers.begin(); it != host.headers.end(); ++it) {
        for (const QString& spelled : spellings(it.value().toObject())) {
            bySpelling[spelled].append(it.key());
        }
    }
    for (auto it = module.headers.begin(); it != module.headers.end(); ++it) {
        const QJsonObject entry = it.value().toObject();
        if (!compared(entry)) {
            continue;
        }
        QStringList matches;
        if (host.headers.contains(it.key())) {
            matches.append(it.key());
        }
        for (const QString& spelled : spellings(entry)) {
            for (const QString& name : bySpelling.value(spelled)) {
                if (!matches.contains(name)) {
                    matches.append(name);
                }
            }
        }
        bool counted = false;
        for (const QString& name : matches) {
            const QJsonObject own = host.headers.value(name).toObject();
            if (!compared(own)) {
                continue;
            }
            if (!counted) {
                ++verdict.compared;
                counted = true;
            }
            if (own.value(QStringLiteral("digest")) == entry.value(QStringLiteral("digest"))) {
                continue;
            }
            const QString shown = name == it.key()
                ? name
                : QStringLiteral("%1 (read by the module as %2)").arg(name, it.key());
            if (accept.contains(name) || accept.contains(it.key())) {
                verdict.accepted.append(shown);
            } else {
                verdict.differing.append(shown);
            }
        }
    }
    if (!verdict.differing.isEmpty()) {
        verdict.reason = QStringLiteral("%1 of the %2 headers both were compiled with differ: %3")
                             .arg(verdict.differing.size())
                             .arg(verdict.compared)
                             .arg(verdict.differing.join(QStringLiteral(", ")));
        return verdict;
    }
    verdict.agrees = true;
    verdict.reason = QStringLiteral("the %1 headers both were compiled with agree")
                         .arg(verdict.compared);
    if (!verdict.accepted.isEmpty()) {
        verdict.reason += QStringLiteral(", except %1, a difference accepted by the load")
                              .arg(verdict.accepted.join(QStringLiteral(", ")));
    }
    return verdict;
}

QString interfaceRefusal(const InterfaceRecord& module,
                         const InterfaceVerdict& verdict,
                         const QString& modulePath)
{
    const QString preamble = QStringLiteral(
        "this module was compiled against a host interface that differs from the one this "
        "process was built from: %1. A module reads the host's types at offsets fixed when it "
        "was compiled, so it would read this process's objects at the wrong places.")
                                 .arg(verdict.reason);
    if (verdict.layoutDiffers) {
        return preamble + QStringLiteral(
            " A load does not accept a difference in the layout options. Rebuild the module with "
            "the compiler and options this process was built with: agentctl.py compile takes "
            "them from a translation unit of the build this process came from.");
    }
    // The module's own translation unit, as a path in the tree where the
    // module was built.
    QString source = QStringLiteral("<source>");
    for (const QString& name : module.sources) {
        if (name.startsWith(QStringLiteral("source:"))) {
            source = name.mid(7);
            break;
        }
        if (name.startsWith(QLatin1Char('/'))) {
            source = name;
        }
    }
    QString command = QStringLiteral("python3 tools/agentctl.py compile %1 --host %2")
                          .arg(source, QString::number(QCoreApplication::applicationPid()));
    if (!module.buildDir.isEmpty()) {
        command += QStringLiteral(" --build-dir %1").arg(module.buildDir);
    }
    // A module built in the context of another translation unit is written to
    // a file of its own, and a target built from its own source is written to
    // the target's output.
    if (!module.context.isEmpty()) {
        const QString context = module.context.startsWith(QStringLiteral("source:"))
            ? module.context.mid(7)
            : module.context;
        command += QStringLiteral(" --context %1 --output %2").arg(context, modulePath);
    }
    QStringList names;
    for (const QString& shown : verdict.differing) {
        names.append(shown.section(QLatin1Char(' '), 0, 0));
    }
    return preamble + QStringLiteral(
        " It can be loaded into this running process in two ways. Build it against this process's "
        "interface: the build then puts this process's own headers first on the search "
        "path (a module whose own source needs a newer header then fails to compile): in the "
        "checkout it was built in, %1. Or, where the difference is judged harmless, load it with "
        "acceptHeaders listing %2 (agentctl.py reload --accept-header for each).")
        .arg(command, names.join(QStringLiteral(", ")));
}

} // namespace runtime_agent
