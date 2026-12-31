#include "azookey/learning/TypoLearningStore.h"

#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <locale>
#include <sstream>
#include <system_error>
#include <utility>

#include "azookey/learning/FileLock.h"

namespace azookey::learning {

namespace {

// --- SQLite memory: every block is overwritten with zeros before it is freed
// (section 12.8 "メモリ上の平文の消去"), including the deserialized database
// and the buffers sqlite3_serialize returns. Each block carries its size in a
// header that keeps malloc's 16-byte alignment.
constexpr size_t kAllocationHeader = 16;

void ZeroBytes(void* data, size_t size) noexcept {
  volatile unsigned char* bytes = static_cast<volatile unsigned char*>(data);
  for (size_t i = 0; i < size; ++i) bytes[i] = 0;
}

int ZeroingSize(void* block) {
  if (!block) return 0;
  int size = 0;
  std::memcpy(&size, static_cast<unsigned char*>(block) - kAllocationHeader, sizeof(size));
  return size;
}

void* ZeroingMalloc(int size) {
  if (size <= 0) return nullptr;
  auto* base =
      static_cast<unsigned char*>(std::malloc(kAllocationHeader + static_cast<size_t>(size)));
  if (!base) return nullptr;
  std::memcpy(base, &size, sizeof(size));
  return base + kAllocationHeader;
}

void ZeroingFree(void* block) {
  if (!block) return;
  auto* base = static_cast<unsigned char*>(block) - kAllocationHeader;
  ZeroBytes(base, kAllocationHeader + static_cast<size_t>(ZeroingSize(block)));
  std::free(base);
}

// Never realloc in place: the old block is copied, zeroed and freed, so a
// growing database leaves no plaintext behind in released memory.
void* ZeroingRealloc(void* block, int size) {
  if (!block) return ZeroingMalloc(size);
  if (size <= 0) {
    ZeroingFree(block);
    return nullptr;
  }
  void* fresh = ZeroingMalloc(size);
  if (!fresh) return nullptr;
  std::memcpy(fresh, block, static_cast<size_t>((std::min)(ZeroingSize(block), size)));
  ZeroingFree(block);
  return fresh;
}

int ZeroingRoundup(int size) { return (size + 7) & ~7; }
int ZeroingInit(void*) { return SQLITE_OK; }
void ZeroingShutdown(void*) {}

// sqlite3_config must run once per process before any other SQLite call.
bool ConfigureSqlite() {
  static const bool configured = [] {
    static const sqlite3_mem_methods methods = {
        ZeroingMalloc,  ZeroingFree, ZeroingRealloc,  ZeroingSize,
        ZeroingRoundup, ZeroingInit, ZeroingShutdown, nullptr,
    };
    if (sqlite3_config(SQLITE_CONFIG_MALLOC, &methods) != SQLITE_OK) {
      std::cerr << "TypoLearningStore: SQLite was initialized before its allocator was set\n";
      return false;
    }
    return sqlite3_initialize() == SQLITE_OK;
  }();
  return configured;
}

struct StatementDeleter {
  void operator()(sqlite3_stmt* statement) const { sqlite3_finalize(statement); }
};
using Statement = std::unique_ptr<sqlite3_stmt, StatementDeleter>;

struct SqliteBuffer {
  unsigned char* data{nullptr};
  sqlite3_int64 size{0};
  SqliteBuffer() = default;
  SqliteBuffer(const SqliteBuffer&) = delete;
  SqliteBuffer& operator=(const SqliteBuffer&) = delete;
  ~SqliteBuffer() { sqlite3_free(data); }
  std::string_view view() const {
    return {reinterpret_cast<const char*>(data), static_cast<size_t>(size)};
  }
};

constexpr const char* kSchemaSql =
    "CREATE TABLE typo_patterns ("
    "  id INTEGER PRIMARY KEY,"
    "  observed_pattern TEXT NOT NULL,"
    "  intended_pattern TEXT NOT NULL,"
    "  typo_type TEXT NOT NULL,"
    "  keyboard_layout TEXT,"
    "  confidence REAL DEFAULT 0.5,"
    "  accept_count INTEGER DEFAULT 0,"
    "  reject_count INTEGER DEFAULT 0,"
    "  last_used_at INTEGER,"
    "  created_at INTEGER NOT NULL,"
    "  updated_at INTEGER NOT NULL"
    ");"
    "CREATE TABLE typo_events ("
    "  id INTEGER PRIMARY KEY,"
    "  observed_reading TEXT NOT NULL,"
    "  corrected_reading TEXT NOT NULL,"
    "  selected_surface TEXT,"
    "  typo_type TEXT,"
    "  pattern_id INTEGER,"
    "  app_name TEXT,"
    "  left_context_hash TEXT,"
    "  event_type TEXT NOT NULL,"
    "  created_at INTEGER NOT NULL"
    ");"
    "CREATE TABLE typo_settings ("
    "  key TEXT PRIMARY KEY,"
    "  value TEXT NOT NULL,"
    "  updated_at INTEGER NOT NULL"
    ");"
    "CREATE TABLE typo_reading_pairs ("
    "  wrong_reading TEXT NOT NULL,"
    "  correct_reading TEXT NOT NULL,"
    "  count INTEGER NOT NULL,"
    "  last_updated_at INTEGER NOT NULL,"
    "  PRIMARY KEY (wrong_reading, correct_reading)"
    ");"
    // A pattern is identified by its four key columns, a NULL keyboard_layout
    // being the same as an empty one; the index keeps lookups and imports from
    // scanning the whole table.
    "CREATE UNIQUE INDEX typo_patterns_key ON typo_patterns "
    "(observed_pattern, intended_pattern, typo_type, IFNULL(keyboard_layout, ''));"
    "PRAGMA user_version = 1;";

// Every column the store reads; a database without them is corrupt.
constexpr const char* kSchemaProbes[] = {
    "SELECT id, observed_pattern, intended_pattern, typo_type, keyboard_layout, confidence, "
    "accept_count, reject_count, last_used_at, created_at, updated_at FROM typo_patterns LIMIT 0",
    "SELECT id, observed_reading, corrected_reading, selected_surface, typo_type, pattern_id, "
    "app_name, left_context_hash, event_type, created_at FROM typo_events LIMIT 0",
    "SELECT key, value, updated_at FROM typo_settings LIMIT 0",
    "SELECT wrong_reading, correct_reading, count, last_updated_at FROM typo_reading_pairs LIMIT 0",
};

constexpr std::string_view kOriginKey = "store_origin";
constexpr std::string_view kEventAccept = "typo_accept";
constexpr std::string_view kEventReject = "typo_reject";
constexpr uint32_t kMaxCount = (std::numeric_limits<uint32_t>::max)();
constexpr size_t kMaxKeyboardLayoutBytes = 16;
constexpr size_t kMaxAppNameBytes = 260;
constexpr size_t kMaxSurfaceBytes = 1024;

sqlite3_int64 ToSql(uint64_t value) {
  return static_cast<sqlite3_int64>(
      (std::min)(value, static_cast<uint64_t>((std::numeric_limits<sqlite3_int64>::max)())));
}

uint64_t FromSql(sqlite3_int64 value) { return value < 0 ? 0 : static_cast<uint64_t>(value); }

uint32_t CountFromSql(sqlite3_int64 value) {
  if (value < 0) return 0;
  return static_cast<uint32_t>((std::min)(static_cast<uint64_t>(value), uint64_t{kMaxCount}));
}

uint32_t SaturatingAdd(uint32_t lhs, uint32_t rhs) {
  return static_cast<uint32_t>((std::min)(uint64_t{lhs} + rhs, uint64_t{kMaxCount}));
}

void BindText(sqlite3_stmt* statement, int index, std::string_view value) {
  sqlite3_bind_text(statement, index, value.data(), static_cast<int>(value.size()),
                    SQLITE_TRANSIENT);
}

void BindOptionalText(sqlite3_stmt* statement, int index, std::string_view value) {
  if (value.empty()) {
    sqlite3_bind_null(statement, index);
  } else {
    BindText(statement, index, value);
  }
}

std::string ColumnText(sqlite3_stmt* statement, int column) {
  const auto* text = sqlite3_column_text(statement, column);
  const int size = sqlite3_column_bytes(statement, column);
  return text ? std::string(reinterpret_cast<const char*>(text), static_cast<size_t>(size))
              : std::string();
}

std::string_view OriginName(TypoStoreOrigin origin) {
  switch (origin) {
    case TypoStoreOrigin::V1Migrated:
      return "v1_migrated";
    case TypoStoreOrigin::Empty:
      return "empty";
    case TypoStoreOrigin::Rebuilt:
      return "rebuilt";
    case TypoStoreOrigin::None:
      break;
  }
  return {};
}

enum class FileState { Missing, Present, Unreadable };

bool PathExists(const std::filesystem::path& path, bool& exists) {
  std::error_code ec;
  exists = std::filesystem::exists(path, ec);
  return !ec;
}

// Erases the readings of a list of pairs when it goes out of scope.
struct ScopedEntryErase {
  std::vector<TypoCorrectionEntry>& entries;
  explicit ScopedEntryErase(std::vector<TypoCorrectionEntry>& target) : entries(target) {}
  ScopedEntryErase(const ScopedEntryErase&) = delete;
  ScopedEntryErase& operator=(const ScopedEntryErase&) = delete;
  ~ScopedEntryErase() {
    for (auto& entry : entries) {
      SecureErase(entry.wrong_reading);
      SecureErase(entry.correct_reading);
    }
  }
};

// Reads a stored (encrypted) file as it is on disk.
bool ReadFileBytes(const std::filesystem::path& path, std::string& bytes) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return false;
  bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  return !input.bad();
}

// True when a "<stored>.corrupt-<epoch>" file beside `stored` holds `bytes`.
bool HasCorruptCopyWithBytes(const std::filesystem::path& stored, const std::string& bytes) {
  auto prefix = stored.filename();
  prefix += ".corrupt-";
  const auto& prefix_name = prefix.native();
  std::error_code ec;
  const auto directory =
      stored.has_parent_path() ? stored.parent_path() : std::filesystem::path(".");
  for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end;
       it.increment(ec)) {
    const auto name = it->path().filename().native();
    if (name.compare(0, prefix_name.size(), prefix_name) != 0) continue;
    std::error_code size_ec;
    if (!it->is_regular_file(size_ec) || it->file_size(size_ec) != bytes.size() || size_ec) {
      continue;
    }
    std::string existing;
    if (ReadFileBytes(it->path(), existing) && existing == bytes) return true;
  }
  return false;
}

