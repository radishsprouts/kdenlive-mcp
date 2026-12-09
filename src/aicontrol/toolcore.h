/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <climits>
#include <functional>
#include <optional>

/** @file
 * AI 制御の窓口（MCP サーバー）で使うツールの共通部品。
 * ツールの定義（ToolDef）・結果（ToolResult）・JSON Schema の組み立て・時刻の引数の読み取りを持つ。
 */

class QPushButton;
class QWidget;

namespace AiControl {

/** 失敗の符号。structuredContent の code に入る */
namespace Code {
inline const QString NoProject = QStringLiteral("NO_PROJECT");
inline const QString DialogOpen = QStringLiteral("DIALOG_OPEN");
/** 読み込み中など、待てば終わる状態。少し待って同じ呼び出しをやり直す（利用者の操作は要らない） */
inline const QString Busy = QStringLiteral("BUSY");
inline const QString NotFound = QStringLiteral("NOT_FOUND");
inline const QString Failed = QStringLiteral("FAILED");
inline const QString NotReady = QStringLiteral("NOT_READY");
inline const QString Unsaved = QStringLiteral("UNSAVED");
inline const QString BadArgument = QStringLiteral("BAD_ARGUMENT");
} // namespace Code

/** ツール1回の結果。失敗は JSON-RPC のエラーではなく isError の結果として返す（AI が読んで次の手を決められるように日本語で書く） */
struct ToolResult
{
    bool isError{false};
    QString summary;         // 人が読む一行（任意）
    QJsonObject data;        // structuredContent
    QJsonArray extraContent; // content へ追加する要素（画像など）

