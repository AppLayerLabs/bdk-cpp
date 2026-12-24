/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "db.h"

#include "dynamicexception.h"

#include <system_error>
#include <atomic>
#include <mutex>
#include <set>
#include <utility>

namespace {
  const char* openModeName(const DB::OpenMode mode) {
    switch (mode) {
      case DB::OpenMode::CreateForWrite: return "CreateForWrite";
      case DB::OpenMode::OpenExisting: return "OpenExisting";
      case DB::OpenMode::OpenComplete: return "OpenComplete";
      case DB::OpenMode::ReadOnly: return "ReadOnly";
    }
    return "Unknown";
  }
}

DB::StatusInjection::StatusInjection(DB& db, std::string operation, rocksdb::Status status)
  : db_(db), operation_(std::move(operation)), status_(status) {
  std::lock_guard lock(this->db_.injectionLock_);
  this->hadPrevious_ = this->db_.injectionArmed_.load(std::memory_order_relaxed);
  if (this->hadPrevious_) {
    this->previousOperation_ = this->db_.injectedOperation_;
    this->previousStatus_ = this->db_.injectedStatus_;
  }
  this->db_.injectedOperation_ = this->operation_;
  this->db_.injectedStatus_ = this->status_;
  this->db_.injectionArmed_.store(true, std::memory_order_release);
}

DB::StatusInjection::~StatusInjection() {
  std::lock_guard lock(this->db_.injectionLock_);
  if (this->hadPrevious_) {
    this->db_.injectedOperation_ = this->previousOperation_;
    this->db_.injectedStatus_ = this->previousStatus_;
    this->db_.injectionArmed_.store(true, std::memory_order_release);
  } else {
    this->db_.injectedOperation_.clear();
    this->db_.injectedStatus_ = rocksdb::Status();
    this->db_.injectionArmed_.store(false, std::memory_order_release);
  }
}

std::optional<rocksdb::Status> DB::injectedStatusFor(const std::string& operation) const {
  if (!this->injectionArmed_.load(std::memory_order_acquire)) return std::nullopt;
  std::lock_guard lock(this->injectionLock_);
  if (!this->injectionArmed_.load(std::memory_order_relaxed)) return std::nullopt;
  if (this->injectedOperation_ != operation) return std::nullopt;
  return this->injectedStatus_;
}

bool DB::failIfInjected(const std::string& operation) const {
  const std::optional<rocksdb::Status> injected = this->injectedStatusFor(operation);
  if (!injected) return false;
  this->checkStatus(operation, *injected);
  return true;
}

DB::DB(const std::filesystem::path& path, bool compress)
  : DB(path, chooseMode(path), compress) {}

DB::DB(const std::filesystem::path& path, OpenMode mode, bool compress) : path_(path) {
  if (mode == OpenMode::CreateForWrite) {
    this->opts_.create_if_missing = true; // Create database folder in disk if it doesn't exist
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
      throw DynamicException(
        "Failed to inspect DB path '" + path.string() + "': " + ec.message()
      );
    }
    if (!exists) {
      std::filesystem::create_directories(path, ec);
      if (ec) {
        throw DynamicException(
          "Failed to create DB directory '" + path.string() + "': " + ec.message()
        );
      }
    }
  } else {
    // These modes must never materialize the candidate path.
    // RocksDB::Open itself calls CreateDirIfMissing unconditionally, so the
    // existence check must happen before the handle is opened; relying on
    // create_if_missing alone would still create the directory on failure.
    this->opts_.create_if_missing = false;
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
      const std::string message =
        "Failed to open DB '" + path.string() + "' (" + openModeName(mode) + "): " + ec.message();
      LOGERROR(message.c_str());
      throw DynamicException(message);
    }
    if (!exists) {
      const std::string message =
        "Failed to open DB '" + path.string() + "' (" + openModeName(mode) +
        "): path does not exist and this mode does not create it";
      LOGERROR(message.c_str());
      throw DynamicException(message);
    }
    // RocksDB also writes its LOG and LOCK files into a directory before it
    // finds that no database is there. Every database has a CURRENT file, so a
    // directory without one is refused while it is still untouched. A path
    // that is not a directory keeps the RocksDB error.
    const bool isDir = std::filesystem::is_directory(path, ec);
    const bool hasDatabase = !ec && std::filesystem::exists(path / "CURRENT", ec);
    if (ec || (isDir && !hasDatabase)) {
      const std::string message =
        "Failed to open DB '" + path.string() + "' (" + openModeName(mode) + "): " +
        (ec ? ec.message() : "directory holds no database and this mode does not create one");
      LOGERROR(message.c_str());
      throw DynamicException(message);
    }
  }
  if (compress) this->opts_.compression = rocksdb::kLZ4Compression; // Activate LZ4 compression for database entries if requested
  // By default RocksDB drops a cut record at the end of a log without an error. That
  // is right after a crash, but in a copied folder it hides that rows are missing.
  if (mode == OpenMode::OpenComplete) this->opts_.wal_recovery_mode = rocksdb::WALRecoveryMode::kAbsoluteConsistency;

  rocksdb::Status status;
  if (mode == OpenMode::ReadOnly) {
    status = rocksdb::DB::OpenForReadOnly(this->opts_, path.string(), &this->db_);
  } else {
    status = rocksdb::DB::Open(this->opts_, path.string(), &this->db_);
  }
  if (!status.ok()) {
    const std::string message =
      "Failed to open DB '" + path.string() + "' (" + openModeName(mode) + "): " + status.ToString();
    LOGERROR(message.c_str());
    throw DynamicException(message);
  }
}

