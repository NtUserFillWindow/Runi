#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "runi/core/json_value.hpp"
#include "runi/core/result.hpp"

namespace runi::protocol {

inline constexpr std::uint64_t kProtocolVersion = 1;
inline constexpr std::size_t kDefaultMaxFrameLength = 16 * 1'024 * 1'024;

struct CborLimits {
    std::size_t max_bytes{kDefaultMaxFrameLength};
    std::size_t max_items{1'000'000};
    std::size_t max_depth{64};
};

[[nodiscard]] Result<std::vector<std::uint8_t>> encode_cbor(
    const JsonValue& value,
    CborLimits limits = {});
[[nodiscard]] Result<JsonValue> decode_cbor(
    std::span<const std::uint8_t> bytes,
    CborLimits limits = {});
[[nodiscard]] Result<std::vector<std::uint8_t>> encode_frame(
    const JsonValue& value,
    CborLimits limits = {});

class FrameDecoder {
public:
    explicit FrameDecoder(CborLimits limits = {});
    [[nodiscard]] Result<std::vector<JsonValue>> push(std::span<const std::uint8_t> chunk);
    [[nodiscard]] Result<void> finish() const;
    void reset();

private:
    CborLimits limits_;
    std::vector<std::uint8_t> buffer_;
    std::optional<std::size_t> expected_payload_;
};

}  // namespace runi::protocol
