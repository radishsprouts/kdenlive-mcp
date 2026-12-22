/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 読み上げのツール: tts_speakers / tts_synthesize / tts_script / tts_wait
 *
 * VOICEVOX のエンジンを HTTP で呼ぶ（voicevoxclient.cpp）。合成は GPU だけで行う（GPU で動いていなければ NOT_ON_GPU）。
 * - 音声は、プロジェクトのフォルダの ai-tts/ に、文・話者・パラメーターのハッシュの名前で置く。同じ条件の 2 回目は作り直さない
 *   （モーラの時刻も同じ名前の .json に保存するので、2 回目はエンジンの合成が要らない）
 * - tts_script は長い処理。job_id と wait_seconds の仕組みで動かし、終わったらタイムラインへ並べる所までを undo 1 回のマクロで行う
 * - 並べた後の立ち絵の口パクは tools_portrait.cpp（buildPortraits）
 */

#include "ttscommon.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <memory>

namespace AiControl {

namespace {

using Voicevox::EngineInfo;
using Voicevox::MoraTimeline;
using Voicevox::Reply;
using Voicevox::VoiceParams;

constexpr int MaxWaitSeconds = 540;
constexpr int CacheVersion = 1;
constexpr int MaxLines = 500;

// ---- 話者 ----

struct Style
{
    QString name;
    int id{0};
};

struct Character
{
    QString name;
    QList<Style> styles;
};

QList<Character> &characterCache()
{
    static QList<Character> cache;
    return cache;
}

bool parseCharacters(const QByteArray &body, QList<Character> &out)
{
    const QJsonDocument doc = QJsonDocument::fromJson(body);
    if (!doc.isArray()) {
        return false;
    }
    out.clear();
    for (const QJsonValue &v : doc.array()) {
        const QJsonObject o = v.toObject();
        Character c;
        c.name = o.value(QStringLiteral("name")).toString();
        for (const QJsonValue &sv : o.value(QStringLiteral("styles")).toArray()) {
            const QJsonObject so = sv.toObject();
            c.styles.append({so.value(QStringLiteral("name")).toString(), so.value(QStringLiteral("id")).toInt()});
        }
        if (!c.name.isEmpty() && !c.styles.isEmpty()) {
            out.append(c);
        }
    }
    return !out.isEmpty();
}

/** 話者の指定（id・「ずんだもん」・「ずんだもん/あまあま」）を id・キャラクター名・スタイル名にする */
bool resolveSpeaker(const QList<Character> &characters, const QJsonValue &spec, int &id, QString &character, QString &style, QString &error)
{
    auto defaultStyle = [](const Character &c) -> const Style & {
        for (const Style &s : c.styles) {
            if (s.name == QLatin1String("ノーマル")) {
                return s;
            }
        }
        return c.styles.first();
    };
    int wanted = -1;
    if (spec.isDouble()) {
        wanted = int(std::llround(spec.toDouble()));
    } else if (spec.isString()) {
        bool isNumber = false;
        const int n = spec.toString().trimmed().toInt(&isNumber);
        if (isNumber) {
            wanted = n;
        }
    }
    if (wanted >= 0) {
        for (const Character &c : characters) {
            for (const Style &s : c.styles) {
                if (s.id == wanted) {
                    id = s.id;
                    character = c.name;
                    style = s.name;
                    return true;
                }
            }
        }
        error = QStringLiteral("話者 id=%1 がありません。tts_speakers で確かめてください").arg(wanted);
        return false;
    }
    const QString text = spec.toString().trimmed();
    if (text.isEmpty()) {
        error = QStringLiteral("speaker（話者。id か「ずんだもん」「ずんだもん/あまあま」の名前）を指定してください");
        return false;
    }
    // 名前そのもの → 名前/スタイル（名前に「/」が入るキャラクターもあるので、先に全部の名前と比べる）
    for (const Character &c : characters) {
        if (c.name == text) {
            const Style &s = defaultStyle(c);
            id = s.id;
            character = c.name;
            style = s.name;
            return true;
        }
    }
    for (const Character &c : characters) {
        for (const QString &sep : {QStringLiteral("/"), QStringLiteral("・"), QStringLiteral(":")}) {
            if (!text.startsWith(c.name + sep)) {
                continue;
            }
            const QString wantedStyle = text.mid(c.name.size() + sep.size()).trimmed();
            for (const Style &s : c.styles) {
                if (s.name == wantedStyle) {
                    id = s.id;
                    character = c.name;
                    style = s.name;
                    return true;
                }
            }
            QStringList styleNames;
            for (const Style &s : c.styles) {
                styleNames << s.name;
            }
            error = QStringLiteral("「%1」にスタイル「%2」はありません。使えるのは: %3").arg(c.name, wantedStyle, styleNames.join(QStringLiteral("、")));
            return false;
        }
    }
    // 名前の一部（1 つに決まる時だけ）
    QList<const Character *> hits;
    for (const Character &c : characters) {
        if (c.name.contains(text)) {
            hits << &c;
        }
    }
    if (hits.size() == 1) {
        const Style &s = defaultStyle(*hits.first());
        id = s.id;
        character = hits.first()->name;
        style = s.name;
        return true;
    }
    error = QStringLiteral("話者「%1」が見つかりません。tts_speakers で名前を確かめてください").arg(text);
    return false;
}

void loadCharacters(std::function<void(bool, const QString &)> done)
{
    if (!characterCache().isEmpty()) {
        done(true, QString());
        return;
    }
    Voicevox::request("GET", QStringLiteral("/speakers"), QByteArray(), [done](const Reply &r) {
        if (!r.ok || !parseCharacters(r.body, characterCache())) {
            characterCache().clear();
            done(false, QStringLiteral("話者の一覧を取れませんでした: %1").arg(r.error));
            return;
        }
        done(true, QString());
    });
}

// ---- 口調の表 ----

QString toneTablePath()
{
    const QString env = qEnvironmentVariable("KDENLIVE_AI_VOICEVOX_CHARACTERS");
    return env.isEmpty() ? QStringLiteral("voicevox-characters.md") : env;
}

QString normalizedName(const QString &name)
{
    QString n = name.normalized(QString::NormalizationForm_KC);
    n.remove(QRegularExpression(QStringLiteral("\\s")));
    return n;
}

/** キャラクターの口調の節（表の見出しから次の見出しまで）。表に無ければ空 */
QString toneSection(const QString &characterName, bool &tableExists)
{
    QFile file(toneTablePath());
    tableExists = file.open(QIODevice::ReadOnly);
    if (!tableExists) {
        return QString();
    }
    const QStringList lines = QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'));
    static const QRegularExpression heading(QStringLiteral("^##\\s+(.+?)（id:"));
    const QString wanted = normalizedName(characterName);
    QStringList section;
    bool inside = false;
    for (const QString &raw : lines) {
        const QString line = raw.trimmed();
        if (inside && (line.startsWith(QStringLiteral("## ")) || line.startsWith(QStringLiteral("### ")) || line == QLatin1String("---"))) {
            break;
        }
        if (!inside) {
            const QRegularExpressionMatch m = heading.match(line);
            if (m.hasMatch() && normalizedName(m.captured(1)) == wanted) {
                inside = true;
                section << line;
            }
            continue;
        }
        section << line;
    }
    return section.join(QLatin1Char('\n')).trimmed();
}

// ---- 書き出し先・キャッシュ ----

QString ttsDirectory(QString &error)
{
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc) {
        error = QStringLiteral("プロジェクトが開かれていません");
        return QString();
    }
    QString base;
    const QUrl url = doc->url();
    if (url.isValid() && url.isLocalFile() && !url.toLocalFile().isEmpty()) {
        base = QFileInfo(url.toLocalFile()).absolutePath();
    } else {
        base = doc->projectDataFolder();
    }
    if (base.isEmpty()) {
        error = QStringLiteral("プロジェクトのフォルダが分かりません。プロジェクトを保存してからもう一度呼んでください");
        return QString();
    }
    const QString dir = QDir(base).absoluteFilePath(QStringLiteral("ai-tts"));
    if (!QDir().mkpath(dir)) {
        error = QStringLiteral("音声の置き場所を作れませんでした: %1").arg(dir);
        return QString();
    }
    return dir;
}

QString cacheKey(const QString &text, int speakerId, const VoiceParams &p)
{
    QJsonObject o;
    o.insert(QStringLiteral("v"), CacheVersion);
    o.insert(QStringLiteral("text"), text);
    o.insert(QStringLiteral("speaker"), speakerId);
    o.insert(QStringLiteral("speed"), p.speed);
    o.insert(QStringLiteral("pitch"), p.pitch);
    o.insert(QStringLiteral("intonation"), p.intonation);
    o.insert(QStringLiteral("volume"), p.volume);
    o.insert(QStringLiteral("pre"), p.preSilence);
    o.insert(QStringLiteral("post"), p.postSilence);
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(o).toJson(QJsonDocument::Compact), QCryptographicHash::Sha1).toHex().left(24));
}

QJsonObject timelineToJson(const MoraTimeline &t)
{
    QJsonArray moras;
    for (const Voicevox::Mora &m : t.moras) {
        moras.append(QJsonArray{m.text, m.vowel, m.start, m.end, m.closed});
    }
    QJsonObject o;
    o.insert(QStringLiteral("moras"), moras);
    o.insert(QStringLiteral("total_frames"), t.totalFrames);
    o.insert(QStringLiteral("seconds"), t.seconds);
    o.insert(QStringLiteral("upspeak_moras"), t.upspeakMoras);
    return o;
}

