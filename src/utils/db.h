/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef DB_H
#define DB_H

#include <rocksdb/db.h> // rocksdb/transaction_log.h -> rocksdb/write_batch.h, includes mutex somewhere in there too

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>

#include "utils.h" // libs/json.hpp -> (cstring, filesystem, string, vector)
#include "dynamicexception.h"

/// Namespace for accessing database prefixes.
namespace DBPrefix {
//const Bytes blocks =             { 0x00, 0x01 }; ///< "blocks" = "0001" -- unused
//const Bytes heightToBlock =      { 0x00, 0x02 }; ///< "heightToBlock" = "0002" -- unused
  const Bytes nativeAccounts =     { 0x00, 0x03 }; ///< "nativeAccounts" = "0003"
//const Bytes txToBlock =          { 0x00, 0x04 }; ///< "txToBlock" = "0004" -- unused
//const Bytes rdPoS =              { 0x00, 0x05 }; ///< "rdPoS" = "0005" -- unused
  const Bytes contracts =          { 0x00, 0x06 }; ///< "contracts" = "0006"
  const Bytes contractManager =    { 0x00, 0x07 }; ///< "contractManager" = "0007"
  const Bytes events =             { 0x00, 0x08 }; ///< (stored in eventsDb) "events" = "0008"
  const Bytes vmStorage =          { 0x00, 0x09 }; ///< "vmStorage" = "0009"
  const Bytes txToAdditionalData = { 0x00, 0x0A }; ///< "txToAdditionalData" = "000A"
  const Bytes txToCallTrace =      { 0x00, 0x0B }; ///< "txToCallTrace" = "000B"
  const Bytes evmContracts =       { 0x00, 0x0C }; ///< "evmContracts" = "000C"
  const Bytes snapshotMetadata =   { 0x00, 0x0D }; ///< "snapshotMetadata" = "000C"
  const Bytes validatorUpdates =   { 0x00, 0x0E }; ///< "validatorUpdates" = "000D"
  const Bytes validatorSets =      { 0x00, 0x0F }; ///< "validatorSets" = "000E"
  const Bytes txToTraceBlock =     { 0x00, 0x10 };
};

/// Struct for a database connection/endpoint.
struct DBServer {
  std::string host;     ///< Database host/address.
  std::string version;  ///< Database version.

  /**
   * Constructor.
   * @param host The database's host/address.
   * @param version The database's version string.
   */
  DBServer(const std::string& host, const std::string& version) : host(host), version(version) {};
};

/// Struct for a database entry (key/value).
struct DBEntry {
  Bytes key;    ///< Entry key.
  Bytes value;  ///< Entry value.

  /**
   * Constructor.
   * @param key The entry's key.
   * @param value The entry's value.
   */
  DBEntry(const Bytes& key, const Bytes& value) : key(key), value(value) {};

  ///@{
  /**
   * Move constructor.
   * @param key The entry's key.
   * @param value The entry's value.
   */
  DBEntry(Bytes&& key, Bytes&& value) : key(std::move(key)), value(std::move(value)) {};
  DBEntry(const Bytes& key, Bytes&& value) : key(key), value(std::move(value)) {};
  DBEntry(Bytes&& key, const Bytes& value) : key(std::move(key)), value(value) {};
  ///@}
};

/**
 * Abstraction of a database batch request.
 * Several requests can be grouped here to be issued at once.
 * Automatically adds the appropriate prefix to keys and creates the respective
 * slices for the internal database object referencing the inner vectors.
 */
class DBBatch {
  private:
    std::vector<DBEntry> puts_; ///< List of entries to insert.
    std::vector<Bytes> dels_; ///< List of entries to delete.

  public:
    DBBatch() = default; ///< Default constructor.

  /**
   * Add a put entry to the batch.
   * @param key The entry's key.
   * @param value The entry's value.
   * @param prefix The entry's prefix.
   */
  void push_back(const View<Bytes> key, const View<Bytes> value, const Bytes& prefix) {
    Bytes tmp = prefix;
    tmp.reserve(prefix.size() + key.size());
    tmp.insert(tmp.end(), key.begin(), key.end());
    puts_.emplace_back(std::move(tmp), Bytes(value.begin(), value.end()));
  }