// Section 12.8 "学習の削除" step 2: removes every "<name>.corrupt-<epoch>" copy
// of the v2 store, under its logical name and under its encrypted name (a copy
// takes the name the store had then). Other stores' copies in the directory
// stay. False when the directory cannot be read or a copy cannot be removed.
bool RemoveCorruptCopies(const std::filesystem::path& v2_store) {
  std::vector<std::filesystem::path::string_type> prefixes;
  for (const auto& stored : {v2_store, EncryptedPathFor(v2_store)}) {
    auto prefix = stored.filename();
    prefix += ".corrupt-";
    prefixes.push_back(prefix.native());
  }
  const auto directory =
      v2_store.has_parent_path() ? v2_store.parent_path() : std::filesystem::path(".");
  std::vector<std::filesystem::path> copies;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end;
       it.increment(ec)) {
    const auto name = it->path().filename().native();
    for (const auto& prefix : prefixes) {
      if (name.compare(0, prefix.size(), prefix) == 0) {
        copies.push_back(it->path());
        break;
      }
    }
  }
  if (ec) return false;
  for (const auto& copy : copies) {
    std::filesystem::remove(copy, ec);
    if (ec) return false;
  }
  return true;
}

// Whether neither form of a logical path is there. False when that is unknown.
bool IsAbsent(const std::filesystem::path& logical) {
  bool encrypted = false;
  bool plain = false;
  return PathExists(EncryptedPathFor(logical), encrypted) && PathExists(logical, plain) &&
         !encrypted && !plain;
}

// Section 12.8 "パス": the state of a logical path from ReadProtectedText. For
// the v1 store, a lone M34 plaintext backup counts as missing. A store that
// goes away during the read does not make its backup a lone one.
FileState ReadState(const std::filesystem::path& logical, const ByteCrypto& crypto,
                    std::string& text, bool lone_m34_backup_is_missing,
                    TransientReadRetry* retry = nullptr) {
  const bool absent_before = lone_m34_backup_is_missing && IsAbsent(logical);
  switch (ReadProtectedText(logical, crypto, text, retry)) {
    case ProtectedFileSource::Missing:
      return FileState::Missing;
    case ProtectedFileSource::Encrypted:
    case ProtectedFileSource::Plaintext:
      return FileState::Present;
    case ProtectedFileSource::Error:
      break;
  }
  SecureErase(text);
  if (absent_before && IsAbsent(logical)) {
    auto m34_backup = logical;
    m34_backup += ".bak";
    bool backup = false;
    if (PathExists(m34_backup, backup) && backup) return FileState::Missing;
  }
  return FileState::Unreadable;
}

// `store` is constructed on the v1 store path. Load finishes the M34
// plaintext migration before the pairs move on.
FileState LoadV1Store(const std::filesystem::path& path, const ByteCrypto& crypto,
                      TypoCorrectionStore& store, TransientReadRetry* retry) {
  std::string text;
  const auto state = ReadState(path, crypto, text, true, retry);
  SecureErase(text);
  if (state != FileState::Present) return state;
  // Load takes a file that went away since for a store never written. After it
  // read one, plaintext included, the encrypted file is there.
  bool encrypted = false;
  if (!store.Load(retry) || !PathExists(EncryptedPathFor(path), encrypted) || !encrypted) {
    return FileState::Unreadable;
  }
  return FileState::Present;
}

// Rows the v1 parser cannot read stay in the backup; the readable ones move.
// The backup is never migrated or rewritten here.
FileState LoadV1Backup(const std::filesystem::path& path, const ByteCrypto& crypto,
                       TypoCorrectionStore& store, TransientReadRetry* retry) {
  std::string text;
  const auto state = ReadState(path, crypto, text, false, retry);
  if (state == FileState::Present) store.LoadText(text);
  SecureErase(text);
  return state;
}

// Removes both forms of a logical path under the lock WriteProtectedText takes.
// Full reset clears the M34 leftovers before deleting the encrypted store.
bool RemoveProtectedFile(const std::filesystem::path& logical, bool full_reset = false) {
  const auto encrypted = EncryptedPathFor(logical);
  FileLockFailure failure;
  auto lock = AcquireExclusiveFileLockForPath(encrypted, failure);
  if (!lock) return false;
  if (full_reset && !RemovePlaintextMigrationLeftovers(logical)) return false;
  std::error_code ec;
  std::filesystem::remove(encrypted, ec);
  if (ec) return false;
  if (full_reset) return true;
  std::filesystem::remove(logical, ec);
  return !ec;
}

bool IsValidKeyboardLayout(std::string_view layout) {
  if (layout.size() > kMaxKeyboardLayoutBytes) return false;
  return std::all_of(layout.begin(), layout.end(), [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
  });
}

bool IsValidContextHash(std::string_view hash) {
  if (hash.empty()) return true;
  return hash.size() == 8 && std::all_of(hash.begin(), hash.end(), [](char ch) {
           return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
         });
}

bool HasControlCharacter(std::string_view text) {
  return std::any_of(text.begin(), text.end(),
                     [](char ch) { return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f; });
}

bool IsValidEventReading(const std::string& reading) {
  if (reading.empty() || HasControlCharacter(reading)) return false;
  return TypoCorrectionStore::Utf8CharLength(reading) <= kTypoCorrectionMaxReadingLength;
}

bool IsValidPatternKey(const TypoPatternRecord& record) {
  return IsValidTypoPattern(record.observed_pattern) &&
         IsValidTypoPattern(record.intended_pattern) && IsKnownTypoType(record.typo_type) &&
         IsValidKeyboardLayout(record.keyboard_layout);
}

// The TSV escaping of the v1 store, for the typo_patterns backup item.
std::string EscapeField(std::string_view value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (const char ch : value) {
    switch (ch) {
      case '\\':
        escaped += "\\\\";
        break;
      case '\t':
        escaped += "\\t";
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '#':
        escaped += "\\#";
        break;
      default:
        escaped.push_back(ch);
        break;
    }
  }
  return escaped;
}

std::string UnescapeField(std::string_view value) {
  std::string unescaped;
  unescaped.reserve(value.size());
  for (size_t i = 0; i < value.size(); ++i) {
    if (value[i] != '\\' || i + 1 == value.size()) {
      unescaped.push_back(value[i]);
      continue;
    }
    const char escaped = value[++i];
    switch (escaped) {
      case '\\':
        unescaped.push_back('\\');
        break;
      case 't':
        unescaped.push_back('\t');
        break;
      case 'n':
        unescaped.push_back('\n');
        break;
      case 'r':
        unescaped.push_back('\r');
        break;
      case '#':
        unescaped.push_back('#');
        break;
      default:
        unescaped.push_back('\\');
        unescaped.push_back(escaped);
        break;
    }
  }
  return unescaped;
}

template <typename T>
bool ParseUnsignedField(std::string_view token, T& value) {
  if (token.empty()) return false;
  T parsed{};
  const char* const last = token.data() + token.size();
  const auto result = std::from_chars(token.data(), last, parsed);
  if (result.ec != std::errc{} || result.ptr != last) return false;
  value = parsed;
  return true;
}

std::vector<std::string_view> SplitTabs(std::string_view line) {
  std::vector<std::string_view> fields;
  size_t begin = 0;
  while (true) {
    const size_t tab = line.find('\t', begin);
    fields.push_back(line.substr(begin, tab == std::string_view::npos ? tab : tab - begin));
    if (tab == std::string_view::npos) break;
    begin = tab + 1;
  }
  return fields;
}

}  // namespace

// --- The in-memory database --------------------------------------------------

class TypoLearningStore::Database {
 public:
  enum class OpenResult { Ok, Corrupt, TooNew, Failure };

  explicit Database(sqlite3* db) : db_(db) {}
  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;
  ~Database() { sqlite3_close_v2(db_); }

  sqlite3* get() const { return db_; }

  // BEGIN on construction; ROLLBACK on destruction unless Commit() succeeded,
  // so an early return or an exception (std::bad_alloc while copying rows)
  // never leaves a transaction open.
  class Transaction {
   public:
    explicit Transaction(const Database& db) : db_(db), open_(db.Exec("BEGIN")) {}
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction() {
      if (open_) db_.Exec("ROLLBACK");
    }
    bool open() const { return open_; }
    bool Commit() {
      if (!open_ || !db_.Exec("COMMIT")) return false;
      open_ = false;
      return true;
    }

   private:
    const Database& db_;
    bool open_;
  };

  // A connection to an empty in-memory database with the defensive settings.
  static std::unique_ptr<Database> Open() {
    sqlite3* raw = nullptr;
    if (sqlite3_open_v2(":memory:", &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) !=
        SQLITE_OK) {
      sqlite3_close_v2(raw);
      return nullptr;
    }
    auto db = std::make_unique<Database>(raw);
    // Lookaside slots are reused without going through xFree, so they could
    // keep a bound reading until the connection closes; turn them off.
    if (sqlite3_db_config(raw, SQLITE_DBCONFIG_LOOKASIDE, nullptr, 0, 0) != SQLITE_OK) {
      return nullptr;
    }
    int ignored = 0;
    sqlite3_db_config(raw, SQLITE_DBCONFIG_DEFENSIVE, 1, &ignored);
    sqlite3_db_config(raw, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, &ignored);
    sqlite3_db_config(raw, SQLITE_DBCONFIG_ENABLE_TRIGGER, 0, &ignored);
    sqlite3_db_config(raw, SQLITE_DBCONFIG_ENABLE_VIEW, 0, &ignored);
    return db;
  }

  static std::unique_ptr<Database> CreateEmpty() {
    auto db = Open();
    if (!db || !db->ApplyPragmas() || !db->Exec(kSchemaSql)) return nullptr;
    return db;
  }

  // Section 12.8 decisions 3 to 5 on decrypted bytes, which are erased here.
  static OpenResult FromBytes(std::string& bytes, std::unique_ptr<Database>& out,
                              std::string& reason) {
    out.reset();
    if (bytes.empty()) {
      reason = "empty";
      return OpenResult::Corrupt;
    }
    auto db = Open();
    auto* buffer = db ? static_cast<unsigned char*>(sqlite3_malloc64(bytes.size())) : nullptr;
    if (!buffer) {
      SecureErase(bytes);
      return OpenResult::Failure;
    }
    std::memcpy(buffer, bytes.data(), bytes.size());
    const auto size = static_cast<sqlite3_int64>(bytes.size());
    SecureErase(bytes);
    // With FREEONCLOSE, SQLite frees the buffer even when this fails.
    if (sqlite3_deserialize(db->get(), "main", buffer, size, size,
                            SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_RESIZEABLE) !=
        SQLITE_OK) {
      reason = "deserialize";
      return OpenResult::Corrupt;
    }
    // A buffer that is not a database fails on its first read.
    const auto version = db->QueryInt("PRAGMA user_version");
    if (!version) {
      reason = "deserialize";
      return OpenResult::Corrupt;
    }
    if (*version > kTypoLearningSchemaVersion) return OpenResult::TooNew;
    if (*version < 1) {
      reason = "schema";
      return OpenResult::Corrupt;
    }
    if (!db->ApplyPragmas()) {
      reason = "read";
      return OpenResult::Corrupt;
    }
    if (!db->IntegrityOk()) {
      reason = "integrity";
      return OpenResult::Corrupt;
    }
    for (const char* probe : kSchemaProbes) {
      if (!db->Prepare(probe)) {
        reason = "schema";
        return OpenResult::Corrupt;
      }
    }
    if (db->QueryInt("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND "
                     "name = 'typo_patterns_key'")
            .value_or(0) != 1) {
      reason = "schema";
      return OpenResult::Corrupt;
    }
    out = std::move(db);
    return OpenResult::Ok;
  }

