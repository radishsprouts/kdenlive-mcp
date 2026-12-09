/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 素材の解析のツール: media_probe / analyze_silence / analyze_speech / analyze_scenes / analyze_loudness /
 * transcribe / transcribe_wait / analysis_wait / analysis_abort
 *
 * ffmpeg・ffprobe・whisper-cli を QProcess で別のプロセスとして動かす。GUI のスレッドは止まらない。
 * - 解析は同時に 1 本だけ。重い処理なので、プロセスの優先度は「通常以下」にする（Windows）
 * - 結果は一時フォルダ（aiTempDir()/analysis）に保存し、同じファイル（大きさ・更新日時）・同じ区間・同じ引数なら再利用する
 * - 映像の解析は、ffmpeg の scale で縮小してから読む。長い素材も、区間を絞って解析できる
 * - 文字起こしは whisper.cpp の Vulkan 版（GPU）だけを使う。GPU で動いていないと分かったら、その場で止めて理由を返す
 */

#include "beats.h"
#include "toolcore.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "kdenlivesettings.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <memory>

namespace AiControl {

namespace {

constexpr int MaxWaitSeconds = 540; // 中継サーバーの tools/call の待ちは 10 分まで
constexpr int ResultVersion = 1;

double round3(double v)
{
    return std::round(v * 1000.0) / 1000.0;
}

double dbValue(const QString &text)
{
    if (text.contains(QLatin1String("inf"))) {
        return -1000.0;
    }
    return text.toDouble();
}

bool isNumber(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && args.value(key).isDouble();
}

/** ファイル上の時刻（秒）。数値か "SS.s" / "MM:SS.s" / "HH:MM:SS.s" */
bool parseSeconds(const QJsonValue &value, double &out, QString &error, const QString &key)
{
    if (value.isDouble()) {
        out = value.toDouble();
    } else if (value.isString()) {
        const QStringList parts = value.toString().trimmed().split(QLatin1Char(':'));
        if (parts.isEmpty() || parts.size() > 3) {
            error = QStringLiteral("「%1」の時刻の書式が読めません: %2").arg(key, value.toString());
            return false;
        }
        double seconds = 0;
        double scale = 1;
        for (int i = int(parts.size()) - 1; i >= 0; --i) {
            bool ok = false;
            const double v = parts.at(i).toDouble(&ok);
            if (!ok || v < 0) {
                error = QStringLiteral("「%1」の時刻の書式が読めません: %2").arg(key, value.toString());
                return false;
            }
            seconds += v * scale;
            scale *= 60;
        }
        out = seconds;
    } else {
        error = QStringLiteral("「%1」は秒（数値か \"00:01:02.5\" の文字列）で指定してください").arg(key);
        return false;
    }
    if (out < 0) {
        error = QStringLiteral("「%1」は 0 以上にしてください").arg(key);
        return false;
    }
    return true;
}

/** start / end / duration（ファイル上の秒）。end は省略なら -1（最後まで） */
bool readRange(const QJsonObject &args, double &start, double &end, QString &error)
{
    start = 0;
    end = -1;
    const auto present = [&](const QString &key) { return args.contains(key) && !args.value(key).isNull(); };
    if (present(QStringLiteral("start")) && !parseSeconds(args.value(QStringLiteral("start")), start, error, QStringLiteral("start"))) {
        return false;
    }
    if (present(QStringLiteral("end")) && present(QStringLiteral("duration"))) {
        error = QStringLiteral("「end」と「duration」は同時に指定できません");
        return false;
    }
    if (present(QStringLiteral("end"))) {
        if (!parseSeconds(args.value(QStringLiteral("end")), end, error, QStringLiteral("end"))) {
            return false;
        }
    } else if (present(QStringLiteral("duration"))) {
        double d = 0;
        if (!parseSeconds(args.value(QStringLiteral("duration")), d, error, QStringLiteral("duration"))) {
            return false;
        }
        end = start + d;
    }
    if (end >= 0 && end <= start) {
        error = QStringLiteral("区間の終わり（%1 秒）が始まり（%2 秒）以前です").arg(end).arg(start);
        return false;
    }
    return true;
}

/** 解析する素材のフルパス。path か bin_id（プロジェクトのビンのクリップ） */
bool resolveSourcePath(const QJsonObject &args, QString &path, ToolResult &fail)
{
    QString p = argString(args, QStringLiteral("path"));
    const QString binId = argString(args, QStringLiteral("bin_id"));
    if (p.isEmpty() && !binId.isEmpty()) {
        if (auto problem = checkProject()) {
            fail = *problem;
            return false;
        }
        auto model = pCore->projectItemModel();
        if (!model || !model->hasClip(binId)) {
            fail = ToolResult::fail(Code::NotFound, QStringLiteral("bin_id=%1 のクリップがありません。media_list で bin_id を確かめてください").arg(binId));
            return false;
        }
        p = model->getClipByBinID(binId)->url();
    }
    if (p.isEmpty()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("path（素材のフルパス）か bin_id（media_list のクリップ）を指定してください"));
        return false;
    }
    p = QDir::fromNativeSeparators(p);
    const QFileInfo info(p);
    if (!info.isAbsolute()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("path はフルパス（絶対パス）で指定してください: %1").arg(p));
        return false;
    }
    if (!info.exists() || !info.isFile()) {
        fail = ToolResult::fail(Code::NotFound, QStringLiteral("ファイルがありません: %1").arg(p));
        return false;
    }
    path = info.absoluteFilePath();
    return true;
}

void lowerPriority(QProcess *proc)
{
#ifdef Q_OS_WIN
    // BELOW_NORMAL_PRIORITY_CLASS。重い解析が Kdenlive の操作や利用者の他の作業を邪魔しないようにする
    proc->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) { args->flags |= 0x00004000UL; });
#else
    Q_UNUSED(proc)
#endif
}

/** 改行（\n か \r）で区切った行を取り出す。残りは buffer に残す */
template <typename F> void feedLines(QByteArray &buffer, const QByteArray &chunk, F &&handler)
{
    buffer.append(chunk);
    int from = 0;
    for (;;) {
        int nl = -1;
        for (int i = from; i < buffer.size(); ++i) {
            if (buffer.at(i) == '\n' || buffer.at(i) == '\r') {
                nl = i;
                break;
            }
        }
        if (nl < 0) {
            break;
        }
        if (nl > from) {
            handler(QString::fromUtf8(buffer.constData() + from, nl - from));
        }
        from = nl + 1;
    }
    buffer.remove(0, from);
    if (buffer.size() > (1 << 20)) {
        buffer.clear();
    }
}

// ---- ジョブ ----

struct Waiter
{
    ToolReply reply;
    std::shared_ptr<bool> answered;
    int limit{1000};
};

struct Job
{
    QString id;
    QString kind;
    QString state{QStringLiteral("running")}; // running / finished / failed / aborted
    QString phase;
    QString path;
    double reqStart{0};
    double reqEnd{-1};
    double start{0}; // 実際に解析する区間（ファイル上の秒）
    double end{0};
    double fileDuration{0};
    bool hasVideo{false};
    bool hasAudio{false};
    QJsonObject params;
    QString cacheKey;
    QString cacheFile;
    double progress{0.0}; // 0〜100（%）。0.1 刻み
    QJsonObject result;
    QString errorCode;
    QString error;
    QJsonObject errorExtra;
    QElapsedTimer timer;
    qint64 elapsedMs{0};
    QPointer<QProcess> process;
    QList<Waiter> waiters;
    QStringList tempFiles;
    QString logTail;

    // silence / speech
    QList<QPair<double, double>> silences;
    double openSilence{-1};
    // scenes
    QList<QPair<double, double>> scenes; // 時刻, スコア
    bool hwaccel{false};
    // loudness
    double windowIndex{-1};
    double windowBestT{0};
    double windowBestV{-1000};
    QList<QPair<double, double>> windowPeaks;
    double momentaryMax{-1000};
    double shortTermMax{-1000};
    bool inSummary{false};
    double integrated{-1000};
    double range{0};
    double truePeak{-1000};
    bool haveIntegrated{false};
    bool haveTruePeak{false};
    // beats
    std::shared_ptr<BeatDetector> beat;
    QByteArray beatPending;
    bool timelineAlign{false};
    QString binId;
    // transcribe
    QString wavPath;
    QString whisperPrefix;
    QString gpuName;
    bool gpuOk{false};
    bool cpuFallback{false};
    double vulkanMb{-1};
    double modelMb{-1};

    bool running() const { return state == QLatin1String("running"); }
};

QHash<QString, std::shared_ptr<Job>> &jobs()
{
    static QHash<QString, std::shared_ptr<Job>> all;
    return all;
}

QStringList &jobOrder()
{
    static QStringList order;
    return order;
}

int &jobCounter()
{
    static int counter = 0;
    return counter;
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

QString cacheDir()
{
    const QString dir = QDir(aiTempDir()).absoluteFilePath(QStringLiteral("analysis"));
    QDir().mkpath(dir);
    return dir;
}

QString toKey(const QString &kind, const QString &path, double start, double end, const QJsonObject &params, const QString &extra)
{
    const QFileInfo info(path);
    QJsonObject key;
    key.insert(QStringLiteral("v"), ResultVersion);
    key.insert(QStringLiteral("kind"), kind);
    key.insert(QStringLiteral("path"), QDir::fromNativeSeparators(info.absoluteFilePath()).toLower());
    key.insert(QStringLiteral("size"), double(info.size()));
    key.insert(QStringLiteral("mtime"), double(info.lastModified().toMSecsSinceEpoch()));
    key.insert(QStringLiteral("start"), start);
    key.insert(QStringLiteral("end"), end);
    key.insert(QStringLiteral("params"), params);
    key.insert(QStringLiteral("extra"), extra);
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(key).toJson(QJsonDocument::Compact), QCryptographicHash::Sha1).toHex());
}

/** 返す配列の長さを limit までにする。全部は result_path のファイルにある */
QJsonObject shapeResult(const QJsonObject &full, int limit)
{
    QJsonObject out = full;
    bool truncated = false;
    bool segmentsCut = false;
    const QStringList keys = {QStringLiteral("ranges"),           QStringLiteral("speech"), QStringLiteral("scenes"), QStringLiteral("segments"),
                              QStringLiteral("short_term_peaks"), QStringLiteral("words"),  QStringLiteral("beats"),  QStringLiteral("downbeats")};
    for (const QString &key : keys) {
        const QJsonArray array = out.value(key).toArray();
        const int cap = key == QLatin1String("words") ? limit * 10 : limit;
        if (array.size() > cap) {
            QJsonArray cut;
            for (int i = 0; i < cap; ++i) {
                cut.append(array.at(i));
            }
            out.insert(key, cut);
            out.insert(key + QStringLiteral("_total"), int(array.size()));
            truncated = true;
            if (key == QLatin1String("segments")) {
                segmentsCut = true;
            }
        }
    }
    if (segmentsCut) {
        out.remove(QStringLiteral("srt"));
        out.insert(QStringLiteral("srt_omitted"), true);
    }
    if (truncated) {
        out.insert(QStringLiteral("truncated"), true);
        out.insert(
            QStringLiteral("note"),
            QStringLiteral(
                "件数が多いので先頭だけ返しました。全部は result_path のファイル（JSON）にあります。limit を増やすか、区間（start / end）を絞ってください"));
    }
    return out;
}

