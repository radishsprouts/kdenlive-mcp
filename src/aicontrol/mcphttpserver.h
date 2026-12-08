/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPair>
#include <QSet>
#include <QTcpServer>
#include <functional>

class QTcpSocket;
class QTimer;

namespace AiControl {

struct HttpRequest
{
    QByteArray method;
    QByteArray path;
    /** キーは小文字 */
    QHash<QByteArray, QByteArray> headers;
    /** 同じ名前のヘッダが2回以上あったもの（キーは小文字）。後のものが勝つ形にせず、認証・Content-Length では拒否する */
    QSet<QByteArray> duplicateHeaders;
    QByteArray body;
};

struct HttpReply
{
    int status{200};
    QByteArray body;
    QByteArray contentType{"application/json"};
    QList<QPair<QByteArray, QByteArray>> headers;
};

using HttpResponder = std::function<void(const HttpReply &)>;
using HttpHandler = std::function<void(const HttpRequest &, HttpResponder)>;

/**
 * QTcpServer による最小の HTTP/1.1。扱うのは MCP の Streamable HTTP に要る次の4つだけ。
 *   - POST /mcp: Content-Length の本文を受け、keep-alive を保つ。応答は後から（非同期に）返してよい
 *   - GET /mcp: 405（中継サーバーは SSE を開けなくても続ける）
 *   - DELETE /mcp: ハンドラへ渡す
 *   - Authorization: Bearer の照合（一致しなければ 401）
 * 待ち受けは 127.0.0.1 だけ。イベント駆動で、定期的な処理もスレッドも持たない。
 */
class McpHttpServer : public QObject
{
    Q_OBJECT
public:
    explicit McpHttpServer(const QString &token, QObject *parent = nullptr);
    ~McpHttpServer() override;

    /** 127.0.0.1:port で待ち受ける。使用中などで失敗したら false（理由は errorString） */
    bool listen(quint16 port);
    QString errorString() const;
    quint16 port() const;
    void close();
    /** 認証済みの POST / DELETE（パスは /mcp）だけがここへ来る */
    void setHandler(HttpHandler handler) { m_handler = std::move(handler); }

private:
    void onNewConnection();
    void process(QTcpSocket *socket);
    void dispatch(QTcpSocket *socket, const HttpRequest &request, bool keepAlive);
    void writeReply(QTcpSocket *socket, const HttpReply &reply, bool keepAlive);
    void rejectAndClose(QTcpSocket *socket, int status, const QString &message, const QByteArray &wwwAuthenticate = QByteArray());
    /** 接続のアイドルタイマー（要求を待っている間だけ動かす。切れたら接続を捨てる） */
    void armIdle(QTcpSocket *socket);
    void disarmIdle(QTcpSocket *socket);
    bool authorized(const HttpRequest &request) const;
    bool hostAllowed(const HttpRequest &request) const;

    QTcpServer m_server;
    QByteArray m_token;
    HttpHandler m_handler;
    QHash<QTcpSocket *, QByteArray> m_buffers;
    QSet<QTcpSocket *> m_busy;
    QSet<QTcpSocket *> m_continueSent;
    QHash<QTcpSocket *, QTimer *> m_idleTimers;
};

} // namespace AiControl