    /**
     * Add a DBEntry to the batch.
     * @param entry The entry to add.
     */
    void push_back(const DBEntry& entry) { puts_.push_back(entry); }

    /**
     * Add a delete entry to the batch.
     * @param key The entry's key.
     * @param prefix The entry's prefix.
     */
    void delete_key(const View<Bytes> key, const Bytes& prefix) {
      Bytes tmp = prefix;
      tmp.reserve(prefix.size() + key.size());
      tmp.insert(tmp.end(), key.begin(), key.end());
      dels_.emplace_back(std::move(tmp));
    }

    /**
     * Add a delete entry (with a simple Bytes key) to the batch.
     * @param bytes The entry's key.
     */
    void delete_key(const Bytes& bytes) { dels_.push_back(bytes); }

    /// Get the list of put entries.
    inline const std::vector<DBEntry>& getPuts() const { return puts_; }

    /// Get the list of delete entries.
    inline const std::vector<Bytes>& getDels() const { return dels_; }
};

/**
 * Abstraction of a [RocksDB](https://github.com/facebook/rocksdb) database.
 * Keys begin with prefixes that separate entries in several categories. @see DBPrefix
 */
class DB {
  public:
    /**
     * How a database instance is allowed to open its path.
     *
     * `CreateForWrite` is the only mode that may create a filesystem entry.
     * The other modes never create the database directory, so discovery and
     * snapshot loading cannot materialize a candidate path.
     */
    enum class OpenMode {
      CreateForWrite, ///< Create the database directory if it does not exist.
      OpenExisting,   ///< Open an existing database for writing; never create it.
      OpenComplete,   ///< Like OpenExisting, but refuse a log file with a cut or damaged record.
      ReadOnly        ///< Open an existing database read-only; never create it.
    };

    /**
     * Deterministic per-handle RocksDB status injection for focused tests.
     *
     * The hook is bound to exactly one DB instance: arming it cannot affect any
     * other handle, cannot leak across test cases, and attributes a failure to
     * the handle and path that produced it. Production code never constructs
     * one; the call sites then perform one relaxed atomic load and return.
     * While armed, an operation whose exact name matches is intercepted
     * *before* the real RocksDB call, so the supplied status is surfaced at the
     * same wrapper boundary that inspects real statuses and the intercepted
     * call cannot leave behind the side effect it reports as failed. This
     * proves the wrapper propagates contextual failures instead of collapsing
     * them into absence or success.
     */
    class StatusInjection {
      public:
        /**
         * Arm one operation name on one handle.
         * @param db The exact handle whose next matching operation fails.
         * @param operation Exact operation label used by the DB call site.
         * @param status Synthetic status to surface.
         */
        StatusInjection(DB& db, std::string operation, rocksdb::Status status);
        /// Disarm this injection, restoring the handle's previous state.
        ~StatusInjection();
        StatusInjection(const StatusInjection&) = delete;
        StatusInjection& operator=(const StatusInjection&) = delete;

      private:
        DB& db_;                          ///< Handle this injection is bound to.
        std::string operation_;           ///< Operation label to override.
        rocksdb::Status status_;          ///< Synthetic status to surface.
        bool hadPrevious_ = false;        ///< Whether a prior injection is restored.
        std::string previousOperation_;   ///< Prior operation label.
        rocksdb::Status previousStatus_;  ///< Prior synthetic status.
    };

  private:
    rocksdb::DB* db_ = nullptr;     ///< Pointer to the database object itself.
    rocksdb::Options opts_;         ///< Struct with options for managing the database.
    mutable std::mutex batchLock_;  ///< Mutex for managing read/write access to batch operations.
    std::filesystem::path path_;    ///< Filesystem path used for contextual error messages.
    mutable bool closed_ = false;   ///< Whether Close() has already been issued.
    mutable std::mutex injectionLock_;            ///< Guards this handle's injection hook fields.
    mutable std::atomic<bool> injectionArmed_{false}; ///< Fast-path flag for this handle only.
    mutable std::string injectedOperation_;       ///< Operation label currently overridden.
    mutable rocksdb::Status injectedStatus_;      ///< Status currently surfaced.