MoraTimeline timelineFromJson(const QJsonObject &o)
{
    MoraTimeline t;
    for (const QJsonValue &v : o.value(QStringLiteral("moras")).toArray()) {
        const QJsonArray a = v.toArray();
        if (a.size() < 5) {
            continue;
        }
        Voicevox::Mora m;
        m.text = a.at(0).toString();
        m.vowel = a.at(1).toString();
        m.start = a.at(2).toDouble();
        m.end = a.at(3).toDouble();
        m.closed = a.at(4).toBool();
        t.moras.append(m);
    }
    t.totalFrames = o.value(QStringLiteral("total_frames")).toInt();
    t.seconds = o.value(QStringLiteral("seconds")).toDouble();
    t.upspeakMoras = o.value(QStringLiteral("upspeak_moras")).toInt();
    return t;
}

// ---- 読み上げの 1 行・オプション ----

struct LineIn
{
    QString text;
    QString subtitle; // 字幕の文字（省略は text）
    QJsonValue speaker;
    VoiceParams params;
    double pause{-1}; // この行の後の間（秒）。負なら既定の決まり
    int trackId{-1};
    QString expression;      // 立ち絵の表情名（空は既定の絵）
    double bounceScale{1.0}; // 話し始めの跳ねの倍率（1 が既定、0 は跳ねない、負は沈む）
    int portrait{0};         // 立ち絵の出し入れ: 0 指定なし / 1 この行の間は出さない / 2 この行の間は出す
};

/** 台本の立ち絵の出し入れ（行をまたぐ区間）。beforeLine 行目（0 始まり）の頭から効く。行数と同じなら最後の行の終わり */
struct PortraitEventIn
{
    int beforeLine{0};
    QString character; // 空なら全員
    bool hide{true};
};

struct LineOut
{
    int speakerId{0};
    QString character;
    QString style;
    QString wavPath;
    double seconds{0};
    MoraTimeline timeline;
    bool cached{false};
    int mismatchFrames{0};
    // タイムラインへ置いた結果
    QString binId;
    int trackId{-1};
    int clipId{-1};
    int startFrame{0};
    int frames{0};
};

struct Options
{
    bool readingOnly{false}; // 読み（かな）だけを返す。音声・ビン・タイムラインには触らない
    bool place{true}; // タイムラインへ並べる
    bool importBin{true};
    int position{0};
    int trackId{-1};
    QJsonObject speakerTracks;
    double pauseSame{0.4};
    double pauseChange{0.55};
    double pauseQuestion{0.75};
    bool subtitles{false};
    int subtitleLayer{0};
    QJsonValue subtitleColors;
    bool portraits{false};
    PortraitOptions portrait;
    QList<PortraitEventIn> portraitEvents;
    QString undoTitle{QStringLiteral("読み上げの台本を並べる")};
};

struct Waiter
{
    ToolReply reply;
    std::shared_ptr<bool> answered;
};

struct Job
{
    QString id;
    QString kind;
    QString state{QStringLiteral("running")}; // running / finished / failed
    QString phase;
    int total{0};
    int done{0};
    QElapsedTimer timer;
    qint64 elapsedMs{0};
    QList<LineIn> in;
    QList<LineOut> out;
    Options opts;
    QString dir;
    EngineInfo engine;
    std::shared_ptr<ImportResult> imported;
    QStringList warnings;
    ToolResult result;
    QList<Waiter> waiters;
    bool running() const { return state == QLatin1String("running"); }
};

QHash<QString, std::shared_ptr<Job>> &jobs()
{
    static QHash<QString, std::shared_ptr<Job>> all;
    return all;
}

int &jobCounter()
{
    static int n = 0;
    return n;
}

std::shared_ptr<Job> activeJob()
{
    for (const auto &job : jobs()) {
        if (job->running()) {
            return job;
        }
    }
    return nullptr;
}

QJsonObject jobInfo(const Job &job)
{
    QJsonObject o;
    o.insert(QStringLiteral("job_id"), job.id);
    o.insert(QStringLiteral("kind"), job.kind);
    o.insert(QStringLiteral("state"), job.state);
    o.insert(QStringLiteral("phase"), job.phase);
    o.insert(QStringLiteral("lines_done"), job.done);
    o.insert(QStringLiteral("lines_total"), job.total);
    o.insert(QStringLiteral("progress"), job.total > 0 ? std::round(100.0 * job.done / job.total * 10.0) / 10.0 : 0.0);
    const qint64 elapsed = job.running() ? job.timer.elapsed() : job.elapsedMs;
    o.insert(QStringLiteral("elapsed_seconds"), std::round(double(elapsed) / 100.0) / 10.0);
    return o;
}

ToolResult jobResult(const Job &job)
{
    if (job.state == QLatin1String("running")) {
        return ToolResult::ok(
            jobInfo(job),
            QStringLiteral("読み上げを作っています（%1・%2/%3 行）。tts_wait でもう一度待ってください").arg(job.phase).arg(job.done).arg(job.total));
    }
    ToolResult r = job.result;
    const QJsonObject info = jobInfo(job);
    for (auto it = info.begin(); it != info.end(); ++it) {
        if (!r.data.contains(it.key())) {
            r.data.insert(it.key(), it.value());
        }
    }
    return r;
}

void pruneJobs()
{
    QStringList finished;
    for (auto it = jobs().begin(); it != jobs().end(); ++it) {
        if (!it.value()->running()) {
            finished << it.key();
        }
    }
    std::sort(finished.begin(), finished.end(), [](const QString &a, const QString &b) { return a.mid(4).toInt() < b.mid(4).toInt(); });
    while (finished.size() > 8) {
        jobs().remove(finished.takeFirst());
    }
}

void finishJob(const std::shared_ptr<Job> &job, const ToolResult &result)
{
    if (!job->running()) {
        return;
    }
    job->state = result.isError ? QStringLiteral("failed") : QStringLiteral("finished");
    job->elapsedMs = job->timer.elapsed();
    job->done = result.isError ? job->done : job->total;
    job->result = result;
    const QList<Waiter> waiters = job->waiters;
    job->waiters.clear();
    // 取り消し・やり直しの処理は素材（ProjectClip）を持つ。静的な一覧に残すと、Kdenlive の後片付けが済んだ後に素材が破棄されて落ちる
    job->imported.reset();
    for (const Waiter &w : waiters) {
        if (!*w.answered) {
            *w.answered = true;
            w.reply(jobResult(*job));
        }
    }
    Voicevox::touchIdle();
    pruneJobs();
}

void failJob(const std::shared_ptr<Job> &job, const QString &code, const QString &message, const QJsonObject &extra = QJsonObject())
{
    finishJob(job, ToolResult::fail(code, message, extra));
}

void waitJob(const std::shared_ptr<Job> &job, int seconds, ToolReply reply)
{
    if (!job->running() || seconds <= 0) {
        reply(jobResult(*job));
        return;
    }
    auto answered = std::make_shared<bool>(false);
    job->waiters.append({reply, answered});
    QTimer::singleShot(seconds * 1000, qApp, [job, answered, reply]() {
        if (*answered) {
            return;
        }
        *answered = true;
        reply(jobResult(*job));
    });
}

// ---- ビンへの読み込み ----

QString pathKey(const QString &path)
{
    QString p = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#ifdef Q_OS_WIN
    p = p.toLower();
#endif
    return p;
}

struct ImportWait
{
    QStringList paths;
    std::shared_ptr<ImportResult> result;
    std::function<void(std::shared_ptr<ImportResult>)> done;
    QElapsedTimer timer;
};

void pollImport(const std::shared_ptr<ImportWait> &w)
{
    auto model = pCore->projectItemModel();
    bool allReady = true;
    for (const QString &path : std::as_const(w->paths)) {
        const QString id = w->result->binIds.value(path);
        auto clip = model && model->hasClip(id) ? model->getClipByBinID(id) : nullptr;
        if (!clip || !clip->statusReady()) {
            allReady = false;
        }
    }
    if (allReady || w->timer.elapsed() > 30000) {
        if (!allReady) {
            w->result->timedOut = true;
            for (const QString &path : std::as_const(w->paths)) {
                const QString id = w->result->binIds.value(path);
                auto clip = model && model->hasClip(id) ? model->getClipByBinID(id) : nullptr;
                if (!clip || !clip->statusReady()) {
                    w->result->failed << path;
                }
            }
        }
        w->done(w->result);
        return;
    }
    QTimer::singleShot(100, qApp, [w]() { pollImport(w); });
}

} // namespace

void importFiles(const QStringList &paths, std::function<void(std::shared_ptr<ImportResult>)> done)
{
    auto result = std::make_shared<ImportResult>();
    result->undo = []() { return true; };
    result->redo = []() { return true; };
    auto model = pCore->projectItemModel();
    // 既にビンにある素材（同じパス）はそのまま使う
    QHash<QString, QString> existing;
    for (const QString &id : model->getAllClipIds()) {
        if (auto clip = model->getClipByBinID(id)) {
            existing.insert(pathKey(clip->url()), id);
        }
    }
    auto root = model->getRootFolder();
    const QString folder = root ? root->clipId() : QStringLiteral("-1");
    auto wait = std::make_shared<ImportWait>();
    wait->result = result;
    wait->done = std::move(done);
    for (const QString &path : paths) {
        if (result->binIds.contains(path)) {
            continue;
        }
        const QString key = pathKey(path);
        if (existing.contains(key)) {
            result->binIds.insert(path, existing.value(key));
            wait->paths << path;
            continue;
        }
        const QString id = ClipCreator::createClipFromFile(QFileInfo(path).absoluteFilePath(), folder, model, result->undo, result->redo);
        if (id.isEmpty() || id == QLatin1String("-1")) {
            result->failed << path;
            continue;
        }
        result->created = true;
        result->binIds.insert(path, id);
        existing.insert(key, id);
        wait->paths << path;
    }
    wait->timer.start();
    pollImport(wait);
}

