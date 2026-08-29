#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "runi/protocol/messages.hpp"

namespace runi::server {

enum class RuntimeEventKind { Snapshot, Progress, Error };

struct RuntimeEvent {
    RuntimeEventKind kind{RuntimeEventKind::Snapshot};
    JsonValue progress{nullptr};
    std::optional<protocol::ProtocolError> error;
};

using RuntimeListener = std::function<void(const RuntimeEvent&)>;

class ISessionRuntime {
public:
    virtual ~ISessionRuntime() = default;
    [[nodiscard]] virtual Result<protocol::SessionSnapshot> snapshot() const = 0;
    [[nodiscard]] virtual protocol::SessionPhase phase() const noexcept = 0;
    [[nodiscard]] virtual Result<void> prompt(std::string text) = 0;
    [[nodiscard]] virtual Result<void> steer(std::string text) = 0;
    [[nodiscard]] virtual Result<void> abort() = 0;
    [[nodiscard]] virtual Result<void> set_model(protocol::ModelRef model) = 0;
    [[nodiscard]] virtual Result<void> set_thinking(ai::ThinkingLevel level) = 0;
    [[nodiscard]] virtual std::size_t subscribe(RuntimeListener listener) = 0;
    virtual void unsubscribe(std::size_t id) = 0;
    [[nodiscard]] virtual Result<void> dispose() = 0;
};

struct CreateSessionOptions {
    std::string id;
    std::optional<std::string> cwd;
    std::optional<std::string> name;
    std::optional<protocol::ModelRef> model;
    std::optional<ai::ThinkingLevel> thinking_level;
};

class ISessionService {
public:
    virtual ~ISessionService() = default;
    [[nodiscard]] virtual Result<std::vector<protocol::SessionMetadata>> list_sessions() = 0;
    [[nodiscard]] virtual Result<std::vector<protocol::ModelMetadata>> list_models() = 0;
    [[nodiscard]] virtual Result<std::shared_ptr<ISessionRuntime>> create_session(
        const CreateSessionOptions& options) = 0;
    [[nodiscard]] virtual Result<std::shared_ptr<ISessionRuntime>> open_session(std::string_view id) = 0;
};

class ProtocolServerCore {
public:
    explicit ProtocolServerCore(
        std::shared_ptr<ISessionService> service,
        std::string server_id = {});
    ~ProtocolServerCore();

    ProtocolServerCore(const ProtocolServerCore&) = delete;
    ProtocolServerCore& operator=(const ProtocolServerCore&) = delete;

    [[nodiscard]] Result<std::vector<protocol::ServerMessage>> handle(
        std::string connection_id,
        protocol::ClientMessage message);
    [[nodiscard]] std::vector<protocol::ServerMessage> drain(std::string_view connection_id);
    void disconnect(std::string_view connection_id);

    [[nodiscard]] std::size_t connection_count() const;
    [[nodiscard]] std::size_t live_session_count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace runi::server
