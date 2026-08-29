#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "runi/server/protocol_server.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void require(const runi::Result<T>& result, const std::string& message) {
    if (!result) throw std::runtime_error(message + ": " + result.error().message);
}

class FakeRuntime final : public runi::server::ISessionRuntime {
public:
    explicit FakeRuntime(std::string id) {
        snapshot_.id = std::move(id);
        snapshot_.cwd = "D:/workspace";
        snapshot_.created_at = 1;
        snapshot_.updated_at = 1;
        snapshot_.model = {"faux", "model-a"};
        snapshot_.revision = 1;
    }

    runi::Result<runi::protocol::SessionSnapshot> snapshot() const override {
        return runi::Result<runi::protocol::SessionSnapshot>::success(snapshot_);
    }
    runi::protocol::SessionPhase phase() const noexcept override { return phase_; }
    runi::Result<void> prompt(std::string text) override {
        prompts.push_back(std::move(text));
        bump();
        return runi::Result<void>::success();
    }
    runi::Result<void> steer(std::string text) override {
        steers.push_back(std::move(text));
        bump();
        return runi::Result<void>::success();
    }
    runi::Result<void> abort() override {
        ++aborts;
        bump();
        return runi::Result<void>::success();
    }
    runi::Result<void> set_model(runi::protocol::ModelRef model) override {
        snapshot_.model = std::move(model);
        bump();
        return runi::Result<void>::success();
    }
    runi::Result<void> set_thinking(runi::ai::ThinkingLevel level) override {
        snapshot_.thinking_level = level;
        bump();
        return runi::Result<void>::success();
    }
    std::size_t subscribe(runi::server::RuntimeListener listener) override {
        const auto id = next_listener_++;
        listeners_.emplace(id, std::move(listener));
        return id;
    }
    void unsubscribe(std::size_t id) override { listeners_.erase(id); }
    runi::Result<void> dispose() override {
        disposed = true;
        return runi::Result<void>::success();
    }

    void emit_progress() {
        runi::server::RuntimeEvent event;
        event.kind = runi::server::RuntimeEventKind::Progress;
        event.progress = runi::JsonValue::Object{
            {"type", "assistant_delta"}, {"messageId", "assistant-1"}, {"contentIndex", 0},
            {"kind", "text"}, {"delta", "hello"}};
        for (const auto& [id, listener] : listeners_) {
            static_cast<void>(id);
            listener(event);
        }
    }

    std::vector<std::string> prompts;
    std::vector<std::string> steers;
    int aborts{0};
    bool disposed{false};

private:
    void bump() {
        ++snapshot_.revision;
        ++snapshot_.updated_at;
        for (const auto& [id, listener] : listeners_) {
            static_cast<void>(id);
            listener(runi::server::RuntimeEvent{runi::server::RuntimeEventKind::Snapshot, {}, std::nullopt});
        }
    }

    runi::protocol::SessionSnapshot snapshot_;
    runi::protocol::SessionPhase phase_{runi::protocol::SessionPhase::Idle};
    std::map<std::size_t, runi::server::RuntimeListener> listeners_;
    std::size_t next_listener_{1};
};

class FakeService final : public runi::server::ISessionService {
public:
    runi::Result<std::vector<runi::protocol::SessionMetadata>> list_sessions() override {
        std::vector<runi::protocol::SessionMetadata> result;
        for (const auto& [id, runtime] : sessions) {
            const auto current = runtime->snapshot().value();
            result.push_back({id, current.created_at, current.updated_at, std::nullopt,
                std::nullopt, current.cwd});
        }
        return runi::Result<std::vector<runi::protocol::SessionMetadata>>::success(std::move(result));
    }
    runi::Result<std::vector<runi::protocol::ModelMetadata>> list_models() override {
        runi::protocol::ModelMetadata model;
        model.provider = "faux";
        model.id = "model-a";
        model.name = "Model A";
        model.api = "faux";
        model.input = {"text"};
        model.context_window = 10'000;
        model.max_tokens = 1'000;
        model.supported_thinking_levels = {runi::ai::ThinkingLevel::Off};
        model.authenticated = true;
        return runi::Result<std::vector<runi::protocol::ModelMetadata>>::success({std::move(model)});
    }
    runi::Result<std::shared_ptr<runi::server::ISessionRuntime>> create_session(
        const runi::server::CreateSessionOptions& options) override {
        auto runtime = std::make_shared<FakeRuntime>(options.id);
        sessions[options.id] = runtime;
        last_created = runtime;
        return runi::Result<std::shared_ptr<runi::server::ISessionRuntime>>::success(runtime);
    }
    runi::Result<std::shared_ptr<runi::server::ISessionRuntime>> open_session(std::string_view id) override {
        const auto iterator = sessions.find(id);
        if (iterator == sessions.end()) return runi::Result<std::shared_ptr<runi::server::ISessionRuntime>>::failure(
            runi::make_error(runi::ErrorCategory::Persistence, "not_found", "missing session"));
        return runi::Result<std::shared_ptr<runi::server::ISessionRuntime>>::success(iterator->second);
    }

    std::map<std::string, std::shared_ptr<FakeRuntime>, std::less<>> sessions;
    std::shared_ptr<FakeRuntime> last_created;
};

runi::protocol::ServerHello hello(
    runi::server::ProtocolServerCore& server,
    std::string connection = "connection-1") {
    auto messages = server.handle(connection, runi::protocol::ClientHello{1});
    require(messages, "hello failed");
    require(messages.value().size() == 1 &&
            std::holds_alternative<runi::protocol::ServerHello>(messages.value().front()),
        "hello did not return a server snapshot");
    return std::get<runi::protocol::ServerHello>(messages.value().front());
}