DB::OpenMode DB::chooseMode(const std::filesystem::path& path) {
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (ec) {
    throw DynamicException(
      "Failed to inspect DB path '" + path.string() + "': " + ec.message()
    );
  }
  if (!exists) return OpenMode::CreateForWrite;

  const bool isDir = std::filesystem::is_directory(path, ec);
  if (ec) {
    throw DynamicException(
      "Failed to inspect DB path '" + path.string() + "': " + ec.message()
    );
  }
  if (!isDir) {
    // Let RocksDB report the open failure; never replace the path.
    return OpenMode::OpenExisting;
  }

  const bool empty = std::filesystem::is_empty(path, ec);
  if (ec) {
    throw DynamicException(
      "Failed to inspect DB path '" + path.string() + "': " + ec.message()
    );
  }
  // Empty directories are legacy fixtures for the create-on-open constructor.
  // A populated directory is treated as an existing database and is never
  // created or reinitialized by this constructor.
  return empty ? OpenMode::CreateForWrite : OpenMode::OpenExisting;
}

bool DB::close() const {
  if (this->closed_) return true;
  if (this->db_ == nullptr) {
    this->closed_ = true;
    return true;
  }
  const std::optional<rocksdb::Status> injected = this->injectedStatusFor("close");
  if (injected && !injected->ok()) {
    const std::string message =
      "RocksDB close failed for database '" + this->path_.string() + "': " + injected->ToString();
    LOGERROR(message.c_str());
    return false;
  }
  rocksdb::Status status = this->db_->Close();
  this->closed_ = true;
  if (!status.ok()) {
    const std::string message =
      "RocksDB close failed for database '" + this->path_.string() + "': " + status.ToString();
    LOGERROR(message.c_str());
    return false;
  }
  return true;
}

void DB::flush(bool sync) {
  rocksdb::FlushOptions flushOptions;
  flushOptions.wait = true;
  if (!this->failIfInjected("flush")) {
    this->checkStatus("flush", this->db_->Flush(flushOptions));
  }
  if (sync) {
    if (!this->failIfInjected("sync WAL")) {
      this->checkStatus("sync WAL", this->db_->SyncWAL());
    }
  }
}

void DB::checkStatus(const std::string& operation, const rocksdb::Status& status) const {
  if (status.ok()) return;
  const std::string message =
    "RocksDB " + operation + " failed for database '" + this->path_.string() + "': " + status.ToString();
  LOGERROR(message.c_str());
  throw DynamicException(message);
}

void DB::checkIteratorStatus(const std::string& operation, const rocksdb::Iterator& it) const {
  if (this->failIfInjected(operation)) return;
  this->checkStatus(operation, it.status());
}

bool DB::putBatch(const DBBatch& batch) {
  std::lock_guard lock(this->batchLock_);
  rocksdb::WriteBatch wb;
  for (const auto& dels : batch.getDels())
    wb.Delete(rocksdb::Slice(reinterpret_cast<const char*>(dels.data()), dels.size()));
  for (const auto& puts : batch.getPuts())
    wb.Put(rocksdb::Slice(reinterpret_cast<const char*>(puts.key.data()), puts.key.size()),
           rocksdb::Slice(reinterpret_cast<const char*>(puts.value.data()), puts.value.size()));
  rocksdb::Status s;
  if (!this->failIfInjected("batch write")) {
    s = this->db_->Write(rocksdb::WriteOptions(), &wb);
    this->checkStatus("batch write", s);
  }
  return true;
}

