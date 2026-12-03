#include "include/node_database.h"

#include <stdexcept>

#include "include/node_connection.h"
#include "include/node_prepared_statement.h"
#include "include/node_query_result.h"

Napi::Object NodeDatabase::Init(Napi::Env env, Napi::Object exports) {
    Napi::HandleScope scope(env);

    Napi::Function t = DefineClass(env, "NodeDatabase",
        {
            InstanceMethod("initAsync", &NodeDatabase::InitAsync),
            InstanceMethod("initSync", &NodeDatabase::InitSync),
            InstanceMethod("close", &NodeDatabase::Close),
            StaticMethod("getVersion", &NodeDatabase::GetVersion),
            StaticMethod("getStorageVersion", &NodeDatabase::GetStorageVersion),
        });

    exports.Set("NodeDatabase", t);
    return exports;
}

NodeDatabase::NodeDatabase(const Napi::CallbackInfo& info) : Napi::ObjectWrap<NodeDatabase>(info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    databasePath = info[0].ToString();
    bufferPoolSize = info[1].As<Napi::Number>().Int64Value();
    enableCompression = info[2].As<Napi::Boolean>().Value();
    readOnly = info[3].As<Napi::Boolean>().Value();
    maxDBSize = info[4].As<Napi::Number>().Int64Value();
    autoCheckpoint = info[5].As<Napi::Boolean>().Value();
    checkpointThreshold = info[6].As<Napi::Number>().Int64Value();
    throwOnWalReplayFailure = info[7].As<Napi::Boolean>().Value();
    enableChecksums = info[8].As<Napi::Boolean>().Value();
    enableDefaultHashIndex = info[9].As<Napi::Boolean>().Value();
}

Napi::Value NodeDatabase::InitSync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    try {
        InitCppDatabase();
    } catch (const std::exception& exc) {
        Napi::Error::New(env, exc.what()).ThrowAsJavaScriptException();
    }
    return env.Undefined();
}

Napi::Value NodeDatabase::InitAsync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);

    auto callback = info[0].As<Napi::Function>();

    auto* asyncWorker = new DatabaseInitAsyncWorker(callback, this);
    asyncWorker->Queue();
    return info.Env().Undefined();
}

void NodeDatabase::InitCppDatabase() {
    auto systemConfig = SystemConfig();
    if (bufferPoolSize > 0) {
        systemConfig.bufferPoolSize = bufferPoolSize;
    }
    if (!enableCompression) {
        systemConfig.enableCompression = enableCompression;
    }
    systemConfig.readOnly = readOnly;
    if (maxDBSize > 0) {
        systemConfig.maxDBSize = maxDBSize;
    }
    systemConfig.autoCheckpoint = autoCheckpoint;
    systemConfig.throwOnWalReplayFailure = throwOnWalReplayFailure;
    systemConfig.enableChecksums = enableChecksums;
    systemConfig.enableDefaultHashIndex = enableDefaultHashIndex;
    if (checkpointThreshold >= 0) {
        systemConfig.checkpointThreshold = checkpointThreshold;
    }
    handle->database = std::make_shared<Database>(databasePath, systemConfig);
}

// close(wait): destroys the database's connections, query results and prepared statements, then
// the database, and returns true. While an operation on the database is in flight, it returns
// false once close() has started (wait), so that the caller retries after the operation, and
// throws otherwise.
Napi::Value NodeDatabase::Close(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto wait = info.Length() > 0 && info[0].ToBoolean().Value();
    if (handle->operationsInFlight > 0) {
        if (!wait) {
            Napi::Error::New(env, "Cannot close the database while a query or another operation on "
                                  "it is in progress; await close() instead.")
                .ThrowAsJavaScriptException();
            return env.Undefined();
        }
        handle->closing = true;
        return Napi::Boolean::New(env, false);
    }
    handle->close();
    return Napi::Boolean::New(env, true);
}

void NodeDatabaseHandle::close() {
    closing = true;
    // Results and prepared statements first: they use their connection's context.
    for (auto* queryResult : queryResults) {
        queryResult->ReleaseNative();
    }
    queryResults.clear();
    for (auto* preparedStatement : preparedStatements) {
        preparedStatement->ReleaseNative();
    }
    preparedStatements.clear();
    for (auto* connection : connections) {
        connection->ReleaseNative();
    }
    connections.clear();
    database.reset();
}

void ThrowIfDatabaseClosing(const std::shared_ptr<NodeDatabaseHandle>& handle) {
    if (handle != nullptr && handle->closing) {
        throw std::runtime_error("Database is closed.");
    }
}

Napi::Value NodeDatabase::GetVersion(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    return Napi::String::New(env, Version::getVersion());
}

Napi::Value NodeDatabase::GetStorageVersion(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    return Napi::Number::New(env, Version::getStorageVersion());
}
