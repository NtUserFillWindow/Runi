#pragma once

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "runi/ai/types.hpp"
#include "runi/core/result.hpp"

namespace runi::harness {

inline constexpr int kCurrentSessionVersion = 3;

struct SessionHeader {
    std::string type{"session"};
    int version{kCurrentSessionVersion};
    std::string id;
    std::string timestamp;
    std::filesystem::path cwd;
    std::optional<std::filesystem::path> parent_session;
};

struct EntryBase {
    std::string id;
    std::optional<std::string> parent_id;
    std::string timestamp;
};

struct MessageEntry { EntryBase base; ai::AgentMessage message; };
struct ThinkingLevelChangeEntry { EntryBase base; ai::ThinkingLevel thinking_level{ai::ThinkingLevel::Off}; };
struct ModelChangeEntry { EntryBase base; std::string provider; std::string model_id; };
struct CompactionEntry {
    EntryBase base;
    std::string summary;
    std::optional<std::string> first_kept_entry_id;
    std::vector<ai::AgentMessage> retained_tail;
    std::uint64_t tokens_before{0};
    std::optional<ai::Usage> usage;
    JsonValue details{JsonValue::Object{}};
    bool from_hook{false};
};
struct BranchSummaryEntry {
    EntryBase base;
    std::string from_id;
    std::string summary;
    std::optional<ai::Usage> usage;
    JsonValue details{JsonValue::Object{}};
    bool from_hook{false};
};
struct CustomEntry { EntryBase base; std::string custom_type; JsonValue data{JsonValue::Object{}}; };
struct CustomMessageEntry {
    EntryBase base;
    std::string custom_type;
    std::vector<ai::UserContent> content;
    bool display{true};
    JsonValue details{JsonValue::Object{}};
};
struct LabelEntry { EntryBase base; std::string target_id; std::optional<std::string> label; };
struct SessionInfoEntry { EntryBase base; std::optional<std::string> name; };

using SessionEntry = std::variant<
    MessageEntry,
    ThinkingLevelChangeEntry,
    ModelChangeEntry,
    CompactionEntry,
    BranchSummaryEntry,
    CustomEntry,
    CustomMessageEntry,
    LabelEntry,
    SessionInfoEntry>;

struct SessionContext {
    std::vector<ai::AgentMessage> messages;
    std::optional<ai::ThinkingLevel> thinking_level;
    std::optional<std::pair<std::string, std::string>> model;
};

struct SessionMetadata {
    std::string id;
    std::string created_at;
    std::optional<std::string> updated_at;
    std::optional<std::string> parent_session_id;
    std::optional<std::string> name;
    std::filesystem::path cwd;
    std::filesystem::path file;
};

[[nodiscard]] const EntryBase& entry_base(const SessionEntry& entry);
[[nodiscard]] JsonValue session_header_to_json(const SessionHeader& header);
[[nodiscard]] JsonValue session_entry_to_json(const SessionEntry& entry);
[[nodiscard]] Result<SessionHeader> session_header_from_json(const JsonValue& value);
[[nodiscard]] Result<SessionEntry> session_entry_from_json(const JsonValue& value);

class SessionManager {
public:
    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;
    SessionManager(SessionManager&& other) noexcept;
    SessionManager& operator=(SessionManager&& other) noexcept;

    [[nodiscard]] static Result<SessionManager> create(
        std::filesystem::path cwd,
        std::optional<std::filesystem::path> session_dir = std::nullopt,
        std::optional<std::string> requested_id = std::nullopt);
    [[nodiscard]] static Result<SessionManager> open(
        const std::filesystem::path& file,
        std::optional<std::filesystem::path> session_dir = std::nullopt,
        std::optional<std::filesystem::path> cwd_override = std::nullopt);
    [[nodiscard]] static SessionManager in_memory(std::filesystem::path cwd = {});
    [[nodiscard]] static Result<std::vector<SessionMetadata>> list(
        const std::filesystem::path& cwd,
        std::optional<std::filesystem::path> session_dir = std::nullopt);

