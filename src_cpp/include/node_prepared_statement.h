#pragma once

#include "main/riag.h"
#include "node_connection.h"
#include <napi.h>

using namespace riag::main;

class NodePreparedStatement : public Napi::ObjectWrap<NodePreparedStatement> {
    friend class NodeConnection;
    friend class PreparedStatementInitAsyncWorker;

public:
    static Napi::Object Init(Napi::Env env, Napi::Object exports);
    explicit NodePreparedStatement(const Napi::CallbackInfo& info);
    ~NodePreparedStatement() override;

    // Called by the database's close(): the statement is unusable afterwards.
    void ReleaseNative();
    // The statement for an execution; throws if it is not prepared or its database is closed.
    std::shared_ptr<PreparedStatement> GetPreparedStatement() const;

private:
    Napi::Value InitAsync(const Napi::CallbackInfo& info);
    Napi::Value InitSync(const Napi::CallbackInfo& info);
    void InitCppPreparedStatement();
    Napi::Value IsSuccess(const Napi::CallbackInfo& info);
    Napi::Value IsReadOnly(const Napi::CallbackInfo& info);
    Napi::Value GetErrorMessage(const Napi::CallbackInfo& info);

private:
    std::shared_ptr<PreparedStatement> preparedStatement;
    std::shared_ptr<Connection> connection;
    std::shared_ptr<NodeDatabaseHandle> handle;
    std::string queryString;
};

class PreparedStatementInitAsyncWorker : public Napi::AsyncWorker {
public:
    PreparedStatementInitAsyncWorker(Napi::Function& callback,
        NodePreparedStatement* nodePreparedStatement)
        : AsyncWorker(callback), nodePreparedStatement(nodePreparedStatement),
          inFlight(nodePreparedStatement->handle) {}

    ~PreparedStatementInitAsyncWorker() override = default;

    inline void Execute() override {
        try {
            nodePreparedStatement->InitCppPreparedStatement();
        } catch (const std::exception& exc) {
            SetError(std::string(exc.what()));
        }
    }

    inline void OnOK() override { Callback().Call({Env().Null()}); }

    inline void OnError(Napi::Error const& error) override { Callback().Call({error.Value()}); }

private:
    NodePreparedStatement* nodePreparedStatement;
    NodeOperationInFlight inFlight;
};