namespace {

// ---- 合成 ----

QString lineTextForLog(const QString &text)
{
    return text.size() > 20 ? text.left(20) + QStringLiteral("…") : text;
}

bool readCache(const QString &dir, const QString &key, LineOut &out, int &speakerId)
{
    QFile meta(QDir(dir).absoluteFilePath(key + QStringLiteral(".json")));
    if (!meta.open(QIODevice::ReadOnly) || !QFileInfo::exists(QDir(dir).absoluteFilePath(key + QStringLiteral(".wav")))) {
        return false;
    }
    const QJsonObject o = QJsonDocument::fromJson(meta.readAll()).object();
    if (o.value(QStringLiteral("v")).toInt() != CacheVersion) {
        return false;
    }
    speakerId = o.value(QStringLiteral("speaker_id")).toInt();
    out.character = o.value(QStringLiteral("character")).toString();
    out.style = o.value(QStringLiteral("style")).toString();
    out.timeline = timelineFromJson(o.value(QStringLiteral("timeline")).toObject());
    out.seconds = o.value(QStringLiteral("wav_seconds")).toDouble();
    out.mismatchFrames = o.value(QStringLiteral("mismatch_frames")).toInt();
    out.wavPath = QDir(dir).absoluteFilePath(key + QStringLiteral(".wav"));
    out.cached = true;
    return !out.timeline.moras.isEmpty() && out.seconds > 0.0;
}

void synthNext(const std::shared_ptr<Job> &job, int index);
void importPhase(const std::shared_ptr<Job> &job);

/** 1 行を合成して保存する。成功したら次の行へ */
void synthesizeLine(const std::shared_ptr<Job> &job, int index, const QString &key)
{
    const LineIn &in = job->in.at(index);
    LineOut &out = job->out[index];
    const QString query = QStringLiteral("/audio_query?text=%1&speaker=%2").arg(Voicevox::encodeQuery(in.text)).arg(out.speakerId);
    Voicevox::request("POST", query, QByteArray(), [job, index, key](const Reply &r) {
        if (!job->running()) {
            return;
        }
        const LineIn &in = job->in.at(index);
        LineOut &out = job->out[index];
        QJsonObject q = QJsonDocument::fromJson(r.body).object();
        if (!r.ok || q.isEmpty()) {
            failJob(job, Code::Failed,
                    QStringLiteral("%1 行目「%2」の音声の下調べ（audio_query）に失敗しました: %3").arg(index + 1).arg(lineTextForLog(in.text), r.error));
            return;
        }
        q.insert(QStringLiteral("speedScale"), in.params.speed);
        q.insert(QStringLiteral("pitchScale"), in.params.pitch);
        q.insert(QStringLiteral("intonationScale"), in.params.intonation);
        q.insert(QStringLiteral("volumeScale"), in.params.volume);
        q.insert(QStringLiteral("prePhonemeLength"), in.params.preSilence);
        q.insert(QStringLiteral("postPhonemeLength"), in.params.postSilence);
        const MoraTimeline timeline = Voicevox::moraTimeline(q);
        const QByteArray body = QJsonDocument(q).toJson(QJsonDocument::Compact);
        Voicevox::request("POST", QStringLiteral("/synthesis?speaker=%1").arg(out.speakerId), body, [job, index, key, timeline](const Reply &sr) {
            if (!job->running()) {
                return;
            }
            const LineIn &in = job->in.at(index);
            LineOut &out = job->out[index];
            const double seconds = sr.ok ? Voicevox::wavSeconds(sr.body) : -1.0;
            if (!sr.ok || seconds <= 0.0) {
                failJob(job, Code::Failed,
                        QStringLiteral("%1 行目「%2」の音声の合成に失敗しました: %3")
                            .arg(index + 1)
                            .arg(lineTextForLog(in.text), sr.ok ? QStringLiteral("wav を読めません") : sr.error));
                return;
            }
            const int wavFrames = int(std::lround(seconds * 24000.0 / 256.0));
            out.mismatchFrames = wavFrames - timeline.totalFrames;
            out.timeline = timeline;
            out.seconds = seconds;
            out.wavPath = QDir(job->dir).absoluteFilePath(key + QStringLiteral(".wav"));
            QFile wav(out.wavPath);
            if (!wav.open(QIODevice::WriteOnly) || wav.write(sr.body) != sr.body.size()) {
                failJob(job, Code::Failed, QStringLiteral("音声ファイルを書けませんでした: %1").arg(out.wavPath));
                return;
            }
            wav.close();
            QJsonObject meta;
            meta.insert(QStringLiteral("v"), CacheVersion);
            meta.insert(QStringLiteral("text"), in.text);
            meta.insert(QStringLiteral("speaker_id"), out.speakerId);
            meta.insert(QStringLiteral("character"), out.character);
            meta.insert(QStringLiteral("style"), out.style);
            meta.insert(QStringLiteral("wav_seconds"), seconds);
            meta.insert(QStringLiteral("mismatch_frames"), out.mismatchFrames);
            meta.insert(QStringLiteral("timeline"), timelineToJson(timeline));
            QFile metaFile(QDir(job->dir).absoluteFilePath(key + QStringLiteral(".json")));
            if (metaFile.open(QIODevice::WriteOnly)) {
                metaFile.write(QJsonDocument(meta).toJson(QJsonDocument::Compact));
            }
            if (std::abs(out.mismatchFrames) > 1) {
                job->warnings << QStringLiteral("%1 行目: 口パクの時刻の計算と wav の長さが %2 フレームずれています（口パクが少しずれる可能性があります）")
                                     .arg(index + 1)
                                     .arg(out.mismatchFrames);
            }
            Voicevox::touchIdle();
            ++job->done;
            synthNext(job, index + 1);
        });
    });
}

void synthNext(const std::shared_ptr<Job> &job, int index)
{
    if (!job->running()) {
        return;
    }
    // キャッシュにある行は、エンジンを使わずに進む
    while (index < job->in.size()) {
        const LineIn &in = job->in.at(index);
        LineOut &out = job->out[index];
        const QString key = cacheKey(in.text, out.speakerId, in.params);
        int cachedSpeaker = 0;
        LineOut probe;
        if (readCache(job->dir, key, probe, cachedSpeaker)) {
            out.wavPath = probe.wavPath;
            out.seconds = probe.seconds;
            out.timeline = probe.timeline;
            out.mismatchFrames = probe.mismatchFrames;
            out.cached = true;
            ++job->done;
            ++index;
            continue;
        }
        job->phase = QStringLiteral("音声を合成しています");
        synthesizeLine(job, index, key);
        return;
    }
    importPhase(job);
}

// ---- タイムラインへ並べる ----

bool isQuestion(const QString &text)
{
    const QString t = text.trimmed();
    return t.endsWith(QStringLiteral("？")) || t.endsWith(QLatin1Char('?'));
}

QString lineColor(const QString &character, int index, const QJsonValue &colors)
{
    if (colors.isObject() && colors.toObject().value(character).isString()) {
        return colors.toObject().value(character).toString();
    }
    // 仮の既定（キャラクターのイメージカラー。ずんだもんは緑・めたんはピンク）
    if (character == QLatin1String("ずんだもん")) {
        return QStringLiteral("#3FA34D");
    }
    if (character == QLatin1String("四国めたん")) {
        return QStringLiteral("#E0559B");
    }
    static const QStringList palette = {QStringLiteral("#3B82C4"), QStringLiteral("#E08A1E"), QStringLiteral("#8E5BC0"), QStringLiteral("#1FA5A5")};
    return palette.at(index % palette.size());
}

ToolResult applyScript(const std::shared_ptr<Job> &job)
{
    auto tl = pCore->projectManager()->getTimeline();
    auto model = pCore->projectItemModel();
    const Options &opts = job->opts;
    if (job->imported && job->imported->created) {
        pCore->pushUndo(job->imported->undo, job->imported->redo, QStringLiteral("素材を読み込む"));
    }
    const double fps = pCore->getCurrentFps() > 0 ? pCore->getCurrentFps() : 25.0;
    const auto allTracks = tl->getAllTracksIds();
    auto audioTrackOk = [&](int id) { return allTracks.find(id) != allTracks.end() && tl->isAudioTrack(id); };

    int autoTrack = -1;
    int cursor = opts.position;
    for (int i = 0; i < job->out.size(); ++i) {
        LineOut &out = job->out[i];
        const LineIn &in = job->in.at(i);
        out.binId = job->imported->binIds.value(out.wavPath);
        auto clip = model->hasClip(out.binId) ? model->getClipByBinID(out.binId) : nullptr;
        if (!clip || !clip->statusReady()) {
            return ToolResult::fail(Code::NotReady, QStringLiteral("%1 行目の音声の素材（bin_id=%2）を使える状態にできませんでした").arg(i + 1).arg(out.binId));
        }
        int track = in.trackId;
        if (track < 0 && opts.speakerTracks.value(out.character).isDouble()) {
            track = opts.speakerTracks.value(out.character).toInt(-1);
        }
        if (track < 0) {
            track = opts.trackId;
        }
        if (track < 0) {
            if (autoTrack < 0 && (!tl->requestTrackInsertion(0, autoTrack, QStringLiteral("読み上げ"), true) || autoTrack < 0)) {
                return ToolResult::fail(Code::Failed, QStringLiteral("読み上げの音声トラックを追加できませんでした"));
            }
            track = autoTrack;
        }
        if (!audioTrackOk(track) && track != autoTrack) {
            return ToolResult::fail(
                Code::BadArgument, QStringLiteral("%1 行目の track_id=%2 は音声トラックではありません。track_list の type=audio の track_id を指定してください")
                                       .arg(i + 1)
                                       .arg(track));
        }
        out.trackId = track;
        out.frames = std::max(1, int(clip->frameDuration()));
        out.startFrame = cursor;
        int clipId = -1;
        if (!tl->requestClipInsertion(QStringLiteral("A%1").arg(out.binId), track, cursor, clipId, true, true, false) || clipId < 0) {
            return ToolResult::fail(Code::Failed, QStringLiteral("%1 行目の音声を置けませんでした（track_id=%2・位置 %3 "
                                                                 "フレーム）。他のクリップと重なっている、またはトラックがロックされている可能性があります")
                                                      .arg(i + 1)
                                                      .arg(track)
                                                      .arg(cursor));
        }
        out.clipId = clipId;
        double pause = in.pause;
        if (pause < 0) {
            if (i + 1 < job->in.size()) {
                const LineOut &next = job->out.at(i + 1);
                pause = isQuestion(in.text) ? opts.pauseQuestion : (next.character == out.character ? opts.pauseSame : opts.pauseChange);
            } else {
                pause = 0.0;
            }
        }
        cursor += out.frames + int(std::lround(pause * fps));
    }

    QJsonObject info;
    // 字幕（同じ時刻に同じ文）
    QJsonArray subtitleIds;
    if (opts.subtitles) {
        QStringList seen;
        for (int i = 0; i < job->out.size(); ++i) {
            const QString character = job->out.at(i).character;
            if ((opts.subtitleColors.isBool() && opts.subtitleColors.toBool()) || opts.subtitleColors.isObject()) {
                if (!seen.contains(character)) {
                    seen << character;
                    QJsonObject styleArgs;
                    styleArgs.insert(QStringLiteral("name"), character);
                    styleArgs.insert(QStringLiteral("color"), QStringLiteral("#FFFFFF"));
                    styleArgs.insert(QStringLiteral("outline_color"), lineColor(character, int(seen.size()) - 1, opts.subtitleColors));
                    styleArgs.insert(QStringLiteral("outline"), 3);
                    const ToolResult sr = runInnerTool(QStringLiteral("subtitle_style"), styleArgs);
                    if (sr.isError) {
                        return sr;
                    }
                }
            }
        }
        for (int i = 0; i < job->out.size(); ++i) {
            const LineOut &out = job->out.at(i);
            const LineIn &in = job->in.at(i);
            QJsonObject args;
            args.insert(QStringLiteral("text"), in.subtitle.isEmpty() ? in.text : in.subtitle);
            args.insert(QStringLiteral("start_frame"), out.startFrame);
            args.insert(QStringLiteral("end_frame"), out.startFrame + out.frames);
            args.insert(QStringLiteral("layer"), opts.subtitleLayer);
            if ((opts.subtitleColors.isBool() && opts.subtitleColors.toBool()) || opts.subtitleColors.isObject()) {
                args.insert(QStringLiteral("style"), out.character);
            }
            const ToolResult sr = runInnerTool(QStringLiteral("subtitle_add"), args);
            if (sr.isError) {
                return ToolResult::fail(
                    sr.data.value(QStringLiteral("code")).toString(Code::Failed),
                    QStringLiteral("%1 行目の字幕を付けられませんでした: %2").arg(i + 1).arg(sr.data.value(QStringLiteral("message")).toString()));
            }
            subtitleIds.append(sr.data.value(QStringLiteral("subtitle")).toObject().value(QStringLiteral("subtitle_id")));
        }
    }
    // 立ち絵（口パク・跳ね・目パチ）
    if (opts.portraits) {
        QList<PlacedLine> placed;
        for (const LineOut &out : job->out) {
            PlacedLine p;
            p.character = out.character;
            p.startFrame = out.startFrame;
            p.endFrame = out.startFrame + out.frames;
            p.timeline = out.timeline;
            const LineIn &lineIn = job->in.at(int(placed.size()));
            p.expression = lineIn.expression;
            p.bounceScale = lineIn.bounceScale;
            p.portrait = lineIn.portrait;
            placed.append(p);
        }
        // 出し入れの指示を、行の番号からタイムラインのフレームへ変える
        PortraitOptions portraitOptions = opts.portrait;
        for (const PortraitEventIn &e : std::as_const(opts.portraitEvents)) {
            PortraitEvent ev;
            ev.character = e.character;
            ev.hide = e.hide;
            ev.frame = e.beforeLine < job->out.size() ? job->out.at(e.beforeLine).startFrame : placed.last().endFrame;
            portraitOptions.events.append(ev);
        }
        QJsonObject portraitInfo;
        const ToolResult pr = buildPortraits(placed, job->imported->binIds, portraitOptions, portraitInfo);
        if (pr.isError) {
            return pr;
        }
        info.insert(QStringLiteral("portrait"), portraitInfo);
    }

    QJsonArray lines;
    for (int i = 0; i < job->out.size(); ++i) {
        const LineOut &out = job->out.at(i);
        QJsonObject l;
        l.insert(QStringLiteral("index"), i);
        l.insert(QStringLiteral("text"), job->in.at(i).text);
        l.insert(QStringLiteral("speaker_id"), out.speakerId);
        l.insert(QStringLiteral("character"), out.character);
        l.insert(QStringLiteral("style"), out.style);
        l.insert(QStringLiteral("wav_path"), out.wavPath);
        l.insert(QStringLiteral("bin_id"), out.binId);
        l.insert(QStringLiteral("track_id"), out.trackId);
        l.insert(QStringLiteral("clip_id"), out.clipId);
        l.insert(QStringLiteral("duration_seconds"), std::round(out.seconds * 1000.0) / 1000.0);
        putTime(l, QStringLiteral("start"), out.startFrame);
        putTime(l, QStringLiteral("end"), out.startFrame + out.frames);
        l.insert(QStringLiteral("cached"), out.cached);
        if (!subtitleIds.isEmpty() && i < subtitleIds.size()) {
            l.insert(QStringLiteral("subtitle_id"), subtitleIds.at(i));
        }
        lines.append(l);
    }
    info.insert(QStringLiteral("lines"), lines);
    info.insert(QStringLiteral("line_count"), int(job->out.size()));
    putTime(info, QStringLiteral("end"), cursor);
    if (autoTrack >= 0) {
        info.insert(QStringLiteral("created_audio_track_id"), autoTrack);
    }
    return ToolResult::ok(info, QStringLiteral("読み上げ %1 行を並べました").arg(job->out.size()));
}

void applyPhase(const std::shared_ptr<Job> &job)
{
    // 待っている間に、ダイアログが開いた・プロジェクトが変わったことがある
    if (QApplication::activeModalWidget()) {
        finishJob(job, dialogOpenResult());
        return;
    }
    if (auto problem = checkProject()) {
        finishJob(job, *problem);
        return;
    }
    job->phase = QStringLiteral("タイムラインへ並べています");
    UndoMacro macro(job->opts.undoTitle);
    ToolResult result = applyScript(job);
    if (result.isError) {
        macro.rollback();
    } else {
        macro.commit();
    }
    if (!result.isError) {
        result.data.insert(QStringLiteral("engine"), job->engine.toJson());
        if (!job->warnings.isEmpty()) {
            result.data.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(job->warnings));
        }
    }
    finishJob(job, result);
}