  bool Exec(const char* sql) const {
    return sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
  }

  Statement Prepare(std::string_view sql) const {
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) !=
        SQLITE_OK) {
      sqlite3_finalize(statement);
      return Statement{};
    }
    return Statement(statement);
  }

  std::optional<sqlite3_int64> QueryInt(const char* sql) const {
    auto statement = Prepare(sql);
    if (!statement || sqlite3_step(statement.get()) != SQLITE_ROW) return std::nullopt;
    return sqlite3_column_int64(statement.get(), 0);
  }

  bool Serialize(SqliteBuffer& buffer) const {
    buffer.data = sqlite3_serialize(db_, "main", &buffer.size, 0);
    return buffer.data != nullptr || buffer.size == 0;
  }

  TypoStoreOrigin Origin() const {
    auto statement = Prepare("SELECT value FROM typo_settings WHERE key = ?1");
    if (!statement) return TypoStoreOrigin::None;
    BindText(statement.get(), 1, kOriginKey);
    if (sqlite3_step(statement.get()) != SQLITE_ROW) return TypoStoreOrigin::None;
    const auto value = ColumnText(statement.get(), 0);
    for (const auto origin :
         {TypoStoreOrigin::V1Migrated, TypoStoreOrigin::Empty, TypoStoreOrigin::Rebuilt}) {
      if (value == OriginName(origin)) return origin;
    }
    return TypoStoreOrigin::None;
  }

  bool SetOrigin(TypoStoreOrigin origin, uint64_t now) const {
    auto statement = Prepare(
        "INSERT INTO typo_settings (key, value, updated_at) VALUES (?1, ?2, ?3) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at");
    if (!statement) return false;
    BindText(statement.get(), 1, kOriginKey);
    BindText(statement.get(), 2, OriginName(origin));
    sqlite3_bind_int64(statement.get(), 3, ToSql(now));
    return sqlite3_step(statement.get()) == SQLITE_DONE;
  }

  // Adds a pair, or merges it with an existing one by `merge`.
  enum class PairMerge { Replace, ColumnMax, Add };
  bool UpsertPair(const std::string& wrong, const std::string& correct, uint32_t count,
                  uint64_t last_updated, PairMerge merge) const {
    const char* sql = nullptr;
    switch (merge) {
      case PairMerge::Replace:
        sql =
            "INSERT INTO typo_reading_pairs VALUES (?1, ?2, ?3, ?4) "
            "ON CONFLICT(wrong_reading, correct_reading) DO UPDATE SET "
            "count = excluded.count, last_updated_at = excluded.last_updated_at";
        break;
      case PairMerge::ColumnMax:
        sql =
            "INSERT INTO typo_reading_pairs VALUES (?1, ?2, ?3, ?4) "
            "ON CONFLICT(wrong_reading, correct_reading) DO UPDATE SET "
            "count = MAX(count, excluded.count), "
            "last_updated_at = MAX(last_updated_at, excluded.last_updated_at)";
        break;
      case PairMerge::Add:
        sql =
            "INSERT INTO typo_reading_pairs VALUES (?1, ?2, ?3, ?4) "
            "ON CONFLICT(wrong_reading, correct_reading) DO UPDATE SET "
            "count = MIN(count + excluded.count, 4294967295), "
            "last_updated_at = MAX(last_updated_at, excluded.last_updated_at)";
        break;
    }
    auto statement = Prepare(sql);
    if (!statement) return false;
    BindText(statement.get(), 1, wrong);
    BindText(statement.get(), 2, correct);
    sqlite3_bind_int64(statement.get(), 3, count);
    sqlite3_bind_int64(statement.get(), 4, ToSql(last_updated));
    return sqlite3_step(statement.get()) == SQLITE_DONE;
  }

  std::optional<TypoCorrectionRecord> FindPair(const std::string& wrong,
                                               const std::string& correct) const {
    auto statement = Prepare(
        "SELECT count, last_updated_at FROM typo_reading_pairs "
        "WHERE wrong_reading = ?1 AND correct_reading = ?2");
    if (!statement) return std::nullopt;
    BindText(statement.get(), 1, wrong);
    BindText(statement.get(), 2, correct);
    if (sqlite3_step(statement.get()) != SQLITE_ROW) return std::nullopt;
    return TypoCorrectionRecord{CountFromSql(sqlite3_column_int64(statement.get(), 0)),
                                FromSql(sqlite3_column_int64(statement.get(), 1))};
  }

  std::vector<TypoCorrectionEntry> Pairs() const {
    std::vector<TypoCorrectionEntry> entries;
    auto statement = Prepare(
        "SELECT wrong_reading, correct_reading, count, last_updated_at FROM typo_reading_pairs "
        "ORDER BY wrong_reading, correct_reading");
    if (!statement) return entries;
    while (sqlite3_step(statement.get()) == SQLITE_ROW) {
      entries.push_back(TypoCorrectionEntry{
          ColumnText(statement.get(), 0), ColumnText(statement.get(), 1),
          TypoCorrectionRecord{CountFromSql(sqlite3_column_int64(statement.get(), 2)),
                               FromSql(sqlite3_column_int64(statement.get(), 3))}});
    }
    return entries;
  }

  std::optional<sqlite3_int64> CountRows(const char* table) const {
    const std::string sql = std::string("SELECT COUNT(*) FROM ") + table;
    return QueryInt(sql.c_str());
  }

  std::vector<TypoPatternRecord> PatternRows(std::optional<int64_t> id,
                                             bool* complete = nullptr) const {
    std::vector<TypoPatternRecord> records;
    if (complete) *complete = false;
    auto statement =
        Prepare(id ? "SELECT id, observed_pattern, intended_pattern, typo_type, keyboard_layout, "
                     "confidence, accept_count, reject_count, last_used_at, created_at, updated_at "
                     "FROM typo_patterns WHERE id = ?1"
                   : "SELECT id, observed_pattern, intended_pattern, typo_type, keyboard_layout, "
                     "confidence, accept_count, reject_count, last_used_at, created_at, updated_at "
                     "FROM typo_patterns ORDER BY id");
    if (!statement) return records;
    if (id) sqlite3_bind_int64(statement.get(), 1, *id);
    int step = SQLITE_OK;
    while ((step = sqlite3_step(statement.get())) == SQLITE_ROW) {
      TypoPatternRecord record;
      record.id = sqlite3_column_int64(statement.get(), 0);
      record.observed_pattern = ColumnText(statement.get(), 1);
      record.intended_pattern = ColumnText(statement.get(), 2);
      record.typo_type = ColumnText(statement.get(), 3);
      record.keyboard_layout = ColumnText(statement.get(), 4);
      record.confidence = sqlite3_column_double(statement.get(), 5);
      record.accept_count = CountFromSql(sqlite3_column_int64(statement.get(), 6));
      record.reject_count = CountFromSql(sqlite3_column_int64(statement.get(), 7));
      if (sqlite3_column_type(statement.get(), 8) != SQLITE_NULL) {
        record.last_used_at = FromSql(sqlite3_column_int64(statement.get(), 8));
      }
      record.created_at = FromSql(sqlite3_column_int64(statement.get(), 9));
      record.updated_at = FromSql(sqlite3_column_int64(statement.get(), 10));
      records.push_back(std::move(record));
    }
    if (complete) *complete = step == SQLITE_DONE;
    return records;
  }

  std::optional<TypoPatternRecord> FindPattern(const TypoPatternRecord& key) const {
    auto statement = Prepare(
        "SELECT id FROM typo_patterns WHERE observed_pattern = ?1 AND intended_pattern = ?2 "
        "AND typo_type = ?3 AND IFNULL(keyboard_layout, '') = ?4");
    if (!statement) return std::nullopt;
    BindText(statement.get(), 1, key.observed_pattern);
    BindText(statement.get(), 2, key.intended_pattern);
    BindText(statement.get(), 3, key.typo_type);
    BindText(statement.get(), 4, key.keyboard_layout);
    if (sqlite3_step(statement.get()) != SQLITE_ROW) return std::nullopt;
    auto rows = PatternRows(sqlite3_column_int64(statement.get(), 0));
    if (rows.empty()) return std::nullopt;
    return std::move(rows.front());
  }

  // Writes `record` (inserting when its id is 0) with its confidence
  // recomputed at `now`; returns the id.
  std::optional<int64_t> WritePattern(TypoPatternRecord record, uint64_t now) const {
    record.confidence = ComputeTypoConfidence(record.accept_count, record.reject_count,
                                              record.last_used_at, now, false);
    auto statement =
        Prepare(record.id == 0
                    ? "INSERT INTO typo_patterns (observed_pattern, intended_pattern, typo_type, "
                      "keyboard_layout, confidence, accept_count, reject_count, last_used_at, "
                      "created_at, updated_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)"
                    : "UPDATE typo_patterns SET observed_pattern = ?1, intended_pattern = ?2, "
                      "typo_type = ?3, keyboard_layout = ?4, confidence = ?5, accept_count = ?6, "
                      "reject_count = ?7, last_used_at = ?8, created_at = ?9, updated_at = ?10 "
                      "WHERE id = ?11");
    if (!statement) return std::nullopt;
    BindText(statement.get(), 1, record.observed_pattern);
    BindText(statement.get(), 2, record.intended_pattern);
    BindText(statement.get(), 3, record.typo_type);
    BindOptionalText(statement.get(), 4, record.keyboard_layout);
    sqlite3_bind_double(statement.get(), 5, record.confidence);
    sqlite3_bind_int64(statement.get(), 6, record.accept_count);
    sqlite3_bind_int64(statement.get(), 7, record.reject_count);
    if (record.last_used_at) {
      sqlite3_bind_int64(statement.get(), 8, ToSql(*record.last_used_at));
    } else {
      sqlite3_bind_null(statement.get(), 8);
    }
    sqlite3_bind_int64(statement.get(), 9, ToSql(record.created_at));
    sqlite3_bind_int64(statement.get(), 10, ToSql(record.updated_at));
    if (record.id != 0) sqlite3_bind_int64(statement.get(), 11, record.id);
    if (sqlite3_step(statement.get()) != SQLITE_DONE) return std::nullopt;
    return record.id != 0 ? record.id : sqlite3_last_insert_rowid(db_);
  }

  // Section 12.8 "保持上限": oldest rows first, by age and by count. Adds what it deletes to
  // `removals`, which is complete only when this returns true.
  bool ApplyRetention(const TypoLearningLimits& limits, uint64_t now,
                      TypoRetentionRemovals& removals) const {
    const uint64_t cutoff = now > limits.max_age_sec ? now - limits.max_age_sec : 0;
    const auto as_limit = [](size_t value) {
      return static_cast<sqlite3_int64>(
          (std::min)(value, static_cast<size_t>((std::numeric_limits<int>::max)())));
    };
    const auto max_rows = as_limit(limits.max_rows);
    const auto max_patterns = as_limit(limits.max_patterns);
    // What a statement returns for each row it deletes.
    enum class Returns { Nothing, PatternId, Event };
    struct Step {
      const char* sql;
      Returns returns;
    };
    for (const auto& [sql, returns] : {
             // Patterns by count only, least recently updated first, with the
             // events that point at them. A count limit selects the rows over
             // it, which are few, and not the rows it keeps. MAX keeps LIMIT
             // from being negative, which SQLite takes for no limit.
             Step{"DELETE FROM typo_events WHERE pattern_id IN (SELECT id FROM typo_patterns "
                  "ORDER BY updated_at, id LIMIT MAX(0, (SELECT COUNT(*) FROM typo_patterns) - "
                  "?3)) RETURNING observed_reading, corrected_reading, event_type, pattern_id, "
                  "app_name",
                  Returns::Event},
             Step{"DELETE FROM typo_patterns WHERE id IN (SELECT id FROM typo_patterns "
                  "ORDER BY updated_at, id LIMIT MAX(0, (SELECT COUNT(*) FROM typo_patterns) - "
                  "?3)) RETURNING id",
                  Returns::PatternId},
             Step{"DELETE FROM typo_events WHERE created_at < ?1 "
                  "RETURNING observed_reading, corrected_reading, event_type, pattern_id, app_name",
                  Returns::Event},
             Step{"DELETE FROM typo_events WHERE id IN (SELECT id FROM typo_events "
                  "ORDER BY created_at, id LIMIT MAX(0, (SELECT COUNT(*) FROM typo_events) - ?2)) "
                  "RETURNING observed_reading, corrected_reading, event_type, pattern_id, app_name",
                  Returns::Event},
             Step{"DELETE FROM typo_reading_pairs WHERE last_updated_at < ?1", Returns::Nothing},
             Step{"DELETE FROM typo_reading_pairs WHERE rowid IN (SELECT rowid FROM "
                  "typo_reading_pairs ORDER BY last_updated_at, rowid LIMIT "
                  "MAX(0, (SELECT COUNT(*) FROM typo_reading_pairs) - ?2))",
                  Returns::Nothing},
         }) {
      auto statement = Prepare(sql);
      if (!statement) return false;
      const int cutoff_index = sqlite3_bind_parameter_index(statement.get(), "?1");
      const int rows_index = sqlite3_bind_parameter_index(statement.get(), "?2");
      const int patterns_index = sqlite3_bind_parameter_index(statement.get(), "?3");
      if (cutoff_index > 0) sqlite3_bind_int64(statement.get(), cutoff_index, ToSql(cutoff));
      if (rows_index > 0) sqlite3_bind_int64(statement.get(), rows_index, max_rows);
      if (patterns_index > 0) sqlite3_bind_int64(statement.get(), patterns_index, max_patterns);
      // The first step deletes every row; the steps to SQLITE_DONE hand out what RETURNING kept.
      int step = sqlite3_step(statement.get());
      for (; step == SQLITE_ROW; step = sqlite3_step(statement.get())) {
        if (returns == Returns::PatternId) {
          removals.pattern_ids.push_back(sqlite3_column_int64(statement.get(), 0));
        } else if (returns == Returns::Event) {
          const auto type = ColumnText(statement.get(), 2);
          removals.events.push_back({ColumnText(statement.get(), 0), ColumnText(statement.get(), 1),
                                     type == kEventAccept ? 1U : 0U,
                                     type == kEventReject ? 1U : 0U});
          // The events that PatternAppAccepts counts.
          auto app_name = ColumnText(statement.get(), 4);
          if (type == kEventAccept && !app_name.empty() &&
              sqlite3_column_type(statement.get(), 3) != SQLITE_NULL)
            removals.app_accepts.push_back(
                {sqlite3_column_int64(statement.get(), 3), std::move(app_name), 1U});
        }
      }
      if (step != SQLITE_DONE) return false;
    }
    return true;
  }

 private:
  bool ApplyPragmas() const {
    // No journal, WAL or temporary file on disk (section 12.8 "同時書き込み"),
    // and deleted rows are overwritten rather than left in free pages.
    return Exec("PRAGMA journal_mode = MEMORY") && Exec("PRAGMA secure_delete = ON");
  }

  bool IntegrityOk() const {
    auto statement = Prepare("PRAGMA integrity_check");
    if (!statement || sqlite3_step(statement.get()) != SQLITE_ROW) return false;
    if (ColumnText(statement.get(), 0) != "ok") return false;
    return sqlite3_step(statement.get()) == SQLITE_DONE;
  }

  sqlite3* db_;
};

