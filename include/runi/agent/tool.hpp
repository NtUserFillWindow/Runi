#pragma once

#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "runi/ai/types.hpp"
#include "runi/core/result.hpp"

namespace runi::agent {

enum class ToolExecutionMode {
    Sequential,
    Parallel,
};

struct ToolResult {
    std::vector<ai::ToolContent> content;
    JsonValue details{JsonValue::Object{}};
    std::optional<ai::Usage> usage;
    std::vector<std::string> added_tool_names;
    bool terminate{false};
};

using ToolUpdateSink = std::function<void(const ToolResult&)>;

struct ToolDescriptor {
    std::string name;
    std::string label;
    std::string description;
    JsonValue parameters{JsonValue::Object{}};
    ToolExecutionMode execution_mode{ToolExecutionMode::Parallel};
};

class ITool {
public:
    virtual ~ITool() = default;
    [[nodiscard]] virtual const ToolDescriptor& descriptor() const noexcept = 0;
    [[nodiscard]] virtual Result<JsonValue::Object> validate(const JsonValue::Object& arguments) const = 0;
    [[nodiscard]] virtual Result<ToolResult> execute(
        std::string_view tool_call_id,
        const JsonValue::Object& arguments,
        std::stop_token stop_token,
        const ToolUpdateSink& update) = 0;
};

using ToolPtr = std::shared_ptr<ITool>;

}  // namespace runi::agent
