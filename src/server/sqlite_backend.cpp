#include "runi/server/sqlite_backend.hpp"

#include <sqlite3.h>

#include <utility>

#include "runi/core/error.hpp"

namespace runi::server {
namespace {

Error sqlite_error(sqlite3* database, std::string code, std::string prefix) {
    return make_error(ErrorCategory::Persistence, std::move(code),
        std::move(prefix) + ": " + (database == nullptr ? "unknown SQLite error" : sqlite3_errmsg(database)));
}

class Statement {
public:
    Statement() = default;
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    Statement(Statement&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    ~Statement() { if (value_ != nullptr) sqlite3_finalize(value_); }
    sqlite3_stmt** out() { return &value_; }
    sqlite3_stmt* get() const { return value_; }
private:
    sqlite3_stmt* value_{nullptr};
};

Result<Statement> prepare(sqlite3* database, std::string_view sql) {
    Statement statement;
    if (sqlite3_prepare_v2(database, sql.data(), static_cast<int>(sql.size()), statement.out(), nullptr) != SQLITE_OK) {
        return Result<Statement>::failure(sqlite_error(database, "sqlite_prepare", "Could not prepare SQLite statement"));
    }
    return Result<Statement>::success(std::move(statement));
}

Result<void> execute(sqlite3* database, const char* sql) {
    char* message = nullptr;
    const auto code = sqlite3_exec(database, sql, nullptr, nullptr, &message);
    if (code == SQLITE_OK) return Result<void>::success();
    const auto text = message == nullptr ? std::string(sqlite3_errmsg(database)) : std::string(message);
    sqlite3_free(message);
    return Result<void>::failure(make_error(ErrorCategory::Persistence, "sqlite_exec", text));
}

void bind_text(sqlite3_stmt* statement, int index, const std::string& value) {
    sqlite3_bind_text(statement, index, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
}

void bind_optional(sqlite3_stmt* statement, int index, const std::optional<std::string>& value) {
    if (value) bind_text(statement, index, *value); else sqlite3_bind_null(statement, index);
}

std::optional<std::string> optional_column(sqlite3_stmt* statement, int index) {
    if (sqlite3_column_type(statement, index) == SQLITE_NULL) return std::nullopt;
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement, index));
    return text == nullptr ? std::optional<std::string>{} : std::optional<std::string>(text);
}

std::string column(sqlite3_stmt* statement, int index) {
    return optional_column(statement, index).value_or("");
}

}  // namespace

SQLiteSessionBackend::SQLiteSessionBackend(sqlite3* database) : database_(database) {}

SQLiteSessionBackend::SQLiteSessionBackend(SQLiteSessionBackend&& other) noexcept
    : database_(std::exchange(other.database_, nullptr)) {}

SQLiteSessionBackend& SQLiteSessionBackend::operator=(SQLiteSessionBackend&& other) noexcept {
    if (this == &other) return *this;
    if (database_ != nullptr) sqlite3_close(database_);
    database_ = std::exchange(other.database_, nullptr);
    return *this;
}

SQLiteSessionBackend::~SQLiteSessionBackend() {
    if (database_ != nullptr) sqlite3_close(database_);
}

Result<SQLiteSessionBackend> SQLiteSessionBackend::open(const std::filesystem::path& database_path) {
    std::error_code error;
    if (!database_path.parent_path().empty()) std::filesystem::create_directories(database_path.parent_path(), error);
    if (error) return Result<SQLiteSessionBackend>::failure(make_error(
        ErrorCategory::Persistence, "sqlite_mkdir", "Could not create SQLite directory: " + error.message()));
    sqlite3* database = nullptr;
    const auto code = sqlite3_open_v2(database_path.string().c_str(), &database,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (code != SQLITE_OK) {
        auto failure = sqlite_error(database, "sqlite_open", "Could not open SQLite session backend");
        if (database != nullptr) sqlite3_close(database);
        return Result<SQLiteSessionBackend>::failure(std::move(failure));
    }
    sqlite3_busy_timeout(database, 5'000);
    auto configured = execute(database,
        "PRAGMA journal_mode=WAL;"
        "PRAGMA synchronous=NORMAL;"
        "CREATE TABLE IF NOT EXISTS sessions ("
        "id TEXT PRIMARY KEY NOT NULL, created_at TEXT NOT NULL, updated_at TEXT,"
        "parent_session_id TEXT, session_name TEXT, cwd TEXT, jsonl TEXT NOT NULL,"
        "revision INTEGER NOT NULL CHECK(revision >= 1));"
        "CREATE INDEX IF NOT EXISTS sessions_updated_idx ON sessions(updated_at DESC);");
    if (!configured) {
        sqlite3_close(database);
        return Result<SQLiteSessionBackend>::failure(configured.error());
    }
    return Result<SQLiteSessionBackend>::success(SQLiteSessionBackend(database));
}

Result<std::vector<harness::SessionMetadata>> SQLiteSessionBackend::list() const {
    auto statement = prepare(database_,
        "SELECT id,created_at,updated_at,parent_session_id,session_name,cwd "
        "FROM sessions ORDER BY COALESCE(updated_at,created_at) DESC,id ASC");
    if (!statement) return Result<std::vector<harness::SessionMetadata>>::failure(statement.error());
    std::vector<harness::SessionMetadata> result;
    while (true) {
        const auto code = sqlite3_step(statement.value().get());
        if (code == SQLITE_DONE) break;
        if (code != SQLITE_ROW) return Result<std::vector<harness::SessionMetadata>>::failure(sqlite_error(
            database_, "sqlite_list", "Could not list SQLite sessions"));
        result.push_back(harness::SessionMetadata{
            column(statement.value().get(), 0), column(statement.value().get(), 1),
            optional_column(statement.value().get(), 2), optional_column(statement.value().get(), 3),
            optional_column(statement.value().get(), 4), column(statement.value().get(), 5), {},
        });
    }
    return Result<std::vector<harness::SessionMetadata>>::success(std::move(result));
}

Result<std::optional<StoredSession>> SQLiteSessionBackend::load(std::string_view id) const {
    auto statement = prepare(database_,
        "SELECT id,created_at,updated_at,parent_session_id,session_name,cwd,jsonl,revision "
        "FROM sessions WHERE id=?1");
    if (!statement) return Result<std::optional<StoredSession>>::failure(statement.error());
    sqlite3_bind_text(statement.value().get(), 1, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
    const auto code = sqlite3_step(statement.value().get());
    if (code == SQLITE_DONE) return Result<std::optional<StoredSession>>::success(std::nullopt);
    if (code != SQLITE_ROW) return Result<std::optional<StoredSession>>::failure(sqlite_error(
        database_, "sqlite_load", "Could not load SQLite session"));
    StoredSession result;
    result.metadata = harness::SessionMetadata{
        column(statement.value().get(), 0), column(statement.value().get(), 1),
        optional_column(statement.value().get(), 2), optional_column(statement.value().get(), 3),
        optional_column(statement.value().get(), 4), column(statement.value().get(), 5), {},
    };
    result.jsonl = column(statement.value().get(), 6);
    result.revision = static_cast<std::uint64_t>(sqlite3_column_int64(statement.value().get(), 7));
    return Result<std::optional<StoredSession>>::success(std::move(result));
}

Result<std::uint64_t> SQLiteSessionBackend::save(
    StoredSession session,
    std::optional<std::uint64_t> expected_revision) {
    auto begun = execute(database_, "BEGIN IMMEDIATE");
    if (!begun) return Result<std::uint64_t>::failure(begun.error());
    const auto rollback = [&]() { static_cast<void>(execute(database_, "ROLLBACK")); };
    auto current = prepare(database_, "SELECT revision FROM sessions WHERE id=?1");
    if (!current) { rollback(); return Result<std::uint64_t>::failure(current.error()); }
    bind_text(current.value().get(), 1, session.metadata.id);
    const auto step = sqlite3_step(current.value().get());
    if (step != SQLITE_ROW && step != SQLITE_DONE) {
        rollback();
        return Result<std::uint64_t>::failure(sqlite_error(database_, "sqlite_revision", "Could not read revision"));
    }
    const auto existing = step == SQLITE_ROW
        ? static_cast<std::uint64_t>(sqlite3_column_int64(current.value().get(), 0)) : std::uint64_t{0};
    if (expected_revision && *expected_revision != existing) {
        rollback();
        return Result<std::uint64_t>::failure(make_error(
            ErrorCategory::ResumeMismatch, "revision_conflict",
            "Session revision conflict: expected " + std::to_string(*expected_revision) +
                ", found " + std::to_string(existing)));
    }
    const auto revision = existing + 1;
    auto statement = prepare(database_,
        "INSERT INTO sessions(id,created_at,updated_at,parent_session_id,session_name,cwd,jsonl,revision) "
        "VALUES(?1,?2,?3,?4,?5,?6,?7,?8) ON CONFLICT(id) DO UPDATE SET "
        "created_at=excluded.created_at,updated_at=excluded.updated_at,"
        "parent_session_id=excluded.parent_session_id,session_name=excluded.session_name,"
        "cwd=excluded.cwd,jsonl=excluded.jsonl,revision=excluded.revision");
    if (!statement) { rollback(); return Result<std::uint64_t>::failure(statement.error()); }
    bind_text(statement.value().get(), 1, session.metadata.id);
    bind_text(statement.value().get(), 2, session.metadata.created_at);
    bind_optional(statement.value().get(), 3, session.metadata.updated_at);
    bind_optional(statement.value().get(), 4, session.metadata.parent_session_id);
    bind_optional(statement.value().get(), 5, session.metadata.name);
    bind_text(statement.value().get(), 6, session.metadata.cwd.generic_string());
    bind_text(statement.value().get(), 7, session.jsonl);
    sqlite3_bind_int64(statement.value().get(), 8, static_cast<sqlite3_int64>(revision));
    if (sqlite3_step(statement.value().get()) != SQLITE_DONE) {
        rollback();
        return Result<std::uint64_t>::failure(sqlite_error(database_, "sqlite_save", "Could not save SQLite session"));
    }
    auto committed = execute(database_, "COMMIT");
    return committed ? Result<std::uint64_t>::success(revision)
                     : Result<std::uint64_t>::failure(committed.error());
}

Result<void> SQLiteSessionBackend::erase(std::string_view id) {
    auto statement = prepare(database_, "DELETE FROM sessions WHERE id=?1");
    if (!statement) return Result<void>::failure(statement.error());
    sqlite3_bind_text(statement.value().get(), 1, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
    return sqlite3_step(statement.value().get()) == SQLITE_DONE ? Result<void>::success() :
        Result<void>::failure(sqlite_error(database_, "sqlite_erase", "Could not erase SQLite session"));
}

}  // namespace runi::server
