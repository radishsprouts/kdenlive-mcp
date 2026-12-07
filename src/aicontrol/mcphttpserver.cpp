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
constexpr int MaxConnections = 8;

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
}

void McpHttpServer::onNewConnection()
{
    while (m_server.hasPendingConnections()) {
        QTcpSocket *socket = m_server.nextPendingConnection();
        if (m_buffers.size() >= MaxConnections) {
            socket->abort();
            socket->deleteLater();
            continue;
        }
        socket->setParent(this);
        m_buffers.insert(socket, QByteArray());
        connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
            m_buffers[socket].append(socket->readAll());
            process(socket);
        });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
            m_buffers.remove(socket);
            m_busy.remove(socket);
            m_continueSent.remove(socket);
            socket->deleteLater();
        });
    }
}

void McpHttpServer::rejectAndClose(QTcpSocket *socket, int status, const QString &message)
{
    HttpReply reply;
    reply.status = status;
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
            request.headers.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
        }
        if (request.headers.contains("transfer-encoding")) {
            rejectAndClose(socket, 501, QStringLiteral("Transfer-Encoding には対応していません。Content-Length を使ってください"));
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
