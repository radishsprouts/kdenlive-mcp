/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "calllog.h"

#include "relaytoken.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>

namespace AiControl::CallLog {

namespace {
constexpr int MaxArgsChars = 300;
constexpr qint64 MaxFileBytes = 4 * 1024 * 1024;

QFile &file()
{
    static QFile f;
    return f;
}

int &counter()
{
    static int n = 0;
    return n;
}

void write(const QString &event, QJsonObject line)
{
    if (!file().isOpen()) {
        return;
    }
    line.insert(QStringLiteral("event"), event);
    line.insert(QStringLiteral("at"), QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
    // Unbuffered で開いているので、この直後に落ちても OS の側に残る
    file().write(QJsonDocument(line).toJson(QJsonDocument::Compact) + '\n');
}

void writeStart()
{
    write(QStringLiteral("start"), {{QStringLiteral("pid"), QCoreApplication::applicationPid()}});
}

QString shortArgs(const QJsonObject &args)
{
    const QString text = QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact));
    return text.size() > MaxArgsChars ? text.left(MaxArgsChars) + QStringLiteral("…") : text;
}

/** 大きくなりすぎたら、始めから書き直す（落ちた時に要るのは最後の数件だけ） */
void limitSize()
{
    if (file().isOpen() && file().size() > MaxFileBytes) {
        file().resize(0);
        file().seek(0);
        writeStart();
    }
}
} // namespace

void open(const QString &tokenDir, const QString &appName, int port)
{
    const QString base = QFileInfo(RelayToken::fileName(appName, port)).completeBaseName();
    const QDir dir(QDir::cleanPath(tokenDir + QStringLiteral("/../app-calls")));
    const QString path = dir.absoluteFilePath(base + QStringLiteral(".jsonl"));
    const QString previous = dir.absoluteFilePath(base + QStringLiteral(".prev.jsonl"));
    dir.mkpath(QStringLiteral("."));
    if (QFile::exists(path)) {
        QFile::remove(previous);
        QFile::rename(path, previous);
    }
    file().setFileName(path);
    if (!file().open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Unbuffered)) {
        qWarning().noquote() << "[ai-control] 呼び出しの記録を書けません:" << path << file().errorString();
        return;
    }
    writeStart();
}

ToolReply track(const QString &tool, const QJsonObject &args, ToolReply reply)
{
    if (!file().isOpen()) {
        return reply;
    }
    limitSize();
    const int n = ++counter();
    write(QStringLiteral("call"), {{QStringLiteral("n"), n}, {QStringLiteral("tool"), tool}, {QStringLiteral("args"), shortArgs(args)}});
    QElapsedTimer timer;
    timer.start();
    return [n, timer, reply = std::move(reply)](const ToolResult &result) {
        QJsonObject line{{QStringLiteral("n"), n}, {QStringLiteral("ms"), timer.elapsed()}};
        if (result.isError) {
            line.insert(QStringLiteral("error"), result.data.value(QStringLiteral("code")));
        }
        write(QStringLiteral("done"), line);
        reply(result);
    };
}

void inner(const QString &tool, const QJsonObject &args)
{
    write(QStringLiteral("inner"), {{QStringLiteral("tool"), tool}, {QStringLiteral("args"), shortArgs(args)}});
}

void close()
{
    if (file().isOpen()) {
        write(QStringLiteral("quit"), QJsonObject());
        file().close();
    }
}

} // namespace AiControl::CallLog