QJsonObject jobInfo(const Job &job)
{
    QJsonObject o;
    o.insert(QStringLiteral("job_id"), job.id);
    o.insert(QStringLiteral("kind"), job.kind);
    o.insert(QStringLiteral("state"), job.state);
    o.insert(QStringLiteral("progress"), job.progress);
    if (!job.phase.isEmpty()) {
        o.insert(QStringLiteral("phase"), job.phase);
    }
    const qint64 elapsed = job.running() ? job.timer.elapsed() : job.elapsedMs;
    o.insert(QStringLiteral("elapsed_seconds"), std::round(double(elapsed) / 100.0) / 10.0);
    if (job.running() && job.progress >= 0.5 && job.progress < 100) {
        o.insert(QStringLiteral("remaining_seconds_estimate"), std::round(double(elapsed) / 1000.0 * (100 - job.progress) / job.progress));
    }
    o.insert(QStringLiteral("path"), job.path);
    if (job.end > job.start) {
        o.insert(QStringLiteral("analyzed_start"), round3(job.start));
        o.insert(QStringLiteral("analyzed_end"), round3(job.end));
    }
    if (job.fileDuration > 0) {
        o.insert(QStringLiteral("file_duration_seconds"), round3(job.fileDuration));
    }
    o.insert(QStringLiteral("cached"), false);
    o.insert(QStringLiteral("result_path"), job.cacheFile);
    return o;
}

ToolResult jobResult(const Job &job, int limit)
{
    QJsonObject info = jobInfo(job);
    if (job.state == QLatin1String("finished")) {
        QJsonObject full = job.result;
        if (job.kind == QLatin1String("analyze_beats") && job.timelineAlign) {
            QString error;
            if (!addBeatTimelineAlignment(full, job.path, job.binId, error)) {
                return ToolResult::fail(Code::Failed, error, info);
            }
        }
        QJsonObject data = shapeResult(full, limit);
        for (auto it = info.begin(); it != info.end(); ++it) {
            data.insert(it.key(), it.value());
        }
        return ToolResult::ok(data,
                              QStringLiteral("解析が終わりました（%1・%2 秒）").arg(job.kind).arg(info.value(QStringLiteral("elapsed_seconds")).toDouble()));
    }
    if (job.state == QLatin1String("running")) {
        return ToolResult::ok(
            info,
            QStringLiteral("解析中です（%1・%2%）。analysis_wait（文字起こしなら transcribe_wait）でもう一度待ってください").arg(job.kind).arg(job.progress));
    }
    if (job.state == QLatin1String("aborted")) {
        return ToolResult::fail(Code::Failed, QStringLiteral("解析は中止されました（%1）").arg(job.kind), info);
    }
    for (auto it = job.errorExtra.begin(); it != job.errorExtra.end(); ++it) {
        info.insert(it.key(), it.value());
    }
    return ToolResult::fail(job.errorCode.isEmpty() ? Code::Failed : job.errorCode, job.error, info);
}

void pruneJobs()
{
    // 終わったジョブは新しい 8 件だけ残す
    int finished = 0;
    for (const QString &id : jobOrder()) {
        auto it = jobs().constFind(id);
        if (it != jobs().constEnd() && !it.value()->running()) {
            ++finished;
        }
    }
    QStringList keep;
    for (const QString &id : jobOrder()) {
        auto it = jobs().constFind(id);
        if (it == jobs().constEnd()) {
            continue;
        }
        if (!it.value()->running() && finished > 8) {
            jobs().remove(id);
            --finished;
            continue;
        }
        keep << id;
    }
    jobOrder() = keep;
}

void finishJob(const std::shared_ptr<Job> &job, const QString &state, const QString &code = QString(), const QString &error = QString(),
               const QJsonObject &extra = QJsonObject())
{
    if (!job->running()) {
        return;
    }
    job->state = state;
    job->elapsedMs = job->timer.elapsed();
    if (state == QLatin1String("finished")) {
        job->progress = 100;
    }
    job->errorCode = code;
    job->error = error;
    job->errorExtra = extra;
    for (const QString &file : std::as_const(job->tempFiles)) {
        QFile::remove(file);
    }
    job->tempFiles.clear();
    if (job->process && state != QLatin1String("finished")) {
        job->process->kill();
    }
    const QList<Waiter> waiters = job->waiters;
    job->waiters.clear();
    for (const Waiter &w : waiters) {
        if (!*w.answered) {
            *w.answered = true;
            w.reply(jobResult(*job, w.limit));
        }
    }
    pruneJobs();
}

void waitJob(const std::shared_ptr<Job> &job, int seconds, int limit, ToolReply reply)
{
    if (!job->running() || seconds <= 0) {
        reply(jobResult(*job, limit));
        return;
    }
    auto answered = std::make_shared<bool>(false);
    job->waiters.append({reply, answered, limit});
    QTimer::singleShot(seconds * 1000, qApp, [job, answered, reply, limit]() {
        if (*answered) {
            return;
        }
        *answered = true;
        reply(jobResult(*job, limit));
    });
}

void ensureQuitHook()
{
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    // Kdenlive の終了時に、解析のプロセスを残さない
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, qApp, []() {
        for (const auto &job : std::as_const(jobs())) {
            if (job->running() && job->process) {
                job->process->kill();
                job->process->waitForFinished(2000);
            }
            for (const QString &file : std::as_const(job->tempFiles)) {
                QFile::remove(file);
            }
        }
    });
}

void appendLog(const std::shared_ptr<Job> &job, const QString &line)
{
    job->logTail.append(line);
    job->logTail.append(QLatin1Char('\n'));
    if (job->logTail.size() > 6000) {
        job->logTail = job->logTail.right(6000);
    }
}

/** 外部プロセスを動かす。出力は行ごとに onOut / onErr へ渡す。終了は onDone（ジョブが終わっていたら呼ばない） */
void spawn(const std::shared_ptr<Job> &job, const QString &program, const QStringList &args, std::function<void(const QString &)> onOut,
           std::function<void(const QString &)> onErr, std::function<void(int, QProcess::ExitStatus)> onDone)
{
    auto *proc = new QProcess(qApp);
    proc->setProcessChannelMode(QProcess::SeparateChannels);
    lowerPriority(proc);
    job->process = proc;
    auto outBuf = std::make_shared<QByteArray>();
    auto errBuf = std::make_shared<QByteArray>();
    QObject::connect(proc, &QProcess::readyReadStandardOutput, qApp, [proc, outBuf, onOut]() { feedLines(*outBuf, proc->readAllStandardOutput(), onOut); });
    QObject::connect(proc, &QProcess::readyReadStandardError, qApp, [proc, errBuf, onErr]() { feedLines(*errBuf, proc->readAllStandardError(), onErr); });
    QObject::connect(proc, &QProcess::errorOccurred, qApp, [job, proc, program](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            finishJob(job, QStringLiteral("failed"), Code::Failed, QStringLiteral("プロセスを起動できませんでした: %1").arg(program));
            proc->deleteLater();
        }
    });
    QObject::connect(proc, &QProcess::finished, qApp, [proc, outBuf, errBuf, onOut, onErr, onDone](int code, QProcess::ExitStatus status) {
        feedLines(*outBuf, proc->readAllStandardOutput() + "\n", onOut);
        feedLines(*errBuf, proc->readAllStandardError() + "\n", onErr);
        proc->deleteLater();
        onDone(code, status);
    });
    proc->start(program, args);
}

// ---- ffprobe ----

struct ProbeInfo
{
    bool ok{false};
    QString error;
    QJsonObject json;
    double duration{0};
    bool hasVideo{false};
    bool hasAudio{false};
};

void probeFile(const QString &path, std::function<void(const ProbeInfo &)> done)
{
    const QString ffprobe = findMediaTool(KdenliveSettings::ffprobepath(), QStringLiteral("ffprobe"));
    if (ffprobe.isEmpty()) {
        ProbeInfo info;
        info.error = QStringLiteral("ffprobe が見つかりません。Kdenlive の設定（環境）でパスを確かめてください");
        done(info);
        return;
    }
    auto *proc = new QProcess(qApp);
    proc->setProcessChannelMode(QProcess::SeparateChannels);
    auto answered = std::make_shared<bool>(false);
    auto answer = [answered, done](const ProbeInfo &info) {
        if (!*answered) {
            *answered = true;
            done(info);
        }
    };
    QObject::connect(proc, &QProcess::errorOccurred, qApp, [proc, answer, ffprobe](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            ProbeInfo info;
            info.error = QStringLiteral("ffprobe を起動できませんでした: %1").arg(ffprobe);
            answer(info);
            proc->deleteLater();
        }
    });
    QObject::connect(proc, &QProcess::finished, qApp, [proc, answer, path](int code, QProcess::ExitStatus status) {
        const QByteArray out = proc->readAllStandardOutput();
        const QString err = QString::fromUtf8(proc->readAllStandardError());
        proc->deleteLater();
        ProbeInfo info;
        const QJsonObject json = QJsonDocument::fromJson(out).object();
        if (status != QProcess::NormalExit || code != 0 || json.isEmpty()) {
            info.error = QStringLiteral("ファイルを読めません（動画・音声ではない、または壊れています）: %1\n%2").arg(path, err.left(600));
            answer(info);
            return;
        }
        info.json = json;
        info.duration = json.value(QStringLiteral("format")).toObject().value(QStringLiteral("duration")).toString().toDouble();
        for (const QJsonValue &v : json.value(QStringLiteral("streams")).toArray()) {
            const QString type = v.toObject().value(QStringLiteral("codec_type")).toString();
            if (type == QLatin1String("video") &&
                v.toObject().value(QStringLiteral("disposition")).toObject().value(QStringLiteral("attached_pic")).toInt() == 0) {
                info.hasVideo = true;
            } else if (type == QLatin1String("audio")) {
                info.hasAudio = true;
            }
        }
        info.ok = true;
        answer(info);
    });
    QTimer::singleShot(60000, proc, [proc, answer, path]() {
        if (proc->state() != QProcess::NotRunning) {
            proc->kill();
            ProbeInfo info;
            info.error = QStringLiteral("ffprobe が 60 秒で終わりませんでした: %1").arg(path);
            answer(info);
        }
    });
    proc->start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-print_format"), QStringLiteral("json"),
                          QStringLiteral("-show_format"), QStringLiteral("-show_streams"), path});
}