// --- Paths -----------------------------------------------------------------

TypoLearningPaths TypoLearningPathsFor(const std::filesystem::path& v1_store) {
  TypoLearningPaths paths;
  paths.v1_store = v1_store;
  paths.v2_store = v1_store.parent_path() / std::string(kTypoLearningV2FileName);
  auto backup = v1_store.parent_path() / v1_store.stem();
  backup += ".v1";
  backup += v1_store.extension();
  backup += ".bak";
  paths.v1_backup = backup;
  return paths;
}

// --- Store -----------------------------------------------------------------

TypoLearningStore::TypoLearningStore(std::filesystem::path v1_store, const ByteCrypto* crypto,
                                     TypoLearningLimits limits)
    : paths_(TypoLearningPathsFor(v1_store)),
      crypto_(crypto ? crypto : &DpapiCrypto()),
      limits_(limits) {}

TypoLearningStore::~TypoLearningStore() = default;

TypoStoreOrigin TypoLearningStore::origin() const {
  return db_ ? db_->Origin() : TypoStoreOrigin::None;
}

bool TypoLearningStore::StartEmpty(TypoStoreOrigin origin, uint64_t now) {
  db_ = Database::CreateEmpty();
  if (!db_) return false;
  return origin == TypoStoreOrigin::None || db_->SetOrigin(origin, now);
}

void TypoLearningStore::EnterBlocked(TypoLearningLoadResult& result, TypoLearningLoadIssue issue) {
  v1_.reset();
  db_.reset();
  if (issue != TypoLearningLoadIssue::SqliteUnavailable) StartEmpty(TypoStoreOrigin::None, 0);
  mode_ = TypoLearningMode::Blocked;
  result.mode = mode_;
  result.issue = issue;
}

void TypoLearningStore::EnterV1Fallback(std::unique_ptr<TypoCorrectionStore> v1,
                                        TypoLearningLoadResult& result) {
  db_.reset();
  v1_ = std::move(v1);
  mode_ = TypoLearningMode::V1Fallback;
  result.mode = mode_;
  result.issue = TypoLearningLoadIssue::MigrationFailed;
}

void TypoLearningStore::EnterV2(TypoLearningLoadResult& result) {
  v1_.reset();
  mode_ = TypoLearningMode::V2;
  result.mode = mode_;
}

bool TypoLearningStore::WriteDatabase(bool apply_limits, uint64_t now,
                                      std::optional<TypoRetentionRemovals>* removals) {
  return db_ && WriteDatabase(*db_, apply_limits, now, removals);
}

bool TypoLearningStore::WriteDatabase(Database& db, bool apply_limits, uint64_t now,
                                      std::optional<TypoRetentionRemovals>* removals) const {
  TypoRetentionRemovals removed;
  if (apply_limits && db.Origin() != TypoStoreOrigin::None &&
      !db.ApplyRetention(limits_, now, removed)) {
    return false;
  }
  if (removals) *removals = std::move(removed);
  SqliteBuffer buffer;
  if (!db.Serialize(buffer)) return false;
  return RewriteProtectedText(paths_.v2_store, buffer.view(), *crypto_, last_v2_write_);
}

// Migration steps 1 to 5 (section 12.8 "v1 からの移行").
bool TypoLearningStore::MigrateFrom(const TypoCorrectionStore& source, bool from_v1_store,
                                    uint64_t now, TypoLearningLoadResult& result) {
  auto pairs = source.All();
  // The readings are erased however the migration ends.
  const ScopedEntryErase erase_pairs{pairs};
  bool written = false;
  const auto fail = [&] {
    db_.reset();
    // v2 is not created by a failed migration; an unmarked v2 that cannot be
    // removed is redone by decision 6 on the next load.
    if (written) RemoveProtectedFile(paths_.v2_store);
    return false;
  };
  // 1. Every pair as it is, with no retention limit.
  if (!StartEmpty(TypoStoreOrigin::None, now) || !db_->Exec("BEGIN")) return fail();
  for (const auto& pair : pairs) {
    if (!db_->UpsertPair(pair.wrong_reading, pair.correct_reading, pair.record.count,
                         pair.record.last_updated_epoch_sec, Database::PairMerge::Replace)) {
      db_->Exec("ROLLBACK");
      return fail();
    }
  }
  if (!db_->Exec("COMMIT")) return fail();
  // 2. Save without the mark.
  written = true;
  if (!WriteDatabase(false, now)) return fail();
  // 3. Read it back: decrypt, integrity_check, row count.
  {
    std::string text;
    if (ReadProtectedText(paths_.v2_store, *crypto_, text) != ProtectedFileSource::Encrypted) {
      SecureErase(text);
      return fail();
    }
    std::unique_ptr<Database> readback;
    std::string reason;
    if (Database::FromBytes(text, readback, reason) != Database::OpenResult::Ok) return fail();
    const auto rows = readback->CountRows("typo_reading_pairs");
    if (!rows || static_cast<size_t>(*rows) != pairs.size()) return fail();
  }
  // 4. Mark and save again.
  if (!db_->SetOrigin(TypoStoreOrigin::V1Migrated, now) || !WriteDatabase(false, now)) {
    return fail();
  }
  result.migrated = true;
  result.migrated_pairs = pairs.size();
  std::cerr << "TypoLearningStore: migrated " << pairs.size() << " v1 pairs\n";
  // 5. Move the v1 store aside; a backup source is left in place.
  if (from_v1_store) SettleV1Store(result);
  return true;
}