runi::protocol::SuccessResponse success_response(
    runi::server::ProtocolServerCore& server,
    std::string_view connection,
    std::string id,
    runi::protocol::Command command) {
    auto messages = server.handle(std::string(connection),
        runi::protocol::RequestEnvelope{std::move(id), std::move(command)});
    require(messages, "server request failed");
    require(messages.value().size() == 1 &&
            std::holds_alternative<runi::protocol::SuccessResponse>(messages.value().front()),
        "request did not return a success response");
    return std::get<runi::protocol::SuccessResponse>(messages.value().front());
}

void test_handshake_and_version_rejection() {
    auto service = std::make_shared<FakeService>();
    runi::server::ProtocolServerCore server(service, "server-1");
    const auto handshake = hello(server);
    require(handshake.connection_id == "connection-1" && handshake.snapshot.server_id == "server-1",
        "handshake identity mismatch");

    auto rejected = server.handle("bad-version", runi::protocol::ClientHello{2});
    require(rejected && rejected.value().size() == 1 &&
            std::holds_alternative<runi::protocol::ServerHelloError>(rejected.value().front()),
        "unsupported version must receive hello_error");
    const auto error = std::get<runi::protocol::ServerHelloError>(rejected.value().front()).error;
    require(error.code == runi::protocol::ProtocolErrorCode::Version,
        "version rejection returned the wrong error code");
}

void test_session_command_lifecycle_and_broadcasts() {
    using namespace runi::protocol;
    auto service = std::make_shared<FakeService>();
    runi::server::ProtocolServerCore server(service, "server-1");
    hello(server, "one");
    hello(server, "two");

    auto created = success_response(server, "one", "create-1", CreateCommand{
        std::string("D:/workspace"), std::string("named"), ModelRef{"faux", "model-a"},
        runi::ai::ThinkingLevel::Off});
    const auto& created_result = std::get<SessionResult>(created.result);
    const auto session_id = created_result.session.id;
    require(created_result.command == CommandName::Create && created_result.session.attached &&
            created_result.session.locked && service->last_created,
        "create did not acquire and attach a live runtime");

    auto listed = success_response(server, "two", "list-1", ListCommand{});
    require(std::get<ListResult>(listed.result).sessions.size() == 1,
        "live session metadata missing from list");

    auto unattached = server.handle("two", RequestEnvelope{
        "prompt-unattached", PromptCommand{session_id, "forbidden"}});
    require(unattached && std::holds_alternative<ErrorResponse>(unattached.value().front()) &&
            std::get<ErrorResponse>(unattached.value().front()).error.code == ProtocolErrorCode::InvalidRequest,
        "unattached connection was allowed to mutate a session");

    auto attached = success_response(server, "two", "attach-1", AttachCommand{session_id});
    require(std::get<SessionResult>(attached.result).session.attached,
        "second connection did not attach to the live runtime");
    success_response(server, "one", "prompt-1", PromptCommand{session_id, "hello"});
    success_response(server, "one", "steer-1", SteerCommand{session_id, "adjust"});
    success_response(server, "one", "model-1", SetModelCommand{session_id, {"faux", "model-b"}});
    success_response(server, "one", "thinking-1", SetThinkingCommand{
        session_id, runi::ai::ThinkingLevel::High});
    success_response(server, "one", "abort-1", AbortCommand{session_id});
    require(service->last_created->prompts == std::vector<std::string>{"hello"} &&
            service->last_created->steers == std::vector<std::string>{"adjust"} &&
            service->last_created->aborts == 1,
        "session operations did not reach the runtime");

    service->last_created->emit_progress();
    const auto one_events = server.drain("one");
    const auto two_events = server.drain("two");
    const auto has_progress = [](const auto& messages) {
        return std::any_of(messages.begin(), messages.end(), [](const auto& message) {
            if (const auto* envelope = std::get_if<EventEnvelope>(&message)) {
                return std::holds_alternative<SessionProgressEvent>(envelope->event);
            }
            return false;
        });
    };
    require(has_progress(one_events) && has_progress(two_events),
        "runtime progress was not broadcast to every attachment");

    success_response(server, "one", "detach-1", DetachCommand{session_id});
    require(!service->last_created->disposed,
        "runtime was disposed while another connection remained attached");
    success_response(server, "two", "detach-2", DetachCommand{session_id});
    require(service->last_created->disposed && server.live_session_count() == 0,
        "final detach did not dispose the idle runtime");
}

void test_disconnect_releases_only_its_attachment() {
    using namespace runi::protocol;
    auto service = std::make_shared<FakeService>();
    runi::server::ProtocolServerCore server(service, "server-1");
    hello(server, "one");
    hello(server, "two");
    const auto created = success_response(server, "one", "create", CreateCommand{});
    const auto id = std::get<SessionResult>(created.result).session.id;
    success_response(server, "two", "attach", AttachCommand{id});
    server.disconnect("one");
    require(!service->last_created->disposed && server.live_session_count() == 1,
        "disconnect disposed a runtime still attached elsewhere");
    server.disconnect("two");
    require(service->last_created->disposed && server.connection_count() == 0,
        "last disconnect did not release server resources");
}

}  // namespace

int main() {
    try {
        test_handshake_and_version_rejection();
        test_session_command_lifecycle_and_broadcasts();
        test_disconnect_releases_only_its_attachment();
        std::cout << "Protocol server tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "Protocol server test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
