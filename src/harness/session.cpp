#include "runi/harness/session.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <type_traits>

#include "runi/core/error.hpp"
#include "runi/core/json_codec.hpp"
#include "runi/core/time.hpp"

namespace runi::harness {
namespace {

JsonValue::Array agent_messages_to_json(const std::vector<ai::AgentMessage>& messages) {
    JsonValue::Array result;
    result.reserve(messages.size());
    for (const auto& message : messages) result.push_back(ai::to_json(message));
    return result;
}

JsonValue::Array user_content_to_json(const std::vector<ai::UserContent>& content) {
    ai::CustomMessage message;
    message.content = content;
    const auto value = ai::to_json(ai::AgentMessage(message));
    return value.find("content") == nullptr ? JsonValue::Array{} : value.find("content")->as_array();
}

std::optional<std::string> optional_string(const JsonValue& value, std::string_view key) {
    const auto* found = value.find(key);
    if (found == nullptr || found->is_null()) return std::nullopt;
    return found->is_string() ? std::optional(found->as_string()) : std::nullopt;
}

Result<EntryBase> parse_base(const JsonValue& value) {
    const auto id = optional_string(value, "id");
    const auto timestamp = optional_string(value, "timestamp");
    if (!id || !timestamp) return Result<EntryBase>::failure(make_error(
        ErrorCategory::Parse, "invalid_session_entry", "session entry requires id and timestamp"));
    return Result<EntryBase>::success(EntryBase{*id, optional_string(value, "parentId"), *timestamp});
}

std::string entry_type(const SessionEntry& entry) {
    return std::visit([](const auto& value) -> std::string {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, MessageEntry>) return "message";
        if constexpr (std::is_same_v<T, ThinkingLevelChangeEntry>) return "thinking_level_change";
        if constexpr (std::is_same_v<T, ModelChangeEntry>) return "model_change";
        if constexpr (std::is_same_v<T, CompactionEntry>) return "compaction";
        if constexpr (std::is_same_v<T, BranchSummaryEntry>) return "branch_summary";
        if constexpr (std::is_same_v<T, CustomEntry>) return "custom";
        if constexpr (std::is_same_v<T, CustomMessageEntry>) return "custom_message";
        if constexpr (std::is_same_v<T, LabelEntry>) return "label";
        return "session_info";
    }, entry);
}

JsonValue::Object base_json(const SessionEntry& entry) {
    const auto& base = entry_base(entry);
    JsonValue::Object result{
        {"type", entry_type(entry)}, {"id", base.id}, {"timestamp", base.timestamp},
    };
    result["parentId"] = base.parent_id ? JsonValue(*base.parent_id) : JsonValue(nullptr);
    return result;
}

std::filesystem::path normalize(const std::filesystem::path& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) absolute = path;
    return absolute.lexically_normal();
}

std::string encoded_cwd(const std::filesystem::path& cwd) {
    auto text = normalize(cwd).generic_string();
    for (auto& character : text) {
        if (character == '/' || character == '\\' || character == ':' || character == ' ') character = '-';
    }
    while (!text.empty() && text.front() == '-') text.erase(text.begin());
    return "--" + text + "--";
}

Result<void> write_line(const std::filesystem::path& file, const JsonValue& value, bool truncate) {
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    if (error) return Result<void>::failure(make_error(
        ErrorCategory::Persistence, "session_mkdir_failed", "failed to create session directory: " + error.message()));
    std::ofstream output(file, std::ios::binary | (truncate ? std::ios::trunc : std::ios::app));
    if (!output) return Result<void>::failure(make_error(
        ErrorCategory::Persistence, "session_open_failed", "failed to open session file: " + file.string()));
    output << dump_json(value) << '\n';
    output.flush();
    if (!output) return Result<void>::failure(make_error(
        ErrorCategory::Persistence, "session_write_failed", "failed to write session file: " + file.string()));
    return Result<void>::success();
}