// Migration step 5: the v1 store becomes (or is appended to) the v1 backup,
// encrypted as it is.
bool TypoLearningStore::SettleV1Store(TypoLearningLoadResult& result) {
  const auto pending = [&](bool unreadable) {
    result.v1_store_pending = true;
    if (unreadable) result.v1_side_unreadable = true;
    return false;
  };
  std::string backup_text;
  const auto backup_state = ReadState(paths_.v1_backup, *crypto_, backup_text, false);
  if (backup_state == FileState::Unreadable) return pending(true);

  const auto v1_encrypted = EncryptedPathFor(paths_.v1_store);
  const auto backup_encrypted = EncryptedPathFor(paths_.v1_backup);
  if (backup_state == FileState::Missing) {
    FileLockFailure failure;
    auto v1_lock = AcquireExclusiveFileLockForPath(v1_encrypted, failure);
    auto backup_lock =
        v1_lock ? AcquireExclusiveFileLockForPath(backup_encrypted, failure) : std::nullopt;
    if (!backup_lock) return pending(false);
    // rename replaces an existing target, so the backup is checked again under
    // its lock: one that appeared meanwhile is never overwritten.
    bool appeared = true;
    if (!PathExists(backup_encrypted, appeared) || appeared) return pending(false);
    std::error_code ec;
    std::filesystem::rename(v1_encrypted, backup_encrypted, ec);
    return ec ? pending(false) : true;
  }

  // The backup exists: keep it and append the v1 store's text, so the v1
  // parser (later rows win, later '#' lines are comments) reads the v1 store's
  // values while every unparsable row survives as bytes.
  std::string v1_text;
  if (ReadProtectedText(paths_.v1_store, *crypto_, v1_text) != ProtectedFileSource::Encrypted) {
    SecureErase(v1_text);
    SecureErase(backup_text);
    return pending(false);
  }
  // A previous load may have appended the v1 store and then failed to remove
  // it; appending again would grow the backup by the whole v1 store at every
  // start, so a backup that already ends with it is only cleaned up.
  // The match must start a line: a v1 store without the header could otherwise
  // match the tail of a longer row in the backup and be removed unappended.
  const size_t match_at = backup_text.size() - (std::min)(backup_text.size(), v1_text.size());
  const bool already_appended = backup_text.size() >= v1_text.size() &&
                                backup_text.compare(match_at, v1_text.size(), v1_text) == 0 &&
                                (match_at == 0 || backup_text[match_at - 1] == '\n');
  bool appended = already_appended;
  if (!already_appended) {
    // Built in one reserved buffer, so no decrypted copy is left behind by a
    // reallocation.
    std::string combined;
    combined.reserve(backup_text.size() + 1 + v1_text.size());
    combined += backup_text;
    if (!backup_text.empty() && backup_text.back() != '\n') combined.push_back('\n');
    combined += v1_text;
    appended = WriteProtectedText(paths_.v1_backup, combined, *crypto_);
    SecureErase(combined);
  }
  SecureErase(v1_text);
  SecureErase(backup_text);
  if (!appended || !RemoveProtectedFile(paths_.v1_store)) return pending(false);
  return true;
}

TypoLearningStore::V2File TypoLearningStore::ReadV2(TypoLearningLoadResult& result,
                                                    std::string& corruption,
                                                    TransientReadRetry* retry) {
  v1_.reset();
  db_.reset();
  mode_ = TypoLearningMode::Blocked;
  if (!ConfigureSqlite()) {
    EnterBlocked(result, TypoLearningLoadIssue::SqliteUnavailable);
    return V2File::Refused;
  }

  std::string text;
  const auto v2_state = ReadState(paths_.v2_store, *crypto_, text, false, retry);
  if (v2_state == FileState::Unreadable) {
    // Decision 2: neither v2 nor v1 is written.
    EnterBlocked(result, TypoLearningLoadIssue::V2Unreadable);
    return V2File::Refused;
  }
  if (v2_state == FileState::Missing) return V2File::Missing;

  switch (Database::FromBytes(text, db_, corruption)) {
    case Database::OpenResult::Ok:
      return V2File::Loaded;
    case Database::OpenResult::TooNew:
      // Decision 4: written by a newer Host; never overwritten.
      EnterBlocked(result, TypoLearningLoadIssue::V2TooNew);
      return V2File::Refused;
    case Database::OpenResult::Corrupt:
      return V2File::Corrupt;
    case Database::OpenResult::Failure:
      break;
  }
  EnterBlocked(result, TypoLearningLoadIssue::SqliteUnavailable);
  return V2File::Refused;
}

void TypoLearningStore::UseV2AsItIs(bool v1_store_unreadable, TypoLearningLoadResult& result,
                                    TransientReadRetry* retry) {
  if (v1_store_unreadable) {
    result.v1_store_pending = true;
    result.v1_side_unreadable = true;
  } else {
    // Only the backup is left on the v1 side; a reading-pair forget needs it.
    std::string backup_text;
    if (ReadState(paths_.v1_backup, *crypto_, backup_text, false, retry) == FileState::Unreadable) {
      result.v1_side_unreadable = true;
    }
    SecureErase(backup_text);
  }
  EnterV2(result);
}

std::optional<TypoLearningLoadResult> TypoLearningStore::LoadWithoutWriting(
    TransientReadRetry* retry) {
  TypoLearningLoadResult result;
  std::string corruption;
  const auto v2 = ReadV2(result, corruption, retry);
  if (v2 == V2File::Refused) return result;
  if (v2 == V2File::Loaded && db_->Origin() != TypoStoreOrigin::None) {
    // Not LoadV1Store, which encrypts a plaintext v1 store.
    std::string text;
    const auto v1_state = ReadState(paths_.v1_store, *crypto_, text, true, retry);
    SecureErase(text);
    if (v1_state != FileState::Present) {
      UseV2AsItIs(v1_state == FileState::Unreadable, result, retry);
      return result;
    }
  }
  db_.reset();
  return std::nullopt;
}

TypoLearningLoadResult TypoLearningStore::Load(uint64_t now_epoch_sec, TransientReadRetry* retry) {
  TypoLearningLoadResult result;
  std::string corruption;
  switch (ReadV2(result, corruption, retry)) {
    case V2File::Loaded:
      break;
    case V2File::Missing:
      LoadWithoutV2(now_epoch_sec, result, retry);
      return result;
    case V2File::Corrupt:
      RecoverFromCorruption(now_epoch_sec, corruption, result, retry);
      return result;
    case V2File::Refused:
      return result;
  }

  if (db_->Origin() == TypoStoreOrigin::None) {
    RedoUnverifiedMigration(now_epoch_sec, result, retry);
    return result;
  }

  // Decision 7: a v1 store left by an unfinished step 5 (or written by an
  // older Host since) is folded in by column-wise maximum, then moved aside.
  auto v1 = std::make_unique<TypoCorrectionStore>(paths_.v1_store, crypto_);
  const auto v1_state = LoadV1Store(paths_.v1_store, *crypto_, *v1, retry);
  if (v1_state != FileState::Present) {
    UseV2AsItIs(v1_state == FileState::Unreadable, result, retry);
    return result;
  }
  bool imported = db_->Exec("BEGIN");
  auto v1_pairs = v1->All();
  const ScopedEntryErase erase_pairs{v1_pairs};
  for (const auto& pair : v1_pairs) {
    imported = imported &&
               db_->UpsertPair(pair.wrong_reading, pair.correct_reading, pair.record.count,
                               pair.record.last_updated_epoch_sec, Database::PairMerge::ColumnMax);
  }
  imported = imported ? db_->Exec("COMMIT") : (db_->Exec("ROLLBACK"), false);
  if (imported && WriteDatabase(true, now_epoch_sec)) {
    SettleV1Store(result);
  } else {
    result.v1_store_pending = true;
  }
  EnterV2(result);
  return result;
}

// Decision 1: there is no v2 store.
void TypoLearningStore::LoadWithoutV2(uint64_t now, TypoLearningLoadResult& result,
                                      TransientReadRetry* retry) {
  auto v1 = std::make_unique<TypoCorrectionStore>(paths_.v1_store, crypto_);
  switch (LoadV1Store(paths_.v1_store, *crypto_, *v1, retry)) {
    case FileState::Present:
      if (MigrateFrom(*v1, true, now, result)) {
        EnterV2(result);
      } else {
        EnterV1Fallback(std::move(v1), result);
      }
      return;
    case FileState::Unreadable:
      // Creating v2 now would hide a v1 store that may become readable later.
      EnterBlocked(result, TypoLearningLoadIssue::V1StoreUnreadable);
      return;
    case FileState::Missing:
      break;
  }
  TypoCorrectionStore backup(paths_.v1_backup, crypto_);
  switch (LoadV1Backup(paths_.v1_backup, *crypto_, backup, retry)) {
    case FileState::Present:
      // No "v1 のまま読む" here: a new v1 store would be taken for the backup.
      if (MigrateFrom(backup, false, now, result)) {
        EnterV2(result);
      } else {
        EnterBlocked(result, TypoLearningLoadIssue::MigrationFailed);
      }
      return;
    case FileState::Unreadable:
      EnterBlocked(result, TypoLearningLoadIssue::V1BackupUnreadable);
      return;
    case FileState::Missing:
      break;
  }
  if (!StartEmpty(TypoStoreOrigin::Empty, now)) {
    EnterBlocked(result, TypoLearningLoadIssue::SqliteUnavailable);
    return;
  }
  EnterV2(result);
}