void importPhase(const std::shared_ptr<Job> &job)
{
    QStringList files;
    for (const LineOut &out : std::as_const(job->out)) {
        files << out.wavPath;
    }
    if (job->opts.portraits) {
        const auto portraits = loadPortraits();
        for (int i = 0; i < job->out.size(); ++i) {
            const LineOut &out = job->out.at(i);
            // 行で使う表情の絵も読み込む（登録の無い表情は portraitFiles が無視する）
            const QStringList parts = portraitFiles(portraits.value(out.character), QStringList{job->in.at(i).expression});
            for (const QString &p : parts) {
                if (!files.contains(p)) {
                    files << p;
                }
            }
        }
    }
    if (!job->opts.importBin) {
        // 音声を作るだけ（ビンへは入れない）
        QJsonObject data;
        QJsonArray lines;
        for (int i = 0; i < job->out.size(); ++i) {
            const LineOut &out = job->out.at(i);
            QJsonObject l;
            l.insert(QStringLiteral("index"), i);
            l.insert(QStringLiteral("text"), job->in.at(i).text);
            l.insert(QStringLiteral("speaker_id"), out.speakerId);
            l.insert(QStringLiteral("character"), out.character);
            l.insert(QStringLiteral("style"), out.style);
            l.insert(QStringLiteral("wav_path"), out.wavPath);
            l.insert(QStringLiteral("duration_seconds"), std::round(out.seconds * 1000.0) / 1000.0);
            l.insert(QStringLiteral("cached"), out.cached);
            lines.append(l);
        }
        data.insert(QStringLiteral("lines"), lines);
        data.insert(QStringLiteral("engine"), job->engine.toJson());
        if (!job->warnings.isEmpty()) {
            data.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(job->warnings));
        }
        finishJob(job, ToolResult::ok(data, QStringLiteral("音声を作りました")));
        return;
    }
    job->phase = QStringLiteral("素材をビンへ読み込んでいます");
    importFiles(files, [job](std::shared_ptr<ImportResult> result) {
        if (!job->running()) {
            return;
        }
        job->imported = result;
        if (!result->failed.isEmpty()) {
            if (result->created) {
                result->undo();
            }
            QJsonObject extra;
            extra.insert(QStringLiteral("failed_paths"), QJsonArray::fromStringList(result->failed));
            failJob(job, result->timedOut ? Code::NotReady : Code::Failed,
                    QStringLiteral("素材をビンへ読み込めませんでした: %1").arg(result->failed.join(QStringLiteral("、"))), extra);
            return;
        }
        applyPhase(job);
    });
}