QJsonObject streamJson(const QJsonObject &s)
{
    QJsonObject o;
    const QString type = s.value(QStringLiteral("codec_type")).toString();
    o.insert(QStringLiteral("index"), s.value(QStringLiteral("index")).toInt());
    o.insert(QStringLiteral("type"), type);
    o.insert(QStringLiteral("codec"), s.value(QStringLiteral("codec_name")).toString());
    const double bitRate = s.value(QStringLiteral("bit_rate")).toString().toDouble();
    if (bitRate > 0) {
        o.insert(QStringLiteral("bit_rate"), bitRate);
    }
    if (type == QLatin1String("video")) {
        const int width = s.value(QStringLiteral("width")).toInt();
        const int height = s.value(QStringLiteral("height")).toInt();
        o.insert(QStringLiteral("width"), width);
        o.insert(QStringLiteral("height"), height);
        o.insert(QStringLiteral("pix_fmt"), s.value(QStringLiteral("pix_fmt")).toString());
        const QString profile = s.value(QStringLiteral("profile")).toString();
        if (!profile.isEmpty()) {
            o.insert(QStringLiteral("profile"), profile);
        }
        for (const QString &key : {QStringLiteral("avg_frame_rate"), QStringLiteral("r_frame_rate")}) {
            const QStringList rate = s.value(key).toString().split(QLatin1Char('/'));
            if (rate.size() == 2 && rate.at(1).toDouble() > 0 && rate.at(0).toDouble() > 0) {
                o.insert(QStringLiteral("fps"), round3(rate.at(0).toDouble() / rate.at(1).toDouble()));
                break;
            }
        }
        const int frames = s.value(QStringLiteral("nb_frames")).toString().toInt();
        if (frames > 0) {
            o.insert(QStringLiteral("frames"), frames);
        }
        // 回転（スマートフォンの縦撮りなど）。90 / 270 度なら、表示される縦横は入れ替わる
        int rotation = s.value(QStringLiteral("tags")).toObject().value(QStringLiteral("rotate")).toString().toInt();
        for (const QJsonValue &sd : s.value(QStringLiteral("side_data_list")).toArray()) {
            if (sd.toObject().contains(QStringLiteral("rotation"))) {
                rotation = int(std::llround(sd.toObject().value(QStringLiteral("rotation")).toDouble()));
            }
        }
        rotation = ((rotation % 360) + 360) % 360;
        o.insert(QStringLiteral("rotation"), rotation);
        const bool swap = rotation == 90 || rotation == 270;
        o.insert(QStringLiteral("display_width"), swap ? height : width);
        o.insert(QStringLiteral("display_height"), swap ? width : height);
        const QString field = s.value(QStringLiteral("field_order")).toString();
        if (!field.isEmpty()) {
            o.insert(QStringLiteral("field_order"), field);
        }
    } else if (type == QLatin1String("audio")) {
        o.insert(QStringLiteral("sample_rate"), s.value(QStringLiteral("sample_rate")).toString().toInt());
        o.insert(QStringLiteral("channels"), s.value(QStringLiteral("channels")).toInt());
        o.insert(QStringLiteral("channel_layout"), s.value(QStringLiteral("channel_layout")).toString());
    }
    const QString language = s.value(QStringLiteral("tags")).toObject().value(QStringLiteral("language")).toString();
    if (!language.isEmpty()) {
        o.insert(QStringLiteral("language"), language);
    }
    return o;
}

void toolMediaProbe(const QJsonObject &args, ToolReply reply)
{
    QString path;
    ToolResult fail;
    if (!resolveSourcePath(args, path, fail)) {
        reply(fail);
        return;
    }
    probeFile(path, [path, reply](const ProbeInfo &info) {
        if (!info.ok) {
            reply(ToolResult::fail(Code::Failed, info.error));
            return;
        }
        const QJsonObject format = info.json.value(QStringLiteral("format")).toObject();
        QJsonObject data;
        data.insert(QStringLiteral("path"), path);
        data.insert(QStringLiteral("size_bytes"), format.value(QStringLiteral("size")).toString().toDouble());
        data.insert(QStringLiteral("format"), format.value(QStringLiteral("format_name")).toString());
        data.insert(QStringLiteral("duration_seconds"), round3(info.duration));
        data.insert(QStringLiteral("bit_rate"), format.value(QStringLiteral("bit_rate")).toString().toDouble());
        data.insert(QStringLiteral("has_video"), info.hasVideo);
        data.insert(QStringLiteral("has_audio"), info.hasAudio);
        QJsonArray streams;
        bool haveVideo = false;
        bool haveAudio = false;
        for (const QJsonValue &v : info.json.value(QStringLiteral("streams")).toArray()) {
            const QJsonObject s = streamJson(v.toObject());
            streams.append(s);
            const QString type = s.value(QStringLiteral("type")).toString();
            if (type == QLatin1String("video") && !haveVideo && info.hasVideo) {
                haveVideo = true;
                data.insert(QStringLiteral("video"), s);
            } else if (type == QLatin1String("audio") && !haveAudio) {
                haveAudio = true;
                data.insert(QStringLiteral("audio"), s);
            }
        }
        data.insert(QStringLiteral("streams"), streams);
        reply(ToolResult::ok(data, QStringLiteral("%1（%2 秒）").arg(QFileInfo(path).fileName()).arg(round3(info.duration))));
    });
}

// ---- 解析の引数 ----

bool normalizeParams(const QString &kind, const QJsonObject &args, QJsonObject &p, QString &error)
{
    // 範囲の外の値は、黙って丸めずに拒否する（指定の間違いに気付けるように）
    const auto num = [&](const QString &key, double fallback, double lo, double hi, bool asInt = false) {
        double v = fallback;
        if (isNumber(args, key)) {
            v = args.value(key).toDouble();
            if (v < lo || v > hi) {
                error = QStringLiteral("「%1」は %2 〜 %3 の範囲で指定してください（指定: %4）").arg(key).arg(lo).arg(hi).arg(v);
                return false;
            }
        }
        if (asInt) {
            p.insert(key, int(v));
        } else {
            p.insert(key, v);
        }
        return true;
    };
    if (kind == QLatin1String("analyze_silence")) {
        return num(QStringLiteral("threshold_db"), -35, -90, -5) && num(QStringLiteral("min_duration"), 0.5, 0.05, 600);
    }
    if (kind == QLatin1String("analyze_speech")) {
        return num(QStringLiteral("threshold_db"), -35, -90, -5) && num(QStringLiteral("min_silence"), 0.4, 0.05, 600) &&
               num(QStringLiteral("min_speech"), 0.3, 0.0, 600) && num(QStringLiteral("padding"), 0.0, 0.0, 5.0);
    }
    if (kind == QLatin1String("analyze_scenes")) {
        return num(QStringLiteral("threshold"), 10, 1, 100) && num(QStringLiteral("width"), 320, 64, 1280, true) &&
               num(QStringLiteral("min_gap"), 0.5, 0.0, 600);
    }
    if (kind == QLatin1String("analyze_loudness")) {
        return num(QStringLiteral("peaks"), 10, 1, 200, true) && num(QStringLiteral("peak_window"), 10, 1, 600);
    }
    if (kind == QLatin1String("analyze_beats")) {
        return true; // 引数なし（timeline は結果の後処理で、キャッシュの鍵に入れない）
    }
    if (kind == QLatin1String("transcribe")) {
        const QString language = argString(args, QStringLiteral("language")).trimmed();
        p.insert(QStringLiteral("language"), language.isEmpty() ? QStringLiteral("ja") : language);
        p.insert(QStringLiteral("prompt"), argString(args, QStringLiteral("prompt")).trimmed());
        return num(QStringLiteral("max_segment_chars"), 0, 0, 200, true);
    }
    error = QStringLiteral("不明な解析です: %1").arg(kind);
    return false;
}

QString whisperCliPath()
{
    const QString env = qEnvironmentVariable("KDENLIVE_AI_WHISPER_CLI");
    return env.isEmpty() ? QStringLiteral("whisper-cli.exe") : QDir::fromNativeSeparators(env);
}

QString whisperModelPath()
{
    const QString env = qEnvironmentVariable("KDENLIVE_AI_WHISPER_MODEL");
    return env.isEmpty() ? QStringLiteral("ggml-large-v3-turbo.bin") : QDir::fromNativeSeparators(env);
}

// ---- ffmpeg の解析（無音・話している区間・場面転換・ラウドネス）----

QStringList ffmpegBase(const Job &job)
{
    QStringList args = {QStringLiteral("-hide_banner"), QStringLiteral("-nostdin"),  QStringLiteral("-nostats"), QStringLiteral("-loglevel"),
                        QStringLiteral("info"),         QStringLiteral("-progress"), QStringLiteral("pipe:1")};
    if (job.start > 0.0005) {
        args << QStringLiteral("-ss") << QString::number(job.start, 'f', 3);
    }
    args << QStringLiteral("-t") << QString::number(job.end - job.start, 'f', 3);
    return args;
}

void handleProgress(const std::shared_ptr<Job> &job, const QString &line, double scale = 1.0, double offset = 0.0)
{
    static const QRegularExpression rx(QStringLiteral("^out_time_us=(\\d+)"));
    const auto m = rx.match(line);
    if (!m.hasMatch()) {
        return;
    }
    const double span = job->end - job->start;
    if (span <= 0) {
        return;
    }
    const double fraction = std::clamp(m.captured(1).toDouble() / 1e6 / span, 0.0, 1.0);
    job->progress = std::round(std::min(99.0, offset + fraction * 100.0 * scale) * 10.0) / 10.0;
}

void handleFfmpegLine(const std::shared_ptr<Job> &job, const QString &line)
{
    appendLog(job, line);
    if (job->kind == QLatin1String("analyze_silence") || job->kind == QLatin1String("analyze_speech")) {
        static const QRegularExpression rx(QStringLiteral("silence_(start|end):\\s*(-?[\\d.]+)"));
        const auto m = rx.match(line);
        if (!m.hasMatch()) {
            return;
        }
        const double value = m.captured(2).toDouble() + job->start;
        if (m.captured(1) == QLatin1String("start")) {
            job->openSilence = std::max(job->start, value);
        } else if (job->openSilence >= 0) {
            job->silences.append({job->openSilence, std::min(job->end, value)});
            job->openSilence = -1;
        } else {
            job->silences.append({job->start, std::min(job->end, value)}); // 区間の頭から続いていた無音
        }
    } else if (job->kind == QLatin1String("analyze_scenes")) {
        static const QRegularExpression rx(QStringLiteral("lavfi\\.scd\\.score:\\s*([\\d.]+),\\s*lavfi\\.scd\\.time:\\s*([\\d.]+)"));
        const auto m = rx.match(line);
        if (m.hasMatch()) {
            job->scenes.append({m.captured(2).toDouble() + job->start, m.captured(1).toDouble()});
        }
    } else if (job->kind == QLatin1String("analyze_loudness")) {
        if (line.contains(QLatin1String("Summary:"))) {
            job->inSummary = true;
            return;
        }
        if (job->inSummary) {
            static const QRegularExpression integrated(QStringLiteral("^\\s*I:\\s+(-?[\\d.]+|-?inf)\\s+LUFS"));
            static const QRegularExpression range(QStringLiteral("^\\s*LRA:\\s+(-?[\\d.]+)\\s+LU"));
            static const QRegularExpression peak(QStringLiteral("^\\s*Peak:\\s+(-?[\\d.]+|-?inf)\\s+dBFS"));
            if (auto m = integrated.match(line); m.hasMatch()) {
                job->integrated = dbValue(m.captured(1));
                job->haveIntegrated = true;
            } else if (auto m2 = range.match(line); m2.hasMatch()) {
                job->range = m2.captured(1).toDouble();
            } else if (auto m3 = peak.match(line); m3.hasMatch()) {
                job->truePeak = dbValue(m3.captured(1));
                job->haveTruePeak = true;
            }
            return;
        }
        static const QRegularExpression frame(
            QStringLiteral("\\bt:\\s*([\\d.]+)\\s+TARGET:\\S+\\s+LUFS\\s+M:\\s*(-?[\\d.]+|-?inf)\\s+S:\\s*(-?[\\d.]+|-?inf)"));
        const auto m = frame.match(line);
        if (!m.hasMatch()) {
            return;
        }
        const double t = m.captured(1).toDouble() + job->start;
        const double momentary = dbValue(m.captured(2));
        const double shortTerm = dbValue(m.captured(3));
        job->momentaryMax = std::max(job->momentaryMax, momentary);
        job->shortTermMax = std::max(job->shortTermMax, shortTerm);
        const double window = job->params.value(QStringLiteral("peak_window")).toDouble(10.0);
        const double index = std::floor((t - job->start) / window);
        if (job->windowIndex >= 0 && index != job->windowIndex) {
            job->windowPeaks.append({job->windowBestT, job->windowBestV});
            job->windowBestV = -1000;
        }
        job->windowIndex = index;
        if (shortTerm > job->windowBestV) {
            job->windowBestV = shortTerm;
            job->windowBestT = t;
        }
    }
}

