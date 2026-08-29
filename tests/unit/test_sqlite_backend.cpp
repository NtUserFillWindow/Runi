#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>

#include "runi/server/sqlite_backend.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void require(const runi::Result<T>& result, const std::string& message) {
    if (!result) throw std::runtime_error(message + ": " + result.error().message);
}

runi::server::StoredSession stored(std::string id, std::string data) {
    runi::server::StoredSession result;
    result.metadata.id = std::move(id);
    result.metadata.created_at = "2026-01-01T00:00:00Z";
    result.metadata.updated_at = "2026-01-01T00:01:00Z";
    result.metadata.name = "test";
    result.metadata.cwd = "workspace";
    result.jsonl = std::move(data);
    return result;
}

}  // namespace

int main() {
    const auto root = std::filesystem::absolute("build/sqlite-backend-tests").lexically_normal();
    std::error_code error;
    std::filesystem::remove_all(root, error);
    try {
        {
            auto backend_result = runi::server::SQLiteSessionBackend::open(root / "sessions.db");
            require(backend_result, "open backend failed");
            auto backend = std::move(backend_result.value());
            auto first = backend.save(stored("one", "line-1"), 0);
            require(first && first.value() == 1, "first CAS save revision mismatch");
            auto loaded = backend.load("one");
            require(loaded && loaded.value() && loaded.value()->jsonl == "line-1", "SQLite load mismatch");
            auto conflict = backend.save(stored("one", "bad"), 0);
            require(!conflict && conflict.error().code == "revision_conflict", "stale CAS write must fail");
            auto second = backend.save(stored("one", "line-2"), 1);
            require(second && second.value() == 2, "second CAS save revision mismatch");
            require(backend.save(stored("two", "data"), 0), "second session save failed");
            auto listed = backend.list();
            require(listed && listed.value().size() == 2, "SQLite metadata list mismatch");
            require(backend.erase("one"), "SQLite erase failed");
            loaded = backend.load("one");
            require(loaded && !loaded.value(), "erased session still loads");
        }
        std::filesystem::remove_all(root, error);
        require(!error, "failed to clean SQLite test directory");
        std::cout << "SQLite backend tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::filesystem::remove_all(root, error);
        std::cerr << "SQLite backend test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
