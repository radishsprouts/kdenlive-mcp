/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcpdispatcher.h"

#include "calllog.h"

#include <QApplication>
#include <QCoreApplication>
#include <QJsonDocument>
#include <QTimer>
#include <QUuid>
#include <QWidget>
#include <memory>

namespace AiControl {

namespace {
const QStringList SupportedProtocols = {QStringLiteral("2025-06-18"), QStringLiteral("2025-03-26"), QStringLiteral("2024-11-05")};
constexpr int MaxSessions = 64;

QJsonObject rpcResult(const QJsonValue &id, const QJsonObject &result)
{
    QJsonObject o;
    o.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    o.insert(QStringLiteral("id"), id);
    o.insert(QStringLiteral("result"), result);
    return o;
}

QJsonObject rpcError(const QJsonValue &id, int code, const QString &message)
{
    QJsonObject error;
    error.insert(QStringLiteral("code"), code);
    error.insert(QStringLiteral("message"), message);
    QJsonObject o;
    o.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    o.insert(QStringLiteral("id"), id);
    o.insert(QStringLiteral("error"), error);
    return o;
}

HttpReply jsonReply(const QJsonObject &object, int status = 200)
{
    HttpReply reply;
    reply.status = status;
    reply.body = QJsonDocument(object).toJson(QJsonDocument::Compact);
    return reply;
}

HttpReply acceptedReply()
{
    HttpReply reply;
    reply.status = 202;
    return reply;
}

const QString Instructions = QStringLiteral(
    "起動中の Kdenlive を直接操作する窓口です。編集の前に timeline_state で今の状態を読み直してください（利用者が手作業で変えている場合があります）。"
    "時刻の引数は、秒（例: start）かフレーム（例: start_frame）のどちらかで指定します。"
    "1回の編集ツールの呼び出しは undo 1回になり、履歴の題名は「AI: 」で始まります。"
    "BUSY が返った時は、プロジェクトの読み込み中です。利用者の操作は要らないので、2 秒ほど待って同じ呼び出しをやり直してください。"
    "DIALOG_OPEN が返った時は、Kdenlive でダイアログが開いています。利用者に閉じてもらってください。");
} // namespace

McpDispatcher::McpDispatcher(QObject *parent)
    : QObject(parent)
{
    registerAllTools(ToolRegistry::instance());
}

void McpDispatcher::handle(const HttpRequest &request, HttpResponder respond)
{
    const QByteArray sessionHeader = request.headers.value("mcp-session-id");
    if (request.method == "DELETE") {
        m_sessions.remove(sessionHeader);
        m_sessionOrder.removeAll(sessionHeader);
        HttpReply reply;
        reply.status = 200;
        respond(reply);
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(request.body, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        respond(jsonReply(rpcError(QJsonValue::Null, -32700, QStringLiteral("JSON を読めません: %1").arg(parseError.errorString())), 400));
        return;
    }
    if (!doc.isObject()) {
        respond(jsonReply(rpcError(QJsonValue::Null, -32600, QStringLiteral("JSON-RPC のバッチには対応していません。1件ずつ送ってください")), 400));
        return;
    }
    const QJsonObject message = doc.object();
    const QString method = message.value(QStringLiteral("method")).toString();
    const bool hasId = message.contains(QStringLiteral("id"));
    const QJsonValue id = message.value(QStringLiteral("id"));

    if (method.isEmpty()) {
        // クライアントからの応答（result / error）。この窓口は上流発の要求を出さないので受け流す
        respond(acceptedReply());
        return;
    }

    if (method == QLatin1String("initialize")) {
        const QJsonObject params = message.value(QStringLiteral("params")).toObject();
        const QString requested = params.value(QStringLiteral("protocolVersion")).toString();
        const QString version = SupportedProtocols.contains(requested) ? requested : SupportedProtocols.first();

        QJsonObject capabilities;
        QJsonObject tools;
        tools.insert(QStringLiteral("listChanged"), false);
        capabilities.insert(QStringLiteral("tools"), tools);
        QJsonObject serverInfoObject;
        serverInfoObject.insert(QStringLiteral("name"), QStringLiteral("kdenlive"));
        serverInfoObject.insert(QStringLiteral("version"), QCoreApplication::applicationVersion());
        QJsonObject result;
        result.insert(QStringLiteral("protocolVersion"), version);
        result.insert(QStringLiteral("capabilities"), capabilities);
        result.insert(QStringLiteral("serverInfo"), serverInfoObject);
        result.insert(QStringLiteral("instructions"), Instructions);

        // 上限に達したら、全部消さずに一番古いものから消す（使っている相手のセッションを巻き込まない）
        while (m_sessionOrder.size() >= MaxSessions) {
            m_sessions.remove(m_sessionOrder.takeFirst());
        }
        const QByteArray sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces).toUtf8();
        m_sessions.insert(sessionId);
        m_sessionOrder.append(sessionId);
        HttpReply reply = jsonReply(rpcResult(id, result));
        reply.headers.append({QByteArrayLiteral("Mcp-Session-Id"), sessionId});
        respond(reply);
        return;
    }

    // initialize 以外は、知らないセッションなら 404（中継サーバーは initialize からやり直す）
    if (!sessionHeader.isEmpty() && !m_sessions.contains(sessionHeader)) {
        respond(jsonReply(rpcError(id, -32001, QStringLiteral("セッションが見つかりません。initialize からやり直してください")), 404));
        return;
    }

    if (!hasId) {
        // notifications/initialized など。応答は要らない
        respond(acceptedReply());
        return;
    }

    if (method == QLatin1String("ping")) {
        respond(jsonReply(rpcResult(id, QJsonObject())));
        return;
    }
    if (method == QLatin1String("tools/list")) {
        QJsonObject result;
        result.insert(QStringLiteral("tools"), ToolRegistry::instance().toolsListJson());
        respond(jsonReply(rpcResult(id, result)));
        return;
    }
    if (method == QLatin1String("tools/call")) {
        handleToolCall(id, message.value(QStringLiteral("params")).toObject(), respond);
        return;
    }
    respond(jsonReply(rpcError(id, -32601, QStringLiteral("対応していないメソッドです: %1").arg(method))));
}

void McpDispatcher::handleToolCall(const QJsonValue &id, const QJsonObject &params, HttpResponder respond)
{
    const QString name = params.value(QStringLiteral("name")).toString();
    const ToolDef *def = ToolRegistry::instance().find(name);
    if (!def) {
        respond(jsonReply(rpcError(id, -32602, QStringLiteral("不明なツールです: %1").arg(name))));
        return;
    }
    const QJsonObject args = params.value(QStringLiteral("arguments")).toObject();
    if (auto problem = validateArguments(*def, args)) {
        respond(jsonReply(rpcResult(id, problem->toMcp())));
        return;
    }
    submit(def, args, [respond, id](const ToolResult &result) { respond(jsonReply(rpcResult(id, result.toMcp()))); });
}

void McpDispatcher::submit(const ToolDef *def, const QJsonObject &args, ToolReply reply)
{
    if (!def->readOnly || def->blockedByDialog) {
        // モーダルなダイアログの入れ子のイベントループの中で状態を変えると、内部の状態が壊れる。受け付けずに知らせる
        if (QApplication::activeModalWidget()) {
            reply(dialogOpenResult());
            return;
        }
    }
    // 編集ツールの実行中（waitTasksIdle のような入れ子のイベントループの最中を含む）は、アプリ内部の状態を触るツールを割り込ませずに順番を待たせる。
    // blockedByDialog でない読み取り専用のツールは、状態を変えないので割り込んでよい
    if (!def->readOnly || def->blockedByDialog) {
        if (m_busy) {
            m_queue.enqueue({def, args, std::move(reply)});
            return;
        }
    }
    execute(def, args, std::move(reply));
}

void McpDispatcher::execute(const ToolDef *def, const QJsonObject &args, ToolReply reply)
{
    reply = CallLog::track(def->name, args, std::move(reply));
    if (def->needsProject) {
        if (auto problem = checkProject()) {
            reply(*problem);
            return;
        }
    }
    const bool exclusive = !def->readOnly;
    if (exclusive) {
        m_busy = true;
    }

    if (def->async) {
        // 長い処理。開始だけを直列にし、待っている間は他のツールも受け付ける
        def->async(args, reply);
        if (exclusive) {
            m_busy = false;
            pump();
        }
        return;
    }

    if (def->mayOpenDialog) {
        // ダイアログを出しうる既存の関数。呼んだ先が戻らなくなっても答えを返せるよう、次のイベントで実行し、300ms 後に見張る
        auto replied = std::make_shared<bool>(false);
        ToolReply once = [replied, reply](const ToolResult &result) {
            if (*replied) {
                return;
            }
            *replied = true;
            reply(result);
        };
        QTimer::singleShot(0, this, [this, def, args, exclusive, once]() {
            const ToolResult result = runSyncTool(*def, args);
            if (exclusive) {
                m_busy = false;
            }
            once(result);
            pump();
        });
        QTimer::singleShot(300, this, [once]() {
            if (QApplication::activeModalWidget()) {
                once(dialogOpenResult());
            }
        });
        return;
    }

    const ToolResult result = runSyncTool(*def, args);
    if (exclusive) {
        m_busy = false;
    }
    reply(result);
    pump();
}

void McpDispatcher::pump()
{
    if (m_pumping) {
        return;
    }
    m_pumping = true;
    while (!m_busy && !m_queue.isEmpty()) {
        Pending next = m_queue.dequeue();
        submit(next.def, next.args, std::move(next.reply));
    }
    m_pumping = false;
}

} // namespace AiControl
