#include "runi/telemetry/telemetry.hpp"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <utility>

namespace runi::telemetry {
namespace {

std::uint64_t timestamp_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

class NoopSpan final : public ITelemetrySpan {
public:
    std::shared_ptr<ITelemetrySpan> start_span(std::string, Attributes) override {
        return std::make_shared<NoopSpan>();
    }
    void add_event(std::string, Attributes) override {}
    void set_attributes(Attributes) override {}
    void set_status(SpanStatus, std::optional<std::string>, std::optional<std::string>) override {}
    void end() override {}
};

class NoopContext final : public ITelemetryContext {
public:
    std::shared_ptr<ITelemetrySpan> start_span(std::string, Attributes) override {
        return std::make_shared<NoopSpan>();
    }
};

}  // namespace

struct MemoryTelemetryContext::State {
    mutable std::mutex mutex;
    std::vector<SpanRecord> spans;
    std::uint64_t next_id{1};
};

namespace {

class MemorySpan final : public ITelemetrySpan {
public:
    MemorySpan(
        std::shared_ptr<MemoryTelemetryContext::State> state,
        std::uint64_t id)
        : state_(std::move(state)), id_(id) {}

    ~MemorySpan() override { end(); }

    std::shared_ptr<ITelemetrySpan> start_span(std::string name, Attributes attributes) override {
        std::lock_guard lock(state_->mutex);
        const auto id = state_->next_id++;
        state_->spans.push_back(SpanRecord{
            id, id_, std::move(name), std::move(attributes), {}, timestamp_ms(),
            std::nullopt, SpanStatus::Ok, std::nullopt, std::nullopt});
        return std::make_shared<MemorySpan>(state_, id);
    }

    void add_event(std::string name, Attributes attributes) override {
        std::lock_guard lock(state_->mutex);
        if (auto* record = find_record(); record != nullptr && !record->ended_at_ms) {
            record->events.push_back(EventRecord{std::move(name), std::move(attributes), timestamp_ms()});
        }
    }

    void set_attributes(Attributes attributes) override {
        std::lock_guard lock(state_->mutex);
        if (auto* record = find_record(); record != nullptr && !record->ended_at_ms) {
            for (auto& [name, value] : attributes) record->attributes[name] = std::move(value);
        }
    }

    void set_status(
        SpanStatus status,
        std::optional<std::string> error_name,
        std::optional<std::string> error_message) override {
        std::lock_guard lock(state_->mutex);
        if (auto* record = find_record(); record != nullptr && !record->ended_at_ms) {
            record->status = status;
            record->error_name = std::move(error_name);
            record->error_message = std::move(error_message);
        }
    }

    void end() override {
        std::lock_guard lock(state_->mutex);
        if (auto* record = find_record(); record != nullptr && !record->ended_at_ms) {
            record->ended_at_ms = timestamp_ms();
        }
    }

private:
    SpanRecord* find_record() {
        const auto iterator = std::find_if(state_->spans.begin(), state_->spans.end(),
            [&](const SpanRecord& record) { return record.id == id_; });
        return iterator == state_->spans.end() ? nullptr : &*iterator;
    }

    std::shared_ptr<MemoryTelemetryContext::State> state_;
    std::uint64_t id_{0};
};

}  // namespace

std::shared_ptr<ITelemetryContext> noop_context() {
    static const auto instance = std::make_shared<NoopContext>();
    return instance;
}

MemoryTelemetryContext::MemoryTelemetryContext() : state_(std::make_shared<State>()) {}
MemoryTelemetryContext::~MemoryTelemetryContext() = default;

std::shared_ptr<ITelemetrySpan> MemoryTelemetryContext::start_span(
    std::string name,
    Attributes attributes) {
    std::lock_guard lock(state_->mutex);
    const auto id = state_->next_id++;
    state_->spans.push_back(SpanRecord{
        id, std::nullopt, std::move(name), std::move(attributes), {}, timestamp_ms(),
        std::nullopt, SpanStatus::Ok, std::nullopt, std::nullopt});
    return std::make_shared<MemorySpan>(state_, id);
}

std::vector<SpanRecord> MemoryTelemetryContext::snapshot() const {
    std::lock_guard lock(state_->mutex);
    return state_->spans;
}

void MemoryTelemetryContext::clear() {
    std::lock_guard lock(state_->mutex);
    state_->spans.clear();
}

}  // namespace runi::telemetry
