#include "runi/client/connection.hpp"

#include <mutex>
#include <optional>
#include <utility>

namespace runi::client {
namespace {

Error protocol_server_error(const protocol::ProtocolError& value) {
    ErrorCategory category = ErrorCategory::Internal;
    if (value.code == protocol::ProtocolErrorCode::InvalidRequest) category = ErrorCategory::Validation;
    if (value.code == protocol::ProtocolErrorCode::Busy ||
        value.code == protocol::ProtocolErrorCode::SessionLocked) category = ErrorCategory::PolicyDenied;
    return make_error(category, std::string(protocol::to_string(value.code)), value.message, false, value.details);
}

std::shared_future<Result<protocol::ServerSnapshot>> failed_handshake(Error error) {
    std::promise<Result<protocol::ServerSnapshot>> promise;
    promise.set_value(Result<protocol::ServerSnapshot>::failure(std::move(error)));
    return promise.get_future().share();
}

}  // namespace

struct ProtocolConnection::Impl {
    Impl(ByteTransportFactory factory_value, protocol::CborLimits limits_value)
        : factory(std::move(factory_value)), limits(limits_value), decoder(limits_value) {}

    std::shared_future<Result<protocol::ServerSnapshot>> connect(
        const std::shared_ptr<ProtocolConnection>& owner) {
        {
            std::lock_guard lock(mutex);
            if (connection_state != ConnectionState::Disconnected) {
                return failed_handshake(make_error(
                    ErrorCategory::Validation,
                    "connection_state",
                    "Protocol connection is already active."));
            }
            connection_state = ConnectionState::Connecting;
            decoder.reset();
            tracker.reset();
            authoritative.on_disconnect();
            connection_identifier.clear();
            handshake = std::make_shared<std::promise<Result<protocol::ServerSnapshot>>>();
            handshake_future = handshake->get_future().share();
        }
        const std::weak_ptr<ProtocolConnection> weak = owner;
        ByteTransportHandlers handlers;
        handlers.on_data = [weak](std::span<const std::uint8_t> bytes) {
            if (const auto self = weak.lock()) self->impl_->on_data(bytes);
        };
        handlers.on_close = [weak]() {
            if (const auto self = weak.lock()) self->impl_->on_close();
        };
        handlers.on_error = [weak](Error error) {
            if (const auto self = weak.lock()) self->impl_->fail(std::move(error));
        };
        auto opened = factory(std::move(handlers));
        if (!opened) {
            fail(opened.error());
            return handshake_future;
        }
        {
            std::lock_guard lock(mutex);
            if (connection_state != ConnectionState::Connecting) {
                opened.value()->close();
                return handshake_future;
            }
            transport = std::move(opened.value());
        }
        auto hello = protocol::encode_client_message(protocol::ClientHello{protocol::kProtocolVersion}, limits);
        if (!hello) {
            fail(hello.error());
            return handshake_future;
        }
        const auto active_transport = transport_copy();
        auto sent = active_transport->send(hello.value());
        if (!sent) fail(sent.error());
        return handshake_future;
    }

    Result<RequestTicket> request(protocol::Command command) {
        std::shared_ptr<IByteTransport> active_transport;
        {
            std::lock_guard lock(mutex);
            if (connection_state != ConnectionState::Connected || !transport) {
                return Result<RequestTicket>::failure(make_error(
                    ErrorCategory::ModelTransport,
                    "client_disconnected",
                    "Protocol client is not connected."));
            }
            active_transport = transport;
        }
        auto ticket = tracker.begin(std::move(command));
        if (!ticket) return ticket;
        auto frame = protocol::encode_client_message(ticket.value().envelope, limits);
        if (!frame) {
            fail(frame.error());
            return Result<RequestTicket>::failure(frame.error());
        }
        auto sent = active_transport->send(frame.value());
        if (!sent) fail(sent.error());
        return ticket;
    }

