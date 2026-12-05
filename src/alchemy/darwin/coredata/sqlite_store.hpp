#pragma once

// Host-side SQLite persistence engine for CoreData (src/alchemy/darwin/coredata/).
// Uses the vendored public-domain SQLite 3.54.1 amalgamation (third_party/sqlite)
// for both persistent NSSQLiteStoreType stores and in-memory NSInMemoryStoreType
// stores (":memory:"). Zero OS headers.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

struct sqlite3;

namespace alchemy::coredata {

enum class ValueKind : std::int32_t {
    null_value = 0,
    int64_value = 1,
    double_value = 2,
    string_value = 3,
    bool_value = 4,
    date_value = 5,
    data_value = 6,
    uuid_value = 7,
    uri_value = 8,
    decimal_value = 9,
};

struct StoreValue {
    ValueKind kind{ValueKind::null_value};
    std::int64_t int_val{};
    double real_val{};
    std::string text_val;
    std::vector<std::uint8_t> blob_val;
};

struct StoredRow {
    std::int64_t pk{};
    std::string entity;
    std::map<std::string, StoreValue> attributes;
    std::map<std::string, std::vector<std::int64_t>> relationships;
};

class SqliteStore {
public:
    SqliteStore() = default;
    ~SqliteStore();
    SqliteStore(const SqliteStore&) = delete;
    SqliteStore& operator=(const SqliteStore&) = delete;

    // Opens a SQLite database at `host_utf8_path` (or ":memory:" when in_memory is true).
    // Returns empty string on success, or an error description on failure.
    [[nodiscard]] std::string open(std::string_view host_utf8_path, bool in_memory, bool read_only,
                                   const std::map<std::string, std::string>& pragmas = {});
    void close();

    [[nodiscard]] bool is_open() const noexcept { return db_ != nullptr; }
    [[nodiscard]] bool is_read_only() const noexcept { return read_only_; }
    [[nodiscard]] const std::string& store_uuid() const noexcept { return uuid_; }

    // Store metadata (Z_METADATA).
    [[nodiscard]] std::map<std::string, StoreValue> load_metadata();
    [[nodiscard]] std::string save_metadata(const std::map<std::string, StoreValue>& entries);

    // Transactions.
    [[nodiscard]] std::string begin_transaction();
    [[nodiscard]] std::string commit_transaction();
    void rollback_transaction();

    // Object persistence.
    [[nodiscard]] std::int64_t allocate_pk(std::string_view entity, std::string* error_out = nullptr);
    [[nodiscard]] std::vector<std::pair<std::int64_t, std::string>> list_objects(const std::vector<std::string>& entity_names);
    [[nodiscard]] std::optional<StoredRow> load_object(std::int64_t pk);
    [[nodiscard]] std::string upsert_object(const StoredRow& row);
    [[nodiscard]] std::string delete_object(std::int64_t pk);

    // Destroys SQLite store files on disk (main file, -wal, -shm).
    [[nodiscard]] static bool destroy_store_files(std::string_view host_utf8_path);

private:
    [[nodiscard]] std::string exec(const char* sql);
    [[nodiscard]] std::string init_schema(std::string_view store_type);
    static std::string generate_uuid();

    sqlite3* db_{};
    bool read_only_{};
    std::string uuid_;
};

} // namespace alchemy::coredata
