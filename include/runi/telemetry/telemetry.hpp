#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace runi::telemetry {

using AttributeValue = std::variant<
    std::string,
    double,
    bool,
    std::vector<std::string>,
    std::vector<double>,
    std::vector<bool>>;
using Attributes = std::map<std::string, AttributeValue, std::less<>>;

enum class SpanStatus { Ok, Error };

struct EventRecord {
    std::string name;
    Attributes attributes;
    std::uint64_t timestamp_ms{0};
};

struct SpanRecord {
    std::uint64_t id{0};
    std::optional<std::uint64_t> parent_id;
    std::string name;
    Attributes attributes;
    std::vector<EventRecord> events;
    std::uint64_t started_at_ms{0};
    std::optional<std::uint64_t> ended_at_ms;
    SpanStatus status{SpanStatus::Ok};
    std::optional<std::string> error_name;
    std::optional<std::string> error_message;
};

class ITelemetrySpan;

class ITelemetryContext {
public:
    virtual ~ITelemetryContext() = default;
    [[nodiscard]] virtual std::shared_ptr<ITelemetrySpan> start_span(
        std::string name,
        Attributes attributes = {}) = 0;
};

class ITelemetrySpan : public ITelemetryContext {
public:
    ~ITelemetrySpan() override = default;
    virtual void add_event(std::string name, Attributes attributes = {}) = 0;
    virtual void set_attributes(Attributes attributes) = 0;
    virtual void set_status(
        SpanStatus status,
        std::optional<std::string> error_name = std::nullopt,
        std::optional<std::string> error_message = std::nullopt) = 0;
    virtual void end() = 0;
};

[[nodiscard]] std::shared_ptr<ITelemetryContext> noop_context();

class MemoryTelemetryContext final : public ITelemetryContext {
public:
    struct State;

    MemoryTelemetryContext();
    ~MemoryTelemetryContext() override;

    [[nodiscard]] std::shared_ptr<ITelemetrySpan> start_span(
        std::string name,
        Attributes attributes = {}) override;
    [[nodiscard]] std::vector<SpanRecord> snapshot() const;
    void clear();

private:
    std::shared_ptr<State> state_;
};

}  // namespace runi::telemetry
