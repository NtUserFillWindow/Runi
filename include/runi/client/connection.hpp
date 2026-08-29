#pragma once

#include <functional>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "runi/client/protocol_client.hpp"

namespace runi::client {

class IByteTransport {
public:
    virtual ~IByteTransport() = default;
    [[nodiscard]] virtual Result<void> send(std::span<const std::uint8_t> chunk) = 0;
    virtual void close() noexcept = 0;
};

struct ByteTransportHandlers {
    std::function<void(std::span<const std::uint8_t>)> on_data;
    std::function<void()> on_close;
    std::function<void(Error)> on_error;
};

using ByteTransportFactory = std::function<Result<std::shared_ptr<IByteTransport>>(ByteTransportHandlers)>;

enum class ConnectionState { Disconnected, Connecting, Connected };

class ProtocolConnection final : public std::enable_shared_from_this<ProtocolConnection> {
public:
    [[nodiscard]] static std::shared_ptr<ProtocolConnection> create(
        ByteTransportFactory factory,
        protocol::CborLimits limits = {});
    ~ProtocolConnection();

    ProtocolConnection(const ProtocolConnection&) = delete;
    ProtocolConnection& operator=(const ProtocolConnection&) = delete;

    [[nodiscard]] std::shared_future<Result<protocol::ServerSnapshot>> connect();
    [[nodiscard]] Result<RequestTicket> request(protocol::Command command);
    void disconnect();

    [[nodiscard]] ConnectionState state() const;
    [[nodiscard]] std::string connection_id() const;
    [[nodiscard]] const ClientState& client_state() const noexcept;

private:
    ProtocolConnection(ByteTransportFactory factory, protocol::CborLimits limits);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace runi::client
