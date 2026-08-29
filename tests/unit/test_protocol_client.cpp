#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>

#include "runi/client/protocol_client.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

runi::protocol::SessionSnapshot snapshot(
    std::uint64_t revision,
    bool attached = true,
    runi::ai::ThinkingLevel thinking = runi::ai::ThinkingLevel::Off) {
    runi::protocol::SessionSnapshot value;
    value.id = "session-1";
    value.cwd = "D:/workspace";
    value.created_at = 1;
    value.updated_at = revision + 1;
    value.model = {"faux", "model-a"};
    value.thinking_level = thinking;
    value.attached = attached;
    value.locked = true;
    value.revision = revision;
    return value;
}

void test_out_of_order_request_correlation() {
    using namespace runi::protocol;
    runi::client::RequestTracker tracker;
    auto listed = tracker.begin(ListCommand{});
    auto attached = tracker.begin(AttachCommand{"session-1"});
    require(listed && attached && tracker.pending_count() == 2, "request tracking setup failed");

    auto accepted_attach = tracker.accept(SuccessResponse{
        attached.value().id,
        SessionResult{CommandName::Attach, snapshot(1)}});
    auto accepted_list = tracker.accept(SuccessResponse{
        listed.value().id,
        ListResult{{}}});
    require(accepted_attach && accepted_list, "out-of-order responses were rejected");

    auto list_result = listed.value().completion.get();
    auto attach_result = attached.value().completion.get();
    require(list_result && std::holds_alternative<ListResult>(list_result.value()),
        "list response was correlated to the wrong request");
    require(attach_result && std::holds_alternative<SessionResult>(attach_result.value()),
        "attach response was correlated to the wrong request");
    require(tracker.pending_count() == 0, "resolved requests remain pending");
}

void test_mismatch_and_server_error_fail_deterministically() {
    using namespace runi::protocol;
    runi::client::RequestTracker tracker;
    auto listed = tracker.begin(ListCommand{});
    auto mismatch = tracker.accept(SuccessResponse{
        listed.value().id,
        SessionResult{CommandName::Attach, snapshot(1)}});
    require(!mismatch && mismatch.error().code == "protocol_response_mismatch" && tracker.failed(),
        "mismatched command must fail the tracker");
    auto completion = listed.value().completion.get();
    require(!completion && completion.error().code == "protocol_response_mismatch",
        "mismatched request was left unresolved");
    require(!tracker.begin(ListCommand{}), "failed tracker accepted a new request");

    runi::client::RequestTracker server_error_tracker;
    auto attaching = server_error_tracker.begin(AttachCommand{"locked"});
    auto accepted = server_error_tracker.accept(ErrorResponse{
        attaching.value().id,
        ProtocolError{ProtocolErrorCode::SessionLocked, "already attached", nullptr}});
    require(accepted.has_value(), "typed server error envelope was rejected");
    auto server_error = attaching.value().completion.get();
    require(!server_error && server_error.error().code == "session_locked",
        "typed server error code was not preserved");
}

void test_authoritative_snapshot_reduction() {
    using namespace runi::protocol;
    runi::client::ClientState state;
    require(state.apply_event(SessionSnapshotEvent{snapshot(1)}).has_value(),
        "initial session event failed");
    const auto before_progress = state.session_snapshot("session-1");
    require(before_progress && before_progress->revision == 1, "initial session snapshot missing");

    auto progress = state.apply_event(SessionProgressEvent{"session-1", runi::JsonValue::Object{
        {"type", "assistant_delta"}, {"messageId", "assistant-1"}, {"contentIndex", 0},
        {"kind", "text"}, {"delta", "transient"}}});
    require(progress && state.session_snapshot("session-1")->revision == 1,
        "transient progress mutated authoritative state");

    require(state.apply_event(SessionSnapshotEvent{
        snapshot(3, true, runi::ai::ThinkingLevel::High)}).has_value(),
        "newer session event failed");
    state.apply_result(SessionResult{
        CommandName::SetThinking, snapshot(2, true, runi::ai::ThinkingLevel::Medium)});
    const auto current = state.session_snapshot("session-1");
    require(current && current->revision == 3 && current->thinking_level == runi::ai::ThinkingLevel::High,
        "delayed response replaced a newer event snapshot");

    ServerSnapshot server;
    server.server_id = "server-1";
    server.revision = 5;
    server.sessions.push_back(SessionMetadata{"session-1", 1, 4, std::nullopt, "named", "D:/workspace"});
    require(state.apply_event(ServerSnapshotEvent{server}).has_value(), "server snapshot event failed");
    require(state.is_attached("session-1"), "metadata snapshot detached an active runtime lease");

    state.apply_result(DetachResult{"session-1"});
    require(!state.is_attached("session-1") && !state.session_snapshot("session-1")->attached,
        "detach result did not update local attachment state");
    require(state.apply_event(SessionRemovedEvent{"session-1"}).has_value(), "session removed event failed");
    require(!state.session_snapshot("session-1"), "session_removed did not clear cached runtime state");
}

void test_server_snapshot_revision_and_disconnect() {
    runi::client::ClientState state;
    runi::protocol::ServerSnapshot newer;
    newer.server_id = "server-1";
    newer.revision = 4;
    runi::protocol::ServerSnapshot older = newer;
    older.revision = 3;
    state.apply_server_snapshot(newer);
    state.apply_server_snapshot(older);
    require(state.server_snapshot() && state.server_snapshot()->revision == 4,
        "stale server snapshot replaced newer state");
    state.apply_session_snapshot(snapshot(1));
    state.on_disconnect();
    require(!state.server_snapshot() && !state.is_attached("session-1") &&
            !state.session_snapshot("session-1"),
        "disconnect did not reset authoritative client state");
}

}  // namespace

int main() {
    try {
        test_out_of_order_request_correlation();
        test_mismatch_and_server_error_fail_deterministically();
        test_authoritative_snapshot_reduction();
        test_server_snapshot_revision_and_disconnect();
        std::cout << "Protocol client tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "Protocol client test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
