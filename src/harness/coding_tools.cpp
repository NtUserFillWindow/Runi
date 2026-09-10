#include "runi/harness/coding_tools.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <fstream>
#include <iterator>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>

#include "runi/core/error.hpp"
#include "runi/core/json_codec.hpp"
#include "runi/core/time.hpp"
#include "runi/tool/process_runner.hpp"

namespace runi::harness {
namespace {

std::vector<std::string_view> split_lines(std::string_view content) {
    std::vector<std::string_view> lines;
    if (content.empty()) return lines;
    std::size_t start = 0;
    while (start <= content.size()) {
        const auto newline = content.find('\n', start);
        if (newline == std::string_view::npos) {
            lines.push_back(content.substr(start));
            break;
        }
        lines.push_back(content.substr(start, newline - start));
        start = newline + 1;
        if (start == content.size()) break;
    }
    return lines;
}

std::string join_lines(const std::vector<std::string_view>& lines, std::size_t begin, std::size_t end) {
    std::string result;
    for (std::size_t index = begin; index < end; ++index) {
        if (index != begin) result.push_back('\n');
        result.append(lines[index]);
    }
    return result;
}

std::string_view truncated_by_text(TruncatedBy value) {
    switch (value) {
        case TruncatedBy::Lines: return "lines";
        case TruncatedBy::Bytes: return "bytes";
        case TruncatedBy::None: return "none";
    }
    return "none";
}

}  // namespace

TruncationResult truncate_head(std::string_view content, std::size_t max_lines, std::size_t max_bytes) {
    TruncationResult result;
    result.total_bytes = content.size();
    result.max_lines = max_lines;
    result.max_bytes = max_bytes;
    const auto lines = split_lines(content);
    result.total_lines = lines.size();
    if (lines.size() <= max_lines && content.size() <= max_bytes) {
        result.content = std::string(content);
        result.output_lines = lines.size();
        result.output_bytes = content.size();
        return result;
    }
    result.truncated = true;
    if (!lines.empty() && lines.front().size() > max_bytes) {
        result.truncated_by = TruncatedBy::Bytes;
        result.first_line_exceeds_limit = true;
        return result;
    }
    std::size_t count = 0;
    std::size_t bytes = 0;
    while (count < lines.size() && count < max_lines) {
        const auto added = lines[count].size() + (count == 0 ? 0 : 1);
        if (bytes + added > max_bytes) {
            result.truncated_by = TruncatedBy::Bytes;
            break;
        }
        bytes += added;
        ++count;
    }
    if (count == max_lines && result.truncated_by == TruncatedBy::None) result.truncated_by = TruncatedBy::Lines;
    result.content = join_lines(lines, 0, count);
    result.output_lines = count;
    result.output_bytes = result.content.size();
    return result;
}

TruncationResult truncate_tail(std::string_view content, std::size_t max_lines, std::size_t max_bytes) {
    TruncationResult result;
    result.total_bytes = content.size();
    result.max_lines = max_lines;
    result.max_bytes = max_bytes;
    const auto lines = split_lines(content);
    result.total_lines = lines.size();
    if (lines.size() <= max_lines && content.size() <= max_bytes) {
        result.content = std::string(content);
        result.output_lines = lines.size();
        result.output_bytes = content.size();
        return result;
    }
    result.truncated = true;
    std::size_t begin = lines.size();
    std::size_t bytes = 0;
    while (begin > 0 && lines.size() - begin < max_lines) {
        const auto candidate = begin - 1;
        const auto added = lines[candidate].size() + (begin == lines.size() ? 0 : 1);
        if (bytes + added > max_bytes) {
            result.truncated_by = TruncatedBy::Bytes;
            if (begin == lines.size()) {
                const auto& line = lines[candidate];
                std::size_t start = line.size() - std::min(max_bytes, line.size());
                while (start < line.size() &&
                    (static_cast<unsigned char>(line[start]) & 0xC0U) == 0x80U) ++start;
                result.content = std::string(line.substr(start));
                result.output_lines = 1;
                result.output_bytes = result.content.size();
                result.last_line_partial = true;
                return result;
            }
            break;
        }
        bytes += added;
        begin = candidate;
    }
    if (lines.size() - begin == max_lines && result.truncated_by == TruncatedBy::None) {
        result.truncated_by = TruncatedBy::Lines;
    }
    result.content = join_lines(lines, begin, lines.size());
    result.output_lines = lines.size() - begin;
    result.output_bytes = result.content.size();
    return result;
}

JsonValue truncation_to_json(const TruncationResult& result) {
    return JsonValue::Object{
        {"content", result.content}, {"truncated", result.truncated},
        {"truncatedBy", std::string(truncated_by_text(result.truncated_by))},
        {"totalLines", result.total_lines}, {"totalBytes", result.total_bytes},
        {"outputLines", result.output_lines}, {"outputBytes", result.output_bytes},
        {"lastLinePartial", result.last_line_partial},
        {"firstLineExceedsLimit", result.first_line_exceeds_limit},
        {"maxLines", result.max_lines}, {"maxBytes", result.max_bytes},
    };
}

namespace {

std::filesystem::path normalized_cwd(const std::filesystem::path& value) {
    std::error_code error;
    auto path = value.empty() ? std::filesystem::current_path(error) : value;
    auto absolute = std::filesystem::absolute(path, error);
    if (!error) path = std::move(absolute);
    return path.lexically_normal();
}

std::filesystem::path resolve_path(const std::filesystem::path& cwd, std::string_view value) {
    std::filesystem::path path(value);
    return (path.is_absolute() ? path : cwd / path).lexically_normal();
}

Result<std::string> required_string(
    const JsonValue::Object& arguments, std::string_view key, std::string_view tool) {
    const auto iterator = arguments.find(key);
    if (iterator == arguments.end() || !iterator->second.is_string()) {
        return Result<std::string>::failure(make_error(
            ErrorCategory::Validation, "invalid_" + std::string(tool) + "_arguments",
            std::string(tool) + " requires string argument '" + std::string(key) + "'"));
    }
    return Result<std::string>::success(iterator->second.as_string());
}

Result<void> check_not_aborted(std::stop_token token) {
    return token.stop_requested()
        ? Result<void>::failure(make_error(ErrorCategory::ToolExecution, "aborted", "Operation aborted"))
        : Result<void>::success();
}

Result<std::string> read_binary(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return Result<std::string>::failure(make_error(
        ErrorCategory::ToolExecution, "read_failed", "Could not read file: " + path.string()));
    std::string content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    return Result<std::string>::success(std::move(content));
}

Result<void> write_text(const std::filesystem::path& path, std::string_view content) {
    std::error_code error;
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path(), error);
    if (error) return Result<void>::failure(make_error(
        ErrorCategory::ToolExecution, "mkdir_failed", "Could not create directory: " + error.message()));
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return Result<void>::failure(make_error(
        ErrorCategory::ToolExecution, "write_failed", "Could not write file: " + path.string()));
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.flush();
    return output ? Result<void>::success() : Result<void>::failure(make_error(
        ErrorCategory::ToolExecution, "write_failed", "Could not write file: " + path.string()));
}

std::optional<std::string> image_mime(const std::filesystem::path& path) {
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
        [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
    if (extension == ".jpg" || extension == ".jpeg") return "image/jpeg";
    if (extension == ".png") return "image/png";
    if (extension == ".gif") return "image/gif";
    if (extension == ".webp") return "image/webp";
    if (extension == ".bmp") return "image/bmp";
    return std::nullopt;
}

std::string base64_encode(std::string_view input) {
    static constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve(((input.size() + 2) / 3) * 4);
    for (std::size_t index = 0; index < input.size(); index += 3) {
        const auto first = static_cast<unsigned char>(input[index]);
        const auto second = index + 1 < input.size() ? static_cast<unsigned char>(input[index + 1]) : 0U;
        const auto third = index + 2 < input.size() ? static_cast<unsigned char>(input[index + 2]) : 0U;
        const auto block = (static_cast<unsigned int>(first) << 16U) |
            (static_cast<unsigned int>(second) << 8U) | static_cast<unsigned int>(third);
        output.push_back(alphabet[(block >> 18U) & 0x3FU]);
        output.push_back(alphabet[(block >> 12U) & 0x3FU]);
        output.push_back(index + 1 < input.size() ? alphabet[(block >> 6U) & 0x3FU] : '=');
        output.push_back(index + 2 < input.size() ? alphabet[block & 0x3FU] : '=');
    }
    return output;
}

JsonValue::Object object_schema(std::initializer_list<std::pair<std::string, JsonValue>> properties) {
    JsonValue::Object fields;
    JsonValue::Array required;
    for (const auto& [name, schema] : properties) {
        fields[name] = schema;
        required.emplace_back(name);
    }
    return {{"type", "object"}, {"properties", std::move(fields)},
        {"required", std::move(required)}, {"additionalProperties", false}};
}

class ToolBase : public agent::ITool {
public:
    const agent::ToolDescriptor& descriptor() const noexcept override { return descriptor_; }

protected:
    explicit ToolBase(CodingToolOptions options) : options_(std::move(options)) {
        options_.cwd = normalized_cwd(options_.cwd);
    }
    agent::ToolDescriptor descriptor_;
    CodingToolOptions options_;
};

std::mutex mutation_registry_mutex;
std::map<std::string, std::weak_ptr<std::mutex>, std::less<>> mutation_registry;

std::shared_ptr<std::mutex> mutation_mutex(const std::filesystem::path& path) {
    std::lock_guard lock(mutation_registry_mutex);
    const auto key = path.lexically_normal().generic_string();
    if (auto existing = mutation_registry[key].lock()) return existing;
    auto created = std::make_shared<std::mutex>();
    mutation_registry[key] = created;
    return created;
}

class ReadTool final : public ToolBase {
public:
    explicit ReadTool(CodingToolOptions options) : ToolBase(std::move(options)) {
        descriptor_.name = "read";
        descriptor_.label = "read";
        descriptor_.description =
            "Read file contents, including jpg/png/gif/webp/bmp images. Text output is truncated to "
            "2000 lines or 50KB; use offset/limit to continue.";
        descriptor_.parameters = JsonValue::Object{
            {"type", "object"},
            {"properties", JsonValue::Object{
                {"path", JsonValue::Object{{"type", "string"}}},
                {"offset", JsonValue::Object{{"type", "number"}}},
                {"limit", JsonValue::Object{{"type", "number"}}},
            }},
            {"required", JsonValue::Array{JsonValue("path")}},
            {"additionalProperties", false},
        };
    }

    Result<JsonValue::Object> validate(const JsonValue::Object& arguments) const override {
        auto path = required_string(arguments, "path", "read");
        if (!path) return Result<JsonValue::Object>::failure(path.error());
        for (const auto key : {"offset", "limit"}) {
            if (const auto iterator = arguments.find(key); iterator != arguments.end() &&
                (!iterator->second.is_number() || iterator->second.as_number() <= 0.0)) {
                return Result<JsonValue::Object>::failure(make_error(
                    ErrorCategory::Validation, "invalid_read_arguments",
                    std::string(key) + " must be a positive number"));
            }
        }
        return Result<JsonValue::Object>::success(arguments);
    }

    Result<agent::ToolResult> execute(
        std::string_view, const JsonValue::Object& arguments, std::stop_token stop_token,
        const agent::ToolUpdateSink&) override {
        auto aborted = check_not_aborted(stop_token);
        if (!aborted) return Result<agent::ToolResult>::failure(aborted.error());
        const auto path_text = arguments.at("path").as_string();
        const auto path = resolve_path(options_.cwd, path_text);
        auto content = read_binary(path);
        if (!content) return Result<agent::ToolResult>::failure(content.error());
        agent::ToolResult result;
        if (const auto mime = image_mime(path)) {
            result.content.emplace_back(ai::TextContent{"Read image file [" + *mime + "]"});
            result.content.emplace_back(ai::ImageContent{base64_encode(content.value()), *mime});
            return Result<agent::ToolResult>::success(std::move(result));
        }
        const auto lines = split_lines(content.value());
        const auto offset = arguments.find("offset");
        const auto start = offset == arguments.end() ? std::size_t{0} :
            static_cast<std::size_t>(offset->second.as_number() - 1.0);
        if (start >= lines.size()) return Result<agent::ToolResult>::failure(make_error(
            ErrorCategory::ToolExecution, "offset_out_of_bounds",
            "Offset " + std::to_string(start + 1) + " is beyond end of file (" +
                std::to_string(lines.size()) + " lines total)"));
        std::size_t end = lines.size();
        bool user_limited = false;
        if (const auto limit = arguments.find("limit"); limit != arguments.end()) {
            end = std::min(lines.size(), start + static_cast<std::size_t>(limit->second.as_number()));
            user_limited = end < lines.size();
        }
        const auto truncation = truncate_head(join_lines(lines, start, end));
        std::string output;
        if (truncation.first_line_exceeds_limit) {
            output = "[Line " + std::to_string(start + 1) + " is " +
                std::to_string(lines[start].size()) + " bytes, exceeds 50.0KB limit.]";
            result.details = JsonValue::Object{{"truncation", truncation_to_json(truncation)}};
        } else if (truncation.truncated) {
            const auto last = start + truncation.output_lines;
            output = truncation.content + "\n\n[Showing lines " + std::to_string(start + 1) + "-" +
                std::to_string(last) + " of " + std::to_string(lines.size());
            if (truncation.truncated_by == TruncatedBy::Bytes) output += " (50.0KB limit)";
            output += ". Use offset=" + std::to_string(last + 1) + " to continue.]";
            result.details = JsonValue::Object{{"truncation", truncation_to_json(truncation)}};
        } else if (user_limited) {
            output = truncation.content + "\n\n[" + std::to_string(lines.size() - end) +
                " more lines in file. Use offset=" + std::to_string(end + 1) + " to continue.]";
        } else {
            output = truncation.content;
        }
        result.content.emplace_back(ai::TextContent{std::move(output)});
        return Result<agent::ToolResult>::success(std::move(result));
    }
};

class WriteTool final : public ToolBase {
public:
    explicit WriteTool(CodingToolOptions options) : ToolBase(std::move(options)) {
        descriptor_.name = "write";
        descriptor_.label = "write";
        descriptor_.description =
            "Write content to a file, creating it and parent directories or overwriting an existing file.";
        descriptor_.parameters = object_schema({
            {"path", JsonValue::Object{{"type", "string"}}},
            {"content", JsonValue::Object{{"type", "string"}}},
        });
    }

    Result<JsonValue::Object> validate(const JsonValue::Object& arguments) const override {
        auto path = required_string(arguments, "path", "write");
        if (!path) return Result<JsonValue::Object>::failure(path.error());
        auto content = required_string(arguments, "content", "write");
        return content ? Result<JsonValue::Object>::success(arguments)
                       : Result<JsonValue::Object>::failure(content.error());
    }

    Result<agent::ToolResult> execute(
        std::string_view, const JsonValue::Object& arguments, std::stop_token stop_token,
        const agent::ToolUpdateSink&) override {
        auto aborted = check_not_aborted(stop_token);
        if (!aborted) return Result<agent::ToolResult>::failure(aborted.error());
        const auto path_text = arguments.at("path").as_string();
        const auto content = arguments.at("content").as_string();
        const auto path = resolve_path(options_.cwd, path_text);
        auto file_mutex = mutation_mutex(path);
        std::lock_guard lock(*file_mutex);
        auto written = write_text(path, content);
        if (!written) return Result<agent::ToolResult>::failure(written.error());
        agent::ToolResult result;
        result.content.emplace_back(ai::TextContent{
            "Successfully wrote " + std::to_string(content.size()) + " bytes to " + path_text});
        return Result<agent::ToolResult>::success(std::move(result));
    }
};

struct Replacement {
    std::size_t index{0};
    std::size_t length{0};
    std::string new_text;
    std::size_t source_index{0};
};

std::string normalize_newlines(std::string_view content) {
    std::string result;
    result.reserve(content.size());
    for (std::size_t index = 0; index < content.size(); ++index) {
        if (content[index] == '\r') {
            if (index + 1 < content.size() && content[index + 1] == '\n') ++index;
            result.push_back('\n');
        } else {
            result.push_back(content[index]);
        }
    }
    return result;
}

std::size_t occurrence_count(std::string_view content, std::string_view needle) {
    if (needle.empty()) return 0;
    std::size_t result = 0;
    std::size_t offset = 0;
    while ((offset = content.find(needle, offset)) != std::string_view::npos) {
        ++result;
        offset += needle.size();
    }
    return result;
}

class EditTool final : public ToolBase {
public:
    explicit EditTool(CodingToolOptions options) : ToolBase(std::move(options)) {
        descriptor_.name = "edit";
        descriptor_.label = "edit";
        descriptor_.description =
            "Edit one file using exact replacements. Every edits[].oldText must match one unique, "
            "non-overlapping region of the original file.";
        descriptor_.parameters = JsonValue::Object{
            {"type", "object"},
            {"properties", JsonValue::Object{
                {"path", JsonValue::Object{{"type", "string"}}},
                {"edits", JsonValue::Object{{"type", "array"}, {"items", JsonValue::Object{{"type", "object"}}}}},
            }},
            {"required", JsonValue::Array{JsonValue("path"), JsonValue("edits")}},
            {"additionalProperties", false},
        };
    }

    Result<JsonValue::Object> validate(const JsonValue::Object& arguments) const override {
        auto path = required_string(arguments, "path", "edit");
        if (!path) return Result<JsonValue::Object>::failure(path.error());
        auto prepared = arguments;
        auto iterator = prepared.find("edits");
        if (iterator != prepared.end() && iterator->second.is_string()) {
            auto parsed = parse_json(iterator->second.as_string());
            if (parsed) iterator->second = std::move(parsed.value());
        }
        if (iterator == prepared.end()) {
            const auto old_text = prepared.find("oldText");
            const auto new_text = prepared.find("newText");
            if (old_text != prepared.end() && new_text != prepared.end() &&
                old_text->second.is_string() && new_text->second.is_string()) {
                prepared["edits"] = JsonValue::Array{JsonValue::Object{
                    {"oldText", old_text->second}, {"newText", new_text->second}}};
                iterator = prepared.find("edits");
            }
        }
        if (iterator == prepared.end() || !iterator->second.is_array() || iterator->second.as_array().empty()) {
            return Result<JsonValue::Object>::failure(make_error(
                ErrorCategory::Validation, "invalid_edit_arguments",
                "Edit tool input is invalid. edits must contain at least one replacement."));
        }
        for (const auto& edit : iterator->second.as_array()) {
            if (!edit.is_object() || edit.find("oldText") == nullptr || edit.find("newText") == nullptr ||
                !edit.find("oldText")->is_string() || !edit.find("newText")->is_string()) {
                return Result<JsonValue::Object>::failure(make_error(
                    ErrorCategory::Validation, "invalid_edit_arguments",
                    "Each edit requires string oldText and newText"));
            }
        }
        return Result<JsonValue::Object>::success(std::move(prepared));
    }

    Result<agent::ToolResult> execute(
        std::string_view, const JsonValue::Object& arguments, std::stop_token stop_token,
        const agent::ToolUpdateSink&) override {
        auto aborted = check_not_aborted(stop_token);
        if (!aborted) return Result<agent::ToolResult>::failure(aborted.error());
        const auto path_text = arguments.at("path").as_string();
        const auto path = resolve_path(options_.cwd, path_text);
        auto file_mutex = mutation_mutex(path);
        std::lock_guard lock(*file_mutex);
        auto original = read_binary(path);
        if (!original) return Result<agent::ToolResult>::failure(original.error());
        const bool has_bom = original.value().size() >= 3 &&
            static_cast<unsigned char>(original.value()[0]) == 0xEFU &&
            static_cast<unsigned char>(original.value()[1]) == 0xBBU &&
            static_cast<unsigned char>(original.value()[2]) == 0xBFU;
        const auto without_bom = has_bom ? std::string_view(original.value()).substr(3) :
            std::string_view(original.value());
        const bool crlf = without_bom.find("\r\n") != std::string_view::npos;
        const auto base = normalize_newlines(without_bom);
        const auto& edits = arguments.at("edits").as_array();
        std::vector<Replacement> replacements;
        for (std::size_t index = 0; index < edits.size(); ++index) {
            const auto old_text = normalize_newlines(edits[index].at("oldText").as_string());
            const auto new_text = normalize_newlines(edits[index].at("newText").as_string());
            if (old_text.empty()) return Result<agent::ToolResult>::failure(make_error(
                ErrorCategory::Validation, "empty_old_text", "edits[" + std::to_string(index) +
                    "].oldText must not be empty in " + path_text));
            const auto occurrences = occurrence_count(base, old_text);
            if (occurrences == 0) return Result<agent::ToolResult>::failure(make_error(
                ErrorCategory::ToolExecution, "edit_text_not_found",
                "Could not find edits[" + std::to_string(index) + "] in " + path_text));
            if (occurrences > 1) return Result<agent::ToolResult>::failure(make_error(
                ErrorCategory::ToolExecution, "edit_text_not_unique",
                "Found " + std::to_string(occurrences) + " occurrences of edits[" +
                    std::to_string(index) + "] in " + path_text));
            replacements.push_back({base.find(old_text), old_text.size(), new_text, index});
        }
        std::sort(replacements.begin(), replacements.end(),
            [](const auto& left, const auto& right) { return left.index < right.index; });
        for (std::size_t index = 1; index < replacements.size(); ++index) {
            if (replacements[index - 1].index + replacements[index - 1].length > replacements[index].index) {
                return Result<agent::ToolResult>::failure(make_error(
                    ErrorCategory::Validation, "overlapping_edits",
                    "edits[" + std::to_string(replacements[index - 1].source_index) + "] and edits[" +
                        std::to_string(replacements[index].source_index) + "] overlap in " + path_text));
            }
        }
        auto changed = base;
        for (auto iterator = replacements.rbegin(); iterator != replacements.rend(); ++iterator) {
            changed.replace(iterator->index, iterator->length, iterator->new_text);
        }
        if (changed == base) return Result<agent::ToolResult>::failure(make_error(
            ErrorCategory::Validation, "edit_no_change", "The replacements produced identical content."));
        std::string persisted;
        if (has_bom) persisted = "\xEF\xBB\xBF";
        if (crlf) {
            for (const auto character : changed) {
                if (character == '\n') persisted.push_back('\r');
                persisted.push_back(character);
            }
        } else {
            persisted += changed;
        }
        auto written = write_text(path, persisted);
        if (!written) return Result<agent::ToolResult>::failure(written.error());
        const auto changed_line = 1 + static_cast<std::size_t>(std::count(
            base.begin(), base.begin() + static_cast<std::ptrdiff_t>(replacements.front().index), '\n'));
        agent::ToolResult result;
        result.content.emplace_back(ai::TextContent{
            "Successfully replaced " + std::to_string(edits.size()) + " block(s) in " + path_text + "."});
        result.details = JsonValue::Object{
            {"diff", "--- " + path_text + "\n+++ " + path_text + "\n@@ line " +
                std::to_string(changed_line) + " @@\n"},
            {"patch", "--- a/" + path_text + "\n+++ b/" + path_text + "\n"},
            {"firstChangedLine", changed_line},
        };
        return Result<agent::ToolResult>::success(std::move(result));
    }
};

class ShellTool final : public ToolBase {
public:
    ShellTool(CodingToolOptions options, bool powershell) : ToolBase(std::move(options)), powershell_(powershell) {
        descriptor_.name = powershell_ ? "powershell" : "bash";
        descriptor_.label = descriptor_.name;
        descriptor_.description = "Execute a " + std::string(powershell_ ? "PowerShell" : "bash") +
            " command in the current directory. Returns stdout and stderr, truncated to the last "
            "2000 lines or 50KB. Full truncated output is saved to a temp file.";
        descriptor_.parameters = JsonValue::Object{
            {"type", "object"}, {"properties", JsonValue::Object{
                {"command", JsonValue::Object{{"type", "string"}}},
                {"timeout", JsonValue::Object{{"type", "number"}}}}},
            {"required", JsonValue::Array{JsonValue("command")}}, {"additionalProperties", false}};
    }

    Result<JsonValue::Object> validate(const JsonValue::Object& arguments) const override {
        auto command = required_string(arguments, "command", descriptor_.name);
        if (!command) return Result<JsonValue::Object>::failure(command.error());
        if (const auto timeout = arguments.find("timeout"); timeout != arguments.end() &&
            (!timeout->second.is_number() || timeout->second.as_number() <= 0.0 ||
             timeout->second.as_number() > 86'400.0)) {
            return Result<JsonValue::Object>::failure(make_error(
                ErrorCategory::Validation, "invalid_timeout",
                "Invalid timeout: must be between 0 and 86400 seconds"));
        }
        return Result<JsonValue::Object>::success(arguments);
    }

    Result<agent::ToolResult> execute(
        std::string_view, const JsonValue::Object& arguments, std::stop_token stop_token,
        const agent::ToolUpdateSink& update) override {
        auto aborted = check_not_aborted(stop_token);
        if (!aborted) return Result<agent::ToolResult>::failure(aborted.error());
        auto command = arguments.at("command").as_string();
        if (powershell_) {
#ifdef _WIN32
            command = "powershell.exe -NoLogo -NoProfile -NonInteractive -Command \"" + command + "\"";
#else
            command = "pwsh -NoLogo -NoProfile -NonInteractive -Command \"" + command + "\"";
#endif
        } else if (options_.shell_path) {
            command = "\"" + options_.shell_path->string() + "\" -lc \"" + command + "\"";
        }
        ProcessRequest request;
        request.command = std::move(command);
        request.working_directory = options_.cwd;
        request.timeout = std::chrono::seconds(86'400);
        if (const auto timeout = arguments.find("timeout"); timeout != arguments.end()) {
            request.timeout = std::chrono::seconds(static_cast<long long>(timeout->second.as_number()));
        }
        request.environment = options_.environment;
        if (options_.session_id) request.environment["RUNI_SESSION_ID"] = *options_.session_id;
        if (options_.session_file) request.environment["RUNI_SESSION_FILE"] = options_.session_file->string();
        if (options_.provider) request.environment["RUNI_PROVIDER"] = *options_.provider;
        if (options_.model) request.environment["RUNI_MODEL"] = *options_.model;
        if (options_.reasoning_level) request.environment["RUNI_REASONING_LEVEL"] = *options_.reasoning_level;
        ProcessRunner runner;
        auto process = runner.run(request, stop_token);
        if (!process) return Result<agent::ToolResult>::failure(process.error());
        auto output = process.value().stdout_text;
        if (!process.value().stderr_text.empty()) {
            if (!output.empty() && output.back() != '\n') output.push_back('\n');
            output += process.value().stderr_text;
        }
        const auto truncation = truncate_tail(output);
        std::optional<std::filesystem::path> full_output;
        auto text = truncation.content.empty() ? std::string("(no output)") : truncation.content;
        if (truncation.truncated) {
            std::error_code error;
            const auto temp = std::filesystem::temp_directory_path(error);
            if (!error) {
                full_output = temp / ((powershell_ ? "runi-powershell-" : "runi-bash-") + random_hex(8) + ".log");
                if (!write_text(*full_output, output)) full_output.reset();
            }
            const auto first = truncation.total_lines - truncation.output_lines + 1;
            text += "\n\n[Showing lines " + std::to_string(first) + "-" +
                std::to_string(truncation.total_lines) + " of " + std::to_string(truncation.total_lines);
            if (truncation.truncated_by == TruncatedBy::Bytes) text += " (50.0KB limit)";
            if (full_output) text += ". Full output: " + full_output->string();
            text += "]";
        }
        agent::ToolResult result;
        result.content.emplace_back(ai::TextContent{text});
        if (truncation.truncated) {
            JsonValue::Object details{{"truncation", truncation_to_json(truncation)}};
            if (full_output) details["fullOutputPath"] = full_output->string();
            result.details = std::move(details);
        }
        update(result);
        if (process.value().exit_code != 0) return Result<agent::ToolResult>::failure(make_error(
            ErrorCategory::ToolExecution, "command_failed",
            text + "\n\nCommand exited with code " + std::to_string(process.value().exit_code)));
        return Result<agent::ToolResult>::success(std::move(result));
    }

private:
    bool powershell_{false};
};

std::regex glob_regex(std::string_view pattern, bool insensitive = false) {
    std::string expression{"^"};
    for (std::size_t index = 0; index < pattern.size(); ++index) {
        const auto character = pattern[index];
        if (character == '*') {
            if (index + 1 < pattern.size() && pattern[index + 1] == '*') {
                ++index;
                if (index + 1 < pattern.size() && pattern[index + 1] == '/') {
                    ++index;
                    expression += "(?:.*/)?";
                } else expression += ".*";
            } else expression += "[^/]*";
        } else if (character == '?') expression += "[^/]";
        else if (std::string_view(".^$|()[]{}+\\").find(character) != std::string_view::npos) {
            expression.push_back('\\');
            expression.push_back(character);
        } else if (character == '\\') expression.push_back('/');
        else expression.push_back(character);
    }
    expression.push_back('$');
    return std::regex(expression, insensitive ? std::regex::icase : std::regex::ECMAScript);
}

bool path_matches(const std::filesystem::path& relative, const std::optional<std::regex>& pattern) {
    return !pattern || std::regex_match(relative.generic_string(), *pattern) ||
        std::regex_match(relative.filename().generic_string(), *pattern);
}

bool skip_directory(const std::filesystem::path& path) {
    const auto name = path.filename().string();
    return name == ".git" || name == "node_modules";
}

std::size_t positive_limit(const JsonValue::Object& arguments, std::size_t fallback) {
    const auto iterator = arguments.find("limit");
    if (iterator == arguments.end() || !iterator->second.is_number() || iterator->second.as_number() <= 0.0) {
        return fallback;
    }
    return static_cast<std::size_t>(iterator->second.as_number());
}

Result<void> optional_non_negative(
    const JsonValue::Object& arguments, std::string_view key, std::string_view tool) {
    const auto iterator = arguments.find(key);
    if (iterator != arguments.end() &&
        (!iterator->second.is_number() || iterator->second.as_number() < 0.0)) {
        return Result<void>::failure(make_error(
            ErrorCategory::Validation, "invalid_" + std::string(tool) + "_arguments",
            std::string(key) + " must be a non-negative number"));
    }
    return Result<void>::success();
}

class LsTool final : public ToolBase {
public:
    explicit LsTool(CodingToolOptions options) : ToolBase(std::move(options)) {
        descriptor_.name = "ls";
        descriptor_.label = "ls";
        descriptor_.description =
            "List directory contents alphabetically, including dotfiles and '/' suffixes for directories.";
        descriptor_.parameters = JsonValue::Object{{"type", "object"}, {"properties", JsonValue::Object{
            {"path", JsonValue::Object{{"type", "string"}}},
            {"limit", JsonValue::Object{{"type", "number"}}}}}};
    }

    Result<JsonValue::Object> validate(const JsonValue::Object& arguments) const override {
        if (const auto path = arguments.find("path"); path != arguments.end() && !path->second.is_string()) {
            return Result<JsonValue::Object>::failure(make_error(
                ErrorCategory::Validation, "invalid_ls_arguments", "path must be a string"));
        }
        auto checked = optional_non_negative(arguments, "limit", "ls");
        return checked ? Result<JsonValue::Object>::success(arguments)
                       : Result<JsonValue::Object>::failure(checked.error());
    }

    Result<agent::ToolResult> execute(
        std::string_view, const JsonValue::Object& arguments, std::stop_token token,
        const agent::ToolUpdateSink&) override {
        auto aborted = check_not_aborted(token);
        if (!aborted) return Result<agent::ToolResult>::failure(aborted.error());
        const auto path = resolve_path(options_.cwd,
            arguments.contains("path") ? arguments.at("path").as_string() : ".");
        std::error_code error;
        if (!std::filesystem::is_directory(path, error)) return Result<agent::ToolResult>::failure(make_error(
            ErrorCategory::ToolExecution, "not_a_directory", "Not a directory: " + path.string()));
        std::vector<std::string> entries;
        for (const auto& item : std::filesystem::directory_iterator(path, error)) {
            if (error) break;
            auto name = item.path().filename().string();
            if (item.is_directory(error)) name.push_back('/');
            entries.push_back(std::move(name));
        }
        if (error) return Result<agent::ToolResult>::failure(make_error(
            ErrorCategory::ToolExecution, "list_failed", error.message()));
        std::sort(entries.begin(), entries.end());
        const auto limit = positive_limit(arguments, 500);
        const bool limited = entries.size() > limit;
        if (limited) entries.resize(limit);
        std::ostringstream output;
        for (std::size_t index = 0; index < entries.size(); ++index) {
            if (index) output << '\n';
            output << entries[index];
        }
        const auto truncation = truncate_head(output.str(), entries.size() + 1, kDefaultMaxToolBytes);
        agent::ToolResult result;
        result.content.emplace_back(ai::TextContent{truncation.content.empty() ? "(empty directory)" : truncation.content});
        JsonValue::Object details;
        if (limited) details["entryLimitReached"] = limit;
        if (truncation.truncated) details["truncation"] = truncation_to_json(truncation);
        if (!details.empty()) result.details = std::move(details);
        return Result<agent::ToolResult>::success(std::move(result));
    }
};

class FindTool final : public ToolBase {
public:
    explicit FindTool(CodingToolOptions options) : ToolBase(std::move(options)) {
        descriptor_.name = "find";
        descriptor_.label = "find";
        descriptor_.description = "Find files by glob and return paths relative to the search directory.";
        descriptor_.parameters = JsonValue::Object{{"type", "object"}, {"properties", JsonValue::Object{
            {"pattern", JsonValue::Object{{"type", "string"}}},
            {"path", JsonValue::Object{{"type", "string"}}},
            {"limit", JsonValue::Object{{"type", "number"}}}}},
            {"required", JsonValue::Array{JsonValue("pattern")}}};
    }

    Result<JsonValue::Object> validate(const JsonValue::Object& arguments) const override {
        auto pattern = required_string(arguments, "pattern", "find");
        if (!pattern) return Result<JsonValue::Object>::failure(pattern.error());
        if (const auto path = arguments.find("path"); path != arguments.end() && !path->second.is_string()) {
            return Result<JsonValue::Object>::failure(make_error(
                ErrorCategory::Validation, "invalid_find_arguments", "path must be a string"));
        }
        auto checked = optional_non_negative(arguments, "limit", "find");
        return checked ? Result<JsonValue::Object>::success(arguments)
                       : Result<JsonValue::Object>::failure(checked.error());
    }

    Result<agent::ToolResult> execute(
        std::string_view, const JsonValue::Object& arguments, std::stop_token token,
        const agent::ToolUpdateSink&) override {
        const auto root = resolve_path(options_.cwd,
            arguments.contains("path") ? arguments.at("path").as_string() : ".");
        std::error_code error;
        if (!std::filesystem::exists(root, error)) return Result<agent::ToolResult>::failure(make_error(
            ErrorCategory::ToolExecution, "search_path_missing", "Search path does not exist: " + root.string()));
        std::optional<std::regex> pattern;
        try { pattern = glob_regex(arguments.at("pattern").as_string()); }
        catch (const std::regex_error& value) {
            return Result<agent::ToolResult>::failure(make_error(ErrorCategory::Validation, "invalid_glob", value.what()));
        }
        std::vector<std::string> matches;
        for (std::filesystem::recursive_directory_iterator iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, error), end;
             iterator != end && !error; iterator.increment(error)) {
            if (token.stop_requested()) return Result<agent::ToolResult>::failure(make_error(
                ErrorCategory::ToolExecution, "aborted", "Operation aborted"));
            if (iterator->is_directory(error) && skip_directory(iterator->path())) {
                iterator.disable_recursion_pending();
                continue;
            }
            if (!iterator->is_regular_file(error)) continue;
            auto relative = std::filesystem::relative(iterator->path(), root, error);
            if (!error && path_matches(relative, pattern)) matches.push_back(relative.generic_string());
            error.clear();
        }
        std::sort(matches.begin(), matches.end());
        const auto limit = positive_limit(arguments, kDefaultSearchLimit);
        const bool limited = matches.size() > limit;
        if (limited) matches.resize(limit);
        std::ostringstream output;
        for (std::size_t index = 0; index < matches.size(); ++index) {
            if (index) output << '\n';
            output << matches[index];
        }
        const auto truncation = truncate_head(output.str(), matches.size() + 1, kDefaultMaxToolBytes);
        agent::ToolResult result;
        result.content.emplace_back(ai::TextContent{truncation.content.empty() ? "No files found" : truncation.content});
        JsonValue::Object details;
        if (limited) details["resultLimitReached"] = limit;
        if (truncation.truncated) details["truncation"] = truncation_to_json(truncation);
        if (!details.empty()) result.details = std::move(details);
        return Result<agent::ToolResult>::success(std::move(result));
    }
};

class GrepTool final : public ToolBase {
public:
    explicit GrepTool(CodingToolOptions options) : ToolBase(std::move(options)) {
        descriptor_.name = "grep";
        descriptor_.label = "grep";
        descriptor_.description =
            "Search file contents by regex or literal string and return path, line number and text.";
        descriptor_.parameters = JsonValue::Object{{"type", "object"}, {"properties", JsonValue::Object{
            {"pattern", JsonValue::Object{{"type", "string"}}},
            {"path", JsonValue::Object{{"type", "string"}}},
            {"glob", JsonValue::Object{{"type", "string"}}},
            {"ignoreCase", JsonValue::Object{{"type", "boolean"}}},
            {"literal", JsonValue::Object{{"type", "boolean"}}},
            {"context", JsonValue::Object{{"type", "number"}}},
            {"limit", JsonValue::Object{{"type", "number"}}}}},
            {"required", JsonValue::Array{JsonValue("pattern")}}};
    }

    Result<JsonValue::Object> validate(const JsonValue::Object& arguments) const override {
        auto pattern = required_string(arguments, "pattern", "grep");
        if (!pattern) return Result<JsonValue::Object>::failure(pattern.error());
        for (const auto key : {"path", "glob"}) {
            if (const auto value = arguments.find(key); value != arguments.end() && !value->second.is_string()) {
                return Result<JsonValue::Object>::failure(make_error(
                    ErrorCategory::Validation, "invalid_grep_arguments", std::string(key) + " must be a string"));
            }
        }
        for (const auto key : {"ignoreCase", "literal"}) {
            if (const auto value = arguments.find(key); value != arguments.end() && !value->second.is_bool()) {
                return Result<JsonValue::Object>::failure(make_error(
                    ErrorCategory::Validation, "invalid_grep_arguments", std::string(key) + " must be boolean"));
            }
        }
        for (const auto key : {"context", "limit"}) {
            auto checked = optional_non_negative(arguments, key, "grep");
            if (!checked) return Result<JsonValue::Object>::failure(checked.error());
        }
        return Result<JsonValue::Object>::success(arguments);
    }

    Result<agent::ToolResult> execute(
        std::string_view, const JsonValue::Object& arguments, std::stop_token token,
        const agent::ToolUpdateSink&) override {
        const auto root = resolve_path(options_.cwd,
            arguments.contains("path") ? arguments.at("path").as_string() : ".");
        std::error_code error;
        if (!std::filesystem::exists(root, error)) return Result<agent::ToolResult>::failure(make_error(
            ErrorCategory::ToolExecution, "search_path_missing", "Search path does not exist: " + root.string()));
        const bool insensitive = arguments.contains("ignoreCase") && arguments.at("ignoreCase").bool_or();
        const bool literal = arguments.contains("literal") && arguments.at("literal").bool_or();
        std::optional<std::regex> file_pattern;
        std::optional<std::regex> search_pattern;
        try {
            if (arguments.contains("glob")) file_pattern = glob_regex(arguments.at("glob").as_string(), insensitive);
            if (!literal) search_pattern.emplace(arguments.at("pattern").as_string(),
                insensitive ? std::regex::icase : std::regex::ECMAScript);
        } catch (const std::regex_error& value) {
            return Result<agent::ToolResult>::failure(make_error(ErrorCategory::Validation, "invalid_regex", value.what()));
        }
        auto literal_pattern = arguments.at("pattern").as_string();
        if (insensitive) std::transform(literal_pattern.begin(), literal_pattern.end(), literal_pattern.begin(),
            [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
        const auto context = arguments.contains("context")
            ? static_cast<std::size_t>(arguments.at("context").as_number()) : std::size_t{0};
        const auto limit = positive_limit(arguments, 100);
        std::vector<std::filesystem::path> files;
        if (std::filesystem::is_regular_file(root, error)) files.push_back(root);
        else for (std::filesystem::recursive_directory_iterator iterator(
                      root, std::filesystem::directory_options::skip_permission_denied, error), end;
                  iterator != end && !error; iterator.increment(error)) {
            if (iterator->is_directory(error) && skip_directory(iterator->path())) {
                iterator.disable_recursion_pending();
                continue;
            }
            if (!iterator->is_regular_file(error)) continue;
            auto relative = std::filesystem::relative(iterator->path(), root, error);
            if (!error && path_matches(relative, file_pattern)) files.push_back(iterator->path());
            error.clear();
        }
        std::sort(files.begin(), files.end());
        std::ostringstream output;
        std::size_t matches = 0;
        bool lines_truncated = false;
        for (const auto& file : files) {
            if (token.stop_requested()) return Result<agent::ToolResult>::failure(make_error(
                ErrorCategory::ToolExecution, "aborted", "Operation aborted"));
            auto content = read_binary(file);
            if (!content || content.value().find('\0') != std::string::npos) continue;
            const auto lines = split_lines(content.value());
            std::set<std::size_t> selected;
            std::set<std::size_t> matched;
            for (std::size_t index = 0; index < lines.size() && matches < limit; ++index) {
                auto haystack = std::string(lines[index]);
                bool found = search_pattern ? std::regex_search(haystack, *search_pattern) : false;
                if (!search_pattern) {
                    if (insensitive) std::transform(haystack.begin(), haystack.end(), haystack.begin(),
                        [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
                    found = haystack.find(literal_pattern) != std::string::npos;
                }
                if (!found) continue;
                ++matches;
                matched.insert(index);
                const auto begin = index > context ? index - context : 0;
                const auto end = std::min(lines.size(), index + context + 1);
                for (std::size_t line = begin; line < end; ++line) selected.insert(line);
            }
            std::error_code relative_error;
            auto relative = std::filesystem::is_regular_file(root, relative_error) ? file.filename() :
                std::filesystem::relative(file, root, relative_error);
            if (relative_error) relative = file;
            for (const auto index : selected) {
                auto text = std::string(lines[index]);
                if (text.size() > kGrepMaxLineLength) {
                    text.resize(kGrepMaxLineLength);
                    text += "...";
                    lines_truncated = true;
                }
                const auto delimiter = matched.contains(index) ? ':' : '-';
                output << relative.generic_string() << delimiter << index + 1 << delimiter << text << '\n';
            }
            if (matches >= limit) break;
        }
        auto text = output.str();
        if (!text.empty()) text.pop_back();
        const auto truncation = truncate_head(text);
        agent::ToolResult result;
        result.content.emplace_back(ai::TextContent{truncation.content.empty() ? "No matches found" : truncation.content});
        JsonValue::Object details;
        if (matches >= limit) details["matchLimitReached"] = limit;
        if (lines_truncated) details["linesTruncated"] = true;
        if (truncation.truncated) details["truncation"] = truncation_to_json(truncation);
        if (!details.empty()) result.details = std::move(details);
        return Result<agent::ToolResult>::success(std::move(result));
    }
};

}  // namespace

agent::ToolPtr create_read_tool(CodingToolOptions options) {
    return std::make_shared<ReadTool>(std::move(options));
}
agent::ToolPtr create_write_tool(CodingToolOptions options) {
    return std::make_shared<WriteTool>(std::move(options));
}
agent::ToolPtr create_edit_tool(CodingToolOptions options) {
    return std::make_shared<EditTool>(std::move(options));
}
agent::ToolPtr create_bash_tool(CodingToolOptions options) {
    return std::make_shared<ShellTool>(std::move(options), false);
}
agent::ToolPtr create_powershell_tool(CodingToolOptions options) {
    return std::make_shared<ShellTool>(std::move(options), true);
}
agent::ToolPtr create_grep_tool(CodingToolOptions options) {
    return std::make_shared<GrepTool>(std::move(options));
}
agent::ToolPtr create_find_tool(CodingToolOptions options) {
    return std::make_shared<FindTool>(std::move(options));
}
agent::ToolPtr create_ls_tool(CodingToolOptions options) {
    return std::make_shared<LsTool>(std::move(options));
}

std::vector<agent::ToolPtr> create_coding_tools(CodingToolOptions options) {
    return {create_read_tool(options), create_bash_tool(options),
        create_edit_tool(options), create_write_tool(std::move(options))};
}

std::vector<agent::ToolPtr> create_read_only_tools(CodingToolOptions options) {
    return {create_read_tool(options), create_grep_tool(options),
        create_find_tool(options), create_ls_tool(std::move(options))};
}

std::vector<agent::ToolPtr> create_all_tools(CodingToolOptions options) {
    return {create_read_tool(options), create_bash_tool(options), create_powershell_tool(options),
        create_edit_tool(options), create_write_tool(options), create_grep_tool(options),
        create_find_tool(options), create_ls_tool(std::move(options))};
}

}  // namespace runi::harness
