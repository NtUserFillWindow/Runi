#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

#include "runi/telemetry/telemetry.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

}  // namespace

int main() {
    try {
        runi::telemetry::MemoryTelemetryContext telemetry;
        {
            auto prompt = telemetry.start_span("agent.prompt", {{"provider", std::string("fake")}});
            prompt->add_event("model.start", {{"attempt", 1.0}});
            auto tool = prompt->start_span("tool.execute", {{"tool", std::string("read")}});
            tool->set_attributes({{"is_error", false}});
            tool->set_status(runi::telemetry::SpanStatus::Error, "ToolError", "fixture failure");
            tool->end();
        }
        const auto records = telemetry.snapshot();
        require(records.size() == 2, "memory telemetry record count mismatch");
        require(!records[0].parent_id && records[1].parent_id == records[0].id,
            "telemetry parent-child relationship mismatch");
        require(records[0].events.size() == 1 && records[0].ended_at_ms.has_value(),
            "root event or RAII completion missing");
        require(records[1].status == runi::telemetry::SpanStatus::Error &&
                records[1].error_name == "ToolError" && records[1].ended_at_ms.has_value(),
            "span status or explicit completion missing");

        auto noop = runi::telemetry::noop_context();
        auto span = noop->start_span("ignored");
        span->add_event("ignored");
        span->end();
        std::cout << "Telemetry tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "Telemetry test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
