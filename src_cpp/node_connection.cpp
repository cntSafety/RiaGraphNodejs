#include "include/node_connection.h"

#include <iostream>

#include "include/node_database.h"
#include "include/node_query_result.h"
#include "include/node_util.h"
#include "main/riag.h"
#include "storage/table/arrow_table_support.h"

namespace {

// Maximum number of Arrow arrays accepted in a single batch call.
// Guards against integer-wrap DoS when a raw pointer + count is used.
static constexpr int64_t kMaxArrowBatchCount = 65536;

// Reads a batch-count argument, throwing if it is not a number, not a positive
// integer, or exceeds kMaxArrowBatchCount.
static uint64_t ValidateArrayCount(const Napi::Value& value, const char* name) {
    if (!value.IsNumber()) {
        throw std::runtime_error(std::string(name) + " must be a number.");
    }
    auto count = value.As<Napi::Number>().Int64Value();
    if (count <= 0 || count > kMaxArrowBatchCount) {
        throw std::runtime_error(std::string(name) +
                                 " must be a positive integer no greater than " +
                                 std::to_string(kMaxArrowBatchCount) + ".");
    }
    return static_cast<uint64_t>(count);
}

template<typename T>
T* GetPointerArgument(const Napi::Value& value, const char* name) {
    if (value.IsBigInt()) {
        bool lossless = false;
        auto address = value.As<Napi::BigInt>().Uint64Value(&lossless);
        if (!lossless || address == 0) {
            throw std::runtime_error(std::string(name) + " must be a non-zero pointer BigInt.");
        }
        return reinterpret_cast<T*>(static_cast<uintptr_t>(address));
    }
    if (value.IsExternal()) {
        return value.As<Napi::External<T>>().Data();
    }
    throw std::runtime_error(std::string(name) + " must be a pointer BigInt or N-API External.");
}

ArrowSchemaWrapper TakeArrowSchema(ArrowSchema* schema) {
    ArrowSchemaWrapper wrapper;
    static_cast<ArrowSchema&>(wrapper) = *schema;
    schema->release = nullptr;
    return wrapper;
}

ArrowArrayWrapper TakeArrowArray(ArrowArray* array) {
    ArrowArrayWrapper wrapper;
    static_cast<ArrowArray&>(wrapper) = *array;
    array->release = nullptr;
    return wrapper;
}

std::vector<ArrowArrayWrapper> TakeArrowArrays(const Napi::Value& value, uint64_t numArrays) {
    std::vector<ArrowArrayWrapper> wrappers;
    if (value.IsArray()) {
        auto arrayPointers = value.As<Napi::Array>();
        wrappers.reserve(arrayPointers.Length());
        for (auto i = 0u; i < arrayPointers.Length(); ++i) {
            wrappers.push_back(
                TakeArrowArray(GetPointerArgument<ArrowArray>(arrayPointers.Get(i), "ArrowArray")));
        }
        return wrappers;
    }
    auto* arrays = GetPointerArgument<ArrowArray>(value, "arrays");
    wrappers.reserve(numArrays);
    for (auto i = 0u; i < numArrays; ++i) {
        wrappers.push_back(TakeArrowArray(&arrays[i]));
    }
    return wrappers;
}

void AdoptArrowQueryResult(Napi::Env env, NodeQueryResult* nodeQueryResult,
    std::unique_ptr<QueryResult> result, std::shared_ptr<Connection> connection,
    std::shared_ptr<Database> database) {
    if (result == nullptr) {
        throw std::runtime_error("Arrow table registration did not return a query result.");
    }
    if (!result->isSuccess()) {
        Napi::Error::New(env, result->getErrorMessage()).ThrowAsJavaScriptException();
        return;
    }
    nodeQueryResult->AdoptQueryResult(std::move(result), std::move(connection),
        std::move(database));
}

} // namespace

