#pragma once

// A function as a request's JSON names it, read by the one rule of
// parseFunctionRequest (elf_object.h): symbol and object are text, and offset
// is text or a whole number. Every reader of a request's {symbol, object,
// offset} reads it here: PatchService (patch.check, patch.release,
// symbol.resolve and find_symbol in the host, check and release in the
// patch-service module) and modules such as the test tracer.
//
// Qt Core only and inline, so a module for an older host includes it.
// elf_object.h and elf_object.cpp stay plain C++ and libc, for the selftests
// that build them without Qt.

#include "agent/elf_object.h"

#include <QFile>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <cstdint>
#include <string>

namespace runtime_agent {

// The request a request's three JSON values make. False with error set when
// a value has another JSON type, an offset number is not whole, or
// parseFunctionRequest refuses the text.
[[nodiscard]] inline bool functionRequestFrom(const QJsonValue& symbol, const QJsonValue& object,
                                              const QJsonValue& offset, FunctionRequest& request,
                                              std::string& error)
{
    const auto absent = [](const QJsonValue& value) { return value.isUndefined() || value.isNull(); };
    if (!symbol.isString() && !absent(symbol)) {
        error = "symbol must be text: a name or \"0x<hex>\"";
        return false;
    }
    if (!object.isString() && !absent(object)) {
        error = "object must be text: the path a module was loaded from or \"0x<hex>\"";
        return false;
    }
    std::string offsetText;
    if (offset.isDouble()) {
        const double number = offset.toDouble();
        if (!(number >= 0 && number < 18446744073709551616.0)
            || number != static_cast<double>(static_cast<std::uint64_t>(number))) {
            error = "offset " + QString::number(number).toStdString() + " is not a whole number";
            return false;
        }
        offsetText = std::to_string(static_cast<std::uint64_t>(number));
    } else if (offset.isString()) {
        offsetText = offset.toString().toStdString();
    } else if (!absent(offset)) {
        error = "offset must be \"0x<hex>\", decimal text or a whole number";
        return false;
    }
    return parseFunctionRequest(symbol.toString().toStdString(),
                                QFile::encodeName(object.toString()).toStdString(), offsetText,
                                request, error);
}

// A value that names a function on its own: the symbol as text, or an object
// {symbol, object, offset}.
[[nodiscard]] inline bool functionRequestFrom(const QJsonValue& named, FunctionRequest& request,
                                              std::string& error)
{
    if (!named.isObject()) {
        return functionRequestFrom(named, QJsonValue(), QJsonValue(), request, error);
    }
    const QJsonObject fields = named.toObject();
    return functionRequestFrom(fields.value(QStringLiteral("symbol")),
                               fields.value(QStringLiteral("object")),
                               fields.value(QStringLiteral("offset")), request, error);
}

} // namespace runtime_agent
