#pragma once

// The text form of an address or an offset in the protocol's answers: 0x
// followed by lowercase hexadecimal digits, without padding.
// parseFunctionRequest (elf_object.h) reads the same form, so a client can
// send an address or an offset from an answer back in a request unchanged.
// module.list writes a module's handle in this form, object.list an object's
// address, and the patch service's answers a function's entry and its offset.
//
// The functions are inline and use only Qt Core. elf_object.cpp and
// patch_site.cpp are plain C++ and format the addresses in their messages
// themselves; a client is not expected to send those messages back in a
// request.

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
