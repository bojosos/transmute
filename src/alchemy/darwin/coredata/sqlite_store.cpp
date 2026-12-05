#include "alchemy/darwin/coredata/sqlite_store.hpp"
#include "alchemy/path.hpp"

#include "sqlite3.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <random>

namespace alchemy::coredata {
namespace {

constexpr const char* schema_sql =
    "CREATE TABLE IF NOT EXISTS Z_METADATA ("
    "  key TEXT PRIMARY KEY,"
    "  val_type INTEGER NOT NULL,"
    "  int_val INTEGER,"
    "  real_val REAL,"
    "  text_val TEXT,"
    "  blob_val BLOB"
    ");"
    "CREATE TABLE IF NOT EXISTS Z_OBJECTS ("
    "  pk INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  entity TEXT NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS IDX_Z_OBJECTS_ENTITY ON Z_OBJECTS(entity);"
    "CREATE TABLE IF NOT EXISTS Z_ATTRIBUTES ("
    "  pk INTEGER NOT NULL,"
    "  attr TEXT NOT NULL,"
    "  val_type INTEGER NOT NULL,"
    "  int_val INTEGER,"
    "  real_val REAL,"
    "  text_val TEXT,"
    "  blob_val BLOB,"
    "  PRIMARY KEY(pk, attr)"
    ");"
    "CREATE TABLE IF NOT EXISTS Z_RELATIONS ("
    "  src_pk INTEGER NOT NULL,"
    "  rel TEXT NOT NULL,"
    "  ord INTEGER NOT NULL,"
    "  dst_pk INTEGER NOT NULL,"
    "  PRIMARY KEY(src_pk, rel, dst_pk)"
    ");"
    "CREATE INDEX IF NOT EXISTS IDX_Z_RELATIONS_SRC ON Z_RELATIONS(src_pk, rel, ord);"
    "CREATE INDEX IF NOT EXISTS IDX_Z_RELATIONS_DST ON Z_RELATIONS(dst_pk);";

void bind_value(sqlite3_stmt* stmt, int type_col, const StoreValue& value) {
    sqlite3_bind_int(stmt, type_col, static_cast<int>(value.kind));
    sqlite3_bind_null(stmt, type_col + 1);
    sqlite3_bind_null(stmt, type_col + 2);
    sqlite3_bind_null(stmt, type_col + 3);
    sqlite3_bind_null(stmt, type_col + 4);
    switch (value.kind) {
    case ValueKind::null_value: break;
    case ValueKind::int64_value:
    case ValueKind::bool_value:
        sqlite3_bind_int64(stmt, type_col + 1, value.int_val);
        break;
    case ValueKind::double_value:
    case ValueKind::date_value:
        sqlite3_bind_double(stmt, type_col + 2, value.real_val);
        break;
    case ValueKind::string_value:
    case ValueKind::uuid_value:
    case ValueKind::uri_value:
    case ValueKind::decimal_value:
        sqlite3_bind_text(stmt, type_col + 3, value.text_val.data(), static_cast<int>(value.text_val.size()), SQLITE_TRANSIENT);
        break;
    case ValueKind::data_value:
        sqlite3_bind_blob(stmt, type_col + 4, value.blob_val.empty() ? "" : reinterpret_cast<const char*>(value.blob_val.data()),
                          static_cast<int>(value.blob_val.size()), SQLITE_TRANSIENT);
        break;
    }
}

StoreValue read_value(sqlite3_stmt* stmt, int type_col) {
    StoreValue v;
    v.kind = static_cast<ValueKind>(sqlite3_column_int(stmt, type_col));
    switch (v.kind) {
    case ValueKind::null_value: break;
    case ValueKind::int64_value:
    case ValueKind::bool_value:
        v.int_val = sqlite3_column_int64(stmt, type_col + 1);
        break;
    case ValueKind::double_value:
    case ValueKind::date_value:
        v.real_val = sqlite3_column_double(stmt, type_col + 2);
        break;
    case ValueKind::string_value:
    case ValueKind::uuid_value:
    case ValueKind::uri_value:
    case ValueKind::decimal_value: {
        const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, type_col + 3));
        const int len = sqlite3_column_bytes(stmt, type_col + 3);
        if (txt && len > 0) v.text_val.assign(txt, static_cast<std::size_t>(len));
        break;
    }
    case ValueKind::data_value: {
        const auto* blob = static_cast<const std::uint8_t*>(sqlite3_column_blob(stmt, type_col + 4));
        const int len = sqlite3_column_bytes(stmt, type_col + 4);
        if (blob && len > 0) v.blob_val.assign(blob, blob + len);
        break;
    }
    }
    return v;
}