std::vector<SessionEntry> active_path(
    const std::vector<SessionEntry>& entries,
    const std::map<std::string, std::size_t, std::less<>>& by_id,
    const std::optional<std::string>& leaf_id) {
    std::vector<SessionEntry> reversed;
    auto current = leaf_id;
    std::set<std::string, std::less<>> visited;
    while (current) {
        if (!visited.insert(*current).second) break;
        const auto iterator = by_id.find(*current);
        if (iterator == by_id.end()) break;
        const auto& entry = entries[iterator->second];
        reversed.push_back(entry);
        current = entry_base(entry).parent_id;
    }
    std::reverse(reversed.begin(), reversed.end());
    return reversed;
}

std::vector<ai::AgentMessage> entry_messages(const SessionEntry& entry) {
    return std::visit([](const auto& value) -> std::vector<ai::AgentMessage> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, MessageEntry>) {
            return {value.message};
        } else if constexpr (std::is_same_v<T, CompactionEntry>) {
            std::vector<ai::AgentMessage> result;
            result.emplace_back(ai::CompactionSummaryMessage{
                value.summary, value.tokens_before, ai::unix_time_ms(),
            });
            result.insert(result.end(), value.retained_tail.begin(), value.retained_tail.end());
            return result;
        } else if constexpr (std::is_same_v<T, BranchSummaryEntry>) {
            return {ai::BranchSummaryMessage{value.summary, value.from_id, ai::unix_time_ms()}};
        } else if constexpr (std::is_same_v<T, CustomMessageEntry>) {
            return {ai::CustomMessage{value.custom_type, value.content, value.display, value.details, ai::unix_time_ms()}};
        }
        return {};
    }, entry);
}

Result<std::vector<ai::AgentMessage>> parse_message_array(const JsonValue* value) {
    if (value == nullptr || !value->is_array()) return Result<std::vector<ai::AgentMessage>>::success({});
    std::vector<ai::AgentMessage> result;
    for (const auto& item : value->as_array()) {
        auto message = ai::agent_message_from_json(item);
        if (!message) return Result<std::vector<ai::AgentMessage>>::failure(message.error());
        result.push_back(std::move(message.value()));
    }
    return Result<std::vector<ai::AgentMessage>>::success(std::move(result));
}

}  // namespace

const EntryBase& entry_base(const SessionEntry& entry) {
    return std::visit([](const auto& value) -> const EntryBase& { return value.base; }, entry);
}

JsonValue session_header_to_json(const SessionHeader& header) {
    JsonValue::Object result{
        {"type", "session"}, {"version", header.version}, {"id", header.id},
        {"timestamp", header.timestamp}, {"cwd", header.cwd.generic_string()},
    };
    if (header.parent_session) result["parentSession"] = header.parent_session->generic_string();
    return result;
}

JsonValue session_entry_to_json(const SessionEntry& entry) {
    auto object = base_json(entry);
    std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, MessageEntry>) {
            object["message"] = ai::to_json(value.message);
        } else if constexpr (std::is_same_v<T, ThinkingLevelChangeEntry>) {
            object["thinkingLevel"] = std::string(ai::to_string(value.thinking_level));
        } else if constexpr (std::is_same_v<T, ModelChangeEntry>) {
            object["provider"] = value.provider;
            object["modelId"] = value.model_id;
        } else if constexpr (std::is_same_v<T, CompactionEntry>) {
            object["summary"] = value.summary;
            object["tokensBefore"] = static_cast<std::int64_t>(value.tokens_before);
            object["retainedTail"] = agent_messages_to_json(value.retained_tail);
            object["details"] = value.details;
            object["fromHook"] = value.from_hook;
            if (value.first_kept_entry_id) object["firstKeptEntryId"] = *value.first_kept_entry_id;
            if (value.usage) object["usage"] = ai::to_json(*value.usage);
        } else if constexpr (std::is_same_v<T, BranchSummaryEntry>) {
            object["fromId"] = value.from_id;
            object["summary"] = value.summary;
            object["details"] = value.details;
            object["fromHook"] = value.from_hook;
            if (value.usage) object["usage"] = ai::to_json(*value.usage);
        } else if constexpr (std::is_same_v<T, CustomEntry>) {
            object["customType"] = value.custom_type;
            object["data"] = value.data;
        } else if constexpr (std::is_same_v<T, CustomMessageEntry>) {
            object["customType"] = value.custom_type;
            object["content"] = user_content_to_json(value.content);
            object["display"] = value.display;
            object["details"] = value.details;
        } else if constexpr (std::is_same_v<T, LabelEntry>) {
            object["targetId"] = value.target_id;
            object["label"] = value.label ? JsonValue(*value.label) : JsonValue(nullptr);
        } else if constexpr (std::is_same_v<T, SessionInfoEntry>) {
            object["name"] = value.name ? JsonValue(*value.name) : JsonValue(nullptr);
        }
    }, entry);
    return object;
}

