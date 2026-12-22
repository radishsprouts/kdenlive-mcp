/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "aicontrolserver.h"

#include "calllog.h"
#include "mcpdispatcher.h"
#include "mcphttpserver.h"
#include "relaytoken.h"
#include "toolcore.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>

namespace AiControl {

namespace {
constexpr int DefaultPort = 8767;
const QString AppName = QStringLiteral("kdenlive");
} // namespace

AiControlServer::AiControlServer(QObject *parent)
    : QObject(parent)
{
    if (qEnvironmentVariable("KDENLIVE_AI_CONTROL").trimmed() == QLatin1String("0")) {
        qInfo() << "[ai-control] KDENLIVE_AI_CONTROL=0 のため、AI 制御の窓口を作りません";
        return;
    }

    int port = DefaultPort;
    const QString portText = qEnvironmentVariable("KDENLIVE_AI_CONTROL_PORT").trimmed();
    if (!portText.isEmpty()) {
        bool ok = false;
        const int value = portText.toInt(&ok);
        if (ok && value > 0 && value < 65536) {
            port = value;
        } else {
            qWarning() << "[ai-control] KDENLIVE_AI_CONTROL_PORT の値が使えません。既定の" << DefaultPort << "を使います";
        }
    }
    m_port = port;
    ServerInfo &info = serverInfo();
    info.port = port;

    cleanupAiTemp();
    connectLoadingProgress();

    const QString token = RelayToken::generate();
    m_http = new McpHttpServer(token, this);
    m_dispatcher = new McpDispatcher(this);
    m_http->setHandler([this](const HttpRequest &request, HttpResponder respond) { m_dispatcher->handle(request, std::move(respond)); });

    if (!m_http->listen(quint16(port))) {
        info.message = QStringLiteral("ポート %1 で待ち受けられません（%2）。ほかの Kdenlive が使用中の可能性があります").arg(port).arg(m_http->errorString());
        qWarning().noquote() << "[ai-control]" << info.message << "。AI 制御の窓口を作りません";
        delete m_http;
        m_http = nullptr;
        delete m_dispatcher;
        m_dispatcher = nullptr;
        return;
    }

    m_tokenDir = RelayToken::defaultDir();
    QString error;
    if (!RelayToken::write(m_tokenDir, AppName, port, token, &error)) {
        info.message = QStringLiteral("トークンファイルを書けませんでした: %1").arg(error);
        qWarning().noquote() << "[ai-control]" << info.message << "。AI 制御の窓口を閉じます";
        m_http->close();
        delete m_http;
        m_http = nullptr;
        delete m_dispatcher;
        m_dispatcher = nullptr;
        return;
    }
    m_tokenWritten = true;
    m_listening = true;
    CallLog::open(m_tokenDir, AppName, port);
    info.listening = true;
    info.tokenFile = QDir(m_tokenDir).absoluteFilePath(RelayToken::fileName(AppName, port));
    qInfo().noquote()
        << QStringLiteral("[ai-control] AI 制御の窓口を開きました: http://127.0.0.1:%1/mcp（トークンファイル: %2）").arg(port).arg(info.tokenFile);

    // 異常終了を除き、終了時にトークンファイルを消す
    connect(qApp, &QCoreApplication::aboutToQuit, this, &AiControlServer::cleanup);
}

AiControlServer::~AiControlServer()
{
    cleanup();
}

void AiControlServer::cleanup()
{
    CallLog::close();
    if (m_tokenWritten) {
        RelayToken::remove(m_tokenDir, AppName, m_port);
        m_tokenWritten = false;
    }
    if (m_http) {
        m_http->close();
    }
    m_listening = false;
    serverInfo().listening = false;
}

} // namespace AiControl