bool safe_pragma_identifier(std::string_view s) {
    if (s.empty() || s.size() > 64) return false;
    for (const char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

} // namespace

SqliteStore::~SqliteStore() { close(); }

std::string SqliteStore::generate_uuid() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<std::uint64_t> dist;
    std::array<std::uint8_t, 16> bytes{};
    const auto a = dist(gen), b = dist(gen);
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<std::uint8_t>((a >> (i * 8)) & 0xff);
        bytes[8 + i] = static_cast<std::uint8_t>((b >> (i * 8)) & 0xff);
    }
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0f) | 0x40);
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3f) | 0x80);
    char buf[40]{};
    std::snprintf(buf, sizeof(buf),
                  "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                  bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
                  bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
    return buf;
}

std::string SqliteStore::exec(const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::string msg = err ? err : sqlite3_errmsg(db_);
        if (err) sqlite3_free(err);
        return msg;
    }
    return {};
}

std::string SqliteStore::open(std::string_view host_utf8_path, bool in_memory, bool read_only,
                              const std::map<std::string, std::string>& pragmas) {
    close();
    read_only_ = read_only;
    std::string target = in_memory ? ":memory:" : std::string(host_utf8_path);
    if (!in_memory && !read_only) {
        const auto fs_path = utf8_path(target);
        if (fs_path.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(fs_path.parent_path(), ec);
        }
    }
    const int flags = (read_only && !in_memory) ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    const int rc = sqlite3_open_v2(target.c_str(), &db_, flags | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
        close();
        return msg;
    }
    sqlite3_busy_timeout(db_, 5000);
    if (!in_memory && !read_only) {
        static_cast<void>(exec("PRAGMA journal_mode=WAL;"));
        static_cast<void>(exec("PRAGMA synchronous=NORMAL;"));
    }
    for (const auto& [k, v] : pragmas) {
        if (safe_pragma_identifier(k) && safe_pragma_identifier(v)) {
            const std::string stmt = "PRAGMA " + k + "=" + v + ";";
            static_cast<void>(exec(stmt.c_str()));
        }
    }
    const auto err = init_schema(in_memory ? "InMemory" : "SQLite");
    if (!err.empty()) {
        close();
        return err;
    }
    return {};
}

std::string SqliteStore::init_schema(std::string_view store_type) {
    if (!read_only_) {
        if (const auto err = exec(schema_sql); !err.empty()) return err;
    }
    const auto meta = load_metadata();
    if (const auto it = meta.find("NSStoreUUID"); it != meta.end() && !it->second.text_val.empty()) {
        uuid_ = it->second.text_val;
    } else {
        uuid_ = generate_uuid();
        if (!read_only_) {
            std::map<std::string, StoreValue> init_meta = meta;
            StoreValue uuid_val;
            uuid_val.kind = ValueKind::string_value;
            uuid_val.text_val = uuid_;
            init_meta["NSStoreUUID"] = std::move(uuid_val);
            StoreValue type_val;
            type_val.kind = ValueKind::string_value;
            type_val.text_val = std::string(store_type);
            init_meta["NSStoreType"] = std::move(type_val);
            if (const auto err = save_metadata(init_meta); !err.empty()) return err;
        }
    }
    return {};
}

void SqliteStore::close() {
    if (db_) {
        sqlite3_close_v2(db_);
        db_ = nullptr;
    }
}

std::map<std::string, StoreValue> SqliteStore::load_metadata() {
    std::map<std::string, StoreValue> out;
    if (!db_) return out;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT key, val_type, int_val, real_val, text_val, blob_val FROM Z_METADATA;", -1, &stmt, nullptr) !=
        SQLITE_OK)
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* k = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (!k) continue;
        out[k] = read_value(stmt, 1);
    }
    sqlite3_finalize(stmt);
    return out;
}

