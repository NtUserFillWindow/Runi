#include "runi/client/session_lease.hpp"

#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

namespace runi::client {

struct SessionLease::Token {
    std::string session_id;
    SessionLeaseMode mode{SessionLeaseMode::Shared};
    std::uint64_t id{0};
    std::atomic<SessionLeaseState> state{SessionLeaseState::Active};
};

struct SessionLease::SharedState {
    struct Ownership {
        std::optional<std::uint64_t> exclusive;
        std::set<std::uint64_t> shared;
        std::map<std::uint64_t, std::weak_ptr<Token>> tokens;
    };

    mutable std::mutex mutex;
    std::map<std::string, Ownership, std::less<>> ownership;
    std::uint64_t next_id{1};
};

namespace {

void release_token(
    const std::shared_ptr<SessionLease::SharedState>& state,
    const std::shared_ptr<SessionLease::Token>& token,
    SessionLeaseState terminal) noexcept {
    if (!state || !token) return;
    auto expected = SessionLeaseState::Active;
    if (!token->state.compare_exchange_strong(expected, terminal)) return;
    std::lock_guard lock(state->mutex);
    const auto iterator = state->ownership.find(token->session_id);
    if (iterator == state->ownership.end()) return;
    if (iterator->second.exclusive == token->id) iterator->second.exclusive.reset();
    iterator->second.shared.erase(token->id);
    iterator->second.tokens.erase(token->id);
    if (!iterator->second.exclusive && iterator->second.shared.empty()) {
        state->ownership.erase(iterator);
    }
}

}  // namespace

SessionLease::SessionLease(std::shared_ptr<SharedState> state, std::shared_ptr<Token> token)
    : state_(std::move(state)), token_(std::move(token)) {}

SessionLease::SessionLease(SessionLease&& other) noexcept
    : state_(std::move(other.state_)), token_(std::move(other.token_)) {}

SessionLease& SessionLease::operator=(SessionLease&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::move(other.state_);
        token_ = std::move(other.token_);
    }
    return *this;
}

SessionLease::~SessionLease() { release(); }

std::string_view SessionLease::session_id() const noexcept {
    return token_ ? std::string_view(token_->session_id) : std::string_view{};
}

SessionLeaseMode SessionLease::mode() const noexcept {
    return token_ ? token_->mode : SessionLeaseMode::Shared;
}

SessionLeaseState SessionLease::state() const noexcept {
    return token_ ? token_->state.load() : SessionLeaseState::Released;
}

bool SessionLease::active() const noexcept { return state() == SessionLeaseState::Active; }

void SessionLease::release() noexcept {
    release_token(state_, token_, SessionLeaseState::Released);
}

SessionLeaseManager::SessionLeaseManager() : state_(std::make_shared<SessionLease::SharedState>()) {}

Result<SessionLease> SessionLeaseManager::acquire(std::string session_id, SessionLeaseMode mode) {
    if (session_id.empty()) return Result<SessionLease>::failure(make_error(
        ErrorCategory::Validation, "invalid_session_id", "Session ID must not be empty."));
    std::lock_guard lock(state_->mutex);
    auto& owner = state_->ownership[session_id];
    if (mode == SessionLeaseMode::Exclusive && (owner.exclusive || !owner.shared.empty())) {
        return Result<SessionLease>::failure(make_error(
            ErrorCategory::PolicyDenied, "session_ownership",
            "Session " + session_id + " already has an active lease."));
    }
    if (mode == SessionLeaseMode::Shared && owner.exclusive) {
        return Result<SessionLease>::failure(make_error(
            ErrorCategory::PolicyDenied, "session_ownership",
            "Session " + session_id + " has an exclusive lease."));
    }
    auto token = std::make_shared<SessionLease::Token>();
    token->session_id = std::move(session_id);
    token->mode = mode;
    token->id = state_->next_id++;
    if (mode == SessionLeaseMode::Exclusive) owner.exclusive = token->id;
    else owner.shared.insert(token->id);
    owner.tokens[token->id] = token;
    return Result<SessionLease>::success(SessionLease(state_, std::move(token)));
}

void SessionLeaseManager::invalidate(std::string_view session_id) noexcept {
    std::lock_guard lock(state_->mutex);
    const auto iterator = state_->ownership.find(session_id);
    if (iterator == state_->ownership.end()) return;
    for (const auto& [id, weak] : iterator->second.tokens) {
        static_cast<void>(id);
        if (const auto token = weak.lock()) token->state.store(SessionLeaseState::Invalidated);
    }
    state_->ownership.erase(iterator);
}

void SessionLeaseManager::invalidate_all() noexcept {
    std::lock_guard lock(state_->mutex);
    for (const auto& [session_id, owner] : state_->ownership) {
        static_cast<void>(session_id);
        for (const auto& [id, weak] : owner.tokens) {
            static_cast<void>(id);
            if (const auto token = weak.lock()) token->state.store(SessionLeaseState::Invalidated);
        }
    }
    state_->ownership.clear();
}

std::size_t SessionLeaseManager::active_count(std::string_view session_id) const noexcept {
    std::lock_guard lock(state_->mutex);
    const auto iterator = state_->ownership.find(session_id);
    if (iterator == state_->ownership.end()) return 0;
    return iterator->second.shared.size() + (iterator->second.exclusive ? 1U : 0U);
}

}  // namespace runi::client