// ---- 開始 ----

/** audio_query の accent_phrases を、読みの確認に要る分（かな・アクセントの位置・後の間・疑問）だけにする */
QJsonArray phrasesToJson(const QJsonArray &phrases, QString &reading)
{
    QJsonArray out;
    for (const QJsonValue &v : phrases) {
        const QJsonObject phrase = v.toObject();
        QString text;
        const QJsonArray moras = phrase.value(QStringLiteral("moras")).toArray();
        for (const QJsonValue &m : moras) {
            text += m.toObject().value(QStringLiteral("text")).toString();
        }
        const bool pause = phrase.value(QStringLiteral("pause_mora")).isObject();
        reading += text;
        if (pause) {
            reading += QStringLiteral("、");
        }
        out.append(QJsonObject{{QStringLiteral("text"), text},
                               {QStringLiteral("accent"), phrase.value(QStringLiteral("accent"))},
                               {QStringLiteral("pause_after"), pause},
                               {QStringLiteral("question"), phrase.value(QStringLiteral("is_interrogative")).toBool()}});
    }
    return out;
}

/** index 行目から順に、読みだけをエンジンへ問い合わせる（音声は作らない） */
void readNext(const std::shared_ptr<Job> &job, int index, const QJsonArray &readings)
{
    if (index >= job->in.size()) {
        QJsonObject data;
        data.insert(QStringLiteral("dry_run"), true);
        data.insert(QStringLiteral("lines"), readings);
        data.insert(QStringLiteral("engine"), job->engine.toJson());
        finishJob(job, ToolResult::ok(data, QStringLiteral("%1 行の読みを調べました（音声は作っていません）").arg(readings.size())));
        return;
    }
    job->phase = QStringLiteral("読みを調べています");
    const QString query =
        QStringLiteral("/audio_query?text=%1&speaker=%2").arg(Voicevox::encodeQuery(job->in.at(index).text)).arg(job->out.at(index).speakerId);
    Voicevox::request("POST", query, QByteArray(), [job, index, readings](const Reply &r) {
        if (!job->running()) {
            return;
        }
        const LineIn &in = job->in.at(index);
        const LineOut &out = job->out.at(index);
        const QJsonObject q = QJsonDocument::fromJson(r.body).object();
        if (!r.ok || q.isEmpty()) {
            failJob(job, Code::Failed,
                    QStringLiteral("%1 行目「%2」の読みの確認（audio_query）に失敗しました: %3").arg(index + 1).arg(lineTextForLog(in.text), r.error));
            return;
        }
        QString reading;
        const QJsonArray phrases = phrasesToJson(q.value(QStringLiteral("accent_phrases")).toArray(), reading);
        QJsonArray next = readings;
        next.append(QJsonObject{{QStringLiteral("index"), index},
                                {QStringLiteral("text"), in.text},
                                {QStringLiteral("speaker_id"), out.speakerId},
                                {QStringLiteral("character"), out.character},
                                {QStringLiteral("style"), out.style},
                                {QStringLiteral("reading"), reading},
                                {QStringLiteral("kana"), q.value(QStringLiteral("kana"))},
                                {QStringLiteral("accent_phrases"), phrases}});
        Voicevox::touchIdle();
        ++job->done;
        readNext(job, index + 1, next);
    });
}

void startJob(const std::shared_ptr<Job> &job)
{
    job->phase = QStringLiteral("VOICEVOX のエンジンを確かめています");
    Voicevox::ensureEngine([job](const EngineInfo &engine) {
        if (!job->running()) {
            return;
        }
        if (!engine.ok) {
            failJob(job, engine.code, engine.message, engine.extra);
            return;
        }
        job->engine = engine;
        loadCharacters([job](bool ok, const QString &error) {
            if (!job->running()) {
                return;
            }
            if (!ok) {
                failJob(job, Code::Failed, error);
                return;
            }
            const QMap<QString, PortraitSpec> portraits = job->opts.portraits ? loadPortraits() : QMap<QString, PortraitSpec>();
            for (int i = 0; i < job->in.size(); ++i) {
                LineOut &out = job->out[i];
                QString err;
                if (!resolveSpeaker(characterCache(), job->in.at(i).speaker, out.speakerId, out.character, out.style, err)) {
                    failJob(job, Code::BadArgument, QStringLiteral("%1 行目: %2").arg(i + 1).arg(err));
                    return;
                }
                if (job->opts.portraits && !portraits.contains(out.character)) {
                    failJob(job, Code::NotFound,
                            QStringLiteral("%1 行目の話者のキャラクター「%2」の立ち絵が登録されていません。portrait_register で登録してください")
                                .arg(i + 1)
                                .arg(out.character));
                    return;
                }
            }
            // portrait_events の character は、台本に登場するキャラクター名にする（誤字で黙って効かなくならないように）
            if (job->opts.portraits) {
                QStringList names;
                for (const LineOut &out : std::as_const(job->out)) {
                    if (!names.contains(out.character)) {
                        names << out.character;
                    }
                }
                for (const PortraitEventIn &e : std::as_const(job->opts.portraitEvents)) {
                    if (!e.character.isEmpty() && !names.contains(e.character)) {
                        failJob(job, Code::BadArgument,
                                QStringLiteral("portrait_events の character「%1」は、台本に登場しません（登場: %2）")
                                    .arg(e.character, names.join(QStringLiteral("・"))));
                        return;
                    }
                }
            }
            if (job->opts.readingOnly) {
                readNext(job, 0, QJsonArray());
                return;
            }
            synthNext(job, 0);
        });
    });
}

// ---- 引数 ----

bool readNumber(const QJsonObject &o, const QString &key, double lo, double hi, double &out, ToolResult &fail)
{
    if (!o.contains(key) || o.value(key).isNull()) {
        return true;
    }
    if (!o.value(key).isDouble()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("%1 は数値にしてください").arg(key));
        return false;
    }
    const double v = o.value(key).toDouble();
    if (v < lo || v > hi) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("%1 は %2 から %3 の間にしてください").arg(key).arg(lo).arg(hi));
        return false;
    }
    out = v;
    return true;
}

/** 声のパラメーター（話速・音高・抑揚・音量・前後の無音）を読む。base に上書きする */
bool readVoice(const QJsonObject &o, VoiceParams &p, ToolResult &fail)
{
    return readNumber(o, QStringLiteral("speed"), 0.5, 2.0, p.speed, fail) && readNumber(o, QStringLiteral("pitch"), -0.15, 0.15, p.pitch, fail) &&
           readNumber(o, QStringLiteral("intonation"), 0.0, 2.0, p.intonation, fail) && readNumber(o, QStringLiteral("volume"), 0.0, 2.0, p.volume, fail) &&
           readNumber(o, QStringLiteral("pre_silence"), 0.0, 1.5, p.preSilence, fail) &&
           readNumber(o, QStringLiteral("post_silence"), 0.0, 1.5, p.postSilence, fail);
}

QJsonObject merge(QJsonObject base, const QJsonObject &more)
{
    for (auto it = more.begin(); it != more.end(); ++it) {
        base.insert(it.key(), it.value());
    }
    return base;
}

QJsonObject voiceProps()
{
    using namespace Schema;
    return {{QStringLiteral("speed"), num(QStringLiteral("話速。0.5〜2.0。省略は 1.0（explainer の例は ずんだもん 1.05・めたん 1.0）"))},
            {QStringLiteral("pitch"), num(QStringLiteral("音高。-0.15〜0.15。省略は 0"))},
            {QStringLiteral("intonation"), num(QStringLiteral("抑揚。0〜2.0。省略は 1.0"))},
            {QStringLiteral("volume"), num(QStringLiteral("音量。0〜2.0。省略は 1.0"))},
            {QStringLiteral("pre_silence"), num(QStringLiteral("音声の前の無音（秒）。0〜1.5。省略は 0.1（エンジンの既定）"))},
            {QStringLiteral("post_silence"), num(QStringLiteral("音声の後の無音（秒）。0〜1.5。省略は 0.1"))}};
}

std::shared_ptr<Job> newJob(const QString &kind)
{
    auto job = std::make_shared<Job>();
    job->id = QStringLiteral("tts-%1").arg(++jobCounter());
    job->kind = kind;
    job->timer.start();
    jobs().insert(job->id, job);
    return job;
}