// Decisions 3 and 5: copy the encrypted file aside once, then migrate again
// from whichever v1 file exists, or start over empty. Learning continues.
void TypoLearningStore::RecoverFromCorruption(uint64_t now, const std::string& reason,
                                              TypoLearningLoadResult& result,
                                              TransientReadRetry* retry) {
  result.corruption_reason = reason;
  std::error_code ec;
  auto stored = EncryptedPathFor(paths_.v2_store);
  if (!std::filesystem::exists(stored, ec)) stored = paths_.v2_store;
  auto copy = stored;
  copy += ".corrupt-" + std::to_string(now);
  bool kept = false;
  std::string current;
  if (!ec && ReadFileBytes(stored, current)) {
    if (HasCorruptCopyWithBytes(stored, current)) {
      // An earlier start copied these bytes already (its rebuilt store could
      // not be written); the same corrupt file is not copied again.
      kept = true;
    } else {
      // A different copy from the same second is never overwritten or taken
      // for this one, so saving stops instead.
      bool copy_exists = true;
      kept = PathExists(copy, copy_exists) && !copy_exists &&
             std::filesystem::copy_file(stored, copy, std::filesystem::copy_options::none, ec) &&
             !ec;
    }
  }
  if (!kept) {
    EnterBlocked(result, TypoLearningLoadIssue::CorruptCopyFailed);
    return;
  }
  result.rebuilt_from_corruption = true;
  std::cerr << "TypoLearningStore: v2 store was corrupt (" << reason << "); rebuilding\n";

  TypoCorrectionStore v1(paths_.v1_store, crypto_);
  const auto v1_state = LoadV1Store(paths_.v1_store, *crypto_, v1, retry);
  bool migrated = false;
  if (v1_state == FileState::Present) {
    migrated = MigrateFrom(v1, true, now, result);
  } else {
    if (v1_state == FileState::Unreadable) result.v1_side_unreadable = true;
    TypoCorrectionStore backup(paths_.v1_backup, crypto_);
    const auto backup_state = LoadV1Backup(paths_.v1_backup, *crypto_, backup, retry);
    if (backup_state == FileState::Present) {
      migrated = MigrateFrom(backup, false, now, result);
    } else if (backup_state == FileState::Unreadable) {
      result.v1_side_unreadable = true;
    }
  }
  if (!migrated) {
    if (!StartEmpty(TypoStoreOrigin::Rebuilt, now)) {
      EnterBlocked(result, TypoLearningLoadIssue::SqliteUnavailable);
      return;
    }
    // Replace the corrupt file now. If that fails, learning continues and the
    // next Save retries; the next start finds the copy and does not add another.
    if (!WriteDatabase(false, now)) {
      result.rebuilt_store_unsaved = true;
      std::cerr << "TypoLearningStore: the rebuilt v2 store could not be written yet\n";
    }
  }
  EnterV2(result);
}

// Decision 6: a v2 store whose migration was never verified.
void TypoLearningStore::RedoUnverifiedMigration(uint64_t now, TypoLearningLoadResult& result,
                                                TransientReadRetry* retry) {
  auto v1 = std::make_unique<TypoCorrectionStore>(paths_.v1_store, crypto_);
  switch (LoadV1Store(paths_.v1_store, *crypto_, *v1, retry)) {
    case FileState::Present:
      db_.reset();
      RemoveProtectedFile(paths_.v2_store);
      if (MigrateFrom(*v1, true, now, result)) {
        EnterV2(result);
      } else {
        EnterV1Fallback(std::move(v1), result);
      }
      return;
    case FileState::Unreadable:
      EnterBlocked(result, TypoLearningLoadIssue::V1StoreUnreadable);
      return;
    case FileState::Missing:
      break;
  }
  TypoCorrectionStore backup(paths_.v1_backup, crypto_);
  switch (LoadV1Backup(paths_.v1_backup, *crypto_, backup, retry)) {
    case FileState::Present:
      if (MigrateFrom(backup, false, now, result)) {
        EnterV2(result);
      } else {
        EnterBlocked(result, TypoLearningLoadIssue::MigrationFailed);
      }
      return;
    case FileState::Unreadable:
      EnterBlocked(result, TypoLearningLoadIssue::V1BackupUnreadable);
      return;
    case FileState::Missing:
      break;
  }
  if (!StartEmpty(TypoStoreOrigin::Rebuilt, now)) {
    EnterBlocked(result, TypoLearningLoadIssue::SqliteUnavailable);
    return;
  }
  // The unmarked v2 stays until this is written; the next load redoes
  // decision 6 with nothing copied aside, and the next Save retries.
  if (!WriteDatabase(false, now)) {
    result.rebuilt_store_unsaved = true;
    std::cerr << "TypoLearningStore: the rebuilt v2 store could not be written yet\n";
  }
  EnterV2(result);
}

bool TypoLearningStore::Save(uint64_t now_epoch_sec,
                             std::optional<TypoRetentionRemovals>* removals) {
  if (removals) removals->reset();
  switch (mode_) {
    case TypoLearningMode::Blocked:
      return false;
    case TypoLearningMode::V1Fallback:
      return v1_ && v1_->Save();
    case TypoLearningMode::V2:
      break;
  }
  return WriteDatabase(true, now_epoch_sec, removals);
}

// --- Reading pairs -----------------------------------------------------------

bool TypoLearningStore::ObserveReadingPair(const std::string& wrong, const std::string& correct,
                                           uint64_t now_epoch_sec) {
  if (writes_suspended_) return false;
  if (mode_ == TypoLearningMode::V1Fallback)
    return v1_ && v1_->Observe(wrong, correct, now_epoch_sec);
  if (!db_ || !TypoCorrectionStore::IsLearnablePair(wrong, correct)) return false;
  auto statement = db_->Prepare(
      "INSERT INTO typo_reading_pairs VALUES (?1, ?2, 1, ?3) "
      "ON CONFLICT(wrong_reading, correct_reading) DO UPDATE SET "
      "count = MIN(count + 1, 4294967295), last_updated_at = excluded.last_updated_at");
  if (!statement) return false;
  BindText(statement.get(), 1, wrong);
  BindText(statement.get(), 2, correct);
  sqlite3_bind_int64(statement.get(), 3, ToSql(now_epoch_sec));
  return sqlite3_step(statement.get()) == SQLITE_DONE;
}

std::optional<std::string> TypoLearningStore::LookupReadingPair(const std::string& wrong,
                                                                uint32_t min_count,
                                                                uint64_t now_epoch_sec) const {
  if (mode_ == TypoLearningMode::V1Fallback) {
    return v1_ ? v1_->Lookup(wrong, min_count, now_epoch_sec) : std::nullopt;
  }
  if (!db_) return std::nullopt;
  // The v1 rules: count at least min_count, not older than the v1 cutoff (a
  // future timestamp counts as current), the highest count, ties to the
  // smaller reading.
  const uint64_t cutoff = now_epoch_sec > kTypoCorrectionMaxRecordAgeSec
                              ? now_epoch_sec - kTypoCorrectionMaxRecordAgeSec
                              : 0;
  auto statement = db_->Prepare(
      "SELECT correct_reading FROM typo_reading_pairs WHERE wrong_reading = ?1 AND count >= ?2 "
      "AND last_updated_at >= ?3 ORDER BY count DESC, correct_reading ASC LIMIT 1");
  if (!statement) return std::nullopt;
  BindText(statement.get(), 1, wrong);
  sqlite3_bind_int64(statement.get(), 2, min_count);
  sqlite3_bind_int64(statement.get(), 3, ToSql(cutoff));
  if (sqlite3_step(statement.get()) != SQLITE_ROW) return std::nullopt;
  return ColumnText(statement.get(), 0);
}

std::vector<TypoCorrectionEntry> TypoLearningStore::ReadingPairs() const {
  if (mode_ == TypoLearningMode::V1Fallback)
    return v1_ ? v1_->All() : std::vector<TypoCorrectionEntry>{};
  return db_ ? db_->Pairs() : std::vector<TypoCorrectionEntry>{};
}

// --- Patterns ----------------------------------------------------------------

std::optional<int64_t> TypoLearningStore::RecordPatternEvent(const TypoPatternEvent& event) {
  if (writes_suspended_ || mode_ == TypoLearningMode::V1Fallback || !db_) return std::nullopt;
  TypoPatternRecord key;
  key.observed_pattern = event.observed_pattern;
  key.intended_pattern = event.intended_pattern;
  key.typo_type = event.typo_type;
  key.keyboard_layout = event.keyboard_layout;
  if (!IsValidPatternKey(key) || !IsValidEventReading(event.observed_reading) ||
      !IsValidEventReading(event.corrected_reading) ||
      event.selected_surface.size() > kMaxSurfaceBytes ||
      HasControlCharacter(event.selected_surface) || event.app_name.size() > kMaxAppNameBytes ||
      HasControlCharacter(event.app_name) || !IsValidContextHash(event.left_context_hash)) {
    return std::nullopt;
  }

  const bool accepted = event.outcome == TypoPatternOutcome::Accept;
  const uint64_t now = event.now_epoch_sec;
  Database::Transaction transaction(*db_);
  if (!transaction.open()) return std::nullopt;
  auto record = db_->FindPattern(key).value_or(key);
  if (record.id == 0) record.created_at = now;
  if (accepted) {
    record.accept_count = SaturatingAdd(record.accept_count, 1);
    // A pattern is "used" when its correction is taken; a rejection must not
    // raise its recency bonus.
    record.last_used_at = now;
  } else {
    record.reject_count = SaturatingAdd(record.reject_count, 1);
  }
  record.updated_at = now;
  const auto id = db_->WritePattern(record, now);
  if (!id) return std::nullopt;

  auto statement = db_->Prepare(
      "INSERT INTO typo_events (observed_reading, corrected_reading, selected_surface, "
      "typo_type, pattern_id, app_name, left_context_hash, event_type, created_at) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)");
  if (!statement) return std::nullopt;
  BindText(statement.get(), 1, event.observed_reading);
  BindText(statement.get(), 2, event.corrected_reading);
  BindOptionalText(statement.get(), 3, event.selected_surface);
  BindText(statement.get(), 4, event.typo_type);
  sqlite3_bind_int64(statement.get(), 5, *id);
  BindOptionalText(statement.get(), 6, event.app_name);
  BindOptionalText(statement.get(), 7, event.left_context_hash);
  BindText(statement.get(), 8, accepted ? kEventAccept : kEventReject);
  sqlite3_bind_int64(statement.get(), 9, ToSql(now));
  if (sqlite3_step(statement.get()) != SQLITE_DONE || !transaction.Commit()) return std::nullopt;
  return id;
}

std::vector<TypoPatternRecord> TypoLearningStore::Patterns(bool* complete) const {
  if (complete) *complete = true;
  if (!db_ || mode_ == TypoLearningMode::V1Fallback) return {};
  return db_->PatternRows(std::nullopt, complete);
}

std::optional<TypoPatternRecord> TypoLearningStore::Pattern(int64_t pattern_id) const {
  if (!db_ || mode_ == TypoLearningMode::V1Fallback) return std::nullopt;
  auto rows = db_->PatternRows(pattern_id);
  if (rows.empty()) return std::nullopt;
  return std::move(rows.front());
}