QJsonObject range3(double start, double end)
{
    QJsonObject o;
    o.insert(QStringLiteral("start"), round3(start));
    o.insert(QStringLiteral("end"), round3(end));
    o.insert(QStringLiteral("duration"), round3(end - start));
    return o;
}

QJsonObject buildResult(const std::shared_ptr<Job> &job)
{
    QJsonObject r;
    const QJsonObject &p = job->params;
    if (job->openSilence >= 0 && (job->kind == QLatin1String("analyze_silence") || job->kind == QLatin1String("analyze_speech"))) {
        job->silences.append({job->openSilence, job->end}); // 最後まで続く無音
        job->openSilence = -1;
    }
    if (job->kind == QLatin1String("analyze_silence")) {
        QJsonArray ranges;
        double total = 0;
        for (const auto &s : std::as_const(job->silences)) {
            ranges.append(range3(s.first, s.second));
            total += s.second - s.first;
        }
        r.insert(QStringLiteral("ranges"), ranges);
        r.insert(QStringLiteral("count"), int(job->silences.size()));
        r.insert(QStringLiteral("total_silence_seconds"), round3(total));
        r.insert(QStringLiteral("threshold_db"), p.value(QStringLiteral("threshold_db")));
        r.insert(QStringLiteral("min_duration"), p.value(QStringLiteral("min_duration")));
    } else if (job->kind == QLatin1String("analyze_speech")) {
        const double minSpeech = p.value(QStringLiteral("min_speech")).toDouble();
        const double pad = p.value(QStringLiteral("padding")).toDouble();
        QList<QPair<double, double>> speech;
        double cursor = job->start;
        for (const auto &s : std::as_const(job->silences)) {
            if (s.first - cursor >= std::max(minSpeech, 0.001)) {
                speech.append({cursor, s.first});
            }
            cursor = std::max(cursor, s.second);
        }
        if (job->end - cursor >= std::max(minSpeech, 0.001)) {
            speech.append({cursor, job->end});
        }
        if (pad > 0) {
            QList<QPair<double, double>> merged;
            for (const auto &s : std::as_const(speech)) {
                const double a = std::max(job->start, s.first - pad);
                const double b = std::min(job->end, s.second + pad);
                if (!merged.isEmpty() && a <= merged.last().second) {
                    merged.last().second = std::max(merged.last().second, b);
                } else {
                    merged.append({a, b});
                }
            }
            speech = merged;
        }
        QJsonArray ranges;
        double total = 0;
        for (const auto &s : std::as_const(speech)) {
            ranges.append(range3(s.first, s.second));
            total += s.second - s.first;
        }
        r.insert(QStringLiteral("speech"), ranges);
        r.insert(QStringLiteral("count"), int(speech.size()));
        r.insert(QStringLiteral("total_speech_seconds"), round3(total));
        r.insert(QStringLiteral("analyzed_seconds"), round3(job->end - job->start));
        r.insert(QStringLiteral("threshold_db"), p.value(QStringLiteral("threshold_db")));
        r.insert(QStringLiteral("min_silence"), p.value(QStringLiteral("min_silence")));
    } else if (job->kind == QLatin1String("analyze_scenes")) {
        const double minGap = p.value(QStringLiteral("min_gap")).toDouble();
        QJsonArray list;
        double last = -1e9;
        for (const auto &s : std::as_const(job->scenes)) {
            if (s.first - last < minGap) {
                continue;
            }
            last = s.first;
            QJsonObject o;
            o.insert(QStringLiteral("time"), round3(s.first));
            o.insert(QStringLiteral("score"), round3(s.second));
            list.append(o);
        }
        r.insert(QStringLiteral("scenes"), list);
        r.insert(QStringLiteral("count"), int(list.size()));
        r.insert(QStringLiteral("threshold"), p.value(QStringLiteral("threshold")));
    } else if (job->kind == QLatin1String("analyze_loudness")) {
        if (job->windowIndex >= 0) {
            job->windowPeaks.append({job->windowBestT, job->windowBestV});
        }
        QList<QPair<double, double>> peaks = job->windowPeaks;
        std::sort(peaks.begin(), peaks.end(), [](const QPair<double, double> &a, const QPair<double, double> &b) { return a.second > b.second; });
        const int count = std::min<int>(int(peaks.size()), p.value(QStringLiteral("peaks")).toInt(10));
        QJsonArray list;
        for (int i = 0; i < count; ++i) {
            QJsonObject o;
            o.insert(QStringLiteral("time"), round3(peaks.at(i).first));
            o.insert(QStringLiteral("short_term_lufs"), round3(peaks.at(i).second));
            list.append(o);
        }
        if (job->haveIntegrated) {
            r.insert(QStringLiteral("integrated_lufs"), job->integrated);
        }
        r.insert(QStringLiteral("loudness_range_lu"), job->range);
        if (job->haveTruePeak) {
            r.insert(QStringLiteral("true_peak_dbtp"), job->truePeak);
        }
        r.insert(QStringLiteral("momentary_max_lufs"), job->momentaryMax);
        r.insert(QStringLiteral("short_term_max_lufs"), job->shortTermMax);
        r.insert(QStringLiteral("short_term_peaks"), list);
        r.insert(QStringLiteral("peak_window_seconds"), p.value(QStringLiteral("peak_window")));
    }
    r.insert(QStringLiteral("analyzed_start"), round3(job->start));
    r.insert(QStringLiteral("analyzed_end"), round3(job->end));
    r.insert(QStringLiteral("file_duration_seconds"), round3(job->fileDuration));
    r.insert(QStringLiteral("realtime_factor"), job->timer.elapsed() > 0 ? round3((job->end - job->start) / (double(job->timer.elapsed()) / 1000.0)) : 0.0);
    return r;
}

void saveResult(const std::shared_ptr<Job> &job)
{
    QJsonObject stored = job->result;
    stored.insert(QStringLiteral("result_version"), ResultVersion);
    QFile file(job->cacheFile);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(stored).toJson(QJsonDocument::Compact));
    }
}

void startFfmpegAnalysis(const std::shared_ptr<Job> &job)
{
    const QString ffmpeg = findMediaTool(KdenliveSettings::ffmpegpath(), QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty()) {
        finishJob(job, QStringLiteral("failed"), Code::NotReady, QStringLiteral("ffmpeg が見つかりません。Kdenlive の設定（環境）でパスを確かめてください"));
        return;
    }
    job->silences.clear();
    job->scenes.clear();
    job->openSilence = -1;
    job->progress = 0;
    QStringList args = ffmpegBase(*job);
    const QJsonObject &p = job->params;
    if (job->kind == QLatin1String("analyze_silence") || job->kind == QLatin1String("analyze_speech")) {
        const double minDuration = job->kind == QLatin1String("analyze_silence") ? p.value(QStringLiteral("min_duration")).toDouble()
                                                                                 : p.value(QStringLiteral("min_silence")).toDouble();
        job->phase = QStringLiteral("音声の無音を調べています");
        args << QStringLiteral("-i") << job->path << QStringLiteral("-vn") << QStringLiteral("-sn") << QStringLiteral("-dn") << QStringLiteral("-map")
             << QStringLiteral("0:a:0") << QStringLiteral("-af")
             << QStringLiteral("silencedetect=noise=%1dB:d=%2").arg(p.value(QStringLiteral("threshold_db")).toDouble()).arg(minDuration);
    } else if (job->kind == QLatin1String("analyze_scenes")) {
        job->phase = QStringLiteral("映像を縮小して場面転換を調べています");
        if (job->hwaccel) {
            args << QStringLiteral("-hwaccel") << QStringLiteral("auto");
        }
        args << QStringLiteral("-i") << job->path << QStringLiteral("-an") << QStringLiteral("-sn") << QStringLiteral("-dn") << QStringLiteral("-map")
             << QStringLiteral("0:v:0") << QStringLiteral("-vf")
             << QStringLiteral("scale=%1:-2:flags=fast_bilinear,scdet=t=%2")
                    .arg(p.value(QStringLiteral("width")).toInt())
                    .arg(p.value(QStringLiteral("threshold")).toDouble());
    } else {
        job->phase = QStringLiteral("ラウドネスを測っています");
        args << QStringLiteral("-i") << job->path << QStringLiteral("-vn") << QStringLiteral("-sn") << QStringLiteral("-dn") << QStringLiteral("-map")
             << QStringLiteral("0:a:0") << QStringLiteral("-af") << QStringLiteral("ebur128=peak=true");
        job->windowIndex = -1;
        job->windowBestV = -1000;
        job->windowPeaks.clear();
        job->inSummary = false;
        job->haveIntegrated = false;
        job->haveTruePeak = false;
    }
    args << QStringLiteral("-f") << QStringLiteral("null") << QStringLiteral("-");
    spawn(
        job, ffmpeg, args, [job](const QString &line) { handleProgress(job, line); }, [job](const QString &line) { handleFfmpegLine(job, line); },
        [job](int code, QProcess::ExitStatus status) {
            if (!job->running()) {
                return;
            }
            if (status != QProcess::NormalExit || code != 0) {
                if (job->hwaccel) {
                    // ハードウェアデコードが使えない素材・環境。CPU のデコードでやり直す
                    job->hwaccel = false;
                    startFfmpegAnalysis(job);
                    return;
                }
                finishJob(job, QStringLiteral("failed"), Code::Failed,
                          QStringLiteral("ffmpeg の解析が失敗しました（終了コード %1）。\n%2").arg(code).arg(job->logTail.right(1200)));
                return;
            }
            job->result = buildResult(job);
            saveResult(job);
            finishJob(job, QStringLiteral("finished"));
        });
}

// ---- 文字起こし（whisper.cpp の Vulkan 版）----

QString srtTime(qint64 ms)
{
    const qint64 h = ms / 3600000;
    const qint64 m = (ms / 60000) % 60;
    const qint64 s = (ms / 1000) % 60;
    return QStringLiteral("%1:%2:%3,%4")
        .arg(h, 2, 10, QLatin1Char('0'))
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(s, 2, 10, QLatin1Char('0'))
        .arg(ms % 1000, 3, 10, QLatin1Char('0'));
}

void rejectCpu(const std::shared_ptr<Job> &job, const QString &reason, const QString &line)
{
    if (!job->running() || job->cpuFallback) {
        return;
    }
    job->cpuFallback = true;
    QJsonObject extra;
    extra.insert(QStringLiteral("reason"), QStringLiteral("NOT_ON_GPU"));
    extra.insert(QStringLiteral("log_line"), line);
    extra.insert(QStringLiteral("log_tail"), job->logTail.right(1500));
    finishJob(job, QStringLiteral("failed"), Code::Failed,
              QStringLiteral("whisper が GPU（Vulkan）で動いていないので、その場で止めました（CPU の版には切り替えません）。理由: %1\nログの行: %2")
                  .arg(reason, line),
              extra);
}