Napi::Object NodeConnection::Init(Napi::Env env, Napi::Object exports) {
    Napi::HandleScope scope(env);

    Napi::Function t = DefineClass(env, "NodeConnection",
        {InstanceMethod("initAsync", &NodeConnection::InitAsync),
            InstanceMethod("initSync", &NodeConnection::InitSync),
            InstanceMethod("executeAsync", &NodeConnection::ExecuteAsync),
            InstanceMethod("queryAsync", &NodeConnection::QueryAsync),
            InstanceMethod("queryArrowAsync", &NodeConnection::QueryArrowAsync),
            InstanceMethod("executeSync", &NodeConnection::ExecuteSync),
            InstanceMethod("querySync", &NodeConnection::QuerySync),
            InstanceMethod("queryArrowSync", &NodeConnection::QueryArrowSync),
            InstanceMethod("createArrowTableSync", &NodeConnection::CreateArrowTableSync),
            InstanceMethod("createArrowRelTableSync", &NodeConnection::CreateArrowRelTableSync),
            InstanceMethod("dropArrowTableSync", &NodeConnection::DropArrowTableSync),
            InstanceMethod("setMaxNumThreadForExec", &NodeConnection::SetMaxNumThreadForExec),
            InstanceMethod("setQueryTimeout", &NodeConnection::SetQueryTimeout),
            InstanceMethod("close", &NodeConnection::Close)});

    exports.Set("NodeConnection", t);
    return exports;
}

NodeConnection::NodeConnection(const Napi::CallbackInfo& info)
    : Napi::ObjectWrap<NodeConnection>(info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    NodeDatabase* nodeDatabase = Napi::ObjectWrap<NodeDatabase>::Unwrap(info[0].As<Napi::Object>());
    handle = nodeDatabase->handle;
    if (handle->closing) {
        Napi::Error::New(env, "Database is closed.").ThrowAsJavaScriptException();
        return;
    }
    database = handle->database;
    handle->connections.insert(this);
}

NodeConnection::~NodeConnection() {
    if (handle != nullptr) {
        handle->connections.erase(this);
    }
}

void NodeConnection::ReleaseNative() {
    connection.reset();
    database.reset();
}

std::shared_ptr<Connection>& NodeConnection::GetConnection() {
    ThrowIfDatabaseClosing(handle);
    if (connection == nullptr) {
        throw std::runtime_error("Connection is closed.");
    }
    return connection;
}

void NodeConnection::AttachQueryResult(NodeQueryResult* nodeQueryResult) {
    nodeQueryResult->AttachTo(handle);
}

Napi::Value NodeConnection::InitAsync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto callback = info[0].As<Napi::Function>();
    try {
        ThrowIfDatabaseClosing(handle);
        auto* asyncWorker = new ConnectionInitAsyncWorker(callback, this);
        asyncWorker->Queue();
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return info.Env().Undefined();
}

Napi::Value NodeConnection::InitSync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    try {
        InitCppConnection();
    } catch (const std::exception& exc) {
        Napi::Error::New(env, exc.what()).ThrowAsJavaScriptException();
    }
    return env.Undefined();
}

void NodeConnection::InitCppConnection() {
    if (database == nullptr) {
        throw std::runtime_error("Database is closed.");
    }
    this->connection = std::make_shared<Connection>(database.get());
    ProgressBar::Get(*connection->getClientContext())
        ->setDisplay(std::make_shared<NodeProgressBarDisplay>());
}

