#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "runi/core/result.hpp"
#include "runi/harness/session.hpp"

struct sqlite3;

namespace runi::server {

struct StoredSession {
    harness::SessionMetadata metadata;
    std::string jsonl;
    std::uint64_t revision{0};
};

class SQLiteSessionBackend {
public:
    SQLiteSessionBackend(const SQLiteSessionBackend&) = delete;
    SQLiteSessionBackend& operator=(const SQLiteSessionBackend&) = delete;
    SQLiteSessionBackend(SQLiteSessionBackend&&) noexcept;
    SQLiteSessionBackend& operator=(SQLiteSessionBackend&&) noexcept;
    ~SQLiteSessionBackend();

    [[nodiscard]] static Result<SQLiteSessionBackend> open(const std::filesystem::path& database);
    [[nodiscard]] Result<std::vector<harness::SessionMetadata>> list() const;
    [[nodiscard]] Result<std::optional<StoredSession>> load(std::string_view id) const;
    [[nodiscard]] Result<std::uint64_t> save(
        StoredSession session,
        std::optional<std::uint64_t> expected_revision = std::nullopt);
    [[nodiscard]] Result<void> erase(std::string_view id);

private:
    explicit SQLiteSessionBackend(sqlite3* database);
    sqlite3* database_{nullptr};
};

}  // namespace runi::server
