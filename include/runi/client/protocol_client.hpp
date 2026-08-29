#pragma once

#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#include "runi/protocol/messages.hpp"

namespace runi::client {

struct RequestTicket {
    std::string id;
    protocol::RequestEnvelope envelope;
    std::shared_future<Result<protocol::CommandResult>> completion;
};

class RequestTracker {
public:
    [[nodiscard]] Result<RequestTicket> begin(protocol::Command command);
    [[nodiscard]] Result<void> accept(protocol::SuccessResponse response);
    [[nodiscard]] Result<void> accept(protocol::ErrorResponse response);
    void fail(Error error);
    void reset();

    [[nodiscard]] std::size_t pending_count() const;
    [[nodiscard]] bool failed() const;

private:
    struct Pending {
        protocol::CommandName expected{protocol::CommandName::List};
        std::shared_ptr<std::promise<Result<protocol::CommandResult>>> promise;
    };

    [[nodiscard]] Result<void> fail_unknown(std::string_view id);

    mutable std::mutex mutex_;
    std::map<std::string, Pending, std::less<>> pending_;
    std::uint64_t sequence_{0};
    std::optional<Error> failure_;
};

class ClientState {
public:
    [[nodiscard]] std::optional<protocol::ServerSnapshot> server_snapshot() const;
    [[nodiscard]] std::optional<protocol::SessionSnapshot> session_snapshot(std::string_view id) const;
    [[nodiscard]] bool is_attached(std::string_view id) const;

    void apply_server_snapshot(protocol::ServerSnapshot snapshot);
    void apply_session_snapshot(protocol::SessionSnapshot snapshot, bool force = false);
    void apply_result(const protocol::CommandResult& result);
    [[nodiscard]] Result<void> apply_event(const protocol::ServerEvent& event);
    void on_disconnect();

private:
    mutable std::mutex mutex_;
    std::optional<protocol::ServerSnapshot> server_;
    std::map<std::string, protocol::SessionSnapshot, std::less<>> sessions_;
    std::set<std::string, std::less<>> attached_;
};

}  // namespace runi::client