Result<SessionHeader> session_header_from_json(const JsonValue& value) {
    if (!value.is_object() || value.find("type") == nullptr || value.find("type")->string_or() != "session") {
        return Result<SessionHeader>::failure(make_error(ErrorCategory::Parse, "invalid_session_header", "invalid session header"));
    }
    const auto id = optional_string(value, "id");
    const auto timestamp = optional_string(value, "timestamp");
    const auto cwd = optional_string(value, "cwd");
    if (!id || !timestamp || !cwd) return Result<SessionHeader>::failure(make_error(
        ErrorCategory::Parse, "invalid_session_header", "session header requires id, timestamp and cwd"));
    SessionHeader header;
    header.version = value.find("version") ? static_cast<int>(value.find("version")->integer_or(1)) : 1;
    header.id = *id;
    header.timestamp = *timestamp;
    header.cwd = *cwd;
    if (const auto parent = optional_string(value, "parentSession")) header.parent_session = *parent;
    return Result<SessionHeader>::success(std::move(header));
}

Result<SessionEntry> session_entry_from_json(const JsonValue& value) {
    if (!value.is_object() || value.find("type") == nullptr || !value.find("type")->is_string()) {
        return Result<SessionEntry>::failure(make_error(ErrorCategory::Parse, "invalid_session_entry", "session entry requires type"));
    }
    auto base = parse_base(value);
    if (!base) return Result<SessionEntry>::failure(base.error());
    const auto type = value.find("type")->as_string();
    if (type == "message") {
        const auto* raw = value.find("message");
        if (raw == nullptr) return Result<SessionEntry>::failure(make_error(ErrorCategory::Parse, "missing_message", "message entry requires message"));
        auto message = ai::agent_message_from_json(*raw);
        if (!message) return Result<SessionEntry>::failure(message.error());
        return Result<SessionEntry>::success(MessageEntry{std::move(base.value()), std::move(message.value())});
    }
    if (type == "thinking_level_change") {
        const auto text = optional_string(value, "thinkingLevel");
        const auto level = text ? ai::parse_thinking_level(*text) : std::nullopt;
        if (!level) return Result<SessionEntry>::failure(make_error(ErrorCategory::Parse, "invalid_thinking_level", "invalid thinking level entry"));
        return Result<SessionEntry>::success(ThinkingLevelChangeEntry{std::move(base.value()), *level});
    }
    if (type == "model_change") {
        return Result<SessionEntry>::success(ModelChangeEntry{
            std::move(base.value()), optional_string(value, "provider").value_or(""), optional_string(value, "modelId").value_or(""),
        });
    }
    if (type == "compaction") {
        auto tail = parse_message_array(value.find("retainedTail"));
        if (!tail) return Result<SessionEntry>::failure(tail.error());
        const auto before = value.find("tokensBefore") ? value.find("tokensBefore")->integer_or() : 0;
        CompactionEntry entry;
        entry.base = std::move(base.value());
        entry.summary = optional_string(value, "summary").value_or("");
        entry.first_kept_entry_id = optional_string(value, "firstKeptEntryId");
        entry.retained_tail = std::move(tail.value());
        entry.tokens_before = static_cast<std::uint64_t>(std::max<std::int64_t>(0, before));
        if (const auto* details = value.find("details")) entry.details = *details;
        entry.from_hook = value.find("fromHook") ? value.find("fromHook")->bool_or() : false;
        return Result<SessionEntry>::success(std::move(entry));
    }
    if (type == "branch_summary") {
        BranchSummaryEntry entry;
        entry.base = std::move(base.value());
        entry.from_id = optional_string(value, "fromId").value_or("");
        entry.summary = optional_string(value, "summary").value_or("");
        if (const auto* details = value.find("details")) entry.details = *details;
        entry.from_hook = value.find("fromHook") ? value.find("fromHook")->bool_or() : false;
        return Result<SessionEntry>::success(std::move(entry));
    }
    if (type == "custom") {
        CustomEntry entry{std::move(base.value()), optional_string(value, "customType").value_or(""), JsonValue::Object{}};
        if (const auto* data = value.find("data")) entry.data = *data;
        return Result<SessionEntry>::success(std::move(entry));
    }
    if (type == "custom_message") {
        JsonValue::Object raw{
            {"role", "custom"}, {"customType", optional_string(value, "customType").value_or("")},
            {"content", value.find("content") ? *value.find("content") : JsonValue::Array{}},
            {"display", value.find("display") ? value.find("display")->bool_or(true) : true},
            {"details", value.find("details") ? *value.find("details") : JsonValue::Object{}},
            {"timestamp", 0},
        };
        auto parsed = ai::agent_message_from_json(JsonValue(std::move(raw)));
        if (!parsed || !std::holds_alternative<ai::CustomMessage>(parsed.value())) {
            return Result<SessionEntry>::failure(parsed
                ? make_error(ErrorCategory::Parse, "invalid_custom_message", "custom message content is invalid")
                : parsed.error());
        }
        auto wrapper = std::get<ai::CustomMessage>(std::move(parsed.value()));
        return Result<SessionEntry>::success(CustomMessageEntry{
            std::move(base.value()), std::move(wrapper.custom_type), std::move(wrapper.content),
            wrapper.display, std::move(wrapper.details),
        });
    }
    if (type == "label") return Result<SessionEntry>::success(LabelEntry{
        std::move(base.value()), optional_string(value, "targetId").value_or(""), optional_string(value, "label"),
    });
    if (type == "session_info") return Result<SessionEntry>::success(SessionInfoEntry{
        std::move(base.value()), optional_string(value, "name"),
    });
    return Result<SessionEntry>::failure(make_error(ErrorCategory::Parse, "unknown_session_entry", "unknown session entry type: " + type));
}

