#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "runi/protocol/messages.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void require(const runi::Result<T>& result, const std::string& message) {
    if (!result) throw std::runtime_error(message + ": " + result.error().message);
}

runi::protocol::SessionSnapshot snapshot(std::uint64_t revision = 7) {
    using namespace runi;
    using namespace runi::protocol;
    SessionSnapshot value;
    value.id = "session-1";
    value.name = "fixture";
    value.cwd = "D:/workspace";
    value.created_at = 10;
    value.updated_at = 20;
    value.phase = SessionPhase::Idle;
    value.model = ModelRef{"openai", "gpt-test"};
    value.thinking_level = ai::ThinkingLevel::Medium;
    value.attached = true;
    value.locked = true;
    value.revision = revision;
    value.transcript.push_back(JsonValue::Object{
        {"id", "user-1"}, {"role", "user"},
        {"content", JsonValue::Array{JsonValue::Object{{"type", "text"}, {"text", "hello"}}}},
        {"timestamp", 11},
    });
    value.queued_steer = {};
    value.queued_steer_count = 0;
    return value;
}

runi::protocol::ServerSnapshot server_snapshot() {
    using namespace runi::protocol;
    ServerSnapshot value;
    value.server_id = "server-1";
    value.revision = 3;
    value.sessions.push_back(SessionMetadata{
        "session-1", 10, 20, std::nullopt, std::string("fixture"), std::string("D:/workspace")});
    ModelMetadata model;
    model.provider = "openai";
    model.id = "gpt-test";
    model.name = "GPT Test";
    model.api = "openai-chat";
    model.reasoning = true;
    model.input = {"text", "image"};
    model.context_window = 128'000;
    model.max_tokens = 8'192;
    model.supported_thinking_levels = {
        runi::ai::ThinkingLevel::Off, runi::ai::ThinkingLevel::Medium};
    model.authenticated = true;
    value.models.push_back(std::move(model));
    return value;
}

void test_client_command_round_trip() {
    using namespace runi::protocol;
    const std::vector<ClientMessage> messages{
        ClientHello{1},
        RequestEnvelope{"r-list", ListCommand{}},
        RequestEnvelope{"r-create", CreateCommand{
            std::string("D:/workspace"), std::string("new"), ModelRef{"openai", "gpt-test"},
            runi::ai::ThinkingLevel::High}},
        RequestEnvelope{"r-attach", AttachCommand{"session-1"}},
        RequestEnvelope{"r-detach", DetachCommand{"session-1"}},
        RequestEnvelope{"r-prompt", PromptCommand{"session-1", "hello"}},
        RequestEnvelope{"r-steer", SteerCommand{"session-1", "adjust"}},
        RequestEnvelope{"r-abort", AbortCommand{"session-1"}},
        RequestEnvelope{"r-model", SetModelCommand{"session-1", {"anthropic", "claude-test"}}},
        RequestEnvelope{"r-thinking", SetThinkingCommand{
            "session-1", runi::ai::ThinkingLevel::XHigh}},
    };
    for (const auto& message : messages) {
        const auto encoded = client_message_to_json(message);
        require(encoded, "client message encode failed");
        const auto decoded = client_message_from_json(encoded.value());
        require(decoded, "client message decode failed");
        const auto reencoded = client_message_to_json(decoded.value());
        require(reencoded && reencoded.value() == encoded.value(), "client message round trip mismatch");
    }

    auto frame = encode_client_message(RequestEnvelope{"framed", PromptCommand{"session-1", "go"}});
    require(frame, "client frame encode failed");
    ClientMessageDecoder decoder;
    std::vector<ClientMessage> decoded;
    for (const auto byte : frame.value()) {
        const auto part = decoder.push(std::span<const std::uint8_t>(&byte, 1));
        require(part, "fragmented client decode failed");
        decoded.insert(decoded.end(), part.value().begin(), part.value().end());
    }
    require(decoder.finish(), "client decoder finish failed");
    require(decoded.size() == 1 && std::get<RequestEnvelope>(decoded.front()).id == "framed",
        "fragmented client envelope mismatch");
}

void test_server_message_round_trip() {
    using namespace runi::protocol;
    using runi::JsonValue;
    const std::vector<ServerMessage> messages{
        ServerHello{1, "connection-1", server_snapshot()},
        ServerHelloError{ProtocolError{ProtocolErrorCode::Version, "unsupported", JsonValue(nullptr)}},
        SuccessResponse{"r-list", ListResult{{SessionMetadata{
            "session-1", 10, std::nullopt, std::nullopt, std::nullopt, std::nullopt}}}},
        SuccessResponse{"r-attach", SessionResult{CommandName::Attach, snapshot()}},
        SuccessResponse{"r-detach", DetachResult{"session-1"}},
        ErrorResponse{"r-bad", ProtocolError{
            ProtocolErrorCode::InvalidRequest, "bad command", JsonValue::Object{{"field", "command"}}}},
        EventEnvelope{ServerSnapshotEvent{server_snapshot()}},
        EventEnvelope{SessionSnapshotEvent{snapshot()}},
        EventEnvelope{SessionProgressEvent{"session-1", JsonValue::Object{
            {"type", "assistant_delta"}, {"messageId", "assistant-1"}, {"contentIndex", 0},
            {"kind", "text"}, {"delta", "hi"}}}},
        EventEnvelope{SessionRemovedEvent{"session-1"}},
    };
    for (const auto& message : messages) {
        const auto encoded = server_message_to_json(message);
        require(encoded, "server message encode failed");
        const auto decoded = server_message_from_json(encoded.value());
        require(decoded, "server message decode failed");
        const auto reencoded = server_message_to_json(decoded.value());
        require(reencoded && reencoded.value() == encoded.value(), "server message round trip mismatch");
    }
}

void test_strict_schema_rejections() {
    using namespace runi;
    using namespace runi::protocol;
    require(!client_message_from_json(JsonValue::Object{
        {"type", "hello"}, {"version", 1}, {"extra", true}}),
        "client hello must reject unknown properties");
    require(!client_message_from_json(JsonValue::Object{
        {"type", "request"}, {"id", ""},
        {"request", JsonValue::Object{{"command", "list"}}}}),
        "request must reject an empty correlation ID");
    require(!client_message_from_json(JsonValue::Object{
        {"type", "request"}, {"id", "x"},
        {"request", JsonValue::Object{{"command", "attach"}, {"sessionId", "s"}, {"extra", 1}}}}),
        "nested command must reject unknown properties");

    auto valid = server_message_to_json(ServerMessage(EventEnvelope{SessionSnapshotEvent{snapshot()}}));
    require(valid, "valid snapshot encode failed");
    auto malformed = valid.value();
    auto& transcript_item = malformed["event"]["snapshot"]["transcript"].as_array().front();
    transcript_item["content"].as_array().front()["extra"] = true;
    require(!server_message_from_json(malformed),
        "nested transcript content must reject unknown properties");

    auto bad_progress = JsonValue::Object{
        {"type", "event"}, {"event", JsonValue::Object{
            {"type", "session_progress"}, {"sessionId", "session-1"},
            {"progress", JsonValue::Object{
                {"type", "assistant_delta"}, {"messageId", "assistant-1"},
                {"contentIndex", -1}, {"kind", "text"}, {"delta", "x"}}}}}};
    require(!server_message_from_json(bad_progress),
        "progress must reject a negative content index");
}

}  // namespace

int main() {
    try {
        test_client_command_round_trip();
        test_server_message_round_trip();
        test_strict_schema_rejections();
        std::cout << "Protocol message tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "Protocol message test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