    static ToolResult ok(const QJsonObject &data = QJsonObject(), const QString &summary = QString());
    static ToolResult fail(const QString &code, const QString &message, const QJsonObject &extra = QJsonObject());
    /** MCP の tools/call の result */
    QJsonObject toMcp() const;
};

using ToolReply = std::function<void(const ToolResult &)>;
using SyncHandler = std::function<ToolResult(const QJsonObject &)>;
using AsyncHandler = std::function<void(const QJsonObject &, ToolReply)>;

struct ToolDef
{
    QString name;
    QString description;
    QJsonObject inputSchema;
    /** 読むだけ（GUI の状態とプロジェクトを変えない）。ダイアログが開いていても答え、undo のマクロで包まない。MCP の readOnlyHint
     * はこれだけでは決まらない（sideEffects 参照） */
    bool readOnly{false};
    /** ファイルを書く・ジョブを始める／止める・外部プロセスを起こすなど、環境を変える。readOnly でも MCP の readOnlyHint は false になる */
    bool sideEffects{false};
    /** 読むだけだが、アプリ内部の状態を一時的に触る（フレームの描画など）。ダイアログが開いている間は DIALOG_OPEN にする */
    bool blockedByDialog{false};
    /** プロジェクトが開かれていないと NO_PROJECT を返す */
    bool needsProject{true};
    /** 編集ツール。1回の呼び出しが undo 1回（題名は「AI: 」+ undoTitle）になるようマクロで包む */
    bool edits{false};
    QString undoTitle;
    /** ダイアログを出しうる既存の関数を呼ぶ。次のイベントで実行し、300ms 後にダイアログが開いていれば DIALOG_OPEN で答える */
    bool mayOpenDialog{false};
    SyncHandler sync;
    AsyncHandler async;
};

class ToolRegistry
{
public:
    static ToolRegistry &instance();
    void add(ToolDef def);
    const ToolDef *find(const QString &name) const;
    const QList<ToolDef> &all() const { return m_tools; }
    QJsonArray toolsListJson() const;

private:
    QList<ToolDef> m_tools;
    QHash<QString, int> m_index;
};

/** 全ツールを登録する（初回の1回だけ） */
void registerAllTools(ToolRegistry &registry);
void registerProjectTools(ToolRegistry &registry);
void registerBinTools(ToolRegistry &registry);
void registerTimelineTools(ToolRegistry &registry);
void registerTitleTools(ToolRegistry &registry);
void registerTransitionTools(ToolRegistry &registry);
void registerEffectTools(ToolRegistry &registry);
void registerSubtitleTools(ToolRegistry &registry);
void registerFrameTools(ToolRegistry &registry);
void registerRenderTools(ToolRegistry &registry);
void registerQcTools(ToolRegistry &registry);
void registerAnalysisTools(ToolRegistry &registry);
void registerExtraTimelineTools(ToolRegistry &registry);
void registerExtraProjectTools(ToolRegistry &registry);
void registerExtraBinTools(ToolRegistry &registry);
void registerExtraTransitionTools(ToolRegistry &registry);
void registerExtraEffectTools(ToolRegistry &registry);
void registerExtraMarkerTools(ToolRegistry &registry);
void registerExtraSubtitleTools(ToolRegistry &registry);
void registerExtraMediaTools(ToolRegistry &registry);
void registerExtraMiscTools(ToolRegistry &registry);

/** ffmpeg / ffprobe の実行ファイル。設定のパス → Kdenlive の隣 → PATH の順に探す。見つからなければ空 */
QString findMediaTool(const QString &configured, const QString &name);

/** 素材ファイルを ffprobe で調べた結果（contact_sheet の path 指定が使う） */
struct MediaProbeInfo
{
    bool ok{false};
    QString error;
    double duration{0};
    bool hasVideo{false};
    bool hasAudio{false};
    int displayWidth{0}; // 回転を考えた表示の大きさ（映像が無ければ 0）
    int displayHeight{0};
};
/** ffprobe で素材ファイルを調べる（別のプロセス。GUI は止まらない）。done は GUI のスレッドで呼ばれる */
void probeMedia(const QString &path, std::function<void(const MediaProbeInfo &)> done);
/** path か bin_id（プロジェクトのビンのクリップ）から素材のフルパスを決める。決められなければ fail を入れて false */
bool resolveMediaPath(const QJsonObject &args, QString &path, ToolResult &fail);

/** プロジェクトの読み込みの進み具合（kdenlive_status の project.loading_progress）。読み込み中でなければ空のオブジェクト */
QJsonObject loadingProgressJson();
/** 読み込みで今読んでいる素材の名前を記録する（bin/projectitemmodel.cpp の読み込みの繰り返しから呼ぶ） */
void setLoadingCurrentItem(const QString &name);
/** 読み込みの進み具合の記録を始める（窓口の起動時に 1 回。Core のシグナルへつなぐ） */
void connectLoadingProgress();

/**
 * 素材の解析ジョブ（analyze_silence / analyze_speech / analyze_scenes / analyze_loudness / transcribe）を開始し、
 * wait_seconds まで待って reply を呼ぶ。終わらなければ job_id と進み具合を返す（analysis_wait で待つ）。
 * audio_duck が内部で analyze_speech を使うために公開している。
 */
void runAnalysisJob(const QString &kind, const QJsonObject &args, ToolReply reply);

// ---- JSON Schema の組み立て ----
namespace Schema {
QJsonObject str(const QString &description);
QJsonObject num(const QString &description);
QJsonObject integer(const QString &description);
/** 範囲つきの整数。範囲の外は、ツールを呼ぶ前に BAD_ARGUMENT にする（validateArguments） */
QJsonObject integerRange(const QString &description, int minimum, int maximum = INT_MAX);
QJsonObject boolean(const QString &description);
QJsonObject enumStr(const QStringList &values, const QString &description);
QJsonObject array(const QJsonObject &items, const QString &description);
QJsonObject any(const QString &description);
QJsonObject object(const QJsonObject &properties, const QStringList &required = QStringList(), const QString &description = QString());
} // namespace Schema

// ---- 引数の読み取り ----

/** 時刻の引数。`<key>`（秒。数値か "00:01:02.5" の文字列）か `<key>_frame`（フレーム）のどちらでも受ける */
struct TimeArg
{
    bool present{false};
    int frames{0};
    QString error;
    bool valid() const { return error.isEmpty(); }
};
TimeArg readTime(const QJsonObject &args, const QString &key);
/** `<key>` と `<key>_frame` の2つのキーを出力へ足す */
void putTime(QJsonObject &object, const QString &key, int frames);
/** 「秒」の文字列表記（00:00:01.500） */
QString timecode(int frames);

/**
 * 引数を、ツールの inputSchema に照らして確かめる（ツールを呼ぶ前に、dispatcher と batch が呼ぶ）。
 * ・schema に無い名前の引数（綴り違い）は BAD_ARGUMENT（owner・instance は中継サーバーが付けうるので許す）
 * ・integer の引数は、有限の整数値で、int の範囲と schema の minimum / maximum の内側であること（"abc"・1e30・nan は BAD_ARGUMENT）
 * 問題が無ければ nullopt
 */
std::optional<ToolResult> validateArguments(const ToolDef &def, const QJsonObject &args);

/** ファイル名の一部に使うと、別のフォルダへ出る・ファイル名として使えない文字（区切り・..・Windows で使えない文字・制御文字）が入っているか */
bool isUnsafeNamePart(const QString &name);

/** 文字列の引数。無ければ空 */
QString argString(const QJsonObject &args, const QString &key);
bool argBool(const QJsonObject &args, const QString &key, bool fallback = false);
int argInt(const QJsonObject &args, const QString &key, int fallback);

// ---- 窓口の状態 ----

/** 待ち受けの状態（kdenlive_status で返す。トークンの値は含まない） */
struct ServerInfo
{
    bool listening{false};
    int port{0};
    QString tokenFile; // トークンファイルのパス（値ではない）
    QString message;   // 待ち受けられなかった理由など
};
ServerInfo &serverInfo();

// ---- 一時ファイル ----

/** 一時ファイルの置き場所（%LOCALAPPDATA%\kdenlive-ai-control\tmp）。無ければ作る */
QString aiTempDir();
/** 一時フォルダの1日より古いファイルを消す（起動の時に1回。動いている間も aiTempDir() が1時間に1回消す） */
void cleanupAiTemp();

/** 書き出しが走っているか（app_quit が終了を止めるのに使う） */
bool renderJobsRunning();
/** フレームの描画作業（frame_preview・contact_sheet 等）が動いているか。動いている間は、プロジェクトを開き直す操作を断る */
bool frameJobsRunning();
/** 解析・文字起こし（analyze_* / transcribe）が動いているか */
bool analysisJobsRunning();
/** VOICEVOX の読み上げ（tts_script・tts_synthesize）が動いているか */
bool ttsJobsRunning();
/** 素材のジョブ（プロキシ・変換・切り出し・手ぶれ補正・波形など）が動いているか */
bool mediaJobsRunning();
/**
 * 動いているジョブの一覧（断る時に、理由の対象を構造化して返すのに使う）。各項目は {kind, label, target（素材の名前）, bin_id, wait_with / abort_with,
 * recreatable}。 onlyRecreatable には、一覧の全部が「止めても後で作り直せるジョブ（サムネイル・波形・キャッシュ）」だけかを入れる
 */
QJsonArray runningJobsJson(bool *onlyRecreatable = nullptr);
/** 一覧の文章（「書き出し、サムネイルの作成（clip.mp4）」のように） */
QString runningJobsText(const QJsonArray &jobs);
/** 後で作り直せる素材のジョブ（サムネイル・波形・キャッシュ）を止める。止めた数を返す */
int stopRecreatableMediaJobs();
/** 素材の読み込みなどのジョブが終わるまでイベントを回して待つ。ms 以内に終わらなければ
 * false。プロジェクトを閉じる前に呼ぶ（読み込み中のジョブは画面のスレッドの応答を待つので、待たずに閉じると固まる） */
bool waitTasksIdle(int ms);
/** 書き出しの job_id から出力先のパスを返す。無ければ空 */
QString renderJobOutput(const QString &jobId);

// ---- ツールの実行 ----

/** プロジェクトを読み込み中か（文書が無い間も含む） */
bool projectLoading();
/** プロジェクトが使える状態か。使えなければ返すべき失敗 */
std::optional<ToolResult> checkProject();
/** 開いているモーダルなダイアログ。{open, title, class} */
QJsonObject dialogInfo();
/** 開いているモーダルなダイアログのボタン（見えているもの）。dialog_respond が押す対象 */
QList<QPushButton *> dialogButtons(QWidget *dialog);
QString dialogButtonText(const QPushButton *button);
/** DIALOG_OPEN の失敗結果 */
ToolResult dialogOpenResult();
/** 同期ツールを実行する。edits なら undo のマクロ（題名「AI: …」）で包み、失敗なら取り消す。例外は FAILED にする */
ToolResult runSyncTool(const ToolDef &def, const QJsonObject &args);
/** batch から呼ぶ内側の実行。マクロは外側（batch）が持つので、ここでは作らない。同期ツールだけ */
ToolResult runInnerTool(const QString &name, const QJsonObject &args);

/**
 * undo の履歴を、1つのマクロにまとめる。commit すると履歴は1件（題名「AI: …」）になり、
 * rollback するとそこまでの変更を取り消して履歴にも残さない。何も積まれなかった時も履歴を残さない。
 */
class UndoMacro
{
public:
    explicit UndoMacro(const QString &title);
    ~UndoMacro();
    UndoMacro(const UndoMacro &) = delete;
    UndoMacro &operator=(const UndoMacro &) = delete;
    void commit();
    void rollback();

private:
    bool m_done{false};
};

} // namespace AiControl
