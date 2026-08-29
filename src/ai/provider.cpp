#include "runi/ai/provider.hpp"

#include <type_traits>

#include "runi/core/error.hpp"

namespace runi::ai {
namespace {

Result<void> emit(const AssistantDeltaSink& sink, AssistantDelta event) {
    if (!sink) return Result<void>::success();
    return sink(event);
}

}  // namespace

FauxProvider::FauxProvider(std::vector<AssistantMessage> outputs)
    : outputs_(outputs.begin(), outputs.end()) {}

std::string_view FauxProvider::id() const noexcept { return "faux"; }

Result<AssistantMessage> FauxProvider::stream(
    const ModelDescriptor& model,
    const Context& context,
    const StreamOptions&,
    const AssistantDeltaSink& sink,
    std::stop_token stop_token) {
    AssistantMessage output;
    {
        std::lock_guard lock(mutex_);
        requests_.push_back(context);
        if (outputs_.empty()) return Result<AssistantMessage>::failure(make_error(
            ErrorCategory::ModelProtocol, "faux_exhausted", "faux provider ran out of responses"));
        output = std::move(outputs_.front());
        outputs_.pop_front();
    }

    if (stop_token.stop_requested()) {
        output.stop_reason = StopReason::Aborted;
        output.error_message = "Operation aborted";
        return Result<AssistantMessage>::success(std::move(output));
    }
    if (output.api.empty()) output.api = model.api;
    if (output.provider.empty()) output.provider = model.provider;
    if (output.model.empty()) output.model = model.id;
    if (output.timestamp_ms == 0) output.timestamp_ms = unix_time_ms();

    AssistantMessage partial = output;
    partial.content.clear();
    partial.stop_reason = StopReason::Pending;
    auto emitted = emit(sink, AssistantDelta{AssistantDeltaKind::Start, partial, 0, {}, std::nullopt});
    if (!emitted) return Result<AssistantMessage>::failure(emitted.error());

    for (std::size_t index = 0; index < output.content.size(); ++index) {
        if (stop_token.stop_requested()) {
            output.stop_reason = StopReason::Aborted;
            output.error_message = "Operation aborted";
            return Result<AssistantMessage>::success(std::move(output));
        }
        const auto& content = output.content[index];
        if (const auto* text = std::get_if<TextContent>(&content)) {
            partial.content.emplace_back(TextContent{});
            emitted = emit(sink, AssistantDelta{AssistantDeltaKind::TextStart, partial, index, {}, std::nullopt});
            if (!emitted) return Result<AssistantMessage>::failure(emitted.error());
            std::get<TextContent>(partial.content.back()).text = text->text;
            emitted = emit(sink, AssistantDelta{AssistantDeltaKind::TextDelta, partial, index, text->text, std::nullopt});
            if (!emitted) return Result<AssistantMessage>::failure(emitted.error());
            emitted = emit(sink, AssistantDelta{AssistantDeltaKind::TextEnd, partial, index, {}, std::nullopt});
        } else if (const auto* thinking = std::get_if<ThinkingContent>(&content)) {
            partial.content.emplace_back(ThinkingContent{});
            emitted = emit(sink, AssistantDelta{AssistantDeltaKind::ThinkingStart, partial, index, {}, std::nullopt});
            if (!emitted) return Result<AssistantMessage>::failure(emitted.error());
            std::get<ThinkingContent>(partial.content.back()).thinking = thinking->thinking;
            emitted = emit(sink, AssistantDelta{
                AssistantDeltaKind::ThinkingDelta, partial, index, thinking->thinking, std::nullopt});
            if (!emitted) return Result<AssistantMessage>::failure(emitted.error());
            emitted = emit(sink, AssistantDelta{AssistantDeltaKind::ThinkingEnd, partial, index, {}, std::nullopt});
        } else {
            const auto& call = std::get<ToolCall>(content);
            partial.content.emplace_back(call);
            emitted = emit(sink, AssistantDelta{AssistantDeltaKind::ToolCallStart, partial, index, {}, call});
            if (!emitted) return Result<AssistantMessage>::failure(emitted.error());
            emitted = emit(sink, AssistantDelta{AssistantDeltaKind::ToolCallEnd, partial, index, {}, call});
        }
        if (!emitted) return Result<AssistantMessage>::failure(emitted.error());
    }
    return Result<AssistantMessage>::success(std::move(output));
}

const std::vector<Context>& FauxProvider::requests() const noexcept { return requests_; }

Result<void> ModelRegistry::register_provider(std::shared_ptr<IModelProvider> provider_value) {
    if (!provider_value || provider_value->id().empty()) return Result<void>::failure(make_error(
        ErrorCategory::Validation, "invalid_provider", "provider id must not be empty"));
    std::lock_guard lock(mutex_);
    const auto key = std::string(provider_value->id());
    if (providers_.contains(key)) return Result<void>::failure(make_error(
        ErrorCategory::Validation, "duplicate_provider", "provider is already registered: " + key));
    providers_.emplace(key, std::move(provider_value));
    return Result<void>::success();
}

Result<void> ModelRegistry::register_model(ModelDescriptor model_value) {
    if (model_value.provider.empty() || model_value.id.empty()) return Result<void>::failure(make_error(
        ErrorCategory::Validation, "invalid_model", "model provider and id must not be empty"));
    std::lock_guard lock(mutex_);
    const auto key = model_value.provider + "/" + model_value.id;
    models_.insert_or_assign(key, std::move(model_value));
    return Result<void>::success();
}

std::shared_ptr<IModelProvider> ModelRegistry::provider(std::string_view id_value) const {
    std::lock_guard lock(mutex_);
    const auto iterator = providers_.find(id_value);
    return iterator == providers_.end() ? nullptr : iterator->second;
}

std::optional<ModelDescriptor> ModelRegistry::model(std::string_view provider_value, std::string_view id_value) const {
    std::lock_guard lock(mutex_);
    const auto iterator = models_.find(std::string(provider_value) + "/" + std::string(id_value));
    return iterator == models_.end() ? std::nullopt : std::optional<ModelDescriptor>(iterator->second);
}

std::vector<ModelDescriptor> ModelRegistry::models() const {
    std::lock_guard lock(mutex_);
    std::vector<ModelDescriptor> result;
    result.reserve(models_.size());
    for (const auto& [_, model_value] : models_) result.push_back(model_value);
    return result;
}

}  // namespace runi::ai