    /**
     * Throw a contextual exception for a failed RocksDB status.
     * @param operation The operation that produced the status.
     * @param status The RocksDB status to inspect.
     * @throw DynamicException if the status is not OK.
     */
    void checkStatus(const std::string& operation, const rocksdb::Status& status) const;

    /**
     * Throw a contextual exception for a failed iterator status.
     * @param operation The operation that produced the iterator.
     * @param it The iterator whose status should be inspected.
     * @throw DynamicException if the iterator status is not OK.
     */
    void checkIteratorStatus(const std::string& operation, const rocksdb::Iterator& it) const;

    /**
     * Fetch this handle's armed synthetic status for an operation, if any.
     * The hook is per-instance, so no other handle can observe it.
     * @param operation Exact operation label used by the call site.
     * @return The armed status, or `std::nullopt` when not armed for `operation`.
     */
    std::optional<rocksdb::Status> injectedStatusFor(const std::string& operation) const;

    /**
     * Surface an armed synthetic failure before the real RocksDB call runs.
     *
     * Arming an operation intercepts that operation on this handle only, so an
     * injected write failure cannot leave the side effect of the call it
     * reports as failed. No status is synthesized when nothing is armed.
     * @param operation Exact operation label used by the call site.
     * @return `true` if the operation was intercepted (throwing if non-OK).
     * @throw DynamicException if the armed status is not OK.
     */
    bool failIfInjected(const std::string& operation) const;

    /**
     * Choose a default open mode without creating any filesystem entry.
     * Nonexistent or empty existing directories use `CreateForWrite` to retain
     * the historical constructor behavior; populated directories use
     * `OpenExisting` so loading a snapshot cannot create a missing candidate.
     * @param path The database path to inspect.
     * @return The selected open mode.
     * @throw DynamicException if the path cannot be inspected.
     */
    static OpenMode chooseMode(const std::filesystem::path& path);

  public:
    /**
     * Constructor. Automatically creates the database if it doesn't exist.
     * @param path The database's filesystem path (relative to the binary's current working directory).
     * @param compress (optional) If `true`, activates compression on the database. Defaults to `false`.
     * @throw DynamicException if database opening fails.
     */
    explicit DB(const std::filesystem::path& path, bool compress = false);

    /**
     * Constructor with an explicit open mode.
     * @param path The database's filesystem path.
     * @param mode The open mode; only `CreateForWrite` may create the path.
     * @param compress (optional) If `true`, activates compression on the database. Defaults to `false`.
     * @throw DynamicException if the path cannot be opened in the requested mode.
     */
    DB(const std::filesystem::path& path, OpenMode mode, bool compress = false);

    /// Destructor. Automatically closes the database so it doesn't leave a LOCK file behind.
    ~DB() { this->close(); delete this->db_; this->db_ = nullptr; }

    /**
     * Close the database connection.
     * @return `true` if the database was closed successfully, `false` otherwise.
     */
    bool close() const;

    /**
     * Flush pending writes to the database.
     * @param sync (optional) If `true`, also sync the write-ahead log. Defaults to `false`.
     * @throw DynamicException if the flush or sync fails.
     */
    void flush(bool sync = false);

    /**
     * Check if a key exists in the database.
     * @tparam BytesContainer Any container that stores Bytes.
     * @param key The key to search for.
     * @param pfx (optional) The prefix to search for. Defaults to none.
     * @return `true` if the key exists, `false` otherwise.
     */
    template <typename BytesContainer> bool has(const BytesContainer& key, const Bytes& pfx = {}) const {
      std::unique_ptr<rocksdb::Iterator> it(this->db_->NewIterator(rocksdb::ReadOptions()));
      Bytes keyTmp = pfx;
      keyTmp.reserve(pfx.size() + key.size());
      keyTmp.insert(keyTmp.end(), key.begin(), key.end());
      rocksdb::Slice keySlice(reinterpret_cast<const char*>(keyTmp.data()), keyTmp.size());
      it->Seek(keySlice);
      this->checkIteratorStatus("has seek", *it);
      if (it->Valid()) {
        if (it->key() == keySlice) { it.reset(); return true; }
      }
      it.reset();
      return false;
    }