/** 別の読み上げが動いていれば、その job の情報つきの失敗を返す */
bool rejectIfBusy(ToolReply reply)
{
    if (auto busy = activeJob()) {
        reply(ToolResult::fail(
            Code::Failed,
            QStringLiteral("別の読み上げが実行中です（%1・%2/%3 行）。tts_wait で終わるのを待ってください").arg(busy->id).arg(busy->done).arg(busy->total),
            jobInfo(*busy)));
        return true;
    }
    return false;
}

int waitSeconds(const QJsonObject &args)
{
    return std::clamp(argInt(args, QStringLiteral("wait_seconds"), MaxWaitSeconds), 0, MaxWaitSeconds);
}

// ---- 立ち絵の行ごとの指定（表情・跳ね・出し入れ） ----

/** 跳ねの倍率。"big"（大）= 1.8、"normal"（既定）= 1、"sink"（沈む）= -0.7（下へ動く）、"none"（なし）= 0。数値は倍率そのもの（-3〜3） */
bool parseBounce(const QJsonValue &v, double &scale, QString &error)
{
    if (v.isUndefined() || v.isNull()) {
        return true;
    }
    if (v.isDouble()) {
        const double d = v.toDouble();
        if (d < -3.0 || d > 3.0) {
            error = QStringLiteral("bounce の数値（倍率）は -3 から 3 の間にしてください");
            return false;
        }
        scale = d;
        return true;
    }
    if (v.isString()) {
        const QString s = v.toString().trimmed().toLower();
        if (s.isEmpty() || s == QLatin1String("normal") || s == QLatin1String("default") || s == QLatin1String("普通") || s == QLatin1String("既定")) {
            scale = 1.0;
            return true;
        }
        if (s == QLatin1String("big") || s == QLatin1String("large") || s == QLatin1String("大")) {
            scale = 1.8;
            return true;
        }
        if (s == QLatin1String("sink") || s == QLatin1String("down") || s == QLatin1String("沈")) {
            scale = -0.7;
            return true;
        }
        if (s == QLatin1String("none") || s == QLatin1String("off") || s == QLatin1String("なし") || s == QLatin1String("無し")) {
            scale = 0.0;
            return true;
        }
    }
    error = QStringLiteral("bounce は \"big\"（大きく跳ねる）・\"normal\"（既定）・\"sink\"（沈む）・\"none\"（跳ねない）か、倍率の数値にしてください");
    return false;
}

/** 立ち絵の出し入れの語。hide / 隠す → true、show / 出す → false。それ以外は読めない */
bool parseHideShow(const QString &text, bool &hide)
{
    const QString s = text.trimmed().toLower();
    if (s == QLatin1String("hide") || s == QLatin1String("hidden") || s == QLatin1String("隠す")) {
        hide = true;
        return true;
    }
    if (s == QLatin1String("show") || s == QLatin1String("出す")) {
        hide = false;
        return true;
    }
    return false;
}

/** 行の expression・bounce・portrait を読む。error は「N 行目: 」を付ける前の文 */
bool readPortraitLine(const QJsonObject &o, LineIn &in, QString &error)
{
    in.expression = o.value(QStringLiteral("expression")).toString().trimmed();
    if (!parseBounce(o.value(QStringLiteral("bounce")), in.bounceScale, error)) {
        return false;
    }
    const QString portrait = o.value(QStringLiteral("portrait")).toString();
    if (!portrait.trimmed().isEmpty()) {
        bool hide = true;
        if (!parseHideShow(portrait, hide)) {
            error = QStringLiteral("portrait は \"hide\"（この行の間は立ち絵を出さない）か \"show\"（出す）にしてください");
            return false;
        }
        in.portrait = hide ? 1 : 2;
    }
    return true;
}

/** トップレベルの portrait_events（[{before_line, action, character?}]）を読む。lineCount は台本の行数 */
bool readPortraitEvents(const QJsonValue &v, int lineCount, QList<PortraitEventIn> &out, ToolResult &fail)
{
    if (v.isUndefined() || v.isNull()) {
        return true;
    }
    if (!v.isArray()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("portrait_events は [{before_line, action, character?}] の配列にしてください"));
        return false;
    }
    const QJsonArray array = v.toArray();
    for (int i = 0; i < array.size(); ++i) {
        const QJsonObject o = array.at(i).toObject();
        PortraitEventIn e;
        if (!o.value(QStringLiteral("before_line")).isDouble()) {
            fail = ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("portrait_events の %1 件目: before_line（効き始める行。0 始まり。行数と同じなら最後の行の終わり）を指定してください")
                    .arg(i + 1));
            return false;
        }
        e.beforeLine = o.value(QStringLiteral("before_line")).toInt(-1);
        if (e.beforeLine < 0 || e.beforeLine > lineCount) {
            fail = ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("portrait_events の %1 件目: before_line は 0 から %2（行数）の間にしてください").arg(i + 1).arg(lineCount));
            return false;
        }
        if (!parseHideShow(o.value(QStringLiteral("action")).toString(), e.hide)) {
            fail = ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("portrait_events の %1 件目: action は \"hide\"（隠す）か \"show\"（出す）にしてください").arg(i + 1));
            return false;
        }
        e.character = o.value(QStringLiteral("character")).toString().trimmed();
        out.append(e);
    }
    return true;
}

// ---- tts_script ----

void ttsScript(const QJsonObject &args, ToolReply reply)
{
    if (!args.value(QStringLiteral("lines")).isArray() || args.value(QStringLiteral("lines")).toArray().isEmpty()) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("lines（台本の行の配列。各行は {text, speaker, pause?}）を指定してください")));
        return;
    }
    const QJsonArray rawLines = args.value(QStringLiteral("lines")).toArray();
    if (rawLines.size() > MaxLines) {
        reply(ToolResult::fail(Code::BadArgument,
                               QStringLiteral("lines は %1 行までです。分けて呼んでください（position で続きの位置を指定できます）").arg(MaxLines)));
        return;
    }
    ToolResult fail;
    VoiceParams base;
    if (!readVoice(args, base, fail)) {
        reply(fail);
        return;
    }
    Options opts;
    const TimeArg position = readTime(args, QStringLiteral("position"));
    if (!position.valid()) {
        reply(ToolResult::fail(Code::BadArgument, position.error));
        return;
    }
    opts.position = position.present ? position.frames : 0;
    if (opts.position < 0) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("position は 0 以上にしてください")));
        return;
    }
    opts.trackId = args.value(QStringLiteral("track_id")).isDouble() ? argInt(args, QStringLiteral("track_id"), -1) : -1;
    opts.speakerTracks = args.value(QStringLiteral("speaker_tracks")).toObject();
    if (!readNumber(args, QStringLiteral("pause_same"), 0.0, 10.0, opts.pauseSame, fail) ||
        !readNumber(args, QStringLiteral("pause_change"), 0.0, 10.0, opts.pauseChange, fail) ||
        !readNumber(args, QStringLiteral("pause_question"), 0.0, 10.0, opts.pauseQuestion, fail)) {
        reply(fail);
        return;
    }
    opts.subtitles = argBool(args, QStringLiteral("subtitles"), false);
    opts.subtitleLayer = argInt(args, QStringLiteral("subtitle_layer"), 0);
    opts.subtitleColors = args.value(QStringLiteral("subtitle_colors"));
    opts.portraits = argBool(args, QStringLiteral("portraits"), false);
    opts.portrait.trackMap = args.value(QStringLiteral("portrait_tracks")).toObject();
    opts.portrait.dimInactive = argBool(args, QStringLiteral("dim_inactive"), false);
    if (!readNumber(args, QStringLiteral("bounce_height"), 0.0, 0.2, opts.portrait.bounceHeight, fail) ||
        !readNumber(args, QStringLiteral("bounce_seconds"), 0.05, 2.0, opts.portrait.bounceSeconds, fail) ||
        !readNumber(args, QStringLiteral("blink_interval"), 0.0, 60.0, opts.portrait.blinkInterval, fail) ||
        !readNumber(args, QStringLiteral("dim_level"), 0.0, 1.0, opts.portrait.dimLevel, fail)) {
        reply(fail);
        return;
    }
    opts.portrait.blinkFrames = std::clamp(argInt(args, QStringLiteral("blink_frames"), opts.portrait.blinkFrames), 1, 30);
    if (!readPortraitEvents(args.value(QStringLiteral("portrait_events")), int(rawLines.size()), opts.portraitEvents, fail)) {
        reply(fail);
        return;
    }

    opts.readingOnly = argBool(args, QStringLiteral("dry_run"), false);
    QString dir;
    if (!opts.readingOnly) {
        QString dirError;
        dir = ttsDirectory(dirError);
        if (dir.isEmpty()) {
            reply(ToolResult::fail(Code::NotReady, dirError));
            return;
        }
    }
    QList<LineIn> lines;
    for (int i = 0; i < rawLines.size(); ++i) {
        const QJsonObject o = rawLines.at(i).toObject();
        LineIn in;
        in.text = o.value(QStringLiteral("text")).toString().trimmed();
        if (in.text.isEmpty()) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("%1 行目: text（読み上げる文）を指定してください").arg(i + 1)));
            return;
        }
        in.subtitle = o.value(QStringLiteral("subtitle")).toString();
        in.speaker = o.contains(QStringLiteral("speaker")) ? o.value(QStringLiteral("speaker")) : args.value(QStringLiteral("speaker"));
        in.params = base;
        if (!readVoice(o, in.params, fail)) {
            reply(ToolResult::fail(fail.data.value(QStringLiteral("code")).toString(Code::BadArgument),
                                   QStringLiteral("%1 行目: %2").arg(i + 1).arg(fail.data.value(QStringLiteral("message")).toString())));
            return;
        }
        if (o.value(QStringLiteral("pause")).isDouble()) {
            in.pause = std::max(0.0, o.value(QStringLiteral("pause")).toDouble());
        }
        in.trackId = o.value(QStringLiteral("track_id")).isDouble() ? o.value(QStringLiteral("track_id")).toInt(-1) : -1;
        QString portraitError;
        if (!readPortraitLine(o, in, portraitError)) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("%1 行目: %2").arg(i + 1).arg(portraitError)));
            return;
        }
        lines.append(in);
    }
    if (rejectIfBusy(reply)) {
        return;
    }
    auto job = newJob(QStringLiteral("tts_script"));
    job->in = lines;
    job->out.resize(lines.size());
    job->total = int(lines.size());
    job->opts = opts;
    job->dir = dir;
    waitJob(job, waitSeconds(args), reply);
    startJob(job);
}

