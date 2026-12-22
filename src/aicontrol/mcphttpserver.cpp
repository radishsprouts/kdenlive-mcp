/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcphttpserver.h"

#include <QDebug>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QTcpSocket>
#include <QTimer>
#include <memory>

namespace AiControl {

namespace {
constexpr int MaxHeaderBytes = 64 * 1024;
constexpr qint64 MaxBodyBytes = 32 * 1024 * 1024;
// 中継サーバーはセッションごとに1つあり、それぞれが接続を持つ。小さいと、別のセッションの接続だけで埋まる
constexpr int MaxConnections = 64;
/** 要求を待っている接続が、何も送らずにいられる最長（ミリ秒）。これを過ぎたら切って、接続の枠を空ける */
constexpr int IdleTimeoutMs = 30 * 1000;

QByteArray statusText(int status)
{
    switch (status) {
    case 100:
        return "Continue";
    case 200:
        return "OK";
    case 202:
        return "Accepted";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 411:
        return "Length Required";
    case 413:
        return "Payload Too Large";
    case 431:
        return "Request Header Fields Too Large";
    case 501:
        return "Not Implemented";
    case 503:
        return "Service Unavailable";
    default:
        return status >= 500 ? "Internal Server Error" : "Error";
    }
}

/** 長さ以外の差が時間に出ないように比べる */
bool constantTimeEquals(const QByteArray &a, const QByteArray &b)
{
    int diff = a.size() ^ b.size();
    const int n = qMin(a.size(), b.size());
    for (int i = 0; i < n; ++i) {
        diff |= (static_cast<unsigned char>(a.at(i)) ^ static_cast<unsigned char>(b.at(i)));
    }
    return diff == 0;
}
} // namespace

McpHttpServer::McpHttpServer(const QString &token, QObject *parent)
    : QObject(parent)
    , m_token(token.toUtf8())
{
    m_server.setMaxPendingConnections(MaxConnections);
    connect(&m_server, &QTcpServer::newConnection, this, &McpHttpServer::onNewConnection);
}

McpHttpServer::~McpHttpServer()
{
    close();
}

bool McpHttpServer::listen(quint16 port)
{
    return m_server.listen(QHostAddress::LocalHost, port);
}

QString McpHttpServer::errorString() const
{
    return m_server.errorString();
}

quint16 McpHttpServer::port() const
{
    return m_server.serverPort();
}

void McpHttpServer::close()
{
    m_server.close();
    const QList<QTcpSocket *> sockets = m_buffers.keys();
    for (QTcpSocket *socket : sockets) {
        socket->disconnect(this);
        socket->abort();
        socket->deleteLater();
    }
    m_buffers.clear();
    m_busy.clear();
    m_continueSent.clear();
    m_idleTimers.clear();
}

void McpHttpServer::onNewConnection()
{
    while (m_server.hasPendingConnections()) {
        QTcpSocket *socket = m_server.nextPendingConnection();
        if (m_buffers.size() >= MaxConnections) {
            // 黙って切ると、呼び出し側にはアプリが落ちたのと区別が付かない
            qWarning() << "AI control: too many connections, refused one. Limit:" << MaxConnections;
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            rejectAndClose(socket, 503, QStringLiteral("接続が多すぎます（上限 %1 本）。少し待ってから呼び直してください").arg(MaxConnections));
            continue;
        }
        socket->setParent(this);
        m_buffers.insert(socket, QByteArray());
        armIdle(socket);
        connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
            m_buffers[socket].append(socket->readAll());
            if (!m_busy.contains(socket)) {
                armIdle(socket); // 受け取るたびに数え直す（ゆっくり送ってくる相手も、完了しなければ上限で切れる）
            }
            process(socket);
        });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
            disarmIdle(socket);
            m_buffers.remove(socket);
            m_busy.remove(socket);
            m_continueSent.remove(socket);
            m_idleTimers.remove(socket);
            socket->deleteLater();
        });
    }
}

void McpHttpServer::armIdle(QTcpSocket *socket)
{
    QTimer *timer = m_idleTimers.value(socket, nullptr);
    if (!timer) {
        timer = new QTimer(socket);
        timer->setSingleShot(true);
        QPointer<QTcpSocket> guard(socket);
        connect(timer, &QTimer::timeout, this, [guard]() {
            if (guard) {
                guard->abort();
            }
        });
        m_idleTimers.insert(socket, timer);
    }
    timer->start(IdleTimeoutMs);
}

