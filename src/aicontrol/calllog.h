/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "toolcore.h"

#include <QJsonObject>
#include <QString>

/** @file
 * 窓口が実行した呼び出しを、1 行ずつファイル（JSON Lines）へ残す。Kdenlive が落ちた時に、何をしている時に落ちたかを
 * 中継サーバーの app_status が読む（relay の AppCrashReport）。
 *   - 置き場所は、トークンの置き場所の隣の app-calls/。名前はトークンと同じ app-<名前>-<ポート> に .jsonl
 *   - 起動のたびに前の回を <名前>.prev.jsonl へ移し、新しく始める
 *   - 行の種類（event）: start（起動。pid）/ call（実行の開始。n・tool・args）/ inner（batch の中のツール）/
 *     done（返事をした。n・ms・error）/ quit（終了の手順に入った。これが無ければ途中で落ちたか強制終了された）
 */
namespace AiControl::CallLog {

/** 記録を始める。前の回の記録は .prev.jsonl へ移す。書けなければ、警告を出して記録なしで続ける */
void open(const QString &tokenDir, const QString &appName, int port);

/** 呼び出しの開始を書き、返事をした時に done を書く包みを返す */
ToolReply track(const QString &tool, const QJsonObject &args, ToolReply reply);

/** batch の中の 1 件の開始を書く */
void inner(const QString &tool, const QJsonObject &args);

/** 正常な終了の印を書いて閉じる。2 回目以降は何もしない */
void close();

} // namespace AiControl::CallLog