std::string SqliteStore::save_metadata(const std::map<std::string, StoreValue>& entries) {
    if (!db_) return "store is closed";
    if (read_only_) return "store is read-only";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "INSERT OR REPLACE INTO Z_METADATA(key, val_type, int_val, real_val, text_val, blob_val) "
                           "VALUES (?1, ?2, ?3, ?4, ?5, ?6);",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return sqlite3_errmsg(db_);
    for (const auto& [k, v] : entries) {
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        sqlite3_bind_text(stmt, 1, k.data(), static_cast<int>(k.size()), SQLITE_TRANSIENT);
        bind_value(stmt, 2, v);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            std::string err = sqlite3_errmsg(db_);
            sqlite3_finalize(stmt);
            return err;
        }
    }
    sqlite3_finalize(stmt);
    return {};
}

std::string SqliteStore::begin_transaction() {
    if (!db_) return "store is closed";
    if (read_only_) return "store is read-only";
    return exec("BEGIN IMMEDIATE;");
}

std::string SqliteStore::commit_transaction() {
    if (!db_) return "store is closed";
    return exec("COMMIT;");
}

void SqliteStore::rollback_transaction() {
    if (db_) static_cast<void>(exec("ROLLBACK;"));
}

std::int64_t SqliteStore::allocate_pk(std::string_view entity, std::string* error_out) {
    if (!db_ || read_only_) {
        if (error_out) *error_out = read_only_ ? "store is read-only" : "store is closed";
        return 0;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "INSERT INTO Z_OBJECTS(entity) VALUES (?1);", -1, &stmt, nullptr) != SQLITE_OK) {
        if (error_out) *error_out = sqlite3_errmsg(db_);
        return 0;
    }
    sqlite3_bind_text(stmt, 1, entity.data(), static_cast<int>(entity.size()), SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    const auto pk = rc == SQLITE_DONE ? static_cast<std::int64_t>(sqlite3_last_insert_rowid(db_)) : 0;
    if (rc != SQLITE_DONE && error_out) *error_out = sqlite3_errmsg(db_);
    sqlite3_finalize(stmt);
    return pk;
}

std::vector<std::pair<std::int64_t, std::string>> SqliteStore::list_objects(const std::vector<std::string>& entity_names) {
    std::vector<std::pair<std::int64_t, std::string>> result;
    if (!db_ || entity_names.empty()) return result;
    std::string sql = "SELECT pk, entity FROM Z_OBJECTS WHERE entity IN (";
    for (std::size_t i = 0; i < entity_names.size(); ++i) {
        if (i) sql += ',';
        sql += '?';
    }
    sql += ") ORDER BY pk ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return result;
    for (std::size_t i = 0; i < entity_names.size(); ++i) {
        sqlite3_bind_text(stmt, static_cast<int>(i + 1), entity_names[i].data(), static_cast<int>(entity_names[i].size()),
                          SQLITE_TRANSIENT);
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto pk = sqlite3_column_int64(stmt, 0);
        const auto* entity = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        if (entity) result.emplace_back(pk, entity);
    }
    sqlite3_finalize(stmt);
    return result;
}

std::optional<StoredRow> SqliteStore::load_object(std::int64_t pk) {
    if (!db_ || pk <= 0) return std::nullopt;
    StoredRow row;
    row.pk = pk;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT entity FROM Z_OBJECTS WHERE pk = ?1;", -1, &stmt, nullptr) != SQLITE_OK)
            return std::nullopt;
        sqlite3_bind_int64(stmt, 1, pk);
        if (sqlite3_step(stmt) != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            return std::nullopt;
        }
        const auto* e = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (e) row.entity = e;
        sqlite3_finalize(stmt);
    }
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT attr, val_type, int_val, real_val, text_val, blob_val FROM Z_ATTRIBUTES WHERE pk = ?1;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, pk);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto* attr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (attr) row.attributes[attr] = read_value(stmt, 1);
            }
            sqlite3_finalize(stmt);
        }
    }
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT rel, dst_pk FROM Z_RELATIONS WHERE src_pk = ?1 ORDER BY rel ASC, ord ASC;", -1, &stmt,
                               nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, pk);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto* rel = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (rel) row.relationships[rel].push_back(sqlite3_column_int64(stmt, 1));
            }
            sqlite3_finalize(stmt);
        }
    }
    return row;
}

