#include "runi/client/protocol_client.hpp"

#include <type_traits>
#include <utility>

namespace runi::client {
namespace {

protocol::CommandName command_name(const protocol::Command& command) {
    return std::visit([](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, protocol::ListCommand>) return protocol::CommandName::List;
        if constexpr (std::is_same_v<T, protocol::CreateCommand>) return protocol::CommandName::Create;
        if constexpr (std::is_same_v<T, protocol::AttachCommand>) return protocol::CommandName::Attach;
        if constexpr (std::is_same_v<T, protocol::DetachCommand>) return protocol::CommandName::Detach;
        if constexpr (std::is_same_v<T, protocol::PromptCommand>) return protocol::CommandName::Prompt;
        if constexpr (std::is_same_v<T, protocol::SteerCommand>) return protocol::CommandName::Steer;
        if constexpr (std::is_same_v<T, protocol::AbortCommand>) return protocol::CommandName::Abort;
        if constexpr (std::is_same_v<T, protocol::SetModelCommand>) return protocol::CommandName::SetModel;
        return protocol::CommandName::SetThinking;
    }, command);
}

protocol::CommandName result_name(const protocol::CommandResult& result) {
    return std::visit([](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, protocol::ListResult>) {
            return protocol::CommandName::List;
        } else if constexpr (std::is_same_v<T, protocol::DetachResult>) {
            return protocol::CommandName::Detach;
        } else {
            return value.command;
        }
    }, result);
}

Error server_error(const protocol::ProtocolError& value) {
    ErrorCategory category = ErrorCategory::Internal;
    if (value.code == protocol::ProtocolErrorCode::InvalidRequest) category = ErrorCategory::Validation;
    if (value.code == protocol::ProtocolErrorCode::Busy ||
        value.code == protocol::ProtocolErrorCode::SessionLocked) category = ErrorCategory::PolicyDenied;
    return make_error(category, std::string(protocol::to_string(value.code)), value.message, false, value.details);
}

}  // namespace

Result<RequestTicket> RequestTracker::begin(protocol::Command command) {
    std::lock_guard lock(mutex_);
    if (failure_) return Result<RequestTicket>::failure(*failure_);
    const auto id = "request-" + std::to_string(++sequence_);
    auto promise = std::make_shared<std::promise<Result<protocol::CommandResult>>>();
    auto completion = promise->get_future().share();
    const auto expected = command_name(command);
    protocol::RequestEnvelope envelope{id, std::move(command)};
    pending_.emplace(id, Pending{expected, std::move(promise)});
    return Result<RequestTicket>::success(RequestTicket{id, std::move(envelope), std::move(completion)});
}

Result<void> RequestTracker::accept(protocol::SuccessResponse response) {
    std::unique_lock lock(mutex_);
    const auto iterator = pending_.find(response.id);
    if (iterator == pending_.end()) {
        lock.unlock();
        return fail_unknown(response.id);
    }
    const auto actual = result_name(response.result);
    if (iterator->second.expected != actual) {
        const auto error = make_error(
            ErrorCategory::Validation,
            "protocol_response_mismatch",
            "Response command " + std::string(protocol::to_string(actual)) + " does not match " +
                std::string(protocol::to_string(iterator->second.expected)) + ".");
        lock.unlock();
        fail(error);
        return Result<void>::failure(error);
    }
    auto promise = iterator->second.promise;
    pending_.erase(iterator);
    lock.unlock();
    promise->set_value(Result<protocol::CommandResult>::success(std::move(response.result)));
    return Result<void>::success();
}

Result<void> RequestTracker::accept(protocol::ErrorResponse response) {
    std::unique_lock lock(mutex_);
    const auto iterator = pending_.find(response.id);
    if (iterator == pending_.end()) {
        lock.unlock();
        return fail_unknown(response.id);
    }
    auto promise = iterator->second.promise;
    pending_.erase(iterator);
    lock.unlock();
    promise->set_value(Result<protocol::CommandResult>::failure(server_error(response.error)));
    return Result<void>::success();
}

