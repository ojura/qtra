#pragma once

// Turns the JSON fields {symbol, object, offset} that identify a function in
// a request into a FunctionRequest with parseFunctionRequest (elf_object.h),
// so that every reader of those fields follows one rule: symbol and object
// are text, and offset is text or a whole number. PatchService reads the
// fields here (for patch.check, patch.release, symbol.resolve and the host's
// find_symbol), and so do modules such as the test tracer.
//
// The functions are inline and use only Qt Core, so a module can include this
// header. elf_object.h and elf_object.cpp stay plain C++ with libc, because
// the selftests build them without Qt.

#include "agent/elf_object.h"

#include <QFile>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <cstdint>
#include <string>

namespace runtime_agent {

// Builds the FunctionRequest from a request's symbol, object and offset
// values. Returns false with error set when a value has a JSON type other
// than the ones above, an offset given as a number is not a whole number, or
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

// Builds the FunctionRequest from one value that identifies a function by
// itself: the symbol as text, or an object {symbol, object, offset}.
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
