#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

#include "runi/client/session_lease.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

}  // namespace

int main() {
    try {
        runi::client::SessionLeaseManager leases;
        auto shared_one = leases.acquire("session-a", runi::client::SessionLeaseMode::Shared);
        auto shared_two = leases.acquire("session-a", runi::client::SessionLeaseMode::Shared);
        require(shared_one && shared_two && leases.active_count("session-a") == 2,
            "shared acquisition mismatch");
        auto blocked_exclusive = leases.acquire("session-a", runi::client::SessionLeaseMode::Exclusive);
        require(!blocked_exclusive && blocked_exclusive.error().code == "session_ownership",
            "exclusive acquisition must fail while shared leases exist");
        shared_one.value().release();
        shared_two.value().release();
        auto exclusive = leases.acquire("session-a", runi::client::SessionLeaseMode::Exclusive);
        require(exclusive && exclusive.value().active(), "exclusive acquisition failed");
        auto blocked_shared = leases.acquire("session-a", runi::client::SessionLeaseMode::Shared);
        require(!blocked_shared, "shared acquisition must fail while exclusive lease exists");
        leases.invalidate("session-a");
        require(exclusive.value().state() == runi::client::SessionLeaseState::Invalidated &&
                leases.active_count("session-a") == 0,
            "lease invalidation mismatch");
        auto replacement = leases.acquire("session-a", runi::client::SessionLeaseMode::Exclusive);
        require(replacement.has_value(), "session must be acquirable after invalidation");
        auto moved = std::move(replacement.value());
        require(moved.active() && !replacement.value().active(), "move ownership mismatch");
        std::cout << "Session lease tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "Session lease test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