std::vector<DBEntry> DB::getBatch(
  const Bytes& bytesPfx, const std::vector<Bytes>& keys
) const {
  std::lock_guard lock(this->batchLock_);
  std::vector<DBEntry> ret;
  std::unique_ptr<rocksdb::Iterator> it(this->db_->NewIterator(rocksdb::ReadOptions()));
  // An empty prefix selects every row. Keep its pointer nonnull because
  // Slice::starts_with uses memcmp even when the comparison length is zero.
  rocksdb::Slice pfx(bytesPfx.empty() ? "" : reinterpret_cast<const char*>(bytesPfx.data()),
                     bytesPfx.size());

  // Search for all entries
  if (keys.empty()) {
    for (it->Seek(pfx); it->Valid() && it->key().starts_with(pfx); it->Next()) {
      auto keySlice = it->key();
      keySlice.remove_prefix(pfx.size());
      ret.emplace_back(Bytes(keySlice.data(), keySlice.data() + keySlice.size()), Bytes(it->value().data(), it->value().data() + it->value().size()));
    }
    this->checkIteratorStatus("getBatch scan", *it);
    it.reset();
    return ret;
  }
  // Search for specific entries from keys.
  //
  // A requested key is a complete logical key, not a prefix. After seeking to
  // `bytesPfx || key`, only a byte-identical full key is accepted, so asking
  // for `A` cannot return `AB`, `A\0` or any other extension.
  //
  // Duplicate requests are deduplicated: each unique requested key is looked
  // up once and contributes at most one entry. Visiting the unique keys in
  // lexicographic order keeps the result deterministic.
  const std::set<Bytes> uniqueKeys(keys.begin(), keys.end());
  for (const auto& key : uniqueKeys) {
    Bytes fullKey = bytesPfx;
    Utils::appendBytes(fullKey, key);
    rocksdb::Slice fullKeySlice(reinterpret_cast<const char*>(fullKey.data()), fullKey.size());
    it->Seek(fullKeySlice);
    this->checkIteratorStatus("getBatch specific-key scan", *it);
    if (!it->Valid()) continue;
    // Complete byte equality after the common prefix: extension keys are not
    // exact matches for the requested full key.
    if (it->key() != fullKeySlice) continue;
    auto keySlice = it->key();
    keySlice.remove_prefix(bytesPfx.size());
    ret.emplace_back(Bytes(keySlice.data(), keySlice.data() + keySlice.size()), Bytes(it->value().data(), it->value().data() + it->value().size()));
  }
  it.reset();
  return ret;
}

std::vector<Bytes> DB::getKeys(const Bytes& pfx, const Bytes& start, const Bytes& end) const {
  std::vector<Bytes> ret;
  std::unique_ptr<rocksdb::Iterator> it(this->db_->NewIterator(rocksdb::ReadOptions()));
  Bytes startBytes = pfx;
  Bytes endBytes = pfx;
  if (!start.empty()) Utils::appendBytes(startBytes, start);
  if (!end.empty()) Utils::appendBytes(endBytes, end);
  rocksdb::Slice startSlice(reinterpret_cast<const char*>(startBytes.data()), startBytes.size());
  rocksdb::Slice endSlice(reinterpret_cast<const char*>(endBytes.data()), endBytes.size());
  for (it->Seek(startSlice); it->Valid(); it->Next()) {
    if (this->opts_.comparator->Compare(it->key(), endSlice) > 0) {
      if (!it->key().starts_with(endSlice)) break;
    }
    rocksdb::Slice keySlice = it->key();
    keySlice.remove_prefix(pfx.size());
    ret.emplace_back(keySlice.data(), keySlice.data() + keySlice.size());
  }
  this->checkIteratorStatus("getKeys scan", *it);
  it.reset();
  return ret;
}

Bytes DB::getLastByPrefix(const Bytes& pfx) const {
  std::unique_ptr<rocksdb::Iterator> it(this->db_->NewIterator(rocksdb::ReadOptions()));

  if (pfx.empty()) {
    // An empty prefix denotes the whole keyspace. There is no byte to
    // increment, so the carry loop below must not run: entering it with
    // index -1 would access nextPfx[-1] out of bounds.
    it->SeekToLast();
  } else {
    Bytes nextPfx = pfx;

    bool overflow;
    int i = static_cast<int>(nextPfx.size()) - 1;
    // increment the given prefix by 1
    do { overflow = (++nextPfx[i--]) == 0; } while (overflow && i >= 0);

    if (overflow) [[unlikely]] {
      it->SeekToLast();
    } else [[likely]] {
      // Drop the bytes that wrapped to zero. The first key after the prefix
      // range of 10ff is 11, not 1100: 11 itself would lie between them.
      nextPfx.resize(static_cast<std::size_t>(i + 2));
      const rocksdb::Slice successor(
        reinterpret_cast<const char*>(nextPfx.data()), nextPfx.size()
      );
      it->SeekForPrev(successor);
      // SeekForPrev is inclusive: when the exact successor(prefix) key exists
      // the iterator lands on it, which is outside the prefix range. The set
      // of keys starting with `pfx` is exactly [pfx, successor), so the
      // greatest key below successor is the greatest key under the prefix.
      // A single Prev is therefore sufficient and keeps the lookup bounded.
      const rocksdb::Slice pfxSlice(
        reinterpret_cast<const char*>(pfx.data()), pfx.size()
      );
      if (it->Valid() && !it->key().starts_with(pfxSlice) &&
          this->opts_.comparator->Compare(it->key(), pfxSlice) > 0) {
        it->Prev();
      }
    }
  }
  this->checkIteratorStatus("getLastByPrefix seek", *it);

  if (!it->Valid()) return {};

  // An empty prefix matches every key. Short-circuit before building a
  // zero-length Slice from a possibly-null pfx.data() pointer.
  if (!pfx.empty() &&
      !it->key().starts_with(rocksdb::Slice(reinterpret_cast<const char*>(pfx.data()), pfx.size()))) {
    return {};
  }

  return Bytes(it->value().data(), it->value().data() + it->value().size());
}