    /**
     * Check if a given prefix has any entries in the database.
     * @tparam BytesContainer Any container that stores Bytes.
     * @param pfx The prefix to search for.
     * @return `true` if the prefix has entries, `false` otherwise.
     */
    template <typename BytesContainer> bool hasPrefix(const BytesContainer& pfx) const {
      std::unique_ptr<rocksdb::Iterator> it(this->db_->NewIterator(rocksdb::ReadOptions()));
      rocksdb::Slice pfxSlice(reinterpret_cast<const char*>(pfx.data()), pfx.size());
      it->Seek(pfxSlice);
      this->checkIteratorStatus("hasPrefix seek", *it);
      if (it->Valid()) {
        if (it->key().starts_with(pfxSlice)) { it.reset(); return true; }
      }
      it.reset();
      return false;
    }


    /**
     * Get a value from a given key in the database.
     * @tparam BytesContainer Any container that stores Bytes.
     * @param key The key to search for.
     * @param pfx (optional) The prefix to search for. Defaults to none.
     * @return The requested value, or an empty Bytes object if the key doesn't exist.
     * @throw DynamicException if RocksDB reports a status other than NotFound.
     */
    template <typename BytesContainer> Bytes get(const BytesContainer& key, const Bytes& pfx = {}) const {
      Bytes keyTmp = pfx;
      keyTmp.reserve(pfx.size() + key.size());
      keyTmp.insert(keyTmp.end(), key.cbegin(), key.cend());
      rocksdb::Slice keySlice(reinterpret_cast<const char*>(keyTmp.data()), keyTmp.size());
      std::string ret; // std::string is used to avoid copying the value.
      const std::optional<rocksdb::Status> injected = this->injectedStatusFor("get");
      rocksdb::Status status = injected
        ? *injected
        : this->db_->Get(rocksdb::ReadOptions(), keySlice, &ret);
      if (status.IsNotFound()) return {};
      this->checkStatus("get", status);
      return Bytes(ret.begin(), ret.end());
    }

    /**
     * Insert an entry into the database.
     * @tparam BytesContainerKey Any container that stores Bytes (for the key).
     * @tparam BytesContainerValue Any container that stores Bytes (for the value).
     * @param key The key to insert.
     * @param value The value to insert.
     * @param pfx (optional) The prefix to insert the key into. Defaults to none.
     * @return `true` if the insert is successful.
     * @throw DynamicException if RocksDB reports a write failure.
     */
    template <typename BytesContainerKey, typename BytesContainerValue>
    bool put(const BytesContainerKey& key, const BytesContainerValue& value, const Bytes& pfx = {}) {
      Bytes keyTmp = pfx;
      keyTmp.reserve(pfx.size() + key.size());
      keyTmp.insert(keyTmp.end(), key.begin(), key.end());
      rocksdb::Slice keySlice(reinterpret_cast<const char*>(keyTmp.data()), keyTmp.size());
      rocksdb::Slice valueSlice(reinterpret_cast<const char*>(value.data()), value.size());
      if (!this->failIfInjected("put")) {
        this->checkStatus("put", this->db_->Put(rocksdb::WriteOptions(), keySlice, valueSlice));
      }
      return true;
    }

    /**
     * Delete an entry from the database (overload for Bytes).
     * @tparam BytesContainer Any container that stores Bytes.
     * @param key The key to delete.
     * @param pfx (optional) The prefix to delete the key from. Defaults to none.
     * @return `true` if the deletion is successful.
     * @throw DynamicException if RocksDB reports a write failure.
     */
    template <typename BytesContainer> bool del(const BytesContainer& key, const Bytes& pfx = {}) {
      auto keyTmp = pfx;
      keyTmp.reserve(pfx.size() + key.size());
      keyTmp.insert(keyTmp.end(), key.begin(), key.end());
      rocksdb::Slice keySlice(reinterpret_cast<const char*>(keyTmp.data()), keyTmp.size());
      if (!this->failIfInjected("delete")) {
        this->checkStatus("delete", this->db_->Delete(rocksdb::WriteOptions(), keySlice));
      }
      return true;
    }