// ---- tts_reading ----

void ttsReading(const QJsonObject &args, ToolReply reply)
{
    const QJsonArray rawLines = args.value(QStringLiteral("lines")).toArray();
    if (rawLines.isEmpty() || rawLines.size() > MaxLines) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("lines（{text, speaker} の配列。1〜%1 行）を指定してください").arg(MaxLines)));
        return;
    }
    QList<LineIn> lines;
    for (int i = 0; i < rawLines.size(); ++i) {
        const QJsonObject o = rawLines.at(i).toObject();
        LineIn in;
        in.text = o.value(QStringLiteral("text")).toString().trimmed();
        if (in.text.isEmpty()) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("%1 行目: text（読みを調べる文）を指定してください").arg(i + 1)));
            return;
        }
        in.speaker = o.contains(QStringLiteral("speaker")) ? o.value(QStringLiteral("speaker")) : args.value(QStringLiteral("speaker"));
        lines.append(in);
    }
    if (rejectIfBusy(reply)) {
        return;
    }
    auto job = newJob(QStringLiteral("tts_reading"));
    job->in = lines;
    job->out.resize(lines.size());
    job->total = int(lines.size());
    job->opts.readingOnly = true;
    waitJob(job, waitSeconds(args), reply);
    startJob(job);
}

// ---- tts_synthesize ----

void ttsSynthesize(const QJsonObject &args, ToolReply reply)
{
    const QString text = argString(args, QStringLiteral("text")).trimmed();
    if (text.isEmpty()) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("text（読み上げる文）を指定してください")));
        return;
    }
    ToolResult fail;
    LineIn in;
    in.text = text;
    in.speaker = args.value(QStringLiteral("speaker"));
    if (!readVoice(args, in.params, fail)) {
        reply(fail);
        return;
    }
    Options opts;
    opts.undoTitle = QStringLiteral("読み上げの音声を置く");
    opts.trackId = args.value(QStringLiteral("track_id")).isDouble() ? argInt(args, QStringLiteral("track_id"), -1) : -1;
    opts.place = opts.trackId >= 0;
    opts.importBin = argBool(args, QStringLiteral("bin"), false) || opts.place;
    const TimeArg position = readTime(args, QStringLiteral("position"));
    if (!position.valid()) {
        reply(ToolResult::fail(Code::BadArgument, position.error));
        return;
    }
    if (position.present && !opts.place) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("position を使う時は、置くトラック（track_id。音声トラック）も指定してください")));
        return;
    }
    opts.position = position.present ? position.frames : 0;
    if (opts.position < 0) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("position は 0 以上にしてください")));
        return;
    }
    QString dirError;
    const QString dir = ttsDirectory(dirError);
    if (dir.isEmpty()) {
        reply(ToolResult::fail(Code::NotReady, dirError));
        return;
    }
    if (rejectIfBusy(reply)) {
        return;
    }
    auto job = newJob(QStringLiteral("tts_synthesize"));
    job->in.append(in);
    job->out.resize(1);
    job->total = 1;
    job->opts = opts;
    job->dir = dir;
    waitJob(job, waitSeconds(args), reply);
    startJob(job);
}

// ---- tts_speakers ----

void ttsSpeakers(const QJsonObject &args, ToolReply reply)
{
    const QString query = argString(args, QStringLiteral("query")).trimmed();
    const bool withTone = argBool(args, QStringLiteral("with_tone"), true);
    Voicevox::ensureEngine([query, withTone, reply](const EngineInfo &engine) {
        if (!engine.ok) {
            reply(ToolResult::fail(engine.code, engine.message, engine.extra));
            return;
        }
        loadCharacters([query, withTone, reply, engine](bool ok, const QString &error) {
            if (!ok) {
                reply(ToolResult::fail(Code::Failed, error));
                return;
            }
            QJsonArray list;
            bool tableExists = false;
            for (const Character &c : characterCache()) {
                if (!query.isEmpty() && !c.name.contains(query)) {
                    continue;
                }
                QJsonObject o;
                o.insert(QStringLiteral("name"), c.name);
                QJsonArray styles;
                for (const Style &s : c.styles) {
                    styles.append(QJsonObject{{QStringLiteral("name"), s.name}, {QStringLiteral("id"), s.id}});
                }
                o.insert(QStringLiteral("styles"), styles);
                if (withTone) {
                    const QString section = toneSection(c.name, tableExists);
                    if (!section.isEmpty()) {
                        o.insert(QStringLiteral("tone"), section);
                    } else {
                        o.insert(QStringLiteral("tone"),
                                 tableExists ? QStringLiteral("口調の表（voicevox-characters."
                                                              "md）にこのキャラクターの記載がありません。一人称・語尾を創作せず、中立な話し方で書いてください")
                                             : QStringLiteral("口調の表が読めません（%1）。環境変数 KDENLIVE_AI_VOICEVOX_CHARACTERS で場所を指定できます")
                                                   .arg(toneTablePath()));
                    }
                }
                list.append(o);
            }
            QJsonObject data;
            data.insert(QStringLiteral("characters"), list);
            data.insert(QStringLiteral("count"), list.size());
            data.insert(QStringLiteral("engine"), engine.toJson());
            data.insert(QStringLiteral("tone_table"), toneTablePath());
            Voicevox::touchIdle();
            reply(ToolResult::ok(data, QStringLiteral("台本は、話者のキャラクターの口調（tone）を守って書いてください（例: ずんだもんは「〜のだ」）")));
        });
    });
}

void ttsWait(const QJsonObject &args, ToolReply reply)
{
    const QString id = argString(args, QStringLiteral("job_id"));
    auto it = jobs().constFind(id);
    if (it == jobs().constEnd()) {
        reply(ToolResult::fail(Code::NotFound,
                               QStringLiteral("job_id=%1 の読み上げがありません。tts_script・tts_synthesize が返した job_id を指定してください").arg(id)));
        return;
    }
    waitJob(it.value(), std::clamp(argInt(args, QStringLiteral("timeout"), MaxWaitSeconds), 0, MaxWaitSeconds), reply);
}

} // namespace

bool ttsJobsRunning()
{
    return activeJob() != nullptr;
}

