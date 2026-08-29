#include "runi/server/protocol_server.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <type_traits>
#include <utility>

#include "runi/core/time.hpp"

namespace runi::server {
namespace {

protocol::ProtocolError protocol_error(const Error& error) {
    auto code = protocol::ProtocolErrorCode::InternalError;
    if (error.code == "not_found") code = protocol::ProtocolErrorCode::NotFound;
    else if (error.code == "busy") code = protocol::ProtocolErrorCode::Busy;
    else if (error.code == "session_locked") code = protocol::ProtocolErrorCode::SessionLocked;
    else if (error.category == ErrorCategory::Validation) code = protocol::ProtocolErrorCode::InvalidRequest;
    return {code, error.message, error.safe_details};
}

protocol::ProtocolError invalid_request(std::string message) {
    return {protocol::ProtocolErrorCode::InvalidRequest, std::move(message), nullptr};
}

}  // namespace

struct ProtocolServerCore::Impl {
    enum class ConnectionStage { Ready, Rejected };

    struct Connection {
        ConnectionStage stage{ConnectionStage::Ready};
        std::set<std::string, std::less<>> sessions;
        std::deque<protocol::ServerMessage> outbound;
    };

    struct LiveSession {
        std::string id;
        std::shared_ptr<ISessionRuntime> runtime;
        std::set<std::string, std::less<>> connections;
        std::size_t subscription{0};
        std::size_t operations{0};
        bool terminal{false};
    };

    explicit Impl(std::shared_ptr<ISessionService> service_value, std::string server_id_value)
        : service(std::move(service_value)),
          server_id(server_id_value.empty() ? "runi-server-" + random_hex(12) : std::move(server_id_value)) {}

    ~Impl() {
        std::lock_guard lock(mutex);
        for (auto& [id, live] : sessions) {
            static_cast<void>(id);
            live.runtime->unsubscribe(live.subscription);
            static_cast<void>(live.runtime->dispose());
        }
    }

    Result<protocol::ServerSnapshot> server_snapshot() {
        auto stored = service->list_sessions();
        if (!stored) return Result<protocol::ServerSnapshot>::failure(stored.error());
        auto models = service->list_models();
        if (!models) return Result<protocol::ServerSnapshot>::failure(models.error());
        std::map<std::string, protocol::SessionMetadata, std::less<>> metadata;
        for (auto& item : stored.value()) metadata[item.id] = std::move(item);
        for (const auto& [id, live] : sessions) {
            auto current = live.runtime->snapshot();
            if (!current) return Result<protocol::ServerSnapshot>::failure(current.error());
            protocol::SessionMetadata item;
            item.id = id;
            item.created_at = current.value().created_at;
            item.updated_at = current.value().updated_at;
            item.session_name = current.value().name;
            item.cwd = current.value().cwd;
            metadata[id] = std::move(item);
        }
        protocol::ServerSnapshot result;
        result.server_id = server_id;
        result.revision = revision;
        for (auto& [id, item] : metadata) {
            static_cast<void>(id);
            result.sessions.push_back(std::move(item));
        }
        result.models = std::move(models.value());
        return Result<protocol::ServerSnapshot>::success(std::move(result));
    }

    Result<void> broadcast_server_snapshot() {
        if (connections.empty()) return Result<void>::success();
        ++revision;
        auto snapshot = server_snapshot();
        if (!snapshot) return Result<void>::failure(snapshot.error());
        for (auto& [id, connection] : connections) {
            static_cast<void>(id);
            if (connection.stage == ConnectionStage::Ready) {
                connection.outbound.emplace_back(protocol::EventEnvelope{
                    protocol::ServerSnapshotEvent{snapshot.value()}});
            }
        }
        return Result<void>::success();
    }

    Result<protocol::SessionSnapshot> normalized_snapshot(
        const LiveSession& live,
        std::string_view connection_id) const {
        auto snapshot = live.runtime->snapshot();
        if (!snapshot) return snapshot;
        if (snapshot.value().id != live.id) return Result<protocol::SessionSnapshot>::failure(make_error(
            ErrorCategory::Validation, "runtime_session_id_changed",
            "Runtime session ID changed from " + live.id + " to " + snapshot.value().id + "."));
        snapshot.value().phase = live.runtime->phase();
        snapshot.value().attached = live.connections.contains(connection_id);
        snapshot.value().locked = true;
        return snapshot;
    }