SessionManager::SessionManager(
    SessionHeader header,
    std::filesystem::path session_dir,
    std::optional<std::filesystem::path> session_file,
    std::vector<SessionEntry> entries,
    std::optional<std::string> leaf_id)
    : header_(std::move(header)), session_dir_(std::move(session_dir)), session_file_(std::move(session_file)),
      entries_(std::move(entries)), leaf_id_(std::move(leaf_id)) {
    rebuild_index();
}

SessionManager::SessionManager(SessionManager&& other) noexcept {
    std::lock_guard lock(other.mutex_);
    header_ = std::move(other.header_);
    session_dir_ = std::move(other.session_dir_);
    session_file_ = std::move(other.session_file_);
    entries_ = std::move(other.entries_);
    by_id_ = std::move(other.by_id_);
    leaf_id_ = std::move(other.leaf_id_);
}

SessionManager& SessionManager::operator=(SessionManager&& other) noexcept {
    if (this == &other) return *this;
    std::scoped_lock lock(mutex_, other.mutex_);
    header_ = std::move(other.header_);
    session_dir_ = std::move(other.session_dir_);
    session_file_ = std::move(other.session_file_);
    entries_ = std::move(other.entries_);
    by_id_ = std::move(other.by_id_);
    leaf_id_ = std::move(other.leaf_id_);
    return *this;
}

Result<SessionManager> SessionManager::create(
    std::filesystem::path cwd_value,
    std::optional<std::filesystem::path> session_dir_value,
    std::optional<std::string> requested_id) {
    cwd_value = normalize(cwd_value.empty() ? std::filesystem::current_path() : cwd_value);
    auto directory = normalize(session_dir_value.value_or(default_session_dir(cwd_value)));
    SessionHeader header;
    header.id = requested_id.value_or(new_session_id());
    header.timestamp = now_utc();
    header.cwd = cwd_value;
    const auto file = directory / (local_timestamp() + "_" + header.id + ".jsonl");
    SessionManager result(std::move(header), std::move(directory), file, {}, std::nullopt);
    auto persisted = result.persist_header();
    if (!persisted) return Result<SessionManager>::failure(persisted.error());
    return Result<SessionManager>::success(std::move(result));
}