std::string SqliteStore::upsert_object(const StoredRow& row) {
    if (!db_) return "store is closed";
    if (read_only_) return "store is read-only";
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "INSERT OR REPLACE INTO Z_OBJECTS(pk, entity) VALUES (?1, ?2);", -1, &stmt, nullptr) !=
            SQLITE_OK)
            return sqlite3_errmsg(db_);
        sqlite3_bind_int64(stmt, 1, row.pk);
        sqlite3_bind_text(stmt, 2, row.entity.data(), static_cast<int>(row.entity.size()), SQLITE_TRANSIENT);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) return sqlite3_errmsg(db_);
    }
    {
        sqlite3_stmt* del = nullptr;
        if (sqlite3_prepare_v2(db_, "DELETE FROM Z_ATTRIBUTES WHERE pk = ?1;", -1, &del, nullptr) != SQLITE_OK)
            return sqlite3_errmsg(db_);
        sqlite3_bind_int64(del, 1, row.pk);
        const int rc = sqlite3_step(del);
        sqlite3_finalize(del);
        if (rc != SQLITE_DONE) return sqlite3_errmsg(db_);
    }
    if (!row.attributes.empty()) {
        sqlite3_stmt* ins = nullptr;
        if (sqlite3_prepare_v2(db_,
                               "INSERT INTO Z_ATTRIBUTES(pk, attr, val_type, int_val, real_val, text_val, blob_val) "
                               "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);",
                               -1, &ins, nullptr) != SQLITE_OK)
            return sqlite3_errmsg(db_);
        for (const auto& [attr, val] : row.attributes) {
            sqlite3_reset(ins);
            sqlite3_clear_bindings(ins);
            sqlite3_bind_int64(ins, 1, row.pk);
            sqlite3_bind_text(ins, 2, attr.data(), static_cast<int>(attr.size()), SQLITE_TRANSIENT);
            bind_value(ins, 3, val);
            if (sqlite3_step(ins) != SQLITE_DONE) {
                std::string err = sqlite3_errmsg(db_);
                sqlite3_finalize(ins);
                return err;
            }
        }
        sqlite3_finalize(ins);
    }
    {
        sqlite3_stmt* del = nullptr;
        if (sqlite3_prepare_v2(db_, "DELETE FROM Z_RELATIONS WHERE src_pk = ?1;", -1, &del, nullptr) != SQLITE_OK)
            return sqlite3_errmsg(db_);
        sqlite3_bind_int64(del, 1, row.pk);
        const int rc = sqlite3_step(del);
        sqlite3_finalize(del);
        if (rc != SQLITE_DONE) return sqlite3_errmsg(db_);
    }
    if (!row.relationships.empty()) {
        sqlite3_stmt* ins = nullptr;
        if (sqlite3_prepare_v2(db_, "INSERT OR REPLACE INTO Z_RELATIONS(src_pk, rel, ord, dst_pk) VALUES (?1, ?2, ?3, ?4);", -1,
                               &ins, nullptr) != SQLITE_OK)
            return sqlite3_errmsg(db_);
        for (const auto& [rel, targets] : row.relationships) {
            for (std::size_t ord = 0; ord < targets.size(); ++ord) {
                sqlite3_reset(ins);
                sqlite3_clear_bindings(ins);
                sqlite3_bind_int64(ins, 1, row.pk);
                sqlite3_bind_text(ins, 2, rel.data(), static_cast<int>(rel.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int64(ins, 3, static_cast<std::int64_t>(ord));
                sqlite3_bind_int64(ins, 4, targets[ord]);
                if (sqlite3_step(ins) != SQLITE_DONE) {
                    std::string err = sqlite3_errmsg(db_);
                    sqlite3_finalize(ins);
                    return err;
                }
            }
        }
        sqlite3_finalize(ins);
    }
    return {};
}

std::string SqliteStore::delete_object(std::int64_t pk) {
    if (!db_) return "store is closed";
    if (read_only_) return "store is read-only";
    for (const char* sql : {"DELETE FROM Z_ATTRIBUTES WHERE pk = ?1;", "DELETE FROM Z_RELATIONS WHERE src_pk = ?1 OR dst_pk = ?1;",
                            "DELETE FROM Z_OBJECTS WHERE pk = ?1;"}) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return sqlite3_errmsg(db_);
        sqlite3_bind_int64(stmt, 1, pk);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) return sqlite3_errmsg(db_);
    }
    return {};
}

bool SqliteStore::destroy_store_files(std::string_view host_utf8_path) {
    bool ok = true;
    const std::string base(host_utf8_path);
    for (const std::string suffix : {"", "-wal", "-shm", "-journal"}) {
        std::error_code ec;
        const auto p = utf8_path(base + suffix);
        if (std::filesystem::exists(p, ec)) {
            if (!std::filesystem::remove(p, ec) || ec) ok = false;
        }
    }
    return ok;
}

} // namespace alchemy::coredata
