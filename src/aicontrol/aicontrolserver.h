/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QObject>
#include <QString>

namespace AiControl {

class McpDispatcher;
class McpHttpServer;

/**
 * 起動中の Kdenlive 自身が MCP サーバー（Streamable HTTP）として待ち受ける窓口。
 * MCP-DebugBridge の中継サーバー（--target kdenlive）がここへつなぐ。画面には何も足さない。
 *
 *   - 待ち受けは 127.0.0.1 だけ。既定のポートは 8767（環境変数 KDENLIVE_AI_CONTROL_PORT で変えられる）
 *   - 環境変数 KDENLIVE_AI_CONTROL=0 を付けて起動すると、窓口を作らない
 *   - 起動のたびに乱数のトークンを作り、中継サーバーのトークンの置き場所へ書く。終了時にファイルを消す
 *   - ポートが使用中（2つ目の Kdenlive など）なら窓口を作らず、理由をログに出す
 */
class AiControlServer : public QObject
{
    Q_OBJECT
public:
    explicit AiControlServer(QObject *parent = nullptr);
    ~AiControlServer() override;

    bool isListening() const { return m_listening; }

private:
    void cleanup();

    McpHttpServer *m_http{nullptr};
    McpDispatcher *m_dispatcher{nullptr};
    QString m_tokenDir;
    int m_port{0};
    bool m_tokenWritten{false};
    bool m_listening{false};
};

} // namespace AiControl