Result<SessionManager> SessionManager::open(
    const std::filesystem::path& file,
    std::optional<std::filesystem::path> session_dir_value,
    std::optional<std::filesystem::path> cwd_override) {
    std::ifstream input(file, std::ios::binary);
    if (!input) return Result<SessionManager>::failure(make_error(
        ErrorCategory::Persistence, "session_open_failed", "failed to open session file: " + file.string()));
    std::string line;
    if (!std::getline(input, line)) return Result<SessionManager>::failure(make_error(
        ErrorCategory::Parse, "empty_session", "session file is empty"));
    auto header_json = parse_json(line);
    if (!header_json) return Result<SessionManager>::failure(header_json.error());
    auto header = session_header_from_json(header_json.value());
    if (!header) return Result<SessionManager>::failure(header.error());
    if (cwd_override) header.value().cwd = normalize(*cwd_override);

    std::vector<SessionEntry> entries;
    std::optional<std::string> previous;
    while (std::getline(input, line)) {
        if (line.empty()) continue;
        auto raw = parse_json(line);
        if (!raw) return Result<SessionManager>::failure(raw.error());
        if (header.value().version < 2 && raw.value().is_object()) {
            raw.value()["id"] = random_hex(8);
            raw.value()["parentId"] = previous ? JsonValue(*previous) : JsonValue(nullptr);
        }
        auto entry_value = session_entry_from_json(raw.value());
        if (!entry_value) return Result<SessionManager>::failure(entry_value.error());
        previous = entry_base(entry_value.value()).id;
        entries.push_back(std::move(entry_value.value()));
    }
    header.value().version = kCurrentSessionVersion;
    auto directory = session_dir_value.value_or(file.parent_path());
    return Result<SessionManager>::success(SessionManager{
        std::move(header.value()), normalize(directory), normalize(file), std::move(entries), previous,
    });
}

SessionManager SessionManager::in_memory(std::filesystem::path cwd_value) {
    SessionHeader header;
    header.id = new_session_id();
    header.timestamp = now_utc();
    header.cwd = normalize(cwd_value.empty() ? std::filesystem::current_path() : cwd_value);
    return SessionManager(std::move(header), {}, std::nullopt, {}, std::nullopt);
}

Result<std::vector<SessionMetadata>> SessionManager::list(
    const std::filesystem::path& cwd_value,
    std::optional<std::filesystem::path> session_dir_value) {
    const auto directory = session_dir_value.value_or(default_session_dir(cwd_value));
    std::vector<SessionMetadata> result;
    std::error_code error;
    if (!std::filesystem::exists(directory, error)) return Result<std::vector<SessionMetadata>>::success({});
    for (const auto& item : std::filesystem::directory_iterator(directory, error)) {
        if (error) break;
        if (!item.is_regular_file() || item.path().extension() != ".jsonl") continue;
        auto session = open(item.path(), directory);
        if (!session) continue;
        const auto& manager = session.value();
        result.push_back(SessionMetadata{
            manager.header_.id, manager.header_.timestamp,
            manager.entries_.empty() ? std::nullopt : std::optional(entry_base(manager.entries_.back()).timestamp),
            manager.header_.parent_session ? std::optional(manager.header_.parent_session->string()) : std::nullopt,
            manager.session_name(), manager.header_.cwd, item.path(),
        });
    }
    std::sort(result.begin(), result.end(), [](const auto& left, const auto& right) {
        return left.updated_at.value_or(left.created_at) > right.updated_at.value_or(right.created_at);
    });
    return Result<std::vector<SessionMetadata>>::success(std::move(result));
}

EntryBase SessionManager::next_base() const {
    return EntryBase{random_hex(8), std::nullopt, now_utc()};
}

