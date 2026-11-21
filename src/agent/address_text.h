#pragma once

// An address or an offset as the protocol's answers write it: 0x and
// lowercase hexadecimal digits, without padding, which is the form
// parseFunctionRequest (elf_object.h) reads back, so an address or offset an
// answer gives can be sent in a request as it was received. It is also what a
// module's handle is in module.list and what the key of its admission entry in
// the stash ends with (module_admission.h, stashKey), and a host built before
// this header writes the handle with its own compiled copy of the same form,
// so changing the form here would make the patch-service module write
// admission keys that the handles such a host lists in module.list no longer
// match, and the report would find no entry for them. An object's address
// in object.list, a function's entry and its offset in the patch service's
// answers take this form too.
//
// Qt Core only and inline, so a module for an older host includes it. The
// plain C++ messages of elf_object.cpp and patch_site.cpp write addresses
// in their own text and are not answers a request reads back.

#include <QString>
#include <QtGlobal>

namespace runtime_agent {

inline QString hexText(const quint64 value)
{
    return QStringLiteral("0x%1").arg(value, 0, 16);
}

inline QString addressText(const void* pointer)
{
    return hexText(reinterpret_cast<quintptr>(pointer));
}

} // namespace runtime_agent