    [[nodiscard]] Result<std::string> append_message(ai::AgentMessage message);
    [[nodiscard]] Result<std::string> append_thinking_level_change(ai::ThinkingLevel level);
    [[nodiscard]] Result<std::string> append_model_change(std::string provider, std::string model_id);
    [[nodiscard]] Result<std::string> append_compaction(
        std::string summary,
        std::vector<ai::AgentMessage> retained_tail,
        std::uint64_t tokens_before,
        JsonValue details = JsonValue::Object{},
        bool from_hook = false);
    [[nodiscard]] Result<std::string> append_branch_summary(
        std::string from_id,
        std::string summary,
        JsonValue details = JsonValue::Object{},
        bool from_hook = false);
    [[nodiscard]] Result<std::string> append_custom_entry(std::string custom_type, JsonValue data);
    [[nodiscard]] Result<std::string> append_custom_message(
        std::string custom_type,
        std::vector<ai::UserContent> content,
        bool display,
        JsonValue details = JsonValue::Object{});
    [[nodiscard]] Result<std::string> append_label_change(std::string target_id, std::optional<std::string> label);
    [[nodiscard]] Result<std::string> append_session_info(std::optional<std::string> name);

    [[nodiscard]] Result<void> branch(const std::optional<std::string>& entry_id);
    [[nodiscard]] Result<std::string> branch_with_summary(
        const std::optional<std::string>& entry_id,
        std::string from_id,
        std::string summary);
    [[nodiscard]] Result<std::filesystem::path> clone_active_branch(
        std::optional<std::filesystem::path> target_dir = std::nullopt);

    [[nodiscard]] std::vector<SessionEntry> active_branch() const;
    [[nodiscard]] SessionContext build_context() const;
    [[nodiscard]] std::vector<SessionEntry> entries() const;
    [[nodiscard]] std::optional<SessionEntry> entry(std::string_view id) const;
    [[nodiscard]] std::vector<SessionEntry> children(const std::optional<std::string>& parent_id) const;
    [[nodiscard]] std::optional<std::string> label(std::string_view entry_id) const;

    [[nodiscard]] const SessionHeader& header() const noexcept;
    [[nodiscard]] const std::filesystem::path& cwd() const noexcept;
    [[nodiscard]] const std::filesystem::path& session_dir() const noexcept;
    [[nodiscard]] const std::optional<std::filesystem::path>& session_file() const noexcept;
    [[nodiscard]] const std::optional<std::string>& leaf_id() const noexcept;
    [[nodiscard]] bool is_persisted() const noexcept;
    [[nodiscard]] std::optional<std::string> session_name() const;

private:
    SessionManager(
        SessionHeader header,
        std::filesystem::path session_dir,
        std::optional<std::filesystem::path> session_file,
        std::vector<SessionEntry> entries,
        std::optional<std::string> leaf_id);

    [[nodiscard]] Result<std::string> append(SessionEntry entry);
    [[nodiscard]] EntryBase next_base() const;
    [[nodiscard]] Result<void> persist_header() const;
    [[nodiscard]] Result<void> persist_entry(const SessionEntry& entry) const;
    void rebuild_index();

    mutable std::mutex mutex_;
    SessionHeader header_;
    std::filesystem::path session_dir_;
    std::optional<std::filesystem::path> session_file_;
    std::vector<SessionEntry> entries_;
    std::map<std::string, std::size_t, std::less<>> by_id_;
    std::optional<std::string> leaf_id_;
};

[[nodiscard]] std::filesystem::path default_agent_dir();
[[nodiscard]] std::filesystem::path default_session_dir(
    const std::filesystem::path& cwd,
    const std::filesystem::path& agent_dir = default_agent_dir());

}  // namespace runi::harness
