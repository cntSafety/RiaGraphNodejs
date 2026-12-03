#include "include/node_prepared_statement.h"

#include <stdexcept>

Napi::Object NodePreparedStatement::Init(Napi::Env env, Napi::Object exports) {
    Napi::HandleScope scope(env);

    Napi::Function t = DefineClass(env, "NodePreparedStatement",
        {
            InstanceMethod("initAsync", &NodePreparedStatement::InitAsync),
            InstanceMethod("initSync", &NodePreparedStatement::InitSync),
            InstanceMethod("isSuccess", &NodePreparedStatement::IsSuccess),
            InstanceMethod("isReadOnly", &NodePreparedStatement::IsReadOnly),
            InstanceMethod("getErrorMessage", &NodePreparedStatement::GetErrorMessage),
        });

    exports.Set("NodePreparedStatement", t);
    return exports;
}

NodePreparedStatement::NodePreparedStatement(const Napi::CallbackInfo& info)
    : Napi::ObjectWrap<NodePreparedStatement>(info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    NodeConnection* nodeConnection =
        Napi::ObjectWrap<NodeConnection>::Unwrap(info[0].As<Napi::Object>());
    handle = nodeConnection->handle;
    connection = nodeConnection->connection;
    queryString = info[1].ToString();
    if (handle != nullptr) {
        handle->preparedStatements.insert(this);
    }
}

NodePreparedStatement::~NodePreparedStatement() {
    if (handle != nullptr) {
        handle->preparedStatements.erase(this);
    }
}

void NodePreparedStatement::ReleaseNative() {
    preparedStatement.reset();
    connection.reset();
}

std::shared_ptr<PreparedStatement> NodePreparedStatement::GetPreparedStatement() const {
    ThrowIfDatabaseClosing(handle);
    if (preparedStatement == nullptr) {
        throw std::runtime_error("Prepared statement is not initialized.");
    }
    return preparedStatement;
}

Napi::Value NodePreparedStatement::InitAsync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    auto callback = info[0].As<Napi::Function>();
    try {
        ThrowIfDatabaseClosing(handle);
        auto* asyncWorker = new PreparedStatementInitAsyncWorker(callback, this);
        asyncWorker->Queue();
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return info.Env().Undefined();
}

Napi::Value NodePreparedStatement::InitSync(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    try {
        ThrowIfDatabaseClosing(handle);
        InitCppPreparedStatement();
    } catch (const std::exception& exc) {
        Napi::Error::New(env, std::string(exc.what())).ThrowAsJavaScriptException();
    }
    return info.Env().Undefined();
}

void NodePreparedStatement::InitCppPreparedStatement() {
    if (connection == nullptr) {
        throw std::runtime_error("Connection is closed.");
    }
    preparedStatement = connection->prepare(queryString);
    connection.reset();
}

Napi::Value NodePreparedStatement::IsSuccess(const Napi::CallbackInfo& info) {
    if (preparedStatement == nullptr) {
        return Napi::Boolean::New(info.Env(), false);
    }
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    return Napi::Boolean::New(env, preparedStatement->isSuccess());
}

Napi::Value NodePreparedStatement::IsReadOnly(const Napi::CallbackInfo& info) {
    if (preparedStatement == nullptr) {
        return Napi::Boolean::New(info.Env(), false);
    }
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    return Napi::Boolean::New(env, preparedStatement->isReadOnly());
}

Napi::Value NodePreparedStatement::GetErrorMessage(const Napi::CallbackInfo& info) {
    if (preparedStatement == nullptr) {
        if (handle != nullptr && handle->closing) {
            return Napi::String::New(info.Env(), "Database is closed.");
        }
        return Napi::String::New(info.Env(), "Prepared statement is not initialized.");
    }
    Napi::Env env = info.Env();
    Napi::HandleScope scope(env);
    return Napi::String::New(env, preparedStatement->getErrorMessage());
}