std::optional<std::string> TypoLearningStore::DominantApp(int64_t pattern_id) const {
  if (!db_ || mode_ == TypoLearningMode::V1Fallback) return std::nullopt;
  auto statement = db_->Prepare(
      "SELECT app_name, COUNT(*) AS accepts FROM typo_events WHERE pattern_id = ?1 "
      "AND event_type = ?2 AND app_name IS NOT NULL AND app_name <> '' "
      "GROUP BY app_name ORDER BY accepts DESC, app_name ASC LIMIT 2");
  if (!statement) return std::nullopt;
  sqlite3_bind_int64(statement.get(), 1, pattern_id);
  BindText(statement.get(), 2, kEventAccept);
  if (sqlite3_step(statement.get()) != SQLITE_ROW) return std::nullopt;
  auto app = ColumnText(statement.get(), 0);
  const auto accepts = sqlite3_column_int64(statement.get(), 1);
  if (sqlite3_step(statement.get()) == SQLITE_ROW &&
      sqlite3_column_int64(statement.get(), 1) == accepts) {
    return std::nullopt;
  }
  return app;
}

std::optional<double> TypoLearningStore::PatternConfidence(int64_t pattern_id,
                                                           std::string_view current_app,
                                                           bool app_aware_learning,
                                                           uint64_t now_epoch_sec) const {
  if (!db_ || mode_ == TypoLearningMode::V1Fallback) return std::nullopt;
  const auto rows = db_->PatternRows(pattern_id);
  if (rows.empty()) return std::nullopt;
  bool app_bonus = false;
  if (app_aware_learning && !current_app.empty()) {
    const auto dominant = DominantApp(pattern_id);
    app_bonus = dominant && *dominant == current_app;
  }
  const auto& row = rows.front();
  return ComputeTypoConfidence(row.accept_count, row.reject_count, row.last_used_at, now_epoch_sec,
                               app_bonus);
}

size_t TypoLearningStore::EventCount() const {
  if (!db_ || mode_ == TypoLearningMode::V1Fallback) return 0;
  return static_cast<size_t>(db_->CountRows("typo_events").value_or(0));
}

std::vector<TypoEventReadingPair> TypoLearningStore::EventReadingPairs(bool* complete) const {
  std::vector<TypoEventReadingPair> pairs;
  if (complete) *complete = true;
  if (!db_ || mode_ == TypoLearningMode::V1Fallback) return pairs;
  if (complete) *complete = false;
  auto statement = db_->Prepare(
      "SELECT observed_reading, corrected_reading, SUM(event_type = ?1), SUM(event_type = ?2) "
      "FROM typo_events GROUP BY observed_reading, corrected_reading "
      "ORDER BY observed_reading, corrected_reading");
  if (!statement) return pairs;
  BindText(statement.get(), 1, kEventAccept);
  BindText(statement.get(), 2, kEventReject);
  int step = SQLITE_OK;
  while ((step = sqlite3_step(statement.get())) == SQLITE_ROW) {
    pairs.push_back({ColumnText(statement.get(), 0), ColumnText(statement.get(), 1),
                     CountFromSql(sqlite3_column_int64(statement.get(), 2)),
                     CountFromSql(sqlite3_column_int64(statement.get(), 3))});
  }
  if (complete) *complete = step == SQLITE_DONE;
  return pairs;
}

std::vector<TypoPatternAppAccepts> TypoLearningStore::PatternAppAccepts(bool* complete) const {
  std::vector<TypoPatternAppAccepts> accepts;
  if (complete) *complete = true;
  if (!db_ || mode_ == TypoLearningMode::V1Fallback) return accepts;
  if (complete) *complete = false;
  auto statement = db_->Prepare(
      "SELECT pattern_id, app_name, COUNT(*) FROM typo_events WHERE event_type = ?1 "
      "AND pattern_id IS NOT NULL AND app_name IS NOT NULL AND app_name <> '' "
      "GROUP BY pattern_id, app_name ORDER BY pattern_id, app_name");
  if (!statement) return accepts;
  BindText(statement.get(), 1, kEventAccept);
  int step = SQLITE_OK;
  while ((step = sqlite3_step(statement.get())) == SQLITE_ROW) {
    accepts.push_back({sqlite3_column_int64(statement.get(), 0), ColumnText(statement.get(), 1),
                       CountFromSql(sqlite3_column_int64(statement.get(), 2))});
  }
  if (complete) *complete = step == SQLITE_DONE;
  return accepts;
}

// --- Deletion ----------------------------------------------------------------

// Removes the pair's rows from the v1 backup, then from the v1 store if it is
// still there, keeping every other byte. Both are read before either is
// written, so an unreadable one fails the forget with no file changed.
bool TypoLearningStore::RemovePairFromV1Side(const std::string& wrong, const std::string& correct,
                                             bool& removed) const {
  removed = false;
  struct Side {
    std::filesystem::path path;
    std::string rewritten;
    bool removed{false};
  };
  std::vector<Side> sides;
  const auto erase_all = [&] {
    for (auto& side : sides) SecureErase(side.rewritten);
  };
  for (const auto& [path, v1_rule] :
       {std::pair{paths_.v1_backup, false}, std::pair{paths_.v1_store, true}}) {
    std::string text;
    const auto state = ReadState(path, *crypto_, text, v1_rule);
    if (state == FileState::Missing) continue;
    if (state == FileState::Unreadable) {
      erase_all();
      return false;
    }
    Side side{path, {}, false};
    side.rewritten = TypoCorrectionStore::WithoutPairRows(text, wrong, correct, side.removed);
    SecureErase(text);
    sides.push_back(std::move(side));
  }
  bool ok = true;
  for (auto& side : sides) {
    if (ok && side.removed) {
      ok = WriteProtectedText(side.path, side.rewritten, *crypto_);
      removed = removed || ok;
    }
  }
  erase_all();
  return ok;
}

bool TypoLearningStore::RemoveV1Files() const {
  return RemoveProtectedFile(paths_.v1_backup) &&
         RemoveProtectedFile(paths_.v1_store, /*full_reset=*/true);
}

// A separate copy of the published database, so a change is published only
// after it has been saved.
std::unique_ptr<TypoLearningStore::Database> TypoLearningStore::CopyDatabase() const {
  SqliteBuffer buffer;
  if (!db_ || !db_->Serialize(buffer)) return nullptr;
  std::string bytes(buffer.view());
  std::unique_ptr<Database> copy;
  std::string reason;
  // FromBytes erases `bytes`.
  if (Database::FromBytes(bytes, copy, reason) != Database::OpenResult::Ok) return nullptr;
  return copy;
}

TypoLearningStore::PreparedDeletion::PreparedDeletion(DeletionKind kind, uint64_t now)
    : kind_(kind), now_(now) {}

TypoLearningStore::PreparedDeletion::PreparedDeletion(PreparedDeletion&&) noexcept = default;

TypoLearningStore::PreparedDeletion::~PreparedDeletion() {
  SecureErase(wrong_);
  SecureErase(correct_);
}

std::optional<TypoLearningStore::PreparedDeletion> TypoLearningStore::PrepareDeletion(
    DeletionKind kind, uint64_t now, const std::function<bool(Database&, bool&)>& change) const {
  if (mode_ != TypoLearningMode::V2) return std::nullopt;
  PreparedDeletion deletion(kind, now);
  deletion.copy_ = CopyDatabase();
  if (!deletion.copy_ || !deletion.copy_->Exec("BEGIN")) return std::nullopt;
  if (!change(*deletion.copy_, deletion.changed_) || !deletion.copy_->Exec("COMMIT")) {
    deletion.copy_->Exec("ROLLBACK");
    return std::nullopt;
  }
  return deletion;
}

void TypoLearningStore::WriteDeletion(PreparedDeletion& deletion, bool save_pending) const {
  bool removed_side = false;
  if (deletion.kind_ == DeletionKind::ReadingPair &&
      !RemovePairFromV1Side(deletion.wrong_, deletion.correct_, removed_side)) {
    return;
  }
  const bool reset = deletion.kind_ == DeletionKind::Reset;
  // Remove recovery copies first, so a later rebuild cannot restore the rows.
  if (reset && (!RemoveV1Files() || !RemoveCorruptCopies(paths_.v2_store))) return;

  // Deletion records no input. Save the snapshot even while learning is suspended.
  if (reset || deletion.changed_ || save_pending) {
    if (!deletion.copy_->Exec("VACUUM") || !WriteDatabase(*deletion.copy_, true, deletion.now_)) {
      return;
    }
    deletion.database_written_ = true;
  }
  deletion.outcome_ = reset || deletion.changed_ || removed_side ? TypoForgetResult::Removed
                                                                 : TypoForgetResult::NotFound;
}

TypoLearningStore::DeletionResult TypoLearningStore::PublishDeletion(PreparedDeletion deletion) {
  if (deletion.database_written_) db_ = std::move(deletion.copy_);
  return {deletion.outcome_, deletion.database_written_};
}

TypoForgetResult TypoLearningStore::ForgetReadingPair(const std::string& wrong,
                                                      const std::string& correct,
                                                      uint64_t now_epoch_sec) {
  if (mode_ == TypoLearningMode::Blocked) return TypoForgetResult::Failed;
  bool removed_side = false;
  if (mode_ == TypoLearningMode::V1Fallback) {
    // The backup first, then the v1 store (section 12.8 "v1 のまま読む").
    {
      std::string text;
      const auto state = ReadState(paths_.v1_backup, *crypto_, text, false);
      if (state == FileState::Unreadable) return TypoForgetResult::Failed;
      if (state == FileState::Present) {
        auto rewritten = TypoCorrectionStore::WithoutPairRows(text, wrong, correct, removed_side);
        SecureErase(text);
        const bool ok = !removed_side || WriteProtectedText(paths_.v1_backup, rewritten, *crypto_);
        SecureErase(rewritten);
        if (!ok) return TypoForgetResult::Failed;
      }
    }
    const auto before = v1_->All();
    if (!v1_->Remove(wrong, correct)) {
      return removed_side ? TypoForgetResult::Removed : TypoForgetResult::NotFound;
    }
    if (!v1_->Save()) {
      for (const auto& entry : before) v1_->Put(entry);
      return TypoForgetResult::Failed;
    }
    return TypoForgetResult::Removed;
  }

  auto deletion = PrepareForgetReadingPair(wrong, correct, now_epoch_sec);
  if (!deletion) return TypoForgetResult::Failed;
  WriteDeletion(*deletion);
  return PublishDeletion(std::move(*deletion)).outcome;
}