void McpHttpServer::disarmIdle(QTcpSocket *socket)
{
    if (QTimer *timer = m_idleTimers.value(socket, nullptr)) {
        timer->stop();
    }
}

void McpHttpServer::rejectAndClose(QTcpSocket *socket, int status, const QString &message, const QByteArray &wwwAuthenticate)
{
    HttpReply reply;
    reply.status = status;
    if (!wwwAuthenticate.isEmpty()) {
        reply.headers.append({QByteArrayLiteral("WWW-Authenticate"), wwwAuthenticate});
    }
    QJsonObject error;
    error.insert(QStringLiteral("error"), message);
    reply.body = QJsonDocument(error).toJson(QJsonDocument::Compact);
    writeReply(socket, reply, false);
    m_buffers.remove(socket);
    socket->disconnectFromHost();
}

void McpHttpServer::process(QTcpSocket *socket)
{
    // 1つの接続では、前の要求の応答を返し終えてから次を処理する（パイプラインは順に処理する）
    while (socket->state() == QAbstractSocket::ConnectedState && m_buffers.contains(socket) && !m_busy.contains(socket)) {
        QByteArray &buffer = m_buffers[socket];
        const int headerEnd = int(buffer.indexOf("\r\n\r\n"));
        if (headerEnd < 0) {
            if (buffer.size() > MaxHeaderBytes) {
                rejectAndClose(socket, 431, QStringLiteral("ヘッダが大きすぎます"));
            }
            return;
        }
        const QList<QByteArray> lines = buffer.left(headerEnd).split('\n');
        HttpRequest request;
        {
            const QList<QByteArray> first = lines.first().trimmed().split(' ');
            if (first.size() < 3) {
                rejectAndClose(socket, 400, QStringLiteral("要求行が読めません"));
                return;
            }
            request.method = first.at(0).toUpper();
            request.path = first.at(1);
            const int query = int(request.path.indexOf('?'));
            if (query >= 0) {
                request.path.truncate(query);
            }
        }
        for (int i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines.at(i).trimmed();
            const int colon = int(line.indexOf(':'));
            if (colon <= 0) {
                continue;
            }
            const QByteArray key = line.left(colon).trimmed().toLower();
            if (request.headers.contains(key)) {
                request.duplicateHeaders.insert(key);
            }
            request.headers.insert(key, line.mid(colon + 1).trimmed());
        }
        if (request.headers.contains("transfer-encoding")) {
            rejectAndClose(socket, 501, QStringLiteral("Transfer-Encoding には対応していません。Content-Length を使ってください"));
            return;
        }
        // 本文を受ける前に、Host・Origin と認証を確かめる（認証できない相手の本文を、32MB まで受けない）
        if (!hostAllowed(request)) {
            rejectAndClose(socket, 403, QStringLiteral("この Host / Origin からは受け付けません"));
            return;
        }
        if (!authorized(request)) {
            rejectAndClose(socket, 401, QStringLiteral("認証に失敗しました。トークンファイルを読み直してください"), QByteArrayLiteral("Bearer"));
            return;
        }
        if (request.duplicateHeaders.contains("content-length")) {
            rejectAndClose(socket, 400, QStringLiteral("Content-Length が2回以上あります"));
            return;
        }
        qint64 contentLength = 0;
        if (request.headers.contains("content-length")) {
            bool ok = false;
            contentLength = request.headers.value("content-length").toLongLong(&ok);
            if (!ok || contentLength < 0) {
                rejectAndClose(socket, 400, QStringLiteral("Content-Length が読めません"));
                return;
            }
        } else if (request.method == "POST") {
            rejectAndClose(socket, 411, QStringLiteral("Content-Length が必要です"));
            return;
        }
        if (contentLength > MaxBodyBytes) {
            rejectAndClose(socket, 413, QStringLiteral("本文が大きすぎます"));
            return;
        }
        const qint64 total = headerEnd + 4 + contentLength;
        if (buffer.size() < total) {
            if (request.headers.value("expect").toLower() == "100-continue" && !m_continueSent.contains(socket)) {
                m_continueSent.insert(socket);
                socket->write("HTTP/1.1 100 Continue\r\n\r\n");
            }
            return;
        }
        request.body = buffer.mid(headerEnd + 4, int(contentLength));
        buffer.remove(0, int(total));
        m_continueSent.remove(socket);
        const bool keepAlive = request.headers.value("connection").toLower() != "close";
        dispatch(socket, request, keepAlive);
    }
}

