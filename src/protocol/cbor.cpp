#include "runi/protocol/cbor.hpp"

#include <bit>
#include <cmath>
#include <limits>
#include <set>
#include <string>
#include <type_traits>

#include "runi/core/error.hpp"

namespace runi::protocol {
namespace {

Error cbor_error(std::string code, std::string message) {
    return make_error(ErrorCategory::Parse, std::move(code), std::move(message));
}

void encode_argument(std::vector<std::uint8_t>& output, std::uint8_t major, std::uint64_t value) {
    const auto prefix = static_cast<std::uint8_t>(major << 5U);
    if (value < 24) output.push_back(static_cast<std::uint8_t>(prefix | value));
    else if (value <= 0xFFU) {
        output.push_back(static_cast<std::uint8_t>(prefix | 24U));
        output.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xFFFFU) {
        output.push_back(static_cast<std::uint8_t>(prefix | 25U));
        output.push_back(static_cast<std::uint8_t>(value >> 8U));
        output.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xFFFFFFFFULL) {
        output.push_back(static_cast<std::uint8_t>(prefix | 26U));
        for (int shift = 24; shift >= 0; shift -= 8) output.push_back(static_cast<std::uint8_t>(value >> shift));
    } else {
        output.push_back(static_cast<std::uint8_t>(prefix | 27U));
        for (int shift = 56; shift >= 0; shift -= 8) output.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

Result<void> encode_value(
    const JsonValue& value,
    std::vector<std::uint8_t>& output,
    const CborLimits& limits,
    std::size_t depth,
    std::size_t& items) {
    if (depth > limits.max_depth) return Result<void>::failure(cbor_error(
        "cbor_depth", "CBOR nesting limit exceeded"));
    if (++items > limits.max_items) return Result<void>::failure(cbor_error(
        "cbor_items", "CBOR item limit exceeded"));
    if (value.is_null()) output.push_back(0xF6U);
    else if (value.is_bool()) output.push_back(value.as_bool() ? 0xF5U : 0xF4U);
    else if (value.is_integer()) {
        const auto integer = value.as_integer();
        if (integer >= 0) encode_argument(output, 0, static_cast<std::uint64_t>(integer));
        else encode_argument(output, 1, static_cast<std::uint64_t>(-(integer + 1)));
    } else if (value.is_number()) {
        const auto number = value.as_number();
        if (!std::isfinite(number)) return Result<void>::failure(cbor_error(
            "non_finite_number", "CBOR does not permit non-finite protocol numbers"));
        output.push_back(0xFBU);
        const auto bits = std::bit_cast<std::uint64_t>(number);
        for (int shift = 56; shift >= 0; shift -= 8) output.push_back(static_cast<std::uint8_t>(bits >> shift));
    } else if (value.is_string()) {
        const auto& string = value.as_string();
        encode_argument(output, 3, string.size());
        output.insert(output.end(), string.begin(), string.end());
    } else if (value.is_array()) {
        encode_argument(output, 4, value.as_array().size());
        for (const auto& item : value.as_array()) {
            auto encoded = encode_value(item, output, limits, depth + 1, items);
            if (!encoded) return encoded;
        }
    } else {
        encode_argument(output, 5, value.as_object().size());
        for (const auto& [key, item] : value.as_object()) {
            encode_argument(output, 3, key.size());
            output.insert(output.end(), key.begin(), key.end());
            auto encoded = encode_value(item, output, limits, depth + 1, items);
            if (!encoded) return encoded;
        }
    }
    if (output.size() > limits.max_bytes) return Result<void>::failure(cbor_error(
        "cbor_too_large", "CBOR payload exceeds configured byte limit"));
    return Result<void>::success();
}

bool valid_utf8(std::string_view text) {
    std::size_t index = 0;
    while (index < text.size()) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) { ++index; continue; }
        std::size_t continuation = 0;
        std::uint32_t codepoint = 0;
        if ((first & 0xE0U) == 0xC0U) { continuation = 1; codepoint = first & 0x1FU; }
        else if ((first & 0xF0U) == 0xE0U) { continuation = 2; codepoint = first & 0x0FU; }
        else if ((first & 0xF8U) == 0xF0U) { continuation = 3; codepoint = first & 0x07U; }
        else return false;
        if (index + continuation >= text.size()) return false;
        for (std::size_t offset = 1; offset <= continuation; ++offset) {
            const auto byte = static_cast<unsigned char>(text[index + offset]);
            if ((byte & 0xC0U) != 0x80U) return false;
            codepoint = (codepoint << 6U) | (byte & 0x3FU);
        }
        if ((continuation == 1 && codepoint < 0x80U) ||
            (continuation == 2 && codepoint < 0x800U) ||
            (continuation == 3 && codepoint < 0x10000U) ||
            codepoint > 0x10FFFFU || (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) return false;
        index += continuation + 1;
    }
    return true;
}

class Decoder {
public:
    Decoder(std::span<const std::uint8_t> bytes, CborLimits limits)
        : bytes_(bytes), limits_(limits) {}

    Result<JsonValue> decode() {
        auto value = item(0);
        if (!value) return value;
        if (offset_ != bytes_.size()) return Result<JsonValue>::failure(cbor_error(
            "cbor_trailing_data", "CBOR payload contains trailing data"));
        return value;
    }

private:
    Result<std::uint64_t> argument(std::uint8_t additional) {
        if (additional < 24) return Result<std::uint64_t>::success(additional);
        std::size_t count = 0;
        if (additional == 24) count = 1;
        else if (additional == 25) count = 2;
        else if (additional == 26) count = 4;
        else if (additional == 27) count = 8;
        else return Result<std::uint64_t>::failure(cbor_error(
            "cbor_indefinite", "Indefinite-length or reserved CBOR argument is not supported"));
        if (offset_ + count > bytes_.size()) return Result<std::uint64_t>::failure(cbor_error(
            "cbor_truncated", "CBOR argument is truncated"));
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < count; ++index) value = (value << 8U) | bytes_[offset_++];
        return Result<std::uint64_t>::success(value);
    }

    Result<JsonValue> item(std::size_t depth) {
        if (depth > limits_.max_depth) return Result<JsonValue>::failure(cbor_error(
            "cbor_depth", "CBOR nesting limit exceeded"));
        if (++items_ > limits_.max_items) return Result<JsonValue>::failure(cbor_error(
            "cbor_items", "CBOR item limit exceeded"));
        if (offset_ >= bytes_.size()) return Result<JsonValue>::failure(cbor_error(
            "cbor_truncated", "CBOR item is truncated"));
        const auto initial = bytes_[offset_++];
        const auto major = static_cast<std::uint8_t>(initial >> 5U);
        const auto additional = static_cast<std::uint8_t>(initial & 0x1FU);
        if (major == 7) {
            if (initial == 0xF4U) return Result<JsonValue>::success(JsonValue(false));
            if (initial == 0xF5U) return Result<JsonValue>::success(JsonValue(true));
            if (initial == 0xF6U) return Result<JsonValue>::success(JsonValue(nullptr));
            if (initial == 0xFBU) {
                if (offset_ + 8 > bytes_.size()) return Result<JsonValue>::failure(cbor_error(
                    "cbor_truncated", "CBOR float64 is truncated"));
                std::uint64_t bits = 0;
                for (int index = 0; index < 8; ++index) bits = (bits << 8U) | bytes_[offset_++];
                const auto number = std::bit_cast<double>(bits);
                if (!std::isfinite(number)) return Result<JsonValue>::failure(cbor_error(
                    "non_finite_number", "CBOR protocol number is non-finite"));
                return Result<JsonValue>::success(JsonValue(number));
            }
            return Result<JsonValue>::failure(cbor_error("cbor_simple", "Unsupported CBOR simple value"));
        }
        if (major == 2 || major == 6) return Result<JsonValue>::failure(cbor_error(
            "cbor_type", major == 2 ? "CBOR byte strings are not JSON-valued protocol fields" :
                "CBOR tags are not supported"));
        auto size = argument(additional);
        if (!size) return Result<JsonValue>::failure(size.error());
        if (major == 0) {
            if (size.value() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                return Result<JsonValue>::failure(cbor_error("unsafe_integer", "CBOR integer exceeds int64"));
            }
            return Result<JsonValue>::success(JsonValue(static_cast<std::int64_t>(size.value())));
        }
        if (major == 1) {
            if (size.value() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                return Result<JsonValue>::failure(cbor_error("unsafe_integer", "CBOR negative integer exceeds int64"));
            }
            return Result<JsonValue>::success(JsonValue(-1 - static_cast<std::int64_t>(size.value())));
        }
        if (size.value() > limits_.max_bytes || size.value() > bytes_.size() - offset_) {
            return Result<JsonValue>::failure(cbor_error("cbor_truncated", "CBOR string or collection is truncated"));
        }
        if (major == 3) {
            std::string text(reinterpret_cast<const char*>(bytes_.data() + offset_), static_cast<std::size_t>(size.value()));
            offset_ += static_cast<std::size_t>(size.value());
            if (!valid_utf8(text)) return Result<JsonValue>::failure(cbor_error("invalid_utf8", "CBOR text is not valid UTF-8"));
            return Result<JsonValue>::success(JsonValue(std::move(text)));
        }
        if (size.value() > limits_.max_items) return Result<JsonValue>::failure(cbor_error(
            "cbor_items", "CBOR collection exceeds item limit"));
        if (major == 4) {
            JsonValue::Array array;
            array.reserve(static_cast<std::size_t>(size.value()));
            for (std::uint64_t index = 0; index < size.value(); ++index) {
                auto value = item(depth + 1);
                if (!value) return value;
                array.push_back(std::move(value.value()));
            }
            return Result<JsonValue>::success(JsonValue(std::move(array)));
        }
        if (major == 5) {
            JsonValue::Object object;
            for (std::uint64_t index = 0; index < size.value(); ++index) {
                auto key = item(depth + 1);
                if (!key) return key;
                if (!key.value().is_string()) return Result<JsonValue>::failure(cbor_error(
                    "cbor_map_key", "CBOR protocol map keys must be strings"));
                auto value = item(depth + 1);
                if (!value) return value;
                if (!object.emplace(key.value().as_string(), std::move(value.value())).second) {
                    return Result<JsonValue>::failure(cbor_error("duplicate_key", "CBOR map contains a duplicate key"));
                }
            }
            return Result<JsonValue>::success(JsonValue(std::move(object)));
        }
        return Result<JsonValue>::failure(cbor_error("cbor_type", "Unsupported CBOR major type"));
    }

    std::span<const std::uint8_t> bytes_;
    CborLimits limits_;
    std::size_t offset_{0};
    std::size_t items_{0};
};

}  // namespace

Result<std::vector<std::uint8_t>> encode_cbor(const JsonValue& value, CborLimits limits) {
    std::vector<std::uint8_t> output;
    std::size_t items = 0;
    auto encoded = encode_value(value, output, limits, 0, items);
    return encoded ? Result<std::vector<std::uint8_t>>::success(std::move(output))
                   : Result<std::vector<std::uint8_t>>::failure(encoded.error());
}

Result<JsonValue> decode_cbor(std::span<const std::uint8_t> bytes, CborLimits limits) {
    if (bytes.size() > limits.max_bytes) return Result<JsonValue>::failure(cbor_error(
        "cbor_too_large", "CBOR payload exceeds configured byte limit"));
    return Decoder(bytes, limits).decode();
}

Result<std::vector<std::uint8_t>> encode_frame(const JsonValue& value, CborLimits limits) {
    auto payload = encode_cbor(value, limits);
    if (!payload) return payload;
    if (payload.value().size() > std::numeric_limits<std::uint32_t>::max()) {
        return Result<std::vector<std::uint8_t>>::failure(cbor_error("frame_too_large", "CBOR frame exceeds uint32"));
    }
    const auto size = static_cast<std::uint32_t>(payload.value().size());
    std::vector<std::uint8_t> frame{
        static_cast<std::uint8_t>(size >> 24U), static_cast<std::uint8_t>(size >> 16U),
        static_cast<std::uint8_t>(size >> 8U), static_cast<std::uint8_t>(size),
    };
    frame.insert(frame.end(), payload.value().begin(), payload.value().end());
    return Result<std::vector<std::uint8_t>>::success(std::move(frame));
}

FrameDecoder::FrameDecoder(CborLimits limits) : limits_(limits) {}

Result<std::vector<JsonValue>> FrameDecoder::push(std::span<const std::uint8_t> chunk) {
    buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());
    std::vector<JsonValue> messages;
    while (true) {
        if (!expected_payload_) {
            if (buffer_.size() < 4) break;
            const auto size = (static_cast<std::uint32_t>(buffer_[0]) << 24U) |
                (static_cast<std::uint32_t>(buffer_[1]) << 16U) |
                (static_cast<std::uint32_t>(buffer_[2]) << 8U) | static_cast<std::uint32_t>(buffer_[3]);
            if (size > limits_.max_bytes) return Result<std::vector<JsonValue>>::failure(cbor_error(
                "frame_too_large", "Declared frame length exceeds configured limit"));
            expected_payload_ = size;
            buffer_.erase(buffer_.begin(), buffer_.begin() + 4);
        }
        if (buffer_.size() < *expected_payload_) break;
        auto value = decode_cbor(std::span<const std::uint8_t>(buffer_.data(), *expected_payload_), limits_);
        if (!value) return Result<std::vector<JsonValue>>::failure(value.error());
        messages.push_back(std::move(value.value()));
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(*expected_payload_));
        expected_payload_.reset();
    }
    return Result<std::vector<JsonValue>>::success(std::move(messages));
}

Result<void> FrameDecoder::finish() const {
    return buffer_.empty() && !expected_payload_ ? Result<void>::success() :
        Result<void>::failure(cbor_error("truncated_frame", "Byte stream ended with an incomplete frame"));
}

void FrameDecoder::reset() {
    buffer_.clear();
    expected_payload_.reset();
}

}  // namespace runi::protocol