void NodeConnection::SetMaxNumThreadForExec(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    size_t numThreads = info[0].ToNumber().Int64Value();
    try {
        GetConnection()->setMaxNumThreadForExec(numThreads);
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
}

void NodeConnection::SetQueryTimeout(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    size_t timeout = info[0].ToNumber().Int64Value();
    try {
        GetConnection()->setQueryTimeOut(timeout);
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
}

void NodeConnection::Close(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    this->connection.reset();
    this->database.reset();
}

Napi::Value NodeConnection::ExecuteAsync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto nodePreparedStatement =
        Napi::ObjectWrap<NodePreparedStatement>::Unwrap(info[0].As<Napi::Object>());
    auto nodeQueryResult = Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[1].As<Napi::Object>());
    auto callback = info[3].As<Napi::Function>();
    try {
        auto& conn = GetConnection();
        auto preparedStatement = nodePreparedStatement->GetPreparedStatement();
        auto params = Util::TransformParametersForExec(info[2].As<Napi::Array>());
        AttachQueryResult(nodeQueryResult);
        auto asyncWorker = new ConnectionExecuteAsyncWorker(callback, conn, database, handle,
            std::move(preparedStatement), nodeQueryResult, std::move(params), info[4]);
        asyncWorker->Queue();
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return info.Env().Undefined();
}

Napi::Value NodeConnection::QuerySync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto statement = info[0].As<Napi::String>().Utf8Value();
    auto nodeQueryResult = Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[1].As<Napi::Object>());
    try {
        auto& conn = GetConnection();
        auto result = conn->query(statement);
        if (!result->isSuccess()) {
            Napi::Error::New(env, result->getErrorMessage()).ThrowAsJavaScriptException();
        }
        AttachQueryResult(nodeQueryResult);
        nodeQueryResult->AdoptQueryResult(std::move(result), conn, database);
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return env.Undefined();
}

Napi::Value NodeConnection::ExecuteSync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto nodePreparedStatement =
        Napi::ObjectWrap<NodePreparedStatement>::Unwrap(info[0].As<Napi::Object>());
    auto nodeQueryResult = Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[1].As<Napi::Object>());
    try {
        auto& conn = GetConnection();
        auto preparedStatement = nodePreparedStatement->GetPreparedStatement();
        auto params = Util::TransformParametersForExec(info[2].As<Napi::Array>());
        auto result = conn->executeWithParams(preparedStatement.get(), std::move(params));
        if (!result->isSuccess()) {
            Napi::Error::New(env, result->getErrorMessage()).ThrowAsJavaScriptException();
        }
        AttachQueryResult(nodeQueryResult);
        nodeQueryResult->AdoptQueryResult(std::move(result), conn, database);
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return env.Undefined();
}

Napi::Value NodeConnection::QueryAsync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto statement = info[0].As<Napi::String>().Utf8Value();
    auto nodeQueryResult = Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[1].As<Napi::Object>());
    auto callback = info[2].As<Napi::Function>();
    try {
        auto& conn = GetConnection();
        AttachQueryResult(nodeQueryResult);
        auto asyncWorker = new ConnectionQueryAsyncWorker(callback, conn, database, handle,
            statement, nodeQueryResult, info[3]);
        asyncWorker->Queue();
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return info.Env().Undefined();
}

Napi::Value NodeConnection::QueryArrowAsync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto statement = info[0].As<Napi::String>().Utf8Value();
    auto chunkSize = info[1].As<Napi::Number>().Int64Value();
    auto nodeQueryResult = Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[2].As<Napi::Object>());
    auto callback = info[3].As<Napi::Function>();
    try {
        auto& conn = GetConnection();
        AttachQueryResult(nodeQueryResult);
        auto asyncWorker = new ConnectionQueryArrowAsyncWorker(callback, conn, database, handle,
            statement, chunkSize, nodeQueryResult);
        asyncWorker->Queue();
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return info.Env().Undefined();
}

Napi::Value NodeConnection::QueryArrowSync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto statement = info[0].As<Napi::String>().Utf8Value();
    auto chunkSize = info[1].As<Napi::Number>().Int64Value();
    auto nodeQueryResult = Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[2].As<Napi::Object>());
    try {
        auto& conn = GetConnection();
        auto result = conn->queryAsArrow(statement, chunkSize);
        if (!result->isSuccess()) {
            Napi::Error::New(env, result->getErrorMessage()).ThrowAsJavaScriptException();
        }
        AttachQueryResult(nodeQueryResult);
        nodeQueryResult->AdoptQueryResult(std::move(result), conn, database);
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return env.Undefined();
}