    Result<void> broadcast_session_snapshot(LiveSession& live) {
        for (const auto& connection_id : live.connections) {
            const auto connection = connections.find(connection_id);
            if (connection == connections.end()) continue;
            auto snapshot = normalized_snapshot(live, connection_id);
            if (!snapshot) return Result<void>::failure(snapshot.error());
            connection->second.outbound.emplace_back(protocol::EventEnvelope{
                protocol::SessionSnapshotEvent{std::move(snapshot.value())}});
        }
        return Result<void>::success();
    }

    void handle_runtime_event(const std::string& session_id, const RuntimeEvent& event) {
        std::lock_guard lock(mutex);
        const auto iterator = sessions.find(session_id);
        if (iterator == sessions.end()) return;
        auto& live = iterator->second;
        if (event.kind == RuntimeEventKind::Progress) {
            for (const auto& connection_id : live.connections) {
                const auto connection = connections.find(connection_id);
                if (connection != connections.end()) {
                    connection->second.outbound.emplace_back(protocol::EventEnvelope{
                        protocol::SessionProgressEvent{session_id, event.progress}});
                }
            }
        } else if (event.kind == RuntimeEventKind::Snapshot) {
            static_cast<void>(broadcast_session_snapshot(live));
        } else {
            live.terminal = true;
            for (const auto& connection_id : live.connections) {
                const auto connection = connections.find(connection_id);
                if (connection != connections.end()) {
                    connection->second.outbound.emplace_back(protocol::EventEnvelope{
                        protocol::SessionRemovedEvent{session_id}});
                    connection->second.sessions.erase(session_id);
                }
            }
            live.connections.clear();
            maybe_dispose(session_id);
        }
    }

    Result<LiveSession*> open_live(std::string id) {
        if (const auto iterator = sessions.find(id); iterator != sessions.end()) {
            return Result<LiveSession*>::success(&iterator->second);
        }
        auto runtime = service->open_session(id);
        if (!runtime) return Result<LiveSession*>::failure(runtime.error());
        return install_live(std::move(id), std::move(runtime.value()));
    }

    Result<LiveSession*> create_live(const protocol::CreateCommand& command) {
        CreateSessionOptions options;
        options.id = "session-" + random_hex(24);
        options.cwd = command.cwd;
        options.name = command.name;
        options.model = command.model;
        options.thinking_level = command.thinking_level;
        auto runtime = service->create_session(options);
        if (!runtime) return Result<LiveSession*>::failure(runtime.error());
        return install_live(options.id, std::move(runtime.value()));
    }

    Result<LiveSession*> install_live(std::string id, std::shared_ptr<ISessionRuntime> runtime) {
        auto current = runtime->snapshot();
        if (!current) {
            static_cast<void>(runtime->dispose());
            return Result<LiveSession*>::failure(current.error());
        }
        if (current.value().id != id) {
            static_cast<void>(runtime->dispose());
            return Result<LiveSession*>::failure(make_error(
                ErrorCategory::Validation, "runtime_session_id_mismatch",
                "Service returned session " + current.value().id + " for server-assigned session " + id + "."));
        }
        LiveSession live;
        live.id = id;
        live.runtime = std::move(runtime);
        auto [iterator, inserted] = sessions.emplace(id, std::move(live));
        if (!inserted) return Result<LiveSession*>::success(&iterator->second);
        iterator->second.subscription = iterator->second.runtime->subscribe(
            [this, id](const RuntimeEvent& event) { handle_runtime_event(id, event); });
        return Result<LiveSession*>::success(&iterator->second);
    }

    Result<void> attach(Connection& connection, std::string_view connection_id, LiveSession& live) {
        connection.sessions.insert(live.id);
        live.connections.insert(std::string(connection_id));
        return broadcast_session_snapshot(live);
    }

    void maybe_dispose(std::string_view id) {
        const auto iterator = sessions.find(id);
        if (iterator == sessions.end()) return;
        auto& live = iterator->second;
        if (!live.connections.empty() || live.operations > 0 ||
            (!live.terminal && live.runtime->phase() != protocol::SessionPhase::Idle)) return;
        live.runtime->unsubscribe(live.subscription);
        static_cast<void>(live.runtime->dispose());
        sessions.erase(iterator);
    }

    protocol::ServerMessage error_response(std::string id, protocol::ProtocolError error) {
        return protocol::ErrorResponse{std::move(id), std::move(error)};
    }