TypoForgetResult TypoLearningStore::ForgetPattern(const std::string& observed_pattern,
                                                  const std::string& intended_pattern,
                                                  uint64_t now_epoch_sec) {
  if (mode_ == TypoLearningMode::Blocked) return TypoForgetResult::Failed;
  // "v1 のまま読む" keeps no patterns.
  if (mode_ == TypoLearningMode::V1Fallback) return TypoForgetResult::NotFound;
  auto deletion = PrepareForgetPattern(observed_pattern, intended_pattern, now_epoch_sec);
  if (!deletion) return TypoForgetResult::Failed;
  WriteDeletion(*deletion);
  return PublishDeletion(std::move(*deletion)).outcome;
}

bool TypoLearningStore::ResetAll(uint64_t now_epoch_sec) {
  // 1. A store that could not be loaded cannot be emptied. Suspended writes do
  // not stop a reset, which records no input (section 12.12.2).
  if (mode_ == TypoLearningMode::Blocked) return false;
  if (mode_ == TypoLearningMode::V1Fallback) {
    // Remove recovery copies and migration leftovers before saving the empty v1.
    if (!RemoveProtectedFile(paths_.v1_backup) || !RemoveCorruptCopies(paths_.v2_store) ||
        !RemovePlaintextMigrationLeftovers(paths_.v1_store)) {
      return false;
    }
    const auto before = v1_->All();
    v1_->Reset();
    if (!v1_->Save()) {
      for (const auto& entry : before) v1_->Put(entry);
      return false;
    }
    return true;
  }
  auto deletion = PrepareResetAll(now_epoch_sec);
  if (!deletion) return false;
  WriteDeletion(*deletion);
  return PublishDeletion(std::move(*deletion)).database_written;
}

std::optional<TypoLearningStore::PreparedDeletion> TypoLearningStore::PrepareForgetReadingPair(
    const std::string& wrong, const std::string& correct, uint64_t now_epoch_sec) const {
  auto deletion =
      PrepareDeletion(DeletionKind::ReadingPair, now_epoch_sec, [&](Database& db, bool& any) {
        for (const char* sql : {
                 "DELETE FROM typo_reading_pairs WHERE wrong_reading = ?1 AND correct_reading = ?2",
                 "DELETE FROM typo_events WHERE observed_reading = ?1 AND corrected_reading = ?2",
             }) {
          auto statement = db.Prepare(sql);
          if (!statement) return false;
          BindText(statement.get(), 1, wrong);
          BindText(statement.get(), 2, correct);
          if (sqlite3_step(statement.get()) != SQLITE_DONE) return false;
          any = any || sqlite3_changes(db.get()) > 0;
        }
        return true;
      });
  if (deletion) {
    deletion->wrong_ = wrong;
    deletion->correct_ = correct;
  }
  return deletion;
}

std::optional<TypoLearningStore::PreparedDeletion> TypoLearningStore::PrepareForgetPattern(
    const std::string& observed_pattern, const std::string& intended_pattern,
    uint64_t now_epoch_sec) const {
  return PrepareDeletion(DeletionKind::Pattern, now_epoch_sec, [&](Database& db, bool& any) {
    for (const char* sql : {
             "DELETE FROM typo_events WHERE pattern_id IN (SELECT id FROM typo_patterns "
             "WHERE observed_pattern = ?1 AND intended_pattern = ?2)",
             "DELETE FROM typo_patterns WHERE observed_pattern = ?1 AND intended_pattern = ?2",
         }) {
      auto statement = db.Prepare(sql);
      if (!statement) return false;
      BindText(statement.get(), 1, observed_pattern);
      BindText(statement.get(), 2, intended_pattern);
      if (sqlite3_step(statement.get()) != SQLITE_DONE) return false;
      any = any || sqlite3_changes(db.get()) > 0;
    }
    return true;
  });
}

std::optional<TypoLearningStore::PreparedDeletion> TypoLearningStore::PrepareResetAll(
    uint64_t now_epoch_sec) const {
  // typo_settings is kept.
  return PrepareDeletion(DeletionKind::Reset, now_epoch_sec, [](Database& db, bool&) {
    return db.Exec("DELETE FROM typo_patterns") && db.Exec("DELETE FROM typo_events") &&
           db.Exec("DELETE FROM typo_reading_pairs");
  });
}

// --- Backup items ------------------------------------------------------------

std::string TypoLearningStore::SerializeReadingPairsText() const {
  if (mode_ == TypoLearningMode::V1Fallback) return v1_ ? v1_->SerializeText() : std::string();
  TypoCorrectionStore pairs(std::filesystem::path{}, crypto_);
  for (const auto& entry : ReadingPairs()) pairs.Put(entry);
  return pairs.SerializeText();
}

std::string TypoLearningStore::SerializePatternsText() const {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << kTypoPatternsEscapedTsvHeader << '\n';
  for (const auto& record : Patterns()) {
    out << EscapeField(record.observed_pattern) << '\t' << EscapeField(record.intended_pattern)
        << '\t' << EscapeField(record.typo_type) << '\t' << EscapeField(record.keyboard_layout)
        << '\t' << record.accept_count << '\t' << record.reject_count << '\t';
    if (record.last_used_at) out << *record.last_used_at;
    out << '\t' << record.created_at << '\t' << record.updated_at << '\n';
  }
  return out.str();
}

bool TypoLearningStore::ParsePatternsText(std::string_view text,
                                          std::vector<TypoPatternRecord>& patterns) {
  patterns.clear();
  bool all_valid = true;
  bool first_line = true;
  size_t begin = 0;
  while (begin < text.size()) {
    const size_t newline = text.find('\n', begin);
    const size_t end = newline == std::string_view::npos ? text.size() : newline;
    std::string_view line = text.substr(begin, end - begin);
    begin = newline == std::string_view::npos ? text.size() : newline + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (first_line) {
      first_line = false;
      // The item is always written with its header; without one the fields
      // cannot be unescaped reliably.
      if (line != kTypoPatternsEscapedTsvHeader) return false;
      continue;
    }
    if (line.empty() || line.front() == '#') continue;
    const auto fields = SplitTabs(line);
    TypoPatternRecord record;
    uint64_t last_used = 0;
    const bool parsed = fields.size() == 9 && ParseUnsignedField(fields[4], record.accept_count) &&
                        ParseUnsignedField(fields[5], record.reject_count) &&
                        (fields[6].empty() || ParseUnsignedField(fields[6], last_used)) &&
                        ParseUnsignedField(fields[7], record.created_at) &&
                        ParseUnsignedField(fields[8], record.updated_at);
    if (parsed) {
      record.observed_pattern = UnescapeField(fields[0]);
      record.intended_pattern = UnescapeField(fields[1]);
      record.typo_type = UnescapeField(fields[2]);
      record.keyboard_layout = UnescapeField(fields[3]);
      if (!fields[6].empty()) record.last_used_at = last_used;
    }
    if (!parsed || !IsValidPatternKey(record)) {
      all_valid = false;
      continue;
    }
    patterns.push_back(std::move(record));
  }
  return all_valid && !first_line;
}

std::optional<ImportCounts> TypoLearningStore::MergeReadingPairs(const TypoCorrectionStore& other,
                                                                 ImportConflictPolicy policy) {
  if (mode_ == TypoLearningMode::V1Fallback) return v1_->Merge(other, policy);
  if (!db_) return std::nullopt;
  auto entries = other.All();
  const ScopedEntryErase erase_entries{entries};
  // One transaction: a failure part of the way rolls every pair back, so the
  // import changes nothing (learning-data-management-spec section 6).
  Database::Transaction transaction(*db_);
  if (!transaction.open()) return std::nullopt;
  ImportCounts counts;
  for (const auto& entry : entries) {
    const auto existing = db_->FindPair(entry.wrong_reading, entry.correct_reading);
    auto merge = Database::PairMerge::Replace;
    if (existing) {
      ++counts.conflicts;
      if (policy == ImportConflictPolicy::KeepBoth) {
        ++counts.skipped;
        continue;
      }
      if (policy == ImportConflictPolicy::Merge) merge = Database::PairMerge::Add;
    }
    if (!db_->UpsertPair(entry.wrong_reading, entry.correct_reading, entry.record.count,
                         entry.record.last_updated_epoch_sec, merge)) {
      return std::nullopt;
    }
    ++counts.imported;
  }
  if (!transaction.Commit()) return std::nullopt;
  return counts;
}

std::optional<ImportCounts> TypoLearningStore::MergePatterns(
    const std::vector<TypoPatternRecord>& patterns, ImportConflictPolicy policy,
    uint64_t now_epoch_sec) {
  ImportCounts counts;
  if (mode_ == TypoLearningMode::V1Fallback) {
    counts.skipped = patterns.size();
    return counts;
  }
  if (!db_) return std::nullopt;
  const auto rows = db_->CountRows("typo_patterns");
  if (!rows) return std::nullopt;
  Database::Transaction transaction(*db_);
  if (!transaction.open()) return std::nullopt;
  // Each key is found through the unique index, and new keys stop at the
  // pattern limit, so even a whole archive item of distinct keys finishes in
  // time linear in its rows.
  auto pattern_rows = static_cast<size_t>(*rows);
  for (const auto& incoming : patterns) {
    if (!IsValidPatternKey(incoming)) {
      ++counts.skipped;
      continue;
    }
    auto existing = db_->FindPattern(incoming);
    if (!existing) {
      if (pattern_rows >= limits_.max_patterns) {
        ++counts.skipped;
        continue;
      }
      auto record = incoming;
      record.id = 0;
      if (!db_->WritePattern(record, now_epoch_sec)) return std::nullopt;
      ++pattern_rows;
      ++counts.imported;
      continue;
    }
    ++counts.conflicts;
    switch (policy) {
      case ImportConflictPolicy::Merge:
        existing->accept_count = SaturatingAdd(existing->accept_count, incoming.accept_count);
        existing->reject_count = SaturatingAdd(existing->reject_count, incoming.reject_count);
        if (incoming.last_used_at &&
            (!existing->last_used_at || *incoming.last_used_at > *existing->last_used_at)) {
          existing->last_used_at = incoming.last_used_at;
        }
        existing->created_at = (std::min)(existing->created_at, incoming.created_at);
        existing->updated_at = (std::max)(existing->updated_at, incoming.updated_at);
        break;
      case ImportConflictPolicy::Overwrite: {
        const auto id = existing->id;
        *existing = incoming;
        existing->id = id;
        break;
      }
      case ImportConflictPolicy::KeepBoth:
        ++counts.skipped;
        continue;
    }
    if (!db_->WritePattern(*existing, now_epoch_sec)) return std::nullopt;
    ++counts.imported;
  }
  if (!transaction.Commit()) return std::nullopt;
  return counts;
}

}  // namespace azookey::learning
