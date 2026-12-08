/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>
#include <functional>

/** @file
 * VOICEVOX のエンジン（HTTP）の窓口側の部品。
 * - エンジンの起動・GPU で動いているかの判定・停止（窓口が起動したものだけ止める）
 * - HTTP は QNetworkAccessManager で非同期に行う（GUI のスレッドを止めない）
 * - audio_query の結果から、モーラ（口パクの単位）の時刻を求める式
 */

namespace AiControl {
namespace Voicevox {

/** 失敗の符号（GPU で動いていない時） */
inline const QString NotOnGpu = QStringLiteral("NOT_ON_GPU");

/** 1 モーラ（子音＋母音。口パクの単位） */
struct Mora
{
    QString text;
    QString vowel;      // a i u e o（無声化は A I U E O）・N・cl・pau
    double start{0};    // 音声の先頭からの秒（子音があれば子音の始まり）
    double end{0};      // 母音の終わり（秒）
    bool closed{false}; // pau・N・cl は口を閉じる
};

struct MoraTimeline
{
    QVector<Mora> moras;
    int totalFrames{0};  // 256 サンプル単位のフレーム数（24000Hz）
    double seconds{0};   // totalFrames × 256 / 24000
    int upspeakMoras{0}; // 疑問文で、エンジンが合成の時に足す語尾の上げ（0.15 秒のモーラ）の数
};

/**
 * audio_query の結果（speedScale・prePhonemeLength 等を設定済みのもの）から、モーラの時刻を求める。
 * 音素の長さは、1 つずつ round(長さ / speedScale × 93.75) フレームに丸めて足す（丸めないと最大 0.06 秒ずれる）。
 * 疑問文（is_interrogative）で、最後のモーラの pitch が 0 でない時は、エンジンが 0.15 秒の母音を足すので同じく数える。
 */
MoraTimeline moraTimeline(const QJsonObject &query);

/** wav の長さ（秒）。読めなければ -1 */
double wavSeconds(const QByteArray &wav, int *sampleRate = nullptr);

struct VoiceParams
{
    double speed{1.0};
    double pitch{0.0};
    double intonation{1.0};
    double volume{1.0};
    double preSilence{0.1};
    double postSilence{0.1};
};

struct EngineInfo
{
    bool ok{false};
    QString code;    // 失敗の符号（NOT_READY / NOT_ON_GPU）
    QString message; // 失敗の理由（日本語）
    QJsonObject extra;
    QString version;
    bool startedByUs{false}; // 窓口が起動したエンジンか
    QString gpuName;         // 窓口が起動したエンジンで、ログから確かめた GPU の名前
    bool gpuVerified{false}; // GPU で動いていると確かめられたか（利用者のアプリのエンジンは確かめられない）
    QJsonObject toJson() const;
};

struct Reply
{
    bool ok{false};
    int status{0};
    QByteArray body;
    QString error;
};

QString baseUrl();
QString enginePath();

/** エンジンを使える状態にする。答えていれば何もしない。起動した時は GPU で動いているかを確かめ、違えば止めて NOT_ON_GPU */
void ensureEngine(std::function<void(const EngineInfo &)> done);

/** HTTP の要求（method は GET か POST）。pathAndQuery はパーセントエンコード済みの `/audio_query?text=...` の形 */
void request(const QByteArray &method, const QString &pathAndQuery, const QByteArray &body, std::function<void(const Reply &)> done);

/** 文字列を URL のクエリへ入れる形にする */
QString encodeQuery(const QString &text);

/** 窓口が起動したエンジンを止める（無ければ何もしない）。止めたら true */
bool stopOwnedEngine();

/** 最後に使った時刻を更新する（10 分使われなければエンジンを止める） */
void touchIdle();

} // namespace Voicevox
} // namespace AiControl
