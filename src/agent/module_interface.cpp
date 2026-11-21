#include "agent/module_interface.h"

#include <QFile>
#include <QJsonDocument>

#include <cstring>
#include <elf.h>

namespace runtime_agent {
namespace {

constexpr const char* sectionName = ".qtra_interface";

// Its structures are versioned by their struct_size fields, which the host and
// the module check, so its text deciding a load would refuse what those allow.
const QString notCompared = QStringLiteral("include:agent/agent_abi.h");

} // namespace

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
        const QJsonObject object = QJsonDocument::fromJson(bytes).object();
        record.headers = object.value(QStringLiteral("headers")).toObject();
        record.layout = object.value(QStringLiteral("layout")).toString();
        record.digestMethod = object.value(QStringLiteral("digest")).toString();
        record.present = !record.headers.isEmpty() && !record.layout.isEmpty();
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

InterfaceVerdict compareInterfaces(const InterfaceRecord& module, const InterfaceRecord& host)
{
    InterfaceVerdict verdict;
    if (module.digestMethod != host.digestMethod) {
        verdict.reason = QStringLiteral("the two records were made by different versions of "
                                        "tools/module_interface.py (\"%1\" and \"%2\"), so their "
                                        "digests do not compare; record the module with the "
                                        "version this process was recorded with")
                             .arg(module.digestMethod, host.digestMethod);
        return verdict;
    }
    if (module.layout != host.layout) {
        verdict.reason = QStringLiteral("the compiler or the options that decide type layout "
                                        "differ (module %1, this process %2)")
                             .arg(module.layout, host.layout);
        return verdict;
    }
    for (auto it = module.headers.begin(); it != module.headers.end(); ++it) {
        if (it.key() == notCompared) {
            continue;
        }
        const auto own = host.headers.constFind(it.key());
        if (own == host.headers.constEnd()) {
            continue;
        }
        ++verdict.compared;
        if (own.value() != it.value()) {
            verdict.differing.append(it.key());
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
    return verdict;
}

} // namespace runtime_agent