void handleWhisperLine(const std::shared_ptr<Job> &job, const QString &line)
{
    appendLog(job, line);
    if (!job->running()) {
        return;
    }
    if (line.contains(QLatin1String("ggml_vulkan: 0 = "))) {
        job->gpuName = line.mid(line.indexOf(QLatin1String("ggml_vulkan: 0 = ")) + 17).section(QLatin1Char('|'), 0, 0).trimmed();
    }
    if (line.contains(QLatin1String("using Vulkan"))) {
        job->gpuOk = true;
        return;
    }
    if (line.contains(QRegularExpression(QStringLiteral("use gpu\\s*=\\s*0")))) {
        rejectCpu(job, QStringLiteral("GPU の利用が無効（use gpu = 0）です"), line);
        return;
    }
    if (line.contains(QLatin1String("no GPU found")) || line.contains(QLatin1String("failed to initialize GPU")) ||
        line.contains(QLatin1String("No devices found"))) {
        rejectCpu(job, QStringLiteral("GPU を見つけられませんでした"), line);
        return;
    }
    static const QRegularExpression vulkanSize(QStringLiteral("Vulkan\\d+ total size\\s*=\\s*([\\d.]+)\\s*MB"));
    static const QRegularExpression modelSize(QStringLiteral("model size\\s*=\\s*([\\d.]+)\\s*MB"));
    if (auto m = vulkanSize.match(line); m.hasMatch()) {
        job->vulkanMb = m.captured(1).toDouble();
    } else if (auto m2 = modelSize.match(line); m2.hasMatch()) {
        job->modelMb = m2.captured(1).toDouble();
        if (job->modelMb > 0 && job->vulkanMb >= 0 && job->vulkanMb < job->modelMb * 0.5) {
            rejectCpu(job, QStringLiteral("モデル（%1 MB）の半分以上が GPU のメモリ（%2 MB）に載っていません").arg(job->modelMb).arg(job->vulkanMb), line);
            return;
        }
    }
    if (line.startsWith(QLatin1String("main: processing")) && !job->gpuOk) {
        rejectCpu(job, QStringLiteral("GPU（Vulkan）を使う表示（using Vulkan）が出ないまま、推論が始まりました"), line);
        return;
    }
    static const QRegularExpression progress(QStringLiteral("progress\\s*=\\s*(\\d+)%"));
    if (auto m = progress.match(line); m.hasMatch()) {
        job->phase = QStringLiteral("GPU（%1）で文字起こししています").arg(job->gpuName.isEmpty() ? QStringLiteral("Vulkan") : job->gpuName);
        job->progress = std::min(99.0, 8.0 + m.captured(1).toInt() * 0.91);
    }
}

void finishTranscribe(const std::shared_ptr<Job> &job)
{
    QFile file(job->whisperPrefix + QStringLiteral(".json"));
    if (!file.open(QIODevice::ReadOnly)) {
        finishJob(job, QStringLiteral("failed"), Code::Failed,
                  QStringLiteral("whisper の出力（JSON）を読めません: %1\n%2").arg(file.fileName(), job->logTail.right(800)));
        return;
    }
    const QJsonObject json = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    if (!job->gpuOk) {
        rejectCpu(job, QStringLiteral("GPU（Vulkan）を使う表示（using Vulkan）がログに無いまま終わりました"), job->logTail.right(300));
        return;
    }
    QJsonArray segments;
    QJsonArray words;
    QString text;
    QString srt;
    int index = 0;
    for (const QJsonValue &sv : json.value(QStringLiteral("transcription")).toArray()) {
        const QJsonObject seg = sv.toObject();
        const QString segText = seg.value(QStringLiteral("text")).toString().trimmed();
        const qint64 from = qint64(seg.value(QStringLiteral("offsets")).toObject().value(QStringLiteral("from")).toDouble());
        const qint64 to = qint64(seg.value(QStringLiteral("offsets")).toObject().value(QStringLiteral("to")).toDouble());
        const qint64 offsetMs = qint64(std::llround(job->start * 1000.0));
        if (segText.isEmpty()) {
            continue;
        }
        QJsonObject o;
        o.insert(QStringLiteral("start"), round3(double(from + offsetMs) / 1000.0));
        o.insert(QStringLiteral("end"), round3(double(to + offsetMs) / 1000.0));
        o.insert(QStringLiteral("text"), segText);
        segments.append(o);
        text += segText;
        ++index;
        srt += QStringLiteral("%1\n%2 --> %3\n%4\n\n").arg(index).arg(srtTime(from + offsetMs), srtTime(to + offsetMs), segText);
        for (const QJsonValue &tv : seg.value(QStringLiteral("tokens")).toArray()) {
            const QJsonObject token = tv.toObject();
            const QString tokenText = token.value(QStringLiteral("text")).toString();
            if (tokenText.startsWith(QLatin1String("[_")) || tokenText.trimmed().isEmpty()) {
                continue;
            }
            const QJsonObject offsets = token.value(QStringLiteral("offsets")).toObject();
            QJsonObject w;
            w.insert(QStringLiteral("start"), round3((offsets.value(QStringLiteral("from")).toDouble() + double(offsetMs)) / 1000.0));
            w.insert(QStringLiteral("end"), round3((offsets.value(QStringLiteral("to")).toDouble() + double(offsetMs)) / 1000.0));
            w.insert(QStringLiteral("text"), tokenText);
            w.insert(QStringLiteral("p"), round3(token.value(QStringLiteral("p")).toDouble()));
            words.append(w);
        }
    }
    const QString srtPath = job->cacheFile.left(job->cacheFile.size() - 5) + QStringLiteral(".srt");
    QFile srtFile(srtPath);
    if (srtFile.open(QIODevice::WriteOnly)) {
        srtFile.write(srt.toUtf8());
    }
    QJsonObject r;
    r.insert(QStringLiteral("language"), json.value(QStringLiteral("result")).toObject().value(QStringLiteral("language")).toString());
    r.insert(QStringLiteral("text"), text);
    r.insert(QStringLiteral("segments"), segments);
    r.insert(QStringLiteral("segment_count"), int(segments.size()));
    r.insert(QStringLiteral("words"), words);
    r.insert(QStringLiteral("srt"), srt);
    r.insert(QStringLiteral("srt_path"), srtPath);
    r.insert(QStringLiteral("source_path"), job->path); // transcript_search が素材のパスから結果を探すのに使う
    r.insert(QStringLiteral("time_base"), QStringLiteral("素材ファイルの先頭からの秒（区間を指定しても、時刻は素材の時刻のまま）"));
    QJsonObject gpu;
    gpu.insert(QStringLiteral("backend"), QStringLiteral("Vulkan0"));
    gpu.insert(QStringLiteral("device"), job->gpuName);
    gpu.insert(QStringLiteral("confirmed"), true);
    r.insert(QStringLiteral("gpu"), gpu);
    r.insert(QStringLiteral("model"), whisperModelPath());
    r.insert(QStringLiteral("analyzed_start"), round3(job->start));
    r.insert(QStringLiteral("analyzed_end"), round3(job->end));
    r.insert(QStringLiteral("file_duration_seconds"), round3(job->fileDuration));
    r.insert(QStringLiteral("realtime_factor"), job->timer.elapsed() > 0 ? round3((job->end - job->start) / (double(job->timer.elapsed()) / 1000.0)) : 0.0);
    job->result = r;
    saveResult(job);
    finishJob(job, QStringLiteral("finished"));
}

void startWhisper(const std::shared_ptr<Job> &job)
{
    const QJsonObject &p = job->params;
    QStringList args = {QStringLiteral("-m"),  whisperModelPath(),     QStringLiteral("-f"),
                        job->wavPath,          QStringLiteral("-l"),   p.value(QStringLiteral("language")).toString(),
                        QStringLiteral("-oj"), QStringLiteral("-ojf"), QStringLiteral("-of"),
                        job->whisperPrefix,    QStringLiteral("-pp")};
    if (p.value(QStringLiteral("max_segment_chars")).toInt() > 0) {
        args << QStringLiteral("-ml") << QString::number(p.value(QStringLiteral("max_segment_chars")).toInt());
    }
    if (!p.value(QStringLiteral("prompt")).toString().isEmpty()) {
        args << QStringLiteral("--prompt") << p.value(QStringLiteral("prompt")).toString() << QStringLiteral("--carry-initial-prompt");
    }
    job->phase = QStringLiteral("文字起こしのモデルを GPU に載せています");
    job->progress = 8;
    job->logTail.clear();
    spawn(
        job, whisperCliPath(), args, [](const QString &) {}, [job](const QString &line) { handleWhisperLine(job, line); },
        [job](int code, QProcess::ExitStatus status) {
            if (!job->running()) {
                return;
            }
            if (status != QProcess::NormalExit || code != 0) {
                finishJob(job, QStringLiteral("failed"), Code::Failed,
                          QStringLiteral("whisper-cli が失敗しました（終了コード %1）。\n%2").arg(code).arg(job->logTail.right(1200)));
                return;
            }
            finishTranscribe(job);
        });
}

// ---- 拍の検出（aubio）----

void startBeats(const std::shared_ptr<Job> &job)
{
    if (!BeatDetector::available()) {
        finishJob(job, QStringLiteral("failed"), Code::NotReady, QStringLiteral("この Kdenlive は拍の検出（aubio）なしでビルドされています"));
        return;
    }
    const QString ffmpeg = findMediaTool(KdenliveSettings::ffmpegpath(), QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty()) {
        finishJob(job, QStringLiteral("failed"), Code::NotReady, QStringLiteral("ffmpeg が見つかりません。Kdenlive の設定（環境）でパスを確かめてください"));
        return;
    }
    job->beat = std::make_shared<BeatDetector>();
    if (!job->beat->valid()) {
        finishJob(job, QStringLiteral("failed"), Code::Failed, QStringLiteral("拍の検出（aubio）を初期化できませんでした"));
        return;
    }
    job->progress = 0;
    job->phase = QStringLiteral("音を読んで拍を検出しています（aubio）");
    job->logTail.clear();
    QStringList args = {QStringLiteral("-hide_banner"), QStringLiteral("-nostdin"), QStringLiteral("-nostats"), QStringLiteral("-loglevel"),
                        QStringLiteral("error")};
    if (job->start > 0.0005) {
        args << QStringLiteral("-ss") << QString::number(job->start, 'f', 3);
    }
    args << QStringLiteral("-t") << QString::number(job->end - job->start, 'f', 3) << QStringLiteral("-i") << job->path << QStringLiteral("-vn")
         << QStringLiteral("-sn") << QStringLiteral("-dn") << QStringLiteral("-map") << QStringLiteral("0:a:0") << QStringLiteral("-ac") << QStringLiteral("1")
         << QStringLiteral("-ar") << QString::number(BeatDetector::SampleRate) << QStringLiteral("-f") << QStringLiteral("f32le") << QStringLiteral("pipe:1");
    auto *proc = new QProcess(qApp);
    proc->setProcessChannelMode(QProcess::SeparateChannels);
    lowerPriority(proc);
    job->process = proc;
    const auto consume = [job, proc]() {
        job->beatPending.append(proc->readAllStandardOutput());
        const int usable = int(job->beatPending.size() / int(sizeof(float))) * int(sizeof(float));
        if (usable > 0 && job->running()) {
            job->beat->feed(reinterpret_cast<const float *>(job->beatPending.constData()), usable / int(sizeof(float)));
            job->beatPending.remove(0, usable);
            const double span = job->end - job->start;
            if (span > 0) {
                job->progress = std::min(99.0, std::round(job->beat->processedSeconds() / span * 1000.0) / 10.0);
            }
        }
    };
    QObject::connect(proc, &QProcess::readyReadStandardOutput, qApp, consume);
    QObject::connect(proc, &QProcess::readyReadStandardError, qApp, [job, proc]() { appendLog(job, QString::fromUtf8(proc->readAllStandardError())); });
    QObject::connect(proc, &QProcess::errorOccurred, qApp, [job, proc, ffmpeg](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            finishJob(job, QStringLiteral("failed"), Code::Failed, QStringLiteral("プロセスを起動できませんでした: %1").arg(ffmpeg));
            proc->deleteLater();
        }
    });
    QObject::connect(proc, &QProcess::finished, qApp, [job, proc, consume](int code, QProcess::ExitStatus status) {
        consume();
        appendLog(job, QString::fromUtf8(proc->readAllStandardError()));
        proc->deleteLater();
        if (!job->running()) {
            return;
        }
        if (status != QProcess::NormalExit || code != 0) {
            finishJob(job, QStringLiteral("failed"), Code::Failed,
                      QStringLiteral("ffmpeg の音声の読み出しが失敗しました（終了コード %1）。\n%2").arg(code).arg(job->logTail.right(1200)));
            return;
        }
        job->beat->finish();
        QJsonArray beats;
        for (double t : job->beat->beats()) {
            beats.append(round3(job->start + t));
        }
        QJsonArray downbeats;
        for (double t : job->beat->downbeats()) {
            downbeats.append(round3(job->start + t));
        }
        QJsonObject r;
        r.insert(QStringLiteral("bpm"), round3(job->beat->bpm()));
        r.insert(QStringLiteral("beats"), beats);
        r.insert(QStringLiteral("beat_count"), int(beats.size()));
        r.insert(QStringLiteral("downbeats"), downbeats);
        r.insert(QStringLiteral("downbeat_note"),
                 QStringLiteral("aubio は小節の頭を出さないので、4 拍子と仮定し、拍ごとの音の強さが最大になる並びを小節の頭にしています"));
        r.insert(QStringLiteral("engine"), QStringLiteral("aubio"));
        r.insert(QStringLiteral("time_base"), QStringLiteral("素材ファイルの先頭からの秒（区間を指定しても、時刻は素材の時刻のまま）"));
        r.insert(QStringLiteral("analyzed_start"), round3(job->start));
        r.insert(QStringLiteral("analyzed_end"), round3(job->end));
        r.insert(QStringLiteral("file_duration_seconds"), round3(job->fileDuration));
        if (beats.isEmpty()) {
            r.insert(QStringLiteral("note"), QStringLiteral("拍を検出できませんでした（拍の無い音、または短すぎる区間です）"));
        }
        job->result = r;
        saveResult(job);
        finishJob(job, QStringLiteral("finished"));
    });
    proc->start(ffmpeg, args);
}

