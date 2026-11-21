#include "agent/module_interface.h"

#include <QCoreApplication>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>

#include <cstring>
#include <elf.h>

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
    record.digestMethod = object.value(QStringLiteral("digest")).toString();
    for (const QJsonValue& value : object.value(QStringLiteral("sources")).toArray()) {
        record.sources.append(value.toString());
    }
    record.buildDir = object.value(QStringLiteral("buildDir")).toString();
    record.context = object.value(QStringLiteral("context")).toString();
    record.present = !record.headers.isEmpty() && !record.layout.isEmpty();
    return record;
}

InterfaceRecord readInterfaceRecord(const QString& path)
{
    InterfaceRecord record;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        record.absence = QStringLiteral("%1 cannot be read").arg(path);
        return record;
    }
    const QByteArray data = file.readAll();
    Elf64_Ehdr header{};
    if (data.size() < static_cast<qsizetype>(sizeof header)) {
        record.absence = QStringLiteral("%1 is too short to be an ELF file").arg(path);
        return record;
    }
    std::memcpy(&header, data.constData(), sizeof header);
    if (std::memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 || header.e_ident[EI_CLASS] != ELFCLASS64
        || header.e_shoff == 0 || header.e_shstrndx == SHN_UNDEF) {
        record.absence = QStringLiteral("%1 is not a 64-bit ELF file with section headers")
                             .arg(path);
        return record;
    }
    const auto section = [&](const int index, Elf64_Shdr& out) {
        const qsizetype offset =
            static_cast<qsizetype>(header.e_shoff) + qsizetype(index) * header.e_shentsize;
        if (offset < 0 || offset + static_cast<qsizetype>(sizeof out) > data.size()) {
            return false;
        }
        std::memcpy(&out, data.constData() + offset, sizeof out);
        return true;
    };
    Elf64_Shdr names{};
    if (!section(header.e_shstrndx, names)) {
        record.absence = QStringLiteral("%1 has no readable section names").arg(path);
        return record;
    }
    for (int index = 0; index < header.e_shnum; ++index) {
        Elf64_Shdr candidate{};
        if (!section(index, candidate)) {
            break;
        }
        const qsizetype at = static_cast<qsizetype>(names.sh_offset) + candidate.sh_name;
        if (at >= data.size()
            || std::strncmp(data.constData() + at, sectionName,
                            static_cast<std::size_t>(data.size() - at)) != 0) {
            continue;
        }
        QByteArray bytes = data.mid(static_cast<qsizetype>(candidate.sh_offset),
                                    static_cast<qsizetype>(candidate.sh_size));
        while (bytes.endsWith('\0')) {
            bytes.chop(1);
        }
        record = parseInterfaceRecord(bytes);
        if (!record.present) {
            record.absence = QStringLiteral("the interface record in %1 is unreadable").arg(path);
        }
        return record;
    }
    record.absence = QStringLiteral("%1 contains no interface record").arg(path);
    return record;
}

const InterfaceRecord& hostInterface()
{
    static const InterfaceRecord own = readInterfaceRecord(QStringLiteral("/proc/self/exe"));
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
    if (module.layout != host.layout) {
        verdict.layoutDiffers = true;
        verdict.reason = QStringLiteral("the compiler or the options that decide type layout "
                                        "differ (module %1, this process %2)")
                             .arg(module.layout, host.layout);
        return verdict;
    }
    // The host's names for each spelling, so a file is found by either name.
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
        verdict.reason += QStringLiteral(", except %1, whose difference the load accepts")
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
    // The module's own translation unit, in the tree it was built in.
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
    // A module built in another translation unit's context goes to a file of
    // its own; a target's own source goes to the target's output.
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
        " Two ways let it into this process as it runs. Build it against this process's "
        "interface, which puts the headers this process was built from first on the search "
        "path (a module whose own source needs a newer header then fails to compile): in the "
        "checkout it was built in, %1. Or, where the difference is judged harmless, load it with "
        "acceptHeaders naming %2 (agentctl.py reload --accept-header for each).")
        .arg(command, names.join(QStringLiteral(", ")));
}

} // namespace runtime_agent