void RequestTracker::fail(Error error) {
    std::map<std::string, Pending, std::less<>> pending;
    {
        std::lock_guard lock(mutex_);
        if (failure_) return;
        failure_ = error;
        pending.swap(pending_);
    }
    for (auto& [id, request] : pending) {
        static_cast<void>(id);
        request.promise->set_value(Result<protocol::CommandResult>::failure(error));
    }
}

void RequestTracker::reset() {
    fail(make_error(
        ErrorCategory::ModelTransport,
        "client_reconnected",
        "Pending request was replaced by a new connection."));
    std::lock_guard lock(mutex_);
    failure_.reset();
}

std::size_t RequestTracker::pending_count() const {
    std::lock_guard lock(mutex_);
    return pending_.size();
}

bool RequestTracker::failed() const {
    std::lock_guard lock(mutex_);
    return failure_.has_value();
}

Result<void> RequestTracker::fail_unknown(std::string_view id) {
    const auto error = make_error(
        ErrorCategory::Validation,
        "protocol_unknown_response",
        "Received response for unknown request " + std::string(id) + ".");
    fail(error);
    return Result<void>::failure(error);
}

std::optional<protocol::ServerSnapshot> ClientState::server_snapshot() const {
    std::lock_guard lock(mutex_);
    return server_;
}

std::optional<protocol::SessionSnapshot> ClientState::session_snapshot(std::string_view id) const {
    std::lock_guard lock(mutex_);
    const auto iterator = sessions_.find(id);
    return iterator == sessions_.end() ? std::nullopt : std::optional(iterator->second);
}

bool ClientState::is_attached(std::string_view id) const {
    std::lock_guard lock(mutex_);
    return attached_.contains(id);
}

void ClientState::apply_server_snapshot(protocol::ServerSnapshot snapshot) {
    std::lock_guard lock(mutex_);
    if (server_ && snapshot.revision < server_->revision) return;
    server_ = std::move(snapshot);
}

void ClientState::apply_session_snapshot(protocol::SessionSnapshot snapshot, bool force) {
    std::lock_guard lock(mutex_);
    const auto current = sessions_.find(snapshot.id);
    if (!force && current != sessions_.end() && snapshot.revision < current->second.revision) return;
    const auto id = snapshot.id;
    if (snapshot.attached) attached_.insert(id);
    else attached_.erase(id);
    sessions_[id] = std::move(snapshot);
}

void ClientState::apply_result(const protocol::CommandResult& result) {
    std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, protocol::SessionResult>) {
            apply_session_snapshot(value.session);
        } else if constexpr (std::is_same_v<T, protocol::DetachResult>) {
            std::lock_guard lock(mutex_);
            attached_.erase(value.session_id);
            const auto iterator = sessions_.find(value.session_id);
            if (iterator != sessions_.end()) iterator->second.attached = false;
        }
    }, result);
}

Result<void> ClientState::apply_event(const protocol::ServerEvent& event) {
    std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, protocol::ServerSnapshotEvent>) {
            apply_server_snapshot(value.snapshot);
        } else if constexpr (std::is_same_v<T, protocol::SessionSnapshotEvent>) {
            apply_session_snapshot(value.snapshot);
        } else if constexpr (std::is_same_v<T, protocol::SessionRemovedEvent>) {
            std::lock_guard lock(mutex_);
            sessions_.erase(value.session_id);
            attached_.erase(value.session_id);
        } else {
            // Progress is intentionally transient and never reduced into the
            // authoritative session snapshot.
        }
    }, event);
    return Result<void>::success();
}

void ClientState::on_disconnect() {
    std::lock_guard lock(mutex_);
    server_.reset();
    sessions_.clear();
    attached_.clear();
}

}  // namespace runi::client
