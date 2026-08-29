#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "runi/ai/sse.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void test_fragmentation_crlf_and_multiline_data() {
    runi::ai::SseDecoder decoder;
    const std::string stream =
        ": heartbeat\r\n"
        "id: 42\r\n"
        "event: message\r\n"
        "data: {\"part\":1}\r\n"
        "data: {\"part\":2}\r\n"
        "retry: 1500\r\n\r\n"
        "data: [DONE]\n\n";
    std::vector<runi::ai::SseEvent> events;
    for (std::size_t index = 0; index < stream.size(); ++index) {
        const auto parsed = decoder.push(std::string_view(stream).substr(index, 1));
        require(parsed.has_value(), parsed ? "" : parsed.error().message);
        events.insert(events.end(), parsed.value().begin(), parsed.value().end());
    }
    require(decoder.finish().has_value(), "complete SSE stream failed finish");
    require(events.size() == 2, "SSE event count mismatch");
    require(events[0].event == "message" && events[0].id == "42" &&
            events[0].data == "{\"part\":1}\n{\"part\":2}" && events[0].retry_ms == 1500,
        "SSE field or multiline data parsing mismatch");
    require(events[1].data == "[DONE]", "SSE done event missing");
}

void test_eof_dispatch_and_field_rules() {
    runi::ai::SseDecoder decoder;
    constexpr char raw[] = "event\ndata:test\nid: keep\nid: bad\0id\n";
    const std::string fields(raw, sizeof(raw) - 1);
    auto first = decoder.push(fields);
    require(first && first.value().empty(), "SSE dispatched before blank line/EOF");
    auto final = decoder.finish();
    require(final && final.value().size() == 1, "SSE EOF did not dispatch pending data");
    require(final.value().front().event.empty() && final.value().front().data == "test" &&
            final.value().front().id == "keep",
        "SSE valueless event or NUL id rule mismatch");
}

void test_resource_limit_and_invalid_retry() {
    runi::ai::SseDecoder decoder(16);
    require(decoder.push("retry: nope\ndata: ok\n\n").has_value(), "invalid retry should be ignored");
    auto oversized = decoder.push("data: 01234567890123456789");
    require(!oversized && oversized.error().code == "sse_event_too_large",
        "oversized SSE event was not rejected");
    decoder.reset();
    auto clean = decoder.push("data: recovered\n\n");
    require(clean && clean.value().size() == 1 && clean.value().front().data == "recovered",
        "SSE reset did not recover the decoder");
}

}  // namespace

int main() {
    try {
        test_fragmentation_crlf_and_multiline_data();
        test_eof_dispatch_and_field_rules();
        test_resource_limit_and_invalid_retry();
        std::cout << "SSE tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "SSE test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
