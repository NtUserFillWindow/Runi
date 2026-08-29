#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "runi/client/connection.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

runi::protocol::SessionSnapshot session_snapshot(std::uint64_t revision = 1) {
    runi::protocol::SessionSnapshot value;
    value.id = "session-1";
    value.cwd = "D:/workspace";
    value.created_at = 1;
    value.updated_at = revision;
    value.model = {"faux", "model-a"};
    value.attached = true;
    value.locked = true;
    value.revision = revision;
    return value;
}

runi::protocol::ServerSnapshot server_snapshot(std::uint64_t revision = 0) {
    runi::protocol::ServerSnapshot value;
    value.server_id = "server-1";
    value.revision = revision;
    return value;
}

class ScriptedTransport final : public runi::client::IByteTransport {
public:
    explicit ScriptedTransport(runi::client::ByteTransportHandlers handlers)
        : handlers_(std::move(handlers)) {}

    runi::Result<void> send(std::span<const std::uint8_t> chunk) override {
        const auto decoded = decoder_.push(chunk);
        if (!decoded) return runi::Result<void>::failure(decoded.error());
        std::lock_guard lock(mutex_);
        sent_.insert(sent_.end(), decoded.value().begin(), decoded.value().end());
        return runi::Result<void>::success();
    }

    void close() noexcept override { closed_ = true; }

    std::vector<runi::protocol::ClientMessage> take_sent() {
        std::lock_guard lock(mutex_);
        auto result = std::move(sent_);
        sent_.clear();
        return result;
    }

    void deliver(const runi::protocol::ServerMessage& message, bool fragmented = false) {
        auto frame = runi::protocol::encode_server_message(message);
        if (!frame) throw std::runtime_error(frame.error().message);
        if (fragmented) {
            for (const auto byte : frame.value()) handlers_.on_data(std::span<const std::uint8_t>(&byte, 1));
        } else {
            handlers_.on_data(frame.value());
        }
    }

    void remote_close() { handlers_.on_close(); }
    void remote_error(std::string message) {
        handlers_.on_error(runi::make_error(
            runi::ErrorCategory::ModelTransport, "transport_error", std::move(message)));
    }
    [[nodiscard]] bool closed() const noexcept { return closed_; }

private:
    runi::client::ByteTransportHandlers handlers_;
    runi::protocol::ClientMessageDecoder decoder_;
    std::mutex mutex_;
    std::vector<runi::protocol::ClientMessage> sent_;
    bool closed_{false};
};

struct Fixture {
    std::shared_ptr<ScriptedTransport> transport;
    std::shared_ptr<runi::client::ProtocolConnection> connection;

    Fixture() {
        connection = runi::client::ProtocolConnection::create(
            [&](runi::client::ByteTransportHandlers handlers)
                -> runi::Result<std::shared_ptr<runi::client::IByteTransport>> {
                transport = std::make_shared<ScriptedTransport>(std::move(handlers));
                return runi::Result<std::shared_ptr<runi::client::IByteTransport>>::success(transport);
            });
    }

    void connect(bool fragmented = true) {
        auto future = connection->connect();
        const auto sent = transport->take_sent();
        require(sent.size() == 1 && std::holds_alternative<runi::protocol::ClientHello>(sent.front()),
            "client hello was not the first frame");
        transport->deliver(runi::protocol::ServerHello{
            1, "connection-1", server_snapshot()}, fragmented);
        const auto connected = future.get();
        require(connected && connected.value().server_id == "server-1",
            "server hello did not complete connection");
    }
};

void test_fragmented_handshake_and_out_of_order_responses() {
    using namespace runi::protocol;
    Fixture fixture;
    fixture.connect();
    require(fixture.connection->state() == runi::client::ConnectionState::Connected,
        "connection state did not become connected");

    auto listed = fixture.connection->request(ListCommand{});
    auto attached = fixture.connection->request(AttachCommand{"session-1"});
    require(listed && attached, "connected client rejected requests");
    const auto sent = fixture.transport->take_sent();
    require(sent.size() == 2, "requests were not sent to the byte transport");

    fixture.transport->deliver(SuccessResponse{
        attached.value().id, SessionResult{CommandName::Attach, session_snapshot()}}, true);
    fixture.transport->deliver(SuccessResponse{
        listed.value().id, ListResult{{}}});
    auto list_result = listed.value().completion.get();
    auto attach_result = attached.value().completion.get();
    require(list_result && std::holds_alternative<ListResult>(list_result.value()),
        "out-of-order list response correlation failed");
    require(attach_result && std::holds_alternative<SessionResult>(attach_result.value()),
        "out-of-order attach response correlation failed");
    require(fixture.connection->client_state().is_attached("session-1"),
        "successful attach response was not reduced into client state");
}

void test_progress_is_transient_and_newer_snapshot_wins() {
    using namespace runi::protocol;
    Fixture fixture;
    fixture.connect(false);
    fixture.transport->deliver(EventEnvelope{SessionSnapshotEvent{session_snapshot(2)}});
    fixture.transport->deliver(EventEnvelope{SessionProgressEvent{"session-1", runi::JsonValue::Object{
        {"type", "assistant_delta"}, {"messageId", "assistant-1"}, {"contentIndex", 0},
        {"kind", "text"}, {"delta", "x"}}}});
    require(fixture.connection->client_state().session_snapshot("session-1")->revision == 2,
        "progress event changed authoritative state");
    fixture.transport->deliver(EventEnvelope{SessionSnapshotEvent{session_snapshot(4)}});
    fixture.transport->deliver(EventEnvelope{SessionSnapshotEvent{session_snapshot(3)}});
    require(fixture.connection->client_state().session_snapshot("session-1")->revision == 4,
        "stale session event replaced a newer snapshot");
}

void test_protocol_failure_and_disconnect_settle_pending_requests() {
    using namespace runi::protocol;
    Fixture fixture;
    fixture.connect(false);
    auto listed = fixture.connection->request(ListCommand{});
    fixture.transport->take_sent();
    fixture.transport->deliver(SuccessResponse{
        listed.value().id, SessionResult{CommandName::Attach, session_snapshot()}});
    const auto mismatch = listed.value().completion.get();
    require(!mismatch && mismatch.error().code == "protocol_response_mismatch" &&
            fixture.connection->state() == runi::client::ConnectionState::Disconnected &&
            fixture.transport->closed(),
        "response mismatch did not fail and close the connection");

    Fixture closed;
    closed.connect(false);
    auto pending = closed.connection->request(ListCommand{});
    closed.transport->take_sent();
    closed.transport->remote_close();
    const auto failed = pending.value().completion.get();
    require(!failed && failed.error().code == "transport_closed" &&
            closed.connection->state() == runi::client::ConnectionState::Disconnected &&
            !closed.connection->client_state().server_snapshot(),
        "transport close left request or state alive");
}

void test_handshake_contract_rejects_non_hello() {
    Fixture fixture;
    auto future = fixture.connection->connect();
    fixture.transport->take_sent();
    fixture.transport->deliver(runi::protocol::EventEnvelope{
        runi::protocol::ServerSnapshotEvent{server_snapshot()}});
    const auto failed = future.get();
    require(!failed && failed.error().code == "protocol_handshake" && fixture.transport->closed(),
        "non-hello first server message did not fail the handshake");
}

}  // namespace

int main() {
    try {
        test_fragmented_handshake_and_out_of_order_responses();
        test_progress_is_transient_and_newer_snapshot_wins();
        test_protocol_failure_and_disconnect_settle_pending_requests();
        test_handshake_contract_rejects_non_hello();
        std::cout << "Protocol connection tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "Protocol connection test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
