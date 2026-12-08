/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "mcphttpserver.h"
#include "toolcore.h"

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QQueue>
#include <QSet>

namespace AiControl {

/**
 * MCP（JSON-RPC）の振り分け。initialize（Mcp-Session-Id を発行）・notifications/initialized・ping・tools/list・tools/call を扱う。
 * ツールは GUI のスレッドで1本ずつ実行する（編集ツールは直列。読むだけのツールは実行中でも答える）。
 * ダイアログが開いている間は、編集ツールを受け付けずに DIALOG_OPEN を返す。
 */
class McpDispatcher : public QObject
{
    Q_OBJECT
public:
    explicit McpDispatcher(QObject *parent = nullptr);

    /** 認証済みの POST / DELETE を処理する */
    void handle(const HttpRequest &request, HttpResponder respond);

private:
    struct Pending
    {
        const ToolDef *def;
        QJsonObject args;
        ToolReply reply;
    };

    void handleToolCall(const QJsonValue &id, const QJsonObject &params, HttpResponder respond);
    void submit(const ToolDef *def, const QJsonObject &args, ToolReply reply);
    void execute(const ToolDef *def, const QJsonObject &args, ToolReply reply);
    void pump();

    QSet<QByteArray> m_sessions;
    /** セッションを作った順（古いものから消すため） */
    QList<QByteArray> m_sessionOrder;
    QQueue<Pending> m_queue;
    bool m_busy{false};
    bool m_pumping{false};
};

} // namespace AiControl