Result<std::string> SessionManager::append(SessionEntry entry_value) {
    std::lock_guard lock(mutex_);
    std::visit([&](auto& value) { value.base.parent_id = leaf_id_; }, entry_value);
    const auto id = entry_base(entry_value).id;
    if (by_id_.contains(id)) return Result<std::string>::failure(make_error(
        ErrorCategory::Persistence, "duplicate_entry", "session entry id already exists"));
    auto persisted = persist_entry(entry_value);
    if (!persisted) return Result<std::string>::failure(persisted.error());
    by_id_[id] = entries_.size();
    entries_.push_back(std::move(entry_value));
    leaf_id_ = id;
    return Result<std::string>::success(id);
}

Result<std::string> SessionManager::append_message(ai::AgentMessage message) {
    return append(MessageEntry{next_base(), std::move(message)});
}

Result<std::string> SessionManager::append_thinking_level_change(ai::ThinkingLevel level) {
    return append(ThinkingLevelChangeEntry{next_base(), level});
}

Result<std::string> SessionManager::append_model_change(std::string provider, std::string model_id) {
    return append(ModelChangeEntry{next_base(), std::move(provider), std::move(model_id)});
}

Result<std::string> SessionManager::append_compaction(
    std::string summary,
    std::vector<ai::AgentMessage> retained_tail,
    std::uint64_t tokens_before,
    JsonValue details,
    bool from_hook) {
    return append(CompactionEntry{
        next_base(), std::move(summary), std::nullopt, std::move(retained_tail), tokens_before,
        std::nullopt, std::move(details), from_hook,
    });
}

Result<std::string> SessionManager::append_branch_summary(
    std::string from_id,
    std::string summary,
    JsonValue details,
    bool from_hook) {
    return append(BranchSummaryEntry{
        next_base(), std::move(from_id), std::move(summary), std::nullopt, std::move(details), from_hook,
    });
}

Result<std::string> SessionManager::append_custom_entry(std::string custom_type, JsonValue data) {
    return append(CustomEntry{next_base(), std::move(custom_type), std::move(data)});
}

Result<std::string> SessionManager::append_custom_message(
    std::string custom_type,
    std::vector<ai::UserContent> content,
    bool display,
    JsonValue details) {
    return append(CustomMessageEntry{next_base(), std::move(custom_type), std::move(content), display, std::move(details)});
}

Result<std::string> SessionManager::append_label_change(std::string target_id, std::optional<std::string> label_value) {
    return append(LabelEntry{next_base(), std::move(target_id), std::move(label_value)});
}

Result<std::string> SessionManager::append_session_info(std::optional<std::string> name) {
    return append(SessionInfoEntry{next_base(), std::move(name)});
}

Result<void> SessionManager::branch(const std::optional<std::string>& entry_id) {
    std::lock_guard lock(mutex_);
    if (entry_id && !by_id_.contains(*entry_id)) return Result<void>::failure(make_error(
        ErrorCategory::Validation, "unknown_entry", "cannot branch to an unknown entry"));
    leaf_id_ = entry_id;
    return Result<void>::success();
}

Result<std::string> SessionManager::branch_with_summary(
    const std::optional<std::string>& entry_id,
    std::string from_id,
    std::string summary) {
    auto moved = branch(entry_id);
    if (!moved) return Result<std::string>::failure(moved.error());
    return append_branch_summary(std::move(from_id), std::move(summary));
}

Result<std::filesystem::path> SessionManager::clone_active_branch(
    std::optional<std::filesystem::path> target_dir) {
    const auto branch_entries = active_branch();
    auto cloned = create(cwd(), target_dir.value_or(session_dir()));
    if (!cloned) return Result<std::filesystem::path>::failure(cloned.error());
    cloned.value().header_.parent_session = session_file_;
    auto rewritten = cloned.value().persist_header();
    if (!rewritten) return Result<std::filesystem::path>::failure(rewritten.error());
    for (const auto& source : branch_entries) {
        auto copy = source;
        auto appended = cloned.value().append(std::move(copy));
        if (!appended) return Result<std::filesystem::path>::failure(appended.error());
    }
    return Result<std::filesystem::path>::success(*cloned.value().session_file_);
}