    void on_data(std::span<const std::uint8_t> bytes) {
        std::lock_guard lock(mutex);
        if (connection_state == ConnectionState::Disconnected) return;
        auto messages = decoder.push(bytes);
        if (!messages) {
            fail_locked(messages.error());
            return;
        }
        for (auto& message : messages.value()) {
            if (connection_state == ConnectionState::Disconnected) return;
            if (connection_state == ConnectionState::Connecting) {
                if (const auto* hello_error = std::get_if<protocol::ServerHelloError>(&message)) {
                    fail_locked(protocol_server_error(hello_error->error));
                    return;
                }
                const auto* hello = std::get_if<protocol::ServerHello>(&message);
                if (hello == nullptr) {
                    fail_locked(make_error(
                        ErrorCategory::Validation,
                        "protocol_handshake",
                        "Expected server hello as the first message."));
                    return;
                }
                authoritative.apply_server_snapshot(hello->snapshot);
                connection_identifier = hello->connection_id;
                connection_state = ConnectionState::Connected;
                auto current_handshake = std::move(handshake);
                if (current_handshake) {
                    current_handshake->set_value(Result<protocol::ServerSnapshot>::success(hello->snapshot));
                }
                continue;
            }
            if (std::holds_alternative<protocol::ServerHello>(message) ||
                std::holds_alternative<protocol::ServerHelloError>(message)) {
                fail_locked(make_error(
                    ErrorCategory::Validation,
                    "protocol_handshake",
                    "Unexpected handshake message after connection."));
                return;
            }
            if (auto* response = std::get_if<protocol::SuccessResponse>(&message)) {
                authoritative.apply_result(response->result);
                auto accepted = tracker.accept(std::move(*response));
                if (!accepted) {
                    fail_locked(accepted.error());
                    return;
                }
            } else if (auto* error_response = std::get_if<protocol::ErrorResponse>(&message)) {
                auto accepted = tracker.accept(std::move(*error_response));
                if (!accepted) {
                    fail_locked(accepted.error());
                    return;
                }
            } else if (const auto* event = std::get_if<protocol::EventEnvelope>(&message)) {
                auto applied = authoritative.apply_event(event->event);
                if (!applied) {
                    fail_locked(applied.error());
                    return;
                }
            }
        }
    }

    void on_close() {
        std::lock_guard lock(mutex);
        if (connection_state == ConnectionState::Disconnected) return;
        const auto finished = decoder.finish();
        if (!finished) {
            fail_locked(finished.error());
        } else {
            fail_locked(make_error(
                ErrorCategory::ModelTransport,
                "transport_closed",
                "Byte transport closed."));
        }
    }

    void fail(Error error) {
        std::lock_guard lock(mutex);
        fail_locked(std::move(error));
    }

    void fail_locked(Error error) {
        if (connection_state == ConnectionState::Disconnected) return;
        connection_state = ConnectionState::Disconnected;
        auto active_transport = std::move(transport);
        auto current_handshake = std::move(handshake);
        connection_identifier.clear();
        authoritative.on_disconnect();
        tracker.fail(error);
        if (current_handshake) {
            current_handshake->set_value(Result<protocol::ServerSnapshot>::failure(error));
        }
        if (active_transport) active_transport->close();
    }

    std::shared_ptr<IByteTransport> transport_copy() const {
        std::lock_guard lock(mutex);
        return transport;
    }

    ByteTransportFactory factory;
    protocol::CborLimits limits;
    mutable std::recursive_mutex mutex;
    ConnectionState connection_state{ConnectionState::Disconnected};
    std::shared_ptr<IByteTransport> transport;
    protocol::ServerMessageDecoder decoder;
    std::shared_ptr<std::promise<Result<protocol::ServerSnapshot>>> handshake;
    std::shared_future<Result<protocol::ServerSnapshot>> handshake_future;
    std::string connection_identifier;
    RequestTracker tracker;
    ClientState authoritative;
};

std::shared_ptr<ProtocolConnection> ProtocolConnection::create(
    ByteTransportFactory factory,
    protocol::CborLimits limits) {
    return std::shared_ptr<ProtocolConnection>(new ProtocolConnection(std::move(factory), limits));
}

ProtocolConnection::ProtocolConnection(ByteTransportFactory factory, protocol::CborLimits limits)
    : impl_(std::make_unique<Impl>(std::move(factory), limits)) {}

ProtocolConnection::~ProtocolConnection() { disconnect(); }

std::shared_future<Result<protocol::ServerSnapshot>> ProtocolConnection::connect() {
    return impl_->connect(shared_from_this());
}

Result<RequestTicket> ProtocolConnection::request(protocol::Command command) {
    return impl_->request(std::move(command));
}

void ProtocolConnection::disconnect() {
    impl_->fail(make_error(
        ErrorCategory::ModelTransport,
        "client_disconnected",
        "Client disconnected."));
}

ConnectionState ProtocolConnection::state() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->connection_state;
}

std::string ProtocolConnection::connection_id() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->connection_identifier;
}

const ClientState& ProtocolConnection::client_state() const noexcept { return impl_->authoritative; }

}  // namespace runi::client
