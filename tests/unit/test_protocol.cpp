#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "runi/protocol/cbor.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void require(const runi::Result<T>& result, const std::string& message) {
    if (!result) throw std::runtime_error(message + ": " + result.error().message);
}

void test_cbor_round_trip() {
    const runi::JsonValue value{runi::JsonValue::Object{
        {"type", "hello"}, {"version", 1}, {"enabled", true}, {"none", nullptr},
        {"number", 3.25}, {"items", runi::JsonValue::Array{1, "two", false}},
    }};
    auto encoded = runi::protocol::encode_cbor(value);
    require(encoded.has_value(), encoded ? "" : encoded.error().message);
    auto decoded = runi::protocol::decode_cbor(encoded.value());
    require(decoded.has_value(), decoded ? "" : decoded.error().message);
    require(decoded.value() == value, "CBOR round trip mismatch");
}

void test_fragmentation_and_coalescing() {
    auto first = runi::protocol::encode_frame(runi::JsonValue::Object{{"type", "hello"}, {"version", 1}});
    auto second = runi::protocol::encode_frame(runi::JsonValue::Object{{"type", "request"}, {"id", "one"}});
    require(first && second, "frame encoding failed");
    std::vector<std::uint8_t> bytes = first.value();
    bytes.insert(bytes.end(), second.value().begin(), second.value().end());
    runi::protocol::FrameDecoder decoder;
    std::vector<runi::JsonValue> messages;
    for (std::size_t index = 0; index < bytes.size();) {
        const auto count = std::min<std::size_t>(3, bytes.size() - index);
        auto part = decoder.push(std::span<const std::uint8_t>(bytes.data() + index, count));
        require(part.has_value(), part ? "" : part.error().message);
        for (auto& message : part.value()) messages.push_back(std::move(message));
        index += count;
    }
    require(decoder.finish(), "complete stream reported truncation");
    require(messages.size() == 2 && messages[0].find("type")->string_or() == "hello" &&
        messages[1].find("id")->string_or() == "one", "frame fragmentation/coalescing mismatch");
}

void test_rejections() {
    const std::vector<std::uint8_t> indefinite_array{0x9F, 0x01, 0xFF};
    require(!runi::protocol::decode_cbor(indefinite_array), "indefinite CBOR must be rejected");
    const std::vector<std::uint8_t> trailing{0x01, 0x02};
    require(!runi::protocol::decode_cbor(trailing), "trailing CBOR data must be rejected");
    runi::protocol::FrameDecoder limited({4, 10, 5});
    const std::vector<std::uint8_t> oversized_header{0, 0, 0, 5};
    require(!limited.push(oversized_header), "oversized declared frame must be rejected before payload buffering");
    runi::protocol::FrameDecoder incomplete;
    const std::vector<std::uint8_t> prefix{0, 0, 0, 2, 0x01};
    require(incomplete.push(prefix), "incomplete frame push should wait for more bytes");
    require(!incomplete.finish(), "incomplete stream must fail finish");
}

}  // namespace

int main() {
    try {
        test_cbor_round_trip();
        test_fragmentation_and_coalescing();
        test_rejections();
        std::cout << "protocol tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "protocol test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