std::vector<SessionEntry> SessionManager::active_branch() const {
    std::lock_guard lock(mutex_);
    return active_path(entries_, by_id_, leaf_id_);
}

SessionContext SessionManager::build_context() const {
    const auto path = active_branch();
    SessionContext result;
    std::size_t start = 0;
    for (std::size_t index = 0; index < path.size(); ++index) {
        if (std::holds_alternative<CompactionEntry>(path[index])) start = index;
    }
    for (const auto& entry_value : path) {
        if (const auto* thinking = std::get_if<ThinkingLevelChangeEntry>(&entry_value)) result.thinking_level = thinking->thinking_level;
        if (const auto* model = std::get_if<ModelChangeEntry>(&entry_value)) result.model = std::pair(model->provider, model->model_id);
    }
    for (std::size_t index = start; index < path.size(); ++index) {
        auto messages = entry_messages(path[index]);
        result.messages.insert(result.messages.end(), messages.begin(), messages.end());
    }
    return result;
}

std::vector<SessionEntry> SessionManager::entries() const {
    std::lock_guard lock(mutex_);
    return entries_;
}

std::optional<SessionEntry> SessionManager::entry(std::string_view id) const {
    std::lock_guard lock(mutex_);
    const auto iterator = by_id_.find(id);
    return iterator == by_id_.end() ? std::nullopt : std::optional(entries_[iterator->second]);
}

std::vector<SessionEntry> SessionManager::children(const std::optional<std::string>& parent_id) const {
    std::lock_guard lock(mutex_);
    std::vector<SessionEntry> result;
    for (const auto& item : entries_) if (entry_base(item).parent_id == parent_id) result.push_back(item);
    return result;
}

std::optional<std::string> SessionManager::label(std::string_view entry_id) const {
    std::lock_guard lock(mutex_);
    std::optional<std::string> result;
    for (const auto& item : entries_) {
        if (const auto* label_entry = std::get_if<LabelEntry>(&item); label_entry && label_entry->target_id == entry_id) result = label_entry->label;
    }
    return result;
}

const SessionHeader& SessionManager::header() const noexcept { return header_; }
const std::filesystem::path& SessionManager::cwd() const noexcept { return header_.cwd; }
const std::filesystem::path& SessionManager::session_dir() const noexcept { return session_dir_; }
const std::optional<std::filesystem::path>& SessionManager::session_file() const noexcept { return session_file_; }
const std::optional<std::string>& SessionManager::leaf_id() const noexcept { return leaf_id_; }
bool SessionManager::is_persisted() const noexcept { return session_file_.has_value(); }

std::optional<std::string> SessionManager::session_name() const {
    std::lock_guard lock(mutex_);
    std::optional<std::string> result;
    for (const auto& item : entries_) if (const auto* info = std::get_if<SessionInfoEntry>(&item)) result = info->name;
    return result;
}

Result<void> SessionManager::persist_header() const {
    if (!session_file_) return Result<void>::success();
    return write_line(*session_file_, session_header_to_json(header_), true);
}

Result<void> SessionManager::persist_entry(const SessionEntry& entry_value) const {
    if (!session_file_) return Result<void>::success();
    return write_line(*session_file_, session_entry_to_json(entry_value), false);
}

void SessionManager::rebuild_index() {
    by_id_.clear();
    for (std::size_t index = 0; index < entries_.size(); ++index) by_id_[entry_base(entries_[index]).id] = index;
}

std::filesystem::path default_agent_dir() {
#ifdef _WIN32
    if (const char* profile = std::getenv("USERPROFILE")) return std::filesystem::path(profile) / ".runi" / "agent";
#endif
    if (const char* home = std::getenv("HOME")) return std::filesystem::path(home) / ".runi" / "agent";
    return std::filesystem::current_path() / ".runi" / "agent";
}

std::filesystem::path default_session_dir(
    const std::filesystem::path& cwd_value,
    const std::filesystem::path& agent_dir) {
    return agent_dir / "sessions" / encoded_cwd(cwd_value);
}

}  // namespace runi::harness
