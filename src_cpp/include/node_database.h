#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <unordered_set>

#include "main/riag.h"
#include <napi.h>

using namespace riag::main;

class NodeConnection;
class NodePreparedStatement;
class NodeQueryResult;

// Database.close() must close the database files before it resolves, also while JavaScript
// objects still reference its connections, query results or prepared statements: those hold the
// native database through a shared_ptr. If it stayed open, a Database opened again on the same
// path in this process would share the files with it (POSIX file locks belong to the process),
// and the close-time checkpoint of the old one, once it is finally destroyed, would rotate away
// the WAL the new one commits to (cntSafety/RiaGraph#342). So the database keeps track of
// the native objects that use it, and close() destroys them before the database itself.
//
// Only used on the main thread: objects register in their constructors and unregister in their
// finalizers, and async workers count themselves in operationsInFlight from their construction to
// their destruction, both on the main thread.
struct NodeDatabaseHandle {
    std::shared_ptr<Database> database;
    // Set when close() starts: no new operation may use the database. Atomic because a worker
    // reads it to name the error once its result is released.
    std::atomic<bool> closing = false;
    uint32_t operationsInFlight = 0;
    std::unordered_set<NodeConnection*> connections;
    std::unordered_set<NodeQueryResult*> queryResults;
    std::unordered_set<NodePreparedStatement*> preparedStatements;

    // Destroys the native objects that use the database, then the database. Only call with no
    // operation in flight.
    void close();
};

// Counts an async operation on a database for as long as its worker exists, so that closing the
// database waits for it instead of destroying what it uses. A null handle counts nothing.
class NodeOperationInFlight {
public:
    explicit NodeOperationInFlight(std::shared_ptr<NodeDatabaseHandle> handle)
        : handle{std::move(handle)} {
        if (this->handle != nullptr) {
            this->handle->operationsInFlight++;
        }
    }
    ~NodeOperationInFlight() {
        if (handle != nullptr) {
            handle->operationsInFlight--;
        }
    }
    NodeOperationInFlight(const NodeOperationInFlight&) = delete;
    NodeOperationInFlight& operator=(const NodeOperationInFlight&) = delete;

private:
    std::shared_ptr<NodeDatabaseHandle> handle;
};

// Throws "Database is closed." once close() has started on the handle.
void ThrowIfDatabaseClosing(const std::shared_ptr<NodeDatabaseHandle>& handle);

class NodeDatabase : public Napi::ObjectWrap<NodeDatabase> {
    friend class NodeConnection;
    friend class DatabaseInitAsyncWorker;

public:
    static Napi::Object Init(Napi::Env env, Napi::Object exports);
    explicit NodeDatabase(const Napi::CallbackInfo& info);
    ~NodeDatabase() override = default;

private:
    Napi::Value InitAsync(const Napi::CallbackInfo& info);
    Napi::Value InitSync(const Napi::CallbackInfo& info);
    void InitCppDatabase();
    Napi::Value Close(const Napi::CallbackInfo& info);
    static Napi::Value GetVersion(const Napi::CallbackInfo& info);
    static Napi::Value GetStorageVersion(const Napi::CallbackInfo& info);

private:
    std::string databasePath;
    size_t bufferPoolSize;
    bool enableCompression;
    bool readOnly;
    uint64_t maxDBSize;
    bool autoCheckpoint;
    int64_t checkpointThreshold;
    bool throwOnWalReplayFailure;
    bool enableChecksums;
    bool enableDefaultHashIndex;
    std::shared_ptr<NodeDatabaseHandle> handle = std::make_shared<NodeDatabaseHandle>();
};

class DatabaseInitAsyncWorker : public Napi::AsyncWorker {
public:
    DatabaseInitAsyncWorker(Napi::Function& callback, NodeDatabase* nodeDatabase)
        : AsyncWorker(callback), nodeDatabase(nodeDatabase), inFlight(nodeDatabase->handle) {}

    ~DatabaseInitAsyncWorker() override = default;

    inline void Execute() override {
        try {
            nodeDatabase->InitCppDatabase();

        } catch (const std::exception& exc) {
            SetError(std::string(exc.what()));
        }
    }

    inline void OnOK() override { Callback().Call({Env().Null()}); }

    inline void OnError(Napi::Error const& error) override { Callback().Call({error.Value()}); }

private:
    NodeDatabase* nodeDatabase;
    NodeOperationInFlight inFlight;
};