void startTranscribe(const std::shared_ptr<Job> &job)
{
    const QString ffmpeg = findMediaTool(KdenliveSettings::ffmpegpath(), QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty()) {
        finishJob(job, QStringLiteral("failed"), Code::NotReady, QStringLiteral("ffmpeg が見つかりません。Kdenlive の設定（環境）でパスを確かめてください"));
        return;
    }
    job->wavPath = QDir(cacheDir()).absoluteFilePath(QStringLiteral("work-%1.wav").arg(job->id));
    job->whisperPrefix = QDir(cacheDir()).absoluteFilePath(QStringLiteral("work-%1").arg(job->id));
    job->tempFiles << job->wavPath << job->whisperPrefix + QStringLiteral(".json");
    job->phase = QStringLiteral("音声を 16kHz のモノラルに取り出しています");
    QStringList args = ffmpegBase(*job);
    args << QStringLiteral("-i") << job->path << QStringLiteral("-vn") << QStringLiteral("-sn") << QStringLiteral("-dn") << QStringLiteral("-map")
         << QStringLiteral("0:a:0") << QStringLiteral("-ac") << QStringLiteral("1") << QStringLiteral("-ar") << QStringLiteral("16000")
         << QStringLiteral("-c:a") << QStringLiteral("pcm_s16le") << QStringLiteral("-y") << job->wavPath;
    spawn(
        job, ffmpeg, args, [job](const QString &line) { handleProgress(job, line, 0.08, 0); }, [job](const QString &line) { appendLog(job, line); },
        [job](int code, QProcess::ExitStatus status) {
            if (!job->running()) {
                return;
            }
            if (status != QProcess::NormalExit || code != 0 || !QFileInfo::exists(job->wavPath)) {
                finishJob(job, QStringLiteral("failed"), Code::Failed,
                          QStringLiteral("音声の取り出し（ffmpeg）が失敗しました（終了コード %1）。\n%2").arg(code).arg(job->logTail.right(1200)));
                return;
            }
            startWhisper(job);
        });
}

// ---- ツールの入口 ----

void runJob(const QString &kind, const QJsonObject &args, ToolReply reply)
{
    ToolResult fail;
    QString path;
    if (!resolveSourcePath(args, path, fail)) {
        reply(fail);
        return;
    }
    double start = 0;
    double end = -1;
    QString error;
    if (!readRange(args, start, end, error)) {
        reply(ToolResult::fail(Code::BadArgument, error));
        return;
    }
    QJsonObject params;
    if (!normalizeParams(kind, args, params, error)) {
        reply(ToolResult::fail(Code::BadArgument, error));
        return;
    }
    const int limit = std::clamp(argInt(args, QStringLiteral("limit"), 1000), 1, 100000);
    const int wait = std::clamp(argInt(args, QStringLiteral("wait_seconds"), MaxWaitSeconds), 0, MaxWaitSeconds);

    QString extra;
    if (kind == QLatin1String("transcribe")) {
        const QString cli = whisperCliPath();
        const QString model = whisperModelPath();
        if (!QFileInfo::exists(cli)) {
            reply(ToolResult::fail(Code::NotReady, QStringLiteral("文字起こしの実行ファイル（whisper.cpp の Vulkan 版 whisper-cli.exe）がありません: "
                                                                  "%1。環境変数 KDENLIVE_AI_WHISPER_CLI で置き場所を指定できます。"
                                                                  "GPU を使わない版には切り替えません")
                                                       .arg(cli)));
            return;
        }
        if (!QFileInfo::exists(model)) {
            reply(ToolResult::fail(
                Code::NotReady,
                QStringLiteral("文字起こしのモデル（ggml-large-v3-turbo.bin）がありません: %1。環境変数 KDENLIVE_AI_WHISPER_MODEL で置き場所を指定できます")
                    .arg(model)));
            return;
        }
        extra = QStringLiteral("%1|%2|%3|%4")
                    .arg(model)
                    .arg(QFileInfo(model).size())
                    .arg(QFileInfo(cli).size())
                    .arg(QFileInfo(cli).lastModified().toMSecsSinceEpoch());
    }
    const QString key = toKey(kind, path, start, end, params, extra);
    const QString cacheFile = QDir(cacheDir()).absoluteFilePath(key + QStringLiteral(".json"));

    // 同じファイル・同じ区間・同じ引数の結果があれば再利用する
    if (!argBool(args, QStringLiteral("refresh"), false)) {
        QFile file(cacheFile);
        if (file.open(QIODevice::ReadOnly)) {
            QJsonObject stored = QJsonDocument::fromJson(file.readAll()).object();
            file.close();
            bool usable = stored.value(QStringLiteral("result_version")).toInt() == ResultVersion;
            const QString srtPath = stored.value(QStringLiteral("srt_path")).toString();
            if (usable && !srtPath.isEmpty() && !QFileInfo::exists(srtPath)) {
                usable = false;
            }
            if (usable) {
                stored.remove(QStringLiteral("result_version"));
                if (kind == QLatin1String("analyze_beats") && argBool(args, QStringLiteral("timeline"), false)) {
                    QString alignError;
                    if (!addBeatTimelineAlignment(stored, path, argString(args, QStringLiteral("bin_id")), alignError)) {
                        reply(ToolResult::fail(Code::Failed, alignError));
                        return;
                    }
                }
                QJsonObject data = shapeResult(stored, limit);
                data.insert(QStringLiteral("kind"), kind);
                data.insert(QStringLiteral("state"), QStringLiteral("finished"));
                data.insert(QStringLiteral("cached"), true);
                data.insert(QStringLiteral("path"), path);
                data.insert(QStringLiteral("result_path"), cacheFile);
                reply(ToolResult::ok(data, QStringLiteral("前回の解析の結果を再利用しました（%1）").arg(kind)));
                return;
            }
        }
    }
    if (auto busy = activeJob()) {
        QJsonObject extraInfo = jobInfo(*busy);
        reply(ToolResult::fail(
            Code::Failed,
            QStringLiteral(
                "別の解析が実行中です（%1・job_id=%2・%3%）。解析は 1 本ずつ動かします。analysis_wait で終わるのを待つか、analysis_abort で止めてください")
                .arg(busy->kind, busy->id)
                .arg(busy->progress),
            extraInfo));
        return;
    }

    ensureQuitHook();
    auto job = std::make_shared<Job>();
    job->id = QStringLiteral("analysis-%1").arg(++jobCounter());
    job->kind = kind;
    job->path = path;
    job->reqStart = start;
    job->reqEnd = end;
    job->start = start;
    job->params = params;
    job->cacheKey = key;
    job->cacheFile = cacheFile;
    job->timelineAlign = kind == QLatin1String("analyze_beats") && argBool(args, QStringLiteral("timeline"), false);
    job->binId = argString(args, QStringLiteral("bin_id"));
    job->phase = QStringLiteral("ファイルを調べています");
    job->timer.start();
    jobs().insert(job->id, job);
    jobOrder() << job->id;
    waitJob(job, wait, limit, reply);

    probeFile(path, [job](const ProbeInfo &info) {
        if (!job->running()) {
            return;
        }
        if (!info.ok) {
            finishJob(job, QStringLiteral("failed"), Code::Failed, info.error);
            return;
        }
        job->fileDuration = info.duration;
        job->hasVideo = info.hasVideo;
        job->hasAudio = info.hasAudio;
        if (info.duration <= 0) {
            finishJob(job, QStringLiteral("failed"), Code::Failed, QStringLiteral("ファイルの長さが分かりません: %1").arg(job->path));
            return;
        }
        if (job->reqStart >= info.duration) {
            finishJob(job, QStringLiteral("failed"), Code::BadArgument,
                      QStringLiteral("start（%1 秒）が素材の長さ（%2 秒）以降です").arg(job->reqStart).arg(round3(info.duration)));
            return;
        }
        job->start = job->reqStart;
        job->end = job->reqEnd < 0 ? info.duration : std::min(job->reqEnd, info.duration);
        const bool needsVideo = job->kind == QLatin1String("analyze_scenes");
        if (needsVideo && !info.hasVideo) {
            finishJob(job, QStringLiteral("failed"), Code::BadArgument,
                      QStringLiteral("この素材には映像がありません（場面転換は映像で調べます）: %1").arg(job->path));
            return;
        }
        if (!needsVideo && !info.hasAudio) {
            finishJob(job, QStringLiteral("failed"), Code::BadArgument, QStringLiteral("この素材には音声がありません: %1").arg(job->path));
            return;
        }
        if (job->kind == QLatin1String("transcribe")) {
            startTranscribe(job);
        } else if (job->kind == QLatin1String("analyze_beats")) {
            startBeats(job);
        } else {
            job->hwaccel = needsVideo;
            startFfmpegAnalysis(job);
        }
    });
}

