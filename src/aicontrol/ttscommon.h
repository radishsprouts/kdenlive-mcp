/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "toolcore.h"
#include "voicevoxclient.h"

#include "definitions.h"
#include "undohelper.hpp"

#include <QList>
#include <QMap>
#include <QStringList>
#include <functional>
#include <memory>

/** @file
 * 読み上げ（tools_tts.cpp）と立ち絵（tools_portrait.cpp）が共有する部品。
 */

namespace AiControl {

void registerTtsTools(ToolRegistry &registry);
void registerPortraitTools(ToolRegistry &registry);

/** portrait_register で登録した立ち絵 */
struct PortraitSpec
{
    QString name;                         // キャラクター名（話者のキャラクター名と同じ。例: ずんだもん）
    QString side{QStringLiteral("left")}; // left / right
    double heightRatio{0.4};              // 画面の高さに対する割合
    int width{0};                         // 差分の PNG の大きさ（全差分で同じ）
    int height{0};
    QMap<QString, QString> parts; // closed / open / a i u e o / blink → PNG のパス
    /** 表情名 → その表情の差分（closed / open は必須、a i u e o / blink は任意）。表情の絵が無い行は parts の絵のまま */
    QMap<QString, QMap<QString, QString>> expressions;
};

/** プロジェクトに登録した立ち絵（キャラクター名 → 設定） */
QMap<QString, PortraitSpec> loadPortraits();

/** ビンへの読み込みの結果 */
struct ImportResult
{
    QMap<QString, QString> binIds; // ファイルのパス → bin_id
    QStringList failed;            // 読み込めなかったパス
    bool created{false};           // 新しくビンへ足したものがあるか
    bool timedOut{false};
    Fun undo;
    Fun redo;
};

/**
 * ファイルをビンへ読み込み、全部が使える状態（ready）になってから done を呼ぶ。同じパスの素材が既にビンにあれば、それを使う。
 * 新しく足した分の undo / redo は結果に持つので、呼び出し側が undo のマクロの中で pushUndo する。
 */
void importFiles(const QStringList &paths, std::function<void(std::shared_ptr<ImportResult>)> done);

/** タイムラインに置いた読み上げの 1 行（立ち絵の口パクの元） */
struct PlacedLine
{
    QString character;
    int startFrame{0}; // 音声のクリップの始まり（タイムラインのフレーム）
    int endFrame{0};   // 音声のクリップの終わり（含まない）
    Voicevox::MoraTimeline timeline;
    QString expression;      // 表情名（空は既定の絵）。この行の頭から次の行の頭まで保つ。登録の無い表情は既定の絵のまま
    double bounceScale{1.0}; // 話し始めの跳ねの倍率。1 が既定、0 は跳ねない、負は沈む
    int portrait{0};         // 0 指定なし / 1 この行の間は立ち絵を出さない / 2 この行の間は（区間の「隠す」があっても）出す
};

/** 立ち絵を出し入れする時刻（行をまたぐ区間を表す。台本の「[立ち絵] 隠す / 出す」） */
struct PortraitEvent
{
    int frame{0};      // タイムラインのフレーム
    QString character; // 空なら全員
    bool hide{true};   // true で隠す、false で出す
};

struct PortraitOptions
{
    double bounceHeight{0.02}; // 跳ねる高さ（画面の高さに対する割合）。仮の値
    double bounceSeconds{0.2}; // 跳ねる長さ（秒）。仮の値
    double blinkInterval{4.0}; // 目パチの間隔（秒）。仮の値
    int blinkFrames{3};        // 目を閉じているフレーム数。仮の値
    bool dimInactive{false};   // 話していない側を暗くする
    double dimLevel{0.7};      // 暗くした時の明るさ（1 が元）。仮の値
    QJsonObject trackMap;      // キャラクター名 → {base, mouth}（既存のトラックを使う時）
    QList<PortraitEvent> events; // 出し入れ（時刻順でなくてよい。同じ時刻は並びの順）
};

/**
 * 立ち絵（口を閉じた絵の全長のクリップ＋口パク・目パチのクリップ）を並べ、話し始めに跳ねさせる。
 * undo のマクロは呼び出し側が持つ。binIds は、立ち絵の PNG のパス → bin_id。
 */
ToolResult buildPortraits(const QList<PlacedLine> &lines, const QMap<QString, QString> &binIds, const PortraitOptions &options, QJsonObject &info);

/** 立ち絵の PNG のパス（既定の差分すべてと、expressions に挙げた表情の差分。登録の無い表情は無視する） */
QStringList portraitFiles(const PortraitSpec &spec, const QStringList &expressions = QStringList());

} // namespace AiControl
