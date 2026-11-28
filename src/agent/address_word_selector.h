#pragma once

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>

namespace runtime_agent {

namespace address_word {
inline constexpr char prefix = '&';
inline constexpr char offsetSeparator = '@';
inline constexpr std::string_view hexPrefix = "0x";
} // namespace address_word

// Builds the selector of one address word: "&name" or "&0x<address>",
// followed by "@0x<offset>". The function is given by its dynamic symbol in
// the caller's object, or by its address in the running process, and the word
// by its offset from the caller object's base. The address tells apart local
// functions that have the same name.
[[nodiscard]] inline std::string addressWordSelector(const std::uintptr_t function,
                                                     const std::uintptr_t offset,
                                                     const std::string_view dynamicName = {})
{
    std::string selector(1, address_word::prefix);
    const auto appendHex = [&selector](std::uintptr_t value) {
        char digits[2 * sizeof value];
        const auto converted = std::to_chars(digits, digits + sizeof digits, value, 16);
        selector.append(address_word::hexPrefix).append(digits, converted.ptr);
    };
    if (dynamicName.empty()) {
        appendHex(function);
    } else {
        selector.append(dynamicName);
    }
    selector.push_back(address_word::offsetSeparator);
    appendHex(offset);
    return selector;
}

} // namespace runtime_agent