void toolAnalysisWait(const QJsonObject &args, ToolReply reply)
{
    const QString id = argString(args, QStringLiteral("job_id"));
    auto it = jobs().constFind(id);
    if (it == jobs().constEnd()) {
        reply(ToolResult::fail(Code::NotFound,
                               QStringLiteral("job_id=%1 の解析がありません。解析・文字起こしのツールが返した job_id を指定してください").arg(id)));
        return;
    }
    const int seconds = std::clamp(argInt(args, QStringLiteral("timeout"), MaxWaitSeconds), 0, MaxWaitSeconds);
    const int limit = std::clamp(argInt(args, QStringLiteral("limit"), 1000), 1, 100000);
    waitJob(it.value(), seconds, limit, reply);
}

ToolResult toolAnalysisAbort(const QJsonObject &args)
{
    const QString id = argString(args, QStringLiteral("job_id"));
    auto it = jobs().constFind(id);
    if (it == jobs().constEnd()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("job_id=%1 の解析がありません").arg(id));
    }
    const std::shared_ptr<Job> job = it.value();
    if (!job->running()) {
        return ToolResult::ok(jobInfo(*job), QStringLiteral("この解析は既に終わっています（%1）").arg(job->state));
    }
    finishJob(job, QStringLiteral("aborted"));
    return ToolResult::ok(jobInfo(*job), QStringLiteral("解析を中止しました。プロセスも止めました"));
}

QJsonObject sourceProps()
{
    using namespace Schema;
    return {{QStringLiteral("path"), str(QStringLiteral("素材のフルパス（動画・音声）。path か bin_id のどちらか"))},
            {QStringLiteral("bin_id"), str(QStringLiteral("path の代わりに、media_list のクリップ（その素材ファイルを解析する）"))},
            {QStringLiteral("start"), any(QStringLiteral("解析する区間の始まり（素材ファイルの秒。数値か \"00:10:00\" の文字列）。省略は先頭"))},
            {QStringLiteral("end"), any(QStringLiteral("区間の終わり（秒）。省略は最後まで。duration とは同時に指定できない"))},
            {QStringLiteral("duration"), any(QStringLiteral("区間の長さ（秒）。end の代わり"))},
            {QStringLiteral("limit"), integer(QStringLiteral("返す配列の最大件数。省略は 1000。全部は result_path のファイルにある"))},
            {QStringLiteral("wait_seconds"),
             integer(QStringLiteral(
                 "終わるまで待つ秒数 0〜540。省略は 540。0 ならすぐ job_id を返す。終わらなければ job_id と進み具合を返すので analysis_wait で待つ"))},
            {QStringLiteral("refresh"), boolean(QStringLiteral("true なら前回の結果を使わずやり直す"))}};
}

QJsonObject mergeProps(QJsonObject a, const QJsonObject &b)
{
    for (auto it = b.begin(); it != b.end(); ++it) {
        a.insert(it.key(), it.value());
    }
    return a;
}

// ---- transcript_search ----

/** 文字起こしの結果（transcribe の result_path の JSON と同じ形）を読む。segments が無ければ空 */
QJsonObject readTranscriptFile(const QString &file)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QJsonObject json = QJsonDocument::fromJson(f.readAll()).object();
    return json.contains(QStringLiteral("segments")) ? json : QJsonObject();
}

ToolResult toolTranscriptSearch(const QJsonObject &args)
{
    const QString queryText = argString(args, QStringLiteral("query"));
    if (queryText.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("query（探す言葉。正規表現）を指定してください"));
    }
    QRegularExpression regex(queryText, QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    if (!regex.isValid()) {
        return ToolResult::fail(
            Code::BadArgument,
            QStringLiteral("query が正規表現として正しくありません: %1（%2 文字目）").arg(regex.errorString()).arg(regex.patternErrorOffset()));
    }
    const double contextSeconds =
        std::clamp(args.contains(QStringLiteral("context_seconds")) ? args.value(QStringLiteral("context_seconds")).toDouble() : 0.0, 0.0, 120.0);
    const int limit = std::clamp(argInt(args, QStringLiteral("limit"), 50), 1, 1000);
    double from = 0;
    double to = -1;
    QString error;
    if (!readRange(args, from, to, error)) {
        return ToolResult::fail(Code::BadArgument, error);
    }

    // 文字起こしの結果を集める（複数の区間を別々に文字起こししていれば、全部を合わせる）
    QList<QJsonObject> transcripts;
    QStringList sources;
    const QString jobId = argString(args, QStringLiteral("job_id"));
    const QString pathArg = argString(args, QStringLiteral("path"));
    if (jobId.isEmpty() == pathArg.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("job_id か path のどちらか 1 つを指定してください"));
    }
    if (!jobId.isEmpty()) {
        const auto it = jobs().constFind(jobId);
        if (it == jobs().constEnd()) {
            return ToolResult::fail(
                Code::NotFound,
                QStringLiteral("job_id=%1 の解析がありません（古いジョブは忘れられます。transcribe の result_path か素材の path を使ってください）")
                    .arg(jobId));
        }
        const Job &job = *it.value();
        if (job.kind != QLatin1String("transcribe")) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("job_id=%1 は文字起こし（transcribe）ではありません（%2）").arg(jobId, job.kind));
        }
        if (job.state != QLatin1String("finished")) {
            return ToolResult::fail(Code::NotReady,
                                    QStringLiteral("その文字起こしはまだ終わっていません（状態: %1）。transcribe_wait で待ってください").arg(job.state));
        }
        transcripts << job.result;
        sources << job.cacheFile;
    } else if (pathArg.endsWith(QLatin1String(".json"), Qt::CaseInsensitive)) {
        const QJsonObject json = readTranscriptFile(pathArg);
        if (json.isEmpty()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("文字起こしの結果（segments を持つ JSON）として読めません: %1").arg(pathArg));
        }
        transcripts << json;
        sources << pathArg;
    } else {
        // 素材のパス。解析の結果の置き場（キャッシュ）から、その素材の文字起こしを探す
        ToolResult fail;
        QString media;
        if (!resolveSourcePath(args, media, fail)) {
            return fail;
        }
        const QString want = QDir::fromNativeSeparators(QFileInfo(media).absoluteFilePath()).toLower();
        const QFileInfoList files = QDir(cacheDir()).entryInfoList({QStringLiteral("*.json")}, QDir::Files, QDir::Time);
        for (const QFileInfo &fi : files) {
            const QJsonObject json = readTranscriptFile(fi.absoluteFilePath());
            if (json.isEmpty()) {
                continue;
            }
            if (QDir::fromNativeSeparators(QFileInfo(json.value(QStringLiteral("source_path")).toString()).absoluteFilePath()).toLower() == want) {
                transcripts << json;
                sources << fi.absoluteFilePath();
            }
        }
        if (transcripts.isEmpty()) {
            return ToolResult::fail(
                Code::NotFound,
                QStringLiteral(
                    "この素材の文字起こしの結果が見つかりません: %1。先に transcribe で文字起こしをしてください"
                    "（この機能を入れる前の結果は素材と結び付かないので、transcribe を refresh: true でやり直すか、result_path を path に指定してください）")
                    .arg(media));
        }
    }

    // 区間ごとの結果を合わせる（同じ区間・同じ文は 1 つにする）
    struct Seg
    {
        double start;
        double end;
        QString text;
    };
    QList<Seg> segs;
    QList<QJsonObject> words;
    QSet<QString> seen;
    for (const QJsonObject &t : std::as_const(transcripts)) {
        for (const QJsonValue &v : t.value(QStringLiteral("segments")).toArray()) {
            const QJsonObject o = v.toObject();
            Seg seg{o.value(QStringLiteral("start")).toDouble(), o.value(QStringLiteral("end")).toDouble(), o.value(QStringLiteral("text")).toString()};
            const QString key = QStringLiteral("%1|%2|%3").arg(seg.start).arg(seg.end).arg(seg.text);
            if (seen.contains(key)) {
                continue;
            }
            seen.insert(key);
            segs << seg;
        }
        for (const QJsonValue &v : t.value(QStringLiteral("words")).toArray()) {
            words << v.toObject();
        }
    }
    std::sort(segs.begin(), segs.end(), [](const Seg &a, const Seg &b) { return a.start < b.start; });
    std::sort(words.begin(), words.end(), [](const QJsonObject &a, const QJsonObject &b) {
        return a.value(QStringLiteral("start")).toDouble() < b.value(QStringLiteral("start")).toDouble();
    });

    QJsonArray matches;
    int total = 0;
    for (int i = 0; i < segs.size(); ++i) {
        const Seg &seg = segs.at(i);
        if (seg.end < from || (to >= 0 && seg.start > to)) {
            continue;
        }
        if (!regex.match(seg.text).hasMatch()) {
            continue;
        }
        ++total;
        if (matches.size() >= limit) {
            continue;
        }
        QJsonObject m;
        m.insert(QStringLiteral("start"), round3(seg.start));
        m.insert(QStringLiteral("end"), round3(seg.end));
        m.insert(QStringLiteral("text"), seg.text);
        const auto m1 = regex.match(seg.text);
        m.insert(QStringLiteral("matched"), m1.captured(0));
        // 語（トークン）ごとの時刻。結果に語の時刻があれば、この区間の分を付ける
        QJsonArray ws;
        for (const QJsonObject &w : std::as_const(words)) {
            const double ws0 = w.value(QStringLiteral("start")).toDouble();
            if (ws0 >= seg.end) {
                break;
            }
            if (w.value(QStringLiteral("end")).toDouble() > seg.start) {
                ws.append(w);
            }
        }
        if (!ws.isEmpty()) {
            m.insert(QStringLiteral("words"), ws);
        }
        if (contextSeconds > 0) {
            QString before;
            QString after;
            for (int j = i - 1; j >= 0 && seg.start - segs.at(j).end <= contextSeconds; --j) {
                before.prepend(segs.at(j).text);
            }
            for (int j = i + 1; j < segs.size() && segs.at(j).start - seg.end <= contextSeconds; ++j) {
                after.append(segs.at(j).text);
            }
            m.insert(QStringLiteral("context_before"), before);
            m.insert(QStringLiteral("context_after"), after);
        }
        matches.append(m);
    }
    QJsonObject data;
    data.insert(QStringLiteral("matches"), matches);
    data.insert(QStringLiteral("count"), int(matches.size()));
    data.insert(QStringLiteral("total_matches"), total);
    data.insert(QStringLiteral("segments_searched"), int(segs.size()));
    data.insert(QStringLiteral("sources"), QJsonArray::fromStringList(sources));
    data.insert(QStringLiteral("time_base"), QStringLiteral("素材ファイルの先頭からの秒"));
    if (total > matches.size()) {
        data.insert(QStringLiteral("truncated"), true);
    }
    return ToolResult::ok(data, QStringLiteral("%1 件ヒット（%2 区間を検索）").arg(total).arg(segs.size()));
}

} // namespace

bool resolveMediaPath(const QJsonObject &args, QString &path, ToolResult &fail)
{
    return resolveSourcePath(args, path, fail);
}

void probeMedia(const QString &path, std::function<void(const MediaProbeInfo &)> done)
{
    probeFile(path, [done](const ProbeInfo &info) {
        MediaProbeInfo out;
        out.ok = info.ok;
        out.error = info.error;
        out.duration = info.duration;
        out.hasVideo = info.hasVideo;
        out.hasAudio = info.hasAudio;
        for (const QJsonValue &v : info.json.value(QStringLiteral("streams")).toArray()) {
            const QJsonObject s = streamJson(v.toObject());
            if (s.value(QStringLiteral("type")).toString() == QLatin1String("video") && out.displayWidth == 0 && info.hasVideo) {
                out.displayWidth = s.value(QStringLiteral("display_width")).toInt();
                out.displayHeight = s.value(QStringLiteral("display_height")).toInt();
            }
        }
        done(out);
    });
}