bool McpHttpServer::authorized(const HttpRequest &request) const
{
    if (request.duplicateHeaders.contains("authorization")) {
        return false; // Authorization が2つあると、どちらを見るかが食い違いうる。認証しない
    }
    const QByteArray value = request.headers.value("authorization");
    if (value.size() < 8 || value.left(7).toLower() != "bearer ") {
        return false;
    }
    return !m_token.isEmpty() && constantTimeEquals(value.mid(7).trimmed(), m_token);
}

bool McpHttpServer::hostAllowed(const HttpRequest &request) const
{
    // DNS リバインディング対策: 自分宛て以外の Host と、ブラウザが付ける Origin は受け付けない
    if (request.headers.contains("origin")) {
        return false;
    }
    QByteArray host = request.headers.value("host").toLower();
    if (host.isEmpty()) {
        return true; // HTTP/1.0 相当。待ち受けは 127.0.0.1 だけなので許す
    }
    const int colon = int(host.lastIndexOf(':'));
    if (colon > 0 && host.indexOf(']') < colon) {
        host.truncate(colon);
    }
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

void McpHttpServer::dispatch(QTcpSocket *socket, const HttpRequest &request, bool keepAlive)
{
    auto respondNow = [this, socket, keepAlive](int status, const QString &message, const QByteArray &wwwAuthenticate = QByteArray()) {
        HttpReply reply;
        reply.status = status;
        QJsonObject error;
        error.insert(QStringLiteral("error"), message);
        reply.body = QJsonDocument(error).toJson(QJsonDocument::Compact);
        if (!wwwAuthenticate.isEmpty()) {
            reply.headers.append({QByteArrayLiteral("WWW-Authenticate"), wwwAuthenticate});
        }
        writeReply(socket, reply, keepAlive);
        if (!keepAlive) {
            socket->disconnectFromHost();
        }
    };

    if (!hostAllowed(request)) {
        respondNow(403, QStringLiteral("この Host / Origin からは受け付けません"));
        return;
    }
    if (!authorized(request)) {
        // トークンの値は応答にもログにも出さない
        respondNow(401, QStringLiteral("認証に失敗しました。トークンファイルを読み直してください"), QByteArrayLiteral("Bearer"));
        return;
    }
    if (request.path != "/mcp") {
        respondNow(404, QStringLiteral("パスは /mcp です"));
        return;
    }
    if (request.method != "POST" && request.method != "DELETE") {
        HttpReply reply;
        reply.status = 405;
        reply.headers.append({QByteArrayLiteral("Allow"), QByteArrayLiteral("POST, DELETE")});
        QJsonObject error;
        error.insert(QStringLiteral("error"), QStringLiteral("この窓口は SSE を使いません。POST で要求を送ってください"));
        reply.body = QJsonDocument(error).toJson(QJsonDocument::Compact);
        writeReply(socket, reply, keepAlive);
        if (!keepAlive) {
            socket->disconnectFromHost();
        }
        return;
    }
    if (!m_handler) {
        respondNow(501, QStringLiteral("窓口が準備できていません"));
        return;
    }

    m_busy.insert(socket);
    disarmIdle(socket); // ツールの実行を待っている間は、アイドルとして切らない
    auto answered = std::make_shared<bool>(false);
    QPointer<QTcpSocket> guard(socket);
    HttpResponder responder = [this, guard, keepAlive, answered](const HttpReply &reply) {
        if (*answered) {
            return;
        }
        *answered = true;
        if (!guard) {
            return; // 待っている間に接続が切れた
        }
        writeReply(guard.data(), reply, keepAlive);
        m_busy.remove(guard.data());
        armIdle(guard.data());
        if (!keepAlive) {
            guard->disconnectFromHost();
        } else {
            QTimer::singleShot(0, this, [this, guard]() {
                if (guard && m_buffers.contains(guard.data())) {
                    process(guard.data());
                }
            });
        }
    };
    m_handler(request, responder);
}

void McpHttpServer::writeReply(QTcpSocket *socket, const HttpReply &reply, bool keepAlive)
{
    if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    QByteArray out;
    out.reserve(reply.body.size() + 256);
    out += "HTTP/1.1 " + QByteArray::number(reply.status) + ' ' + statusText(reply.status) + "\r\n";
    if (!reply.body.isEmpty()) {
        out += "Content-Type: " + reply.contentType + "\r\n";
    }
    out += "Content-Length: " + QByteArray::number(reply.body.size()) + "\r\n";
    out += keepAlive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    for (const auto &header : reply.headers) {
        out += header.first + ": " + header.second + "\r\n";
    }
    out += "\r\n";
    out += reply.body;
    socket->write(out);
}

} // namespace AiControl