    Result<std::vector<protocol::ServerMessage>> execute(
        std::string_view connection_id,
        Connection& connection,
        protocol::RequestEnvelope envelope) {
        const auto response = std::visit([&](auto& command) -> protocol::ServerMessage {
            using T = std::decay_t<decltype(command)>;
            if constexpr (std::is_same_v<T, protocol::ListCommand>) {
                auto listed = service->list_sessions();
                if (!listed) return error_response(envelope.id, protocol_error(listed.error()));
                std::map<std::string, protocol::SessionMetadata, std::less<>> merged;
                for (auto& item : listed.value()) merged[item.id] = std::move(item);
                for (const auto& [id, live] : sessions) {
                    auto current = live.runtime->snapshot();
                    if (!current) return error_response(envelope.id, protocol_error(current.error()));
                    merged[id] = protocol::SessionMetadata{id, current.value().created_at,
                        current.value().updated_at, std::nullopt, current.value().name, current.value().cwd};
                }
                protocol::ListResult result;
                for (auto& [id, item] : merged) {
                    static_cast<void>(id);
                    result.sessions.push_back(std::move(item));
                }
                return protocol::SuccessResponse{envelope.id, std::move(result)};
            } else if constexpr (std::is_same_v<T, protocol::CreateCommand>) {
                auto live = create_live(command);
                if (!live) return error_response(envelope.id, protocol_error(live.error()));
                auto attached = attach(connection, connection_id, *live.value());
                if (!attached) return error_response(envelope.id, protocol_error(attached.error()));
                auto current = normalized_snapshot(*live.value(), connection_id);
                if (!current) return error_response(envelope.id, protocol_error(current.error()));
                static_cast<void>(broadcast_server_snapshot());
                return protocol::SuccessResponse{envelope.id, protocol::SessionResult{
                    protocol::CommandName::Create, std::move(current.value())}};
            } else if constexpr (std::is_same_v<T, protocol::AttachCommand>) {
                auto live = open_live(command.session_id);
                if (!live) return error_response(envelope.id, protocol_error(live.error()));
                auto attached = attach(connection, connection_id, *live.value());
                if (!attached) return error_response(envelope.id, protocol_error(attached.error()));
                auto current = normalized_snapshot(*live.value(), connection_id);
                if (!current) return error_response(envelope.id, protocol_error(current.error()));
                static_cast<void>(broadcast_server_snapshot());
                return protocol::SuccessResponse{envelope.id, protocol::SessionResult{
                    protocol::CommandName::Attach, std::move(current.value())}};
            } else if constexpr (std::is_same_v<T, protocol::DetachCommand>) {
                connection.sessions.erase(command.session_id);
                if (const auto iterator = sessions.find(command.session_id); iterator != sessions.end()) {
                    iterator->second.connections.erase(std::string(connection_id));
                    if (!iterator->second.connections.empty()) {
                        static_cast<void>(broadcast_session_snapshot(iterator->second));
                    }
                    maybe_dispose(command.session_id);
                }
                static_cast<void>(broadcast_server_snapshot());
                return protocol::SuccessResponse{envelope.id, protocol::DetachResult{command.session_id}};
            } else {
                const auto session_id = command.session_id;
                if (!connection.sessions.contains(session_id)) {
                    return error_response(envelope.id, invalid_request(
                        "Connection is not attached to session " + session_id + "."));
                }
                const auto iterator = sessions.find(session_id);
                if (iterator == sessions.end() || iterator->second.terminal) {
                    return error_response(envelope.id, {
                        protocol::ProtocolErrorCode::NotFound, "Session is not live: " + session_id, nullptr});
                }
                auto& live = iterator->second;
                ++live.operations;
                Result<void> operated = [&]() {
                    if constexpr (std::is_same_v<T, protocol::PromptCommand>) {
                        return live.runtime->prompt(command.text);
                    } else if constexpr (std::is_same_v<T, protocol::SteerCommand>) {
                        return live.runtime->steer(command.text);
                    } else if constexpr (std::is_same_v<T, protocol::AbortCommand>) {
                        return live.runtime->abort();
                    } else if constexpr (std::is_same_v<T, protocol::SetModelCommand>) {
                        return live.runtime->set_model(command.model);
                    } else {
                        return live.runtime->set_thinking(command.thinking_level);
                    }
                }();
                --live.operations;
                if (!operated) return error_response(envelope.id, protocol_error(operated.error()));
                auto current = normalized_snapshot(live, connection_id);
                if (!current) return error_response(envelope.id, protocol_error(current.error()));
                static_cast<void>(broadcast_session_snapshot(live));
                protocol::CommandName name = protocol::CommandName::Abort;
                if constexpr (std::is_same_v<T, protocol::PromptCommand>) name = protocol::CommandName::Prompt;
                else if constexpr (std::is_same_v<T, protocol::SteerCommand>) name = protocol::CommandName::Steer;
                else if constexpr (std::is_same_v<T, protocol::SetModelCommand>) name = protocol::CommandName::SetModel;
                else if constexpr (std::is_same_v<T, protocol::SetThinkingCommand>) name = protocol::CommandName::SetThinking;
                return protocol::SuccessResponse{envelope.id, protocol::SessionResult{name, std::move(current.value())}};
            }
        }, envelope.request);
        return Result<std::vector<protocol::ServerMessage>>::success({response});
    }