void runAnalysisJob(const QString &kind, const QJsonObject &args, ToolReply reply)
{
    runJob(kind, args, std::move(reply));
}

bool analysisJobsRunning()
{
    return activeJob() != nullptr;
}

void registerAnalysisTools(ToolRegistry &registry)
{
    using namespace Schema;
    const QString commonNote = QStringLiteral(
        "別のプロセスで動くので GUI は止まらない。解析は 1 本ずつ（動いている間は別の解析を始められない）。同じ素材・区間・引数の結果は再利用する。"
        "長い素材は start / end で区間を絞る。終わらなければ job_id と進み具合（progress %）を返すので、analysis_wait で待つ。止めるのは analysis_abort");
    {
        ToolDef d;
        d.name = QStringLiteral("media_probe");
        d.description = QStringLiteral("素材ファイルの長さ・解像度・fps・音声の有無・回転・コーデックを ffprobe で調べる（プロジェクトに取り込まなくてよい）。"
                                       "display_width / display_height は回転を考えた表示の大きさ");
        d.inputSchema = object({{QStringLiteral("path"), str(QStringLiteral("素材のフルパス。path か bin_id のどちらか"))},
                                {QStringLiteral("bin_id"), str(QStringLiteral("path の代わりに、media_list のクリップ"))}});
        d.readOnly = true;
        d.needsProject = false;
        d.async = toolMediaProbe;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("analyze_beats");
        d.description =
            QStringLiteral(
                "素材の音から拍を検出する（aubio）。{bpm, beats（拍の秒）, downbeats（小節の頭の秒。4 拍子と仮定し、拍ごとの音の強さが最大になる並びを選ぶ）} "
                "を返す。"
                "時刻は素材ファイルの秒。BGM の拍に映像の切れ目を合わせる時に使う。"
                "timeline: true なら、その素材を使っているタイムラインのクリップの位置・速度で拍をタイムラインの秒へ写し、"
                "音楽以外の全クリップの切れ目（先頭と末尾）ごとに、最近傍の拍とのずれ（timeline.cuts[].offset_seconds。正なら拍より後）と平均のずれを返す。") +
            commonNote;
        d.inputSchema = object(mergeProps(
            sourceProps(),
            {{QStringLiteral("timeline"), boolean(QStringLiteral("true なら、タイムラインのクリップの切れ目ごとに最近傍の拍とのずれ（秒）を timeline に足す。"
                                                                 "素材はビンに入れて bin_id か path で指定する。この指定は結果のキャッシュに影響しない"))}}));
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.async = [](const QJsonObject &args, ToolReply reply) { runJob(QStringLiteral("analyze_beats"), args, reply); };
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("analyze_silence");
        d.description = QStringLiteral("素材の無音の区間を調べる（ffmpeg の silencedetect）。区間の時刻は素材ファイルの秒。") + commonNote;
        d.inputSchema = object(mergeProps(
            sourceProps(), {{QStringLiteral("threshold_db"), num(QStringLiteral("無音とみなす音量（dB）。省略は -35。小さいほど静かな所だけが無音になる"))},
                            {QStringLiteral("min_duration"), num(QStringLiteral("無音として数える最短の長さ（秒）。省略は 0.5"))}}));
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.async = [](const QJsonObject &args, ToolReply reply) { runJob(QStringLiteral("analyze_silence"), args, reply); };
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("analyze_speech");
        d.description =
            QStringLiteral("素材の話している（音がある）区間を調べる。無音の反対の区間で、audio_duck や無音カットの元になる。区間の時刻は素材ファイルの秒。") +
            commonNote;
        d.inputSchema =
            object(mergeProps(sourceProps(), {{QStringLiteral("threshold_db"), num(QStringLiteral("無音とみなす音量（dB）。省略は -35"))},
                                              {QStringLiteral("min_silence"),
                                               num(QStringLiteral("これより短い無音は、話の途切れとして数えず話し続けているとみなす（秒）。省略は 0.4"))},
                                              {QStringLiteral("min_speech"), num(QStringLiteral("これより短い話の区間は捨てる（秒）。省略は 0.3"))},
                                              {QStringLiteral("padding"), num(QStringLiteral("話の区間の前後を広げる秒数。省略は 0"))}}));
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.async = [](const QJsonObject &args, ToolReply reply) { runJob(QStringLiteral("analyze_speech"), args, reply); };
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("analyze_scenes");
        d.description = QStringLiteral("素材の場面転換（カットの切り替わり）を調べる（ffmpeg の "
                                       "scdet）。映像を先に縮小して読み、ハードウェアデコードを使えれば使う。時刻は素材ファイルの秒。") +
                        commonNote;
        d.inputSchema = object(mergeProps(
            sourceProps(), {{QStringLiteral("threshold"), num(QStringLiteral("場面転換とみなす変化の強さ 1〜100。省略は 10。小さいほど多く検出する"))},
                            {QStringLiteral("width"), integer(QStringLiteral("縮小する横幅（px）64〜1280。省略は 320"))},
                            {QStringLiteral("min_gap"), num(QStringLiteral("この秒数より近い検出は 1 つにまとめる。省略は 0.5"))}}));
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.async = [](const QJsonObject &args, ToolReply reply) { runJob(QStringLiteral("analyze_scenes"), args, reply); };
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("analyze_loudness");
        d.description = QStringLiteral("素材の音量を測る（ffmpeg の ebur128）。統合ラウドネス（LUFS）・ラウドネスレンジ・トゥルーピーク（dBTP）と、"
                                       "短時間ラウドネスが大きい山の時刻（盛り上がりの候補）を返す。時刻は素材ファイルの秒。") +
                        commonNote;
        d.inputSchema = object(mergeProps(
            sourceProps(), {{QStringLiteral("peaks"), integer(QStringLiteral("返す山の数。省略は 10"))},
                            {QStringLiteral("peak_window"), num(QStringLiteral("山を数える窓の長さ（秒）。窓ごとに最大の 1 点を取る。省略は 10"))}}));
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.async = [](const QJsonObject &args, ToolReply reply) { runJob(QStringLiteral("analyze_loudness"), args, reply); };
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("transcribe");
        d.description =
            QStringLiteral("素材の音声を文字起こしする（whisper.cpp の Vulkan 版。GPU だけで動く）。SRT "
                           "と、語（トークン）ごとの時刻を返す。日本語が既定。時刻は素材ファイルの秒"
                           "（区間を指定しても素材の時刻のまま。subtitle_import は SRT をそのまま取り込める）。重い処理なので、全体ではなく必要な区間（start / "
                           "end）だけを指定する。"
                           "GPU で動いていないと分かったら、その場で止めて理由を返す（CPU の版には切り替えない）。実行ファイルかモデルが無ければ NOT_READY。"
                           "終わらなければ job_id を返すので transcribe_wait（analysis_wait と同じ）で待つ。止めるのは analysis_abort。") +
            commonNote;
        d.inputSchema = object(
            mergeProps(sourceProps(),
                       {{QStringLiteral("language"), str(QStringLiteral("言語コード。省略は ja（日本語）。auto で自動判定"))},
                        {QStringLiteral("prompt"), str(QStringLiteral("固有名詞や言い回しの手掛かり。単語の羅列ではなく、普通の文の形で書く"))},
                        {QStringLiteral("max_segment_chars"), integer(QStringLiteral("1 つの字幕（セグメント）の最大の文字数。省略は 0（whisper の既定）"))}}));
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.async = [](const QJsonObject &args, ToolReply reply) { runJob(QStringLiteral("transcribe"), args, reply); };
        registry.add(std::move(d));
    }
    for (const QString &name : {QStringLiteral("analysis_wait"), QStringLiteral("transcribe_wait")}) {
        ToolDef d;
        d.name = name;
        d.description = QStringLiteral("解析・文字起こしの終わりを待つ（最長 9 分）。終わっていれば結果、失敗なら理由、まだなら進み具合（progress "
                                       "%・推定の残り秒）を返す。途中の時は、もう一度呼ぶ。") +
                        (name == QLatin1String("transcribe_wait") ? QStringLiteral("analysis_wait と同じ。") : QStringLiteral("transcribe_wait と同じ。"));
        d.inputSchema = object({{QStringLiteral("job_id"), str(QStringLiteral("解析・文字起こしのツールが返した job_id"))},
                                {QStringLiteral("timeout"), integer(QStringLiteral("待つ秒数 0〜540。省略は 540。0 なら今の進み具合をすぐ返す"))},
                                {QStringLiteral("limit"), integer(QStringLiteral("返す配列の最大件数。省略は 1000"))}},
                               {QStringLiteral("job_id")});
        d.readOnly = true;
        d.needsProject = false;
        d.async = toolAnalysisWait;
        registry.add(std::move(d));
    }
    {
        using namespace Schema;
        ToolDef d;
        d.name = QStringLiteral("transcript_search");
        d.description = QStringLiteral("文字起こし（transcribe）の結果から、言葉を探して時刻を返す。長い録画のどこで何を言ったかを、全文を読まずに引ける。"
                                       "job_id（transcribe の job_id）か path（文字起こしの result_path の "
                                       "JSON、または素材のフルパス。素材なら、その素材の文字起こしを全部合わせて探す）の"
                                       "どちらか 1 つを指定する。query は正規表現（大文字小文字は区別しない）。"
                                       "返す matches[] は {start, end, text, matched, words（語ごとの時刻。結果にあれば）, context_before / "
                                       "context_after（context_seconds を指定した時）}。"
                                       "時刻は素材ファイルの秒。解析は走らせない（先に transcribe で文字起こししておく）。");
        d.inputSchema =
            object({{QStringLiteral("job_id"), str(QStringLiteral("終わった文字起こし（transcribe）の job_id。path とどちらか 1 つ"))},
                    {QStringLiteral("path"), str(QStringLiteral("文字起こしの result_path（JSON）か、文字起こしをした素材のフルパス。job_id とどちらか 1 つ"))},
                    {QStringLiteral("query"), str(QStringLiteral("探す言葉（正規表現。大文字小文字は区別しない）。例: 管理者|op"))},
                    {QStringLiteral("start"), any(QStringLiteral("探す区間の始まり（素材ファイルの秒）。省略は先頭"))},
                    {QStringLiteral("end"), any(QStringLiteral("探す区間の終わり（秒）。省略は最後まで"))},
                    {QStringLiteral("context_seconds"),
                     num(QStringLiteral("前後それぞれ何秒ぶんの文を context_before / context_after に付けるか。省略は 0（付けない）"))},
                    {QStringLiteral("limit"), integer(QStringLiteral("返す最大件数 1〜1000。省略は 50。全件数は total_matches"))}},
                   {QStringLiteral("query")});
        d.readOnly = true;
        d.needsProject = false;
        d.sync = toolTranscriptSearch;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("analysis_abort");
        d.description = QStringLiteral("実行中の解析・文字起こしを中止する（ffmpeg / whisper-cli のプロセスも止める）");
        d.inputSchema = object({{QStringLiteral("job_id"), str(QStringLiteral("解析・文字起こしのツールが返した job_id"))}}, {QStringLiteral("job_id")});
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.sync = toolAnalysisAbort;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
