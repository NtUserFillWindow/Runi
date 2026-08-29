#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "runi/agent/tool.hpp"

namespace runi::harness {

inline constexpr std::size_t kDefaultMaxToolLines = 2'000;
inline constexpr std::size_t kDefaultMaxToolBytes = 50 * 1'024;
inline constexpr std::size_t kDefaultSearchLimit = 1'000;
inline constexpr std::size_t kGrepMaxLineLength = 500;

enum class TruncatedBy { None, Lines, Bytes };

struct TruncationResult {
    std::string content;
    bool truncated{false};
    TruncatedBy truncated_by{TruncatedBy::None};
    std::size_t total_lines{0};
    std::size_t total_bytes{0};
    std::size_t output_lines{0};
    std::size_t output_bytes{0};
    bool last_line_partial{false};
    bool first_line_exceeds_limit{false};
    std::size_t max_lines{kDefaultMaxToolLines};
    std::size_t max_bytes{kDefaultMaxToolBytes};
};

[[nodiscard]] TruncationResult truncate_head(
    std::string_view content,
    std::size_t max_lines = kDefaultMaxToolLines,
    std::size_t max_bytes = kDefaultMaxToolBytes);
[[nodiscard]] TruncationResult truncate_tail(
    std::string_view content,
    std::size_t max_lines = kDefaultMaxToolLines,
    std::size_t max_bytes = kDefaultMaxToolBytes);
[[nodiscard]] JsonValue truncation_to_json(const TruncationResult& result);

struct CodingToolOptions {
    std::filesystem::path cwd;
    std::optional<std::filesystem::path> shell_path;
    std::map<std::string, std::string, std::less<>> environment;
    std::optional<std::string> session_id;
    std::optional<std::filesystem::path> session_file;
    std::optional<std::string> provider;
    std::optional<std::string> model;
    std::optional<std::string> reasoning_level;
};

[[nodiscard]] agent::ToolPtr create_read_tool(CodingToolOptions options);
[[nodiscard]] agent::ToolPtr create_write_tool(CodingToolOptions options);
[[nodiscard]] agent::ToolPtr create_edit_tool(CodingToolOptions options);
[[nodiscard]] agent::ToolPtr create_bash_tool(CodingToolOptions options);
[[nodiscard]] agent::ToolPtr create_powershell_tool(CodingToolOptions options);
[[nodiscard]] agent::ToolPtr create_grep_tool(CodingToolOptions options);
[[nodiscard]] agent::ToolPtr create_find_tool(CodingToolOptions options);
[[nodiscard]] agent::ToolPtr create_ls_tool(CodingToolOptions options);

[[nodiscard]] std::vector<agent::ToolPtr> create_coding_tools(CodingToolOptions options);
[[nodiscard]] std::vector<agent::ToolPtr> create_read_only_tools(CodingToolOptions options);
[[nodiscard]] std::vector<agent::ToolPtr> create_all_tools(CodingToolOptions options);

}  // namespace runi::harness