void registerTtsTools(ToolRegistry &registry)
{
    using namespace Schema;
    {
        ToolDef d;
        d.name = QStringLiteral("tts_speakers");
        d.description = QStringLiteral(
            "VOICEVOX の話者（キャラクターとスタイル。例: ずんだもん・ノーマル）の一覧と id を返す。各キャラクターの tone "
            "は、口調の表（voicevox-characters.md）の"
            "該当する節で、台本はこれを守って書く（ずんだもんは「〜のだ」）。エンジンが起動していなければ起動する（GPU で動かす。GPU でなければ NOT_ON_GPU）");
        d.inputSchema = object({{QStringLiteral("query"), str(QStringLiteral("キャラクター名に含まれる文字で絞る。省略は全部"))},
                                {QStringLiteral("with_tone"), boolean(QStringLiteral("口調の節を付けるか。省略は true"))}});
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.async = ttsSpeakers;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("tts_reading");
        d.description = QStringLiteral(
            "VOICEVOX が文をどう読むか（かな）を、音声を作らずに返す。読み上げの前に誤読（例: 辛い・一日・英字）を見つけて、text をかなに直すために使う。"
            "行ごとに reading（読みのカタカナ。間は「、」）・kana（アクセント記号付きの AquesTalk "
            "風記法）・accent_phrases（text・accent・pause_after・question）を返す。"
            "プロジェクトには触らない。台本の引数のまま調べる時は tts_script の dry_run: true");
        d.inputSchema =
            object({{QStringLiteral("lines"), array(object({{QStringLiteral("text"), str(QStringLiteral("読みを調べる文"))},
                                                            {QStringLiteral("speaker"), any(QStringLiteral("話者（id か名前）。省略は上位の speaker"))}},
                                                           {QStringLiteral("text")}),
                                                    QStringLiteral("調べる行（500 行まで）"))},
                    {QStringLiteral("speaker"), any(QStringLiteral("行に speaker が無い時の話者"))},
                    {QStringLiteral("wait_seconds"),
                     integer(QStringLiteral("終わるまで待つ秒数 0〜540。省略は 540。終わらなければ job_id を返すので tts_wait で待つ"))}},
                   {QStringLiteral("lines")});
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.async = ttsReading;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("tts_synthesize");
        d.description = QStringLiteral("1 つの文を VOICEVOX で読み上げて wav にする（プロジェクトのフォルダの ai-tts/ "
                                       "に、文・話者・パラメーターのハッシュの名前で置く。同じ条件は作り直さない）。"
                                       "bin: true でビンへ入れ、track_id（音声トラック）と position を渡すとタイムラインに置く。台本の読み上げは tts_script");
        d.inputSchema =
            object(merge(QJsonObject{{QStringLiteral("text"), str(QStringLiteral("読み上げる文"))},
                                     {QStringLiteral("speaker"), any(QStringLiteral("話者。id か「ずんだもん」「ずんだもん/あまあま」の名前（tts_speakers）"))},
                                     {QStringLiteral("bin"), boolean(QStringLiteral("true ならビンへ入れる"))},
                                     {QStringLiteral("track_id"),
                                      integer(QStringLiteral("置く音声トラックの track_id（track_list の type=audio）。省略はタイムラインに置かない"))},
                                     {QStringLiteral("position"), num(QStringLiteral("置く位置（秒。position_frame も可）。track_id と一緒に指定。省略は 0"))},
                                     {QStringLiteral("wait_seconds"),
                                      integer(QStringLiteral("終わるまで待つ秒数 0〜540。省略は 540。終わらなければ job_id を返すので tts_wait で待つ"))}},
                         voiceProps()),
                   {QStringLiteral("text"), QStringLiteral("speaker")});
        d.async = ttsSynthesize;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("tts_script");
        d.description = QStringLiteral(
            "台本（行ごとに文・話者・間）を VOICEVOX で読み上げ、音声クリップを音声トラックへ順に並べる。1 回の呼び出しが undo 1 回。subtitles: true "
            "で同じ時刻に同じ文の字幕を付け、"
            "portraits: true で（portrait_register 済みの）立ち絵を画面の下の左右へ置いて、話している間は口パク・話し始めに跳ね・目パチを付ける。"
            "立ち絵は行ごとに、expression（表情。portrait_register で登録）・bounce（跳ねの強さ "
            "big/normal/sink/none）・portrait（hide/show。その行の間だけ隠す・出す）を"
            "指定できる。行をまたぐ区間や台詞の無い間（章扉・大きな図）の出し入れは portrait_events（行の番号で指定）。どれも省略すれば従来どおり。"
            "行の間は、省略すると同じ話者が続く時 0.4 秒・話者が替わる時 0.55 秒・問いかけ（？で終わる行）の後 0.75 "
            "秒（解説動画の例。pause_same・pause_change・pause_question で変えられる）。"
            "台本は、話者のキャラクターの口調（tts_speakers の tone）を守って書くこと。長い処理なので、終わらなければ job_id を返す（tts_wait で待つ）");
        QJsonObject lineProps = merge(
            QJsonObject{
                {QStringLiteral("text"), str(QStringLiteral("読み上げる文"))},
                {QStringLiteral("speaker"), any(QStringLiteral("話者（id か名前）。省略は上位の speaker"))},
                {QStringLiteral("pause"), num(QStringLiteral("この行の後の間（秒）。省略は話者・問いかけで決まる既定"))},
                {QStringLiteral("subtitle"), str(QStringLiteral("字幕の文字。省略は text（読みを直した文を text にした時に、表記を分ける）"))},
                {QStringLiteral("expression"),
                 str(QStringLiteral(
                     "立ち絵の表情名（portrait_register の expression で登録した名前）。この行の頭から次の行の頭まで、その表情の絵にする。"
                     "省略・登録の無い名前は既定の絵のまま（portraits: true の時だけ効く。登録の無い名前は結果の portrait.unknown_expressions に出る）"))},
                {QStringLiteral("bounce"),
                 any(QStringLiteral(
                     "この行の話し始めの跳ね。\"big\"（大きく跳ねる。既定の 1.8 倍）・\"normal\"（既定）・\"sink\"（沈む）・\"none\"（跳ねない）、"
                     "または倍率の数値（-3〜3。負は沈む）。portraits: true の時だけ効く"))},
                {QStringLiteral("portrait"),
                 enumStr(
                     {QStringLiteral("hide"), QStringLiteral("show")},
                     QStringLiteral("hide: この行の間は、この話者の立ち絵を出さない（口パク・目パチも置かない）。show: portrait_events の hide の区間の中でも、"
                                    "この行の間は出す。省略は指定なし。行をまたぐ区間・台詞の無い間（章扉など）は portrait_events で指定する"))},
                {QStringLiteral("track_id"),
                 integer(QStringLiteral("この行を置く音声トラック。省略は speaker_tracks → 上位の track_id → 自動で作る「読み上げ」トラック"))}},
            voiceProps());
        d.inputSchema = object(
            merge(
                QJsonObject{
                    {QStringLiteral("lines"),
                     array(object(lineProps, {QStringLiteral("text")}), QStringLiteral("台本の行。順に読み上げて並べる（500 行まで）"))},
                    {QStringLiteral("speaker"), any(QStringLiteral("行に speaker が無い時の話者"))},
                    {QStringLiteral("dry_run"),
                     boolean(QStringLiteral("true なら引数を検査して、行ごとの読み（tts_reading と同じ形）だけを返す。音声・ビン・トラックは作らない"))},
                    {QStringLiteral("position"), num(QStringLiteral("並べ始める位置（秒。position_frame も可）。省略は 0"))},
                    {QStringLiteral("track_id"), integer(QStringLiteral("置く音声トラック。省略は「読み上げ」トラックを作る"))},
                    {QStringLiteral("speaker_tracks"), any(QStringLiteral("キャラクター名 → 音声トラックの track_id（話者ごとにトラックを分ける時）"))},
                    {QStringLiteral("pause_same"), num(QStringLiteral("同じ話者が続く時の間（秒）。省略は 0.4"))},
                    {QStringLiteral("pause_change"), num(QStringLiteral("話者が替わる時の間（秒）。省略は 0.55"))},
                    {QStringLiteral("pause_question"), num(QStringLiteral("？で終わる行の後の間（秒）。省略は 0.75"))},
                    {QStringLiteral("subtitles"), boolean(QStringLiteral("true なら、各行の音声と同じ時刻に字幕を付ける"))},
                    {QStringLiteral("subtitle_layer"), integer(QStringLiteral("字幕の層。省略は 0"))},
                    {QStringLiteral("subtitle_colors"),
                     any(QStringLiteral("true なら話者ごとの縁取りの色のスタイルを作って使う（ずんだもん=緑・めたん=ピンクが既定の仮の色）。{キャラクター名: "
                                        "\"#rrggbb\"} で色も指定できる"))},
                    {QStringLiteral("portraits"), boolean(QStringLiteral("true なら立ち絵（portrait_register 済み）を置き、口パク・跳ね・目パチを付ける"))},
                    {QStringLiteral("portrait_tracks"),
                     any(QStringLiteral("キャラクター名 → {base: 絵のトラック, mouth: 口パクのトラック}（映像トラックの track_id）。省略は自動で作る"))},
                    {QStringLiteral("portrait_events"),
                     any(QStringLiteral(
                         "立ち絵の出し入れ（行をまたぐ区間）。[{before_line, action, character?}]。before_line は効き始める行（0 始まり。その行の頭から。"
                         "行数と同じなら最後の行の終わり）、action は \"hide\"（隠す）か \"show\"（出す）、character "
                         "を省くと全員（章扉・大きな図の間に両方を隠す時）。"
                         "hide から次の "
                         "show（無ければ最後）まで、その立ち絵のクリップを置かない。時刻は台本の行から決まるので、音声の長さが変わっても追従する"))},
                    {QStringLiteral("bounce_height"),
                     num(QStringLiteral("話し始めに跳ねる高さ（画面の高さに対する割合。行の bounce の倍率の基準）。省略は 0.02（仮の値）"))},
                    {QStringLiteral("bounce_seconds"), num(QStringLiteral("跳ねる長さ（秒）。省略は 0.2（仮の値）"))},
                    {QStringLiteral("blink_interval"), num(QStringLiteral("目パチの間隔（秒）。省略は 4（仮の値）。0 で目パチなし"))},
                    {QStringLiteral("blink_frames"), integer(QStringLiteral("目を閉じるフレーム数。省略は 3（仮の値）"))},
                    {QStringLiteral("dim_inactive"), boolean(QStringLiteral("true なら話していない側の立ち絵を暗くする。省略は false"))},
                    {QStringLiteral("dim_level"), num(QStringLiteral("暗くした時の明るさ（1 が元）。省略は 0.7（仮の値）"))},
                    {QStringLiteral("wait_seconds"),
                     integer(QStringLiteral("終わるまで待つ秒数 0〜540。省略は 540。終わらなければ job_id を返すので tts_wait で待つ"))}},
                voiceProps()),
            {QStringLiteral("lines")});
        d.async = ttsScript;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("tts_wait");
        d.description = QStringLiteral("tts_script・tts_synthesize が job_id を返した時に、終わるまで待って結果を取る");
        d.inputSchema = object({{QStringLiteral("job_id"), str(QStringLiteral("tts_script・tts_synthesize が返した job_id"))},
                                {QStringLiteral("timeout"), integer(QStringLiteral("待つ秒数 0〜540。省略は 540"))}},
                               {QStringLiteral("job_id")});
        d.readOnly = true;
        d.needsProject = false;
        d.async = ttsWait;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
