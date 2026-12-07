/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QString>

/** @file
 * MCP-DebugBridge の中継サーバーが読む、使い捨てトークンのファイルを書く・消す。
 * 取り決め（中継サーバーの core の RelayTokenFile / relay の TokenFiles に合わせる）:
 *   - ファイル名は app-<名前>-<ポート>.token（名前は [A-Za-z0-9_-]{1,32}）
 *   - 置き場所は %USERPROFILE%\.mcp-debugbridge\tokens（環境変数 KDENLIVE_AI_TOKEN_DIR で変えられる）
 *   - 中身は平文のトークン1行だけ（改行なし）。所有者だけが読めるようにする
 *   - トークンの値は、ログにも応答にも出さない
 */
namespace AiControl::RelayToken {

/** 32バイトの乱数を16進文字列（64字）にしたトークン */
QString generate();
/** トークンの置き場所 */
QString defaultDir();
/** app-<名前>-<ポート>.token */
QString fileName(const QString &appName, int port);
/** トークンを書く。所有者だけに権限を絞れなかった時は、値を書かずに false（理由は error。値は含まない） */
bool write(const QString &dir, const QString &appName, int port, const QString &token, QString *error);
/** ファイルを消す。無くてもよい */
void remove(const QString &dir, const QString &appName, int port);

} // namespace AiControl::RelayToken