    /**
     * Get the last value of a given prefix.
     *
     * An empty prefix denotes the whole keyspace: the returned value is the
     * one stored at the lexicographically last key in the database, or empty
     * when the database has no key. For a nonempty prefix the lexicographic
     * successor of the prefix is used as the seek target, including the
     * trailing-0xff and all-0xff carry cases.
     * @param pfx The prefix to query; empty means the whole keyspace.
     * @return The last value found in that prefix, or empty when absent.
     * @throw DynamicException if the iterator reports a read failure.
     */
    Bytes getLastByPrefix(const Bytes& pfx) const;

    /**
     * Insert a new prefix into an already existing one. The new prefix is appended to the end of the old one.
     * @param prefix The prefix to insert into.
     * @param newPrefix The new prefix to insert.
     * @return The newly-formed prefix.
     */
    static Bytes makeNewPrefix(Bytes prefix, std::string_view newPrefix) {
      prefix.reserve(prefix.size() + newPrefix.size());
      prefix.insert(prefix.end(), newPrefix.cbegin(), newPrefix.cend());
      return prefix;
    }

    /**
     * Delete an entry from the database (overload for C-style strings).
     * @param key The key to delete.
     * @param pfx (optional) The prefix to delete the key from. Defaults to none.
     * @return `true` if the deletion is successful.
     * @throw DynamicException if RocksDB reports a write failure.
     */
    bool del(const char* key, const Bytes& pfx = {}) { return this->del(std::string(key), pfx); }

    /**
     * Do several put and/or delete operations in one go.
     * Prefix is already included in DBBatch keys.
     * @param batch The batch object with the put/del operations to be done.
     * @return `true` if all operations were successful.
     * @throw DynamicException if RocksDB reports a write failure.
     */
    bool putBatch(const DBBatch& batch);

    /**
     * Get entries from a given prefix.
     *
     * With an empty `keys` list every entry under `bytesPfx` is returned in
     * lexicographic order. With a nonempty `keys` list each requested key is a
     * complete logical key (WITHOUT the prefix) and must match byte-for-byte:
     * a request for `A` never returns `AB`, `A\0` or any other extension.
     * Duplicate requested keys are deduplicated, so each unique existing key is
     * returned at most once; unique keys are visited in lexicographic order.
     * @param bytesPfx The prefix to search for.
     * @param keys (optional) Complete logical keys to search for, WITHOUT the prefixes. Defaults to an empty list (all keys under the prefix).
     * @return A list of found entries, with keys WITHOUT the prefix.
     * @throw DynamicException if the iterator reports a read failure.
     */
    std::vector<DBEntry> getBatch(
      const Bytes& bytesPfx, const std::vector<Bytes>& keys = {}
    ) const;

    /**
     * Get all keys from a given prefix.
     * Ranges can be used to mitigate very expensive operations
     * (e.g. a query that returns millions of entries at once).
     * Prefix is automatically added to the queries themselves internally.
     * @param pfx The prefix to search keys from.
     * @param start (optional) The first key to start searching from, WITHOUT the prefix. Defaults to none.
     * @param end (optional) The last key to end searching at, WITHOUT the prefix. Defaults to none.
     * @return A list of found keys, WITHOUT their prefixes.
     * @throw DynamicException if the iterator reports a read failure.
     */
    std::vector<Bytes> getKeys(const Bytes& pfx, const Bytes& start = {}, const Bytes& end = {}) const;

    /**
     * Create a Bytes container from a string.
     * @param str The string to convert.
     * @return The Bytes container.
     */
    inline static Bytes keyFromStr(std::string_view str) { return Bytes(str.begin(), str.end()); }
};

#endif // DB_H