    Result<std::vector<protocol::ServerMessage>> handle(
        std::string connection_id,
        protocol::ClientMessage message) {
        std::lock_guard lock(mutex);
        if (const auto* hello = std::get_if<protocol::ClientHello>(&message)) {
            if (connections.contains(connection_id)) {
                return Result<std::vector<protocol::ServerMessage>>::failure(make_error(
                    ErrorCategory::Validation, "duplicate_hello", "Connection already completed its handshake."));
            }
            if (hello->version != protocol::kProtocolVersion) {
                Connection rejected;
                rejected.stage = ConnectionStage::Rejected;
                connections.emplace(connection_id, std::move(rejected));
                return Result<std::vector<protocol::ServerMessage>>::success({protocol::ServerHelloError{
                    {protocol::ProtocolErrorCode::Version,
                     "Unsupported protocol version " + std::to_string(hello->version) + ".", nullptr}}});
            }
            auto snapshot = server_snapshot();
            if (!snapshot) return Result<std::vector<protocol::ServerMessage>>::failure(snapshot.error());
            connections.emplace(connection_id, Connection{});
            return Result<std::vector<protocol::ServerMessage>>::success({protocol::ServerHello{
                protocol::kProtocolVersion, std::move(connection_id), std::move(snapshot.value())}});
        }
        const auto connection = connections.find(connection_id);
        if (connection == connections.end() || connection->second.stage != ConnectionStage::Ready) {
            return Result<std::vector<protocol::ServerMessage>>::failure(make_error(
                ErrorCategory::Validation, "handshake_required", "Client hello must be the first message."));
        }
        return execute(connection_id, connection->second, std::get<protocol::RequestEnvelope>(std::move(message)));
    }

    std::vector<protocol::ServerMessage> drain(std::string_view connection_id) {
        std::lock_guard lock(mutex);
        const auto iterator = connections.find(connection_id);
        if (iterator == connections.end()) return {};
        std::vector<protocol::ServerMessage> result;
        result.reserve(iterator->second.outbound.size());
        while (!iterator->second.outbound.empty()) {
            result.push_back(std::move(iterator->second.outbound.front()));
            iterator->second.outbound.pop_front();
        }
        return result;
    }

    void disconnect(std::string_view connection_id) {
        std::lock_guard lock(mutex);
        const auto connection = connections.find(connection_id);
        if (connection == connections.end()) return;
        const auto attached = connection->second.sessions;
        connections.erase(connection);
        for (const auto& session_id : attached) {
            if (const auto live = sessions.find(session_id); live != sessions.end()) {
                live->second.connections.erase(std::string(connection_id));
                if (!live->second.connections.empty()) {
                    static_cast<void>(broadcast_session_snapshot(live->second));
                }
                maybe_dispose(session_id);
            }
        }
        static_cast<void>(broadcast_server_snapshot());
    }

    std::shared_ptr<ISessionService> service;
    std::string server_id;
    mutable std::recursive_mutex mutex;
    std::map<std::string, Connection, std::less<>> connections;
    std::map<std::string, LiveSession, std::less<>> sessions;
    std::uint64_t revision{0};
};

ProtocolServerCore::ProtocolServerCore(
    std::shared_ptr<ISessionService> service,
    std::string server_id)
    : impl_(std::make_unique<Impl>(std::move(service), std::move(server_id))) {}

ProtocolServerCore::~ProtocolServerCore() = default;

Result<std::vector<protocol::ServerMessage>> ProtocolServerCore::handle(
    std::string connection_id,
    protocol::ClientMessage message) {
    return impl_->handle(std::move(connection_id), std::move(message));
}

std::vector<protocol::ServerMessage> ProtocolServerCore::drain(std::string_view connection_id) {
    return impl_->drain(connection_id);
}

void ProtocolServerCore::disconnect(std::string_view connection_id) { impl_->disconnect(connection_id); }

std::size_t ProtocolServerCore::connection_count() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->connections.size();
}

std::size_t ProtocolServerCore::live_session_count() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->sessions.size();
}

}  // namespace runi::server
