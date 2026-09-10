#pragma once

#include <cstdint>
#include <string_view>

namespace runi::utf8 {

struct Decoded {
    std::uint32_t codepoint{0};
    // Bytes consumed by the sequence; 0 marks an invalid or truncated one.
    std::size_t length{0};
};

// Decodes one UTF-8 sequence starting at index. Strict: rejects malformed or
// truncated sequences, overlong encodings, surrogate code points
// (U+D800..U+DFFF) and code points above U+10FFFF, so anything that passes
// can be emitted to JSON or an API without breaking unicode validation.
[[nodiscard]] constexpr Decoded decode(std::string_view value, std::size_t index) {
    if (index >= value.size()) return {};
    const auto lead = static_cast<unsigned char>(value[index]);
    if (lead < 0x80U) return {lead, 1};
    std::size_t length = 0;
    std::uint32_t codepoint = 0;
    if (lead >= 0xC2U && lead <= 0xDFU) {
        length = 2;
        codepoint = static_cast<std::uint32_t>(lead & 0x1FU);
    } else if (lead >= 0xE0U && lead <= 0xEFU) {
        length = 3;
        codepoint = static_cast<std::uint32_t>(lead & 0x0FU);
    } else if (lead >= 0xF0U && lead <= 0xF4U) {
        length = 4;
        codepoint = static_cast<std::uint32_t>(lead & 0x07U);
    } else {
        return {};
    }
    if (index + length > value.size()) return {};
    for (std::size_t offset = 1; offset < length; ++offset) {
        const auto continuation = static_cast<unsigned char>(value[index + offset]);
        if ((continuation & 0xC0U) != 0x80U) return {};
        codepoint = (codepoint << 6U) | static_cast<std::uint32_t>(continuation & 0x3FU);
    }
    if (length == 3 && codepoint < 0x800U) return {};
    if (codepoint >= 0xD800U && codepoint <= 0xDFFFU) return {};
    if (length == 4 && codepoint < 0x10000U) return {};
    if (codepoint > 0x10FFFFU) return {};
    return {codepoint, length};
}

[[nodiscard]] constexpr bool valid(std::string_view value) {
    for (std::size_t index = 0; index < value.size();) {
        const auto decoded = decode(value, index);
        if (decoded.length == 0) return false;
        index += decoded.length;
    }
    return true;
}

}  // namespace runi::utf8
