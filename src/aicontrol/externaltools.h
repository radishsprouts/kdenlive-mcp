/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QString>

/** @file
 * AI 制御の窓口が使う、Kdenlive の外の道具（whisper.cpp・VOICEVOX・口調の表）の置き場所を決める。
 *
 * 探す順: 環境変数 → 配布物（インストール先の mcp フォルダ）→ 利用者のフォルダ（%LOCALAPPDATA%/Kdenlive-MCP）
 * → 標準のインストール先。どこにも無ければ、利用者が置くべき場所を返す（失敗の文にそのまま出す）。
 */
namespace AiControl {
namespace ExternalTools {

/** 文字起こしの実行ファイル（KDENLIVE_AI_WHISPER_CLI） */
QString whisperCli();
/** 文字起こしのモデル（KDENLIVE_AI_WHISPER_MODEL） */
QString whisperModel();
/** VOICEVOX のエンジン run.exe（KDENLIVE_AI_VOICEVOX_ENGINE。フォルダも可） */
QString voicevoxEngine();
/** VOICEVOX のキャラクターの口調の表（KDENLIVE_AI_VOICEVOX_CHARACTERS） */
QString voicevoxCharacters();

} // namespace ExternalTools
} // namespace AiControl
