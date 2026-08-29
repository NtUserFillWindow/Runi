#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "runi/ai/types.hpp"
#include "runi/protocol/cbor.hpp"

namespace runi::protocol {

enum class SessionPhase { Idle, Turn, Compaction, BranchSummary, Retry };

struct ModelRef {
    std::string provider;
    std::string id;
    friend bool operator==(const ModelRef&, const ModelRef&) = default;
};

struct ModelCost {
    double input{0.0};
    double output{0.0};
    double cache_read{0.0};
    double cache_write{0.0};
    friend bool operator==(const ModelCost&, const ModelCost&) = default;
};

struct ModelMetadata {
    std::string provider;
    std::string id;
    std::string name;
    std::string api;
    bool reasoning{false};
    std::vector<std::string> input;
    std::uint64_t context_window{0};
    std::uint64_t max_tokens{0};
    ModelCost cost;
    std::vector<ai::ThinkingLevel> supported_thinking_levels;
    bool authenticated{false};
    friend bool operator==(const ModelMetadata&, const ModelMetadata&) = default;
};

struct SessionMetadata {
    std::string id;
    std::uint64_t created_at{0};
    std::optional<std::uint64_t> updated_at;
    std::optional<std::string> parent_session_id;
    std::optional<std::string> session_name;
    std::optional<std::string> cwd;
    friend bool operator==(const SessionMetadata&, const SessionMetadata&) = default;
};

struct SessionSnapshot {
    std::string id;
    std::optional<std::string> name;
    std::string cwd;
    std::uint64_t created_at{0};
    std::uint64_t updated_at{0};
    SessionPhase phase{SessionPhase::Idle};
    ModelRef model;
    ai::ThinkingLevel thinking_level{ai::ThinkingLevel::Off};
    bool attached{false};
    bool locked{false};
    std::uint64_t revision{0};
    std::vector<JsonValue> transcript;
    std::vector<JsonValue> queued_steer;
    std::uint64_t queued_steer_count{0};
    friend bool operator==(const SessionSnapshot&, const SessionSnapshot&) = default;
};

struct ServerSnapshot {
    std::string server_id;
    std::uint64_t protocol_version{kProtocolVersion};
    std::uint64_t revision{0};
    std::vector<SessionMetadata> sessions;
    std::vector<ModelMetadata> models;
    friend bool operator==(const ServerSnapshot&, const ServerSnapshot&) = default;
};

enum class ProtocolErrorCode {
    Version,
    Busy,
    SessionLocked,
    NotFound,
    InvalidRequest,
    NotImplemented,
    InternalError,
};

struct ProtocolError {
    ProtocolErrorCode code{ProtocolErrorCode::InternalError};
    std::string message;
    JsonValue details{nullptr};
    friend bool operator==(const ProtocolError&, const ProtocolError&) = default;
};

struct ListCommand {};
struct CreateCommand {
    std::optional<std::string> cwd;
    std::optional<std::string> name;
    std::optional<ModelRef> model;
    std::optional<ai::ThinkingLevel> thinking_level;
};
struct AttachCommand { std::string session_id; };
struct DetachCommand { std::string session_id; };
struct PromptCommand { std::string session_id; std::string text; };
struct SteerCommand { std::string session_id; std::string text; };
struct AbortCommand { std::string session_id; };
struct SetModelCommand { std::string session_id; ModelRef model; };
struct SetThinkingCommand { std::string session_id; ai::ThinkingLevel thinking_level; };

using Command = std::variant<
    ListCommand,
    CreateCommand,
    AttachCommand,
    DetachCommand,
    PromptCommand,
    SteerCommand,
    AbortCommand,
    SetModelCommand,
    SetThinkingCommand>;

enum class CommandName { List, Create, Attach, Detach, Prompt, Steer, Abort, SetModel, SetThinking };

struct ListResult { std::vector<SessionMetadata> sessions; };
struct SessionResult { CommandName command{CommandName::Attach}; SessionSnapshot session; };
struct DetachResult { std::string session_id; };
using CommandResult = std::variant<ListResult, SessionResult, DetachResult>;

struct ServerSnapshotEvent { ServerSnapshot snapshot; };
struct SessionSnapshotEvent { SessionSnapshot snapshot; };
struct SessionProgressEvent { std::string session_id; JsonValue progress; };
struct SessionRemovedEvent { std::string session_id; };
using ServerEvent = std::variant<
    ServerSnapshotEvent,
    SessionSnapshotEvent,
    SessionProgressEvent,
    SessionRemovedEvent>;

struct ClientHello { std::uint64_t version{kProtocolVersion}; };
struct RequestEnvelope { std::string id; Command request; };
using ClientMessage = std::variant<ClientHello, RequestEnvelope>;

struct ServerHello {
    std::uint64_t version{kProtocolVersion};
    std::string connection_id;
    ServerSnapshot snapshot;
};
struct ServerHelloError { ProtocolError error; };
struct SuccessResponse { std::string id; CommandResult result; };
struct ErrorResponse { std::string id; ProtocolError error; };
struct EventEnvelope { ServerEvent event; };
using ServerMessage = std::variant<
    ServerHello,
    ServerHelloError,
    SuccessResponse,
    ErrorResponse,
    EventEnvelope>;

[[nodiscard]] std::string_view to_string(SessionPhase phase) noexcept;
[[nodiscard]] std::string_view to_string(ProtocolErrorCode code) noexcept;
[[nodiscard]] std::string_view to_string(CommandName command) noexcept;

[[nodiscard]] Result<JsonValue> client_message_to_json(const ClientMessage& message);
[[nodiscard]] Result<ClientMessage> client_message_from_json(const JsonValue& value);
[[nodiscard]] Result<JsonValue> server_message_to_json(const ServerMessage& message);
[[nodiscard]] Result<ServerMessage> server_message_from_json(const JsonValue& value);

[[nodiscard]] Result<std::vector<std::uint8_t>> encode_client_message(
    const ClientMessage& message,
    CborLimits limits = {});
[[nodiscard]] Result<std::vector<std::uint8_t>> encode_server_message(
    const ServerMessage& message,
    CborLimits limits = {});

class ClientMessageDecoder {
public:
    explicit ClientMessageDecoder(CborLimits limits = {});
    [[nodiscard]] Result<std::vector<ClientMessage>> push(std::span<const std::uint8_t> chunk);
    [[nodiscard]] Result<void> finish() const;
    void reset();

private:
    FrameDecoder decoder_;
};

class ServerMessageDecoder {
public:
    explicit ServerMessageDecoder(CborLimits limits = {});
    [[nodiscard]] Result<std::vector<ServerMessage>> push(std::span<const std::uint8_t> chunk);
    [[nodiscard]] Result<void> finish() const;
    void reset();

private:
    FrameDecoder decoder_;
};

}  // namespace runi::protocol