Napi::Value NodeConnection::CreateArrowTableSync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto tableName = info[0].As<Napi::String>().Utf8Value();
    auto* schema = GetPointerArgument<ArrowSchema>(info[1], "schema");
    auto numArrays = ValidateArrayCount(info[3], "numArrays");
    auto nodeQueryResult = Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[4].As<Napi::Object>());
    try {
        auto result = riag::ArrowTableSupport::createViewFromArrowTable(*GetConnection(), tableName,
            TakeArrowSchema(schema), TakeArrowArrays(info[2], numArrays));
        AttachQueryResult(nodeQueryResult);
        AdoptArrowQueryResult(env, nodeQueryResult, std::move(result.queryResult), connection,
            database);
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return env.Undefined();
}

Napi::Value NodeConnection::CreateArrowRelTableSync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto tableName = info[0].As<Napi::String>().Utf8Value();
    auto srcTableName = info[1].As<Napi::String>().Utf8Value();
    auto dstTableName = info[2].As<Napi::String>().Utf8Value();
    try {
        if (info.Length() == 11) {
            // CSR mode: info[3]=indicesSchemaPtr, info[4]=indicesArraysPtr,
            // info[5]=numIndicesArrays,
            //           info[6]=indptrSchemaPtr,  info[7]=indptrArraysPtr, info[8]=numIndptrArrays,
            //           info[9]=dstColName,        info[10]=nodeQueryResult
            auto* indicesSchema = GetPointerArgument<ArrowSchema>(info[3], "indicesSchema");
            auto numIndicesArrays = ValidateArrayCount(info[5], "numIndicesArrays");
            auto* indptrSchema = GetPointerArgument<ArrowSchema>(info[6], "indptrSchema");
            auto numIndptrArrays = ValidateArrayCount(info[8], "numIndptrArrays");
            auto dstColName = info[9].As<Napi::String>().Utf8Value();
            auto nodeQueryResult =
                Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[10].As<Napi::Object>());
            auto result = riag::ArrowTableSupport::createRelTableFromArrowCSR(*GetConnection(),
                tableName, srcTableName, dstTableName, TakeArrowSchema(indicesSchema),
                TakeArrowArrays(info[4], numIndicesArrays), TakeArrowSchema(indptrSchema),
                TakeArrowArrays(info[7], numIndptrArrays), dstColName);
            AttachQueryResult(nodeQueryResult);
            AdoptArrowQueryResult(env, nodeQueryResult, std::move(result.queryResult), connection,
                database);
        } else {
            // Flat mode: info[3]=schemaPtr, info[4]=arraysPtr, info[5]=numArrays,
            // info[6]=nodeQueryResult
            auto* schema = GetPointerArgument<ArrowSchema>(info[3], "schema");
            auto numArrays = ValidateArrayCount(info[5], "numArrays");
            auto nodeQueryResult =
                Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[6].As<Napi::Object>());
            auto result = riag::ArrowTableSupport::createRelTableFromArrowTable(*GetConnection(),
                tableName, srcTableName, dstTableName, TakeArrowSchema(schema),
                TakeArrowArrays(info[4], numArrays));
            AttachQueryResult(nodeQueryResult);
            AdoptArrowQueryResult(env, nodeQueryResult, std::move(result.queryResult), connection,
                database);
        }
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return env.Undefined();
}

Napi::Value NodeConnection::DropArrowTableSync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto tableName = info[0].As<Napi::String>().Utf8Value();
    auto nodeQueryResult = Napi::ObjectWrap<NodeQueryResult>::Unwrap(info[1].As<Napi::Object>());
    try {
        auto result = riag::ArrowTableSupport::unregisterArrowTable(*GetConnection(), tableName);
        AttachQueryResult(nodeQueryResult);
        AdoptArrowQueryResult(env, nodeQueryResult, std::move(result), connection, database);
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return env.Undefined();
}
