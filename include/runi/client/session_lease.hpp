#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "runi/core/result.hpp"

namespace runi::client {

enum class SessionLeaseMode { Shared, Exclusive };
enum class SessionLeaseState { Active, Released, Invalidated };

class SessionLeaseManager;

class SessionLease {
public:
    struct SharedState;
    struct Token;

    SessionLease(const SessionLease&) = delete;
    SessionLease& operator=(const SessionLease&) = delete;
    SessionLease(SessionLease&& other) noexcept;
    SessionLease& operator=(SessionLease&& other) noexcept;
    ~SessionLease();

    [[nodiscard]] std::string_view session_id() const noexcept;
    [[nodiscard]] SessionLeaseMode mode() const noexcept;
    [[nodiscard]] SessionLeaseState state() const noexcept;
    [[nodiscard]] bool active() const noexcept;
    void release() noexcept;

private:
    SessionLease(std::shared_ptr<SharedState> state, std::shared_ptr<Token> token);

    std::shared_ptr<SharedState> state_;
    std::shared_ptr<Token> token_;
    friend class SessionLeaseManager;
};

class SessionLeaseManager {
public:
    SessionLeaseManager();
    [[nodiscard]] Result<SessionLease> acquire(std::string session_id, SessionLeaseMode mode);
    void invalidate(std::string_view session_id) noexcept;
    void invalidate_all() noexcept;
    [[nodiscard]] std::size_t active_count(std::string_view session_id) const noexcept;

private:
    std::shared_ptr<SessionLease::SharedState> state_;
};

}  // namespace runi::client
