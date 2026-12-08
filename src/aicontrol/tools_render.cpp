/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 書き出しのツール: render_presets / render / render_wait / render_abort
 *
 * 書き出しは Kdenlive 本体と同じ手順（RenderRequest → kdenlive_render を別のプロセスで起動）で行う。
 * 進み具合と終了は、本体の RenderServer のシグナルで受ける。GUI は止まらない。
 */

#include "toolcore.h"

#include "core.h"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "mainwindow.h"
#include "project/projectmanager.h"
#include "render/renderrequest.h"
#include "render/renderserver.h"
#include "renderpresets/renderpresetmodel.hpp"
#include "renderpresets/renderpresetrepository.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <memory>

namespace AiControl {

namespace {

constexpr int MaxWaitSeconds = 540; // 中継サーバーの tools/call の待ちは 10 分まで

bool hasKey(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && !args.value(key).isNull();
}

struct Waiter
{
    ToolReply reply;
    std::shared_ptr<bool> answered;
};

struct RenderJobState
{
    QString id;
    QString output; // 書き出し先（スラッシュ区切り。kdenlive_render へ渡した文字列と同じ）
    QString preset;
    QString encoder;
    QString vcodec;
    QString state{QStringLiteral("running")}; // running / finished / failed / aborted
    int progress{0};
    int frame{0};
    int totalFrames{0};
    QString error;
    QElapsedTimer timer;
    qint64 elapsedMs{0};
    QPointer<QProcess> process;
    QList<Waiter> waiters;
    bool running() const { return state == QLatin1String("running"); }
};

QHash<QString, std::shared_ptr<RenderJobState>> &jobs()
{
    static QHash<QString, std::shared_ptr<RenderJobState>> all;
    return all;
}

int &jobCounter()
{
    static int counter = 0;
    return counter;
}

QString normalizePath(const QString &path)
{
    return QDir::fromNativeSeparators(path).toLower();
}

std::shared_ptr<RenderJobState> findByOutput(const QString &url)
{
    const QString key = normalizePath(url);
    for (const auto &job : jobs()) {
        if (job->running() && normalizePath(job->output) == key) {
            return job;
        }
    }
    return nullptr;
}

QJsonObject jobJson(const RenderJobState &job)
{
    QJsonObject o;
    o.insert(QStringLiteral("job_id"), job.id);
    o.insert(QStringLiteral("state"), job.state);
    o.insert(QStringLiteral("output"), job.output);
    o.insert(QStringLiteral("preset"), job.preset);
    o.insert(QStringLiteral("encoder"), job.encoder);
    o.insert(QStringLiteral("vcodec"), job.vcodec);
    o.insert(QStringLiteral("progress"), job.progress);
    o.insert(QStringLiteral("frame"), job.frame);
    o.insert(QStringLiteral("total_frames"), job.totalFrames);
    const qint64 elapsed = job.running() ? job.timer.elapsed() : job.elapsedMs;
    o.insert(QStringLiteral("elapsed_seconds"), std::round(double(elapsed) / 100.0) / 10.0);
    const QFileInfo info(job.output);
    o.insert(QStringLiteral("exists"), info.exists());
    if (info.exists()) {
        o.insert(QStringLiteral("size_bytes"), double(info.size()));
    }
    if (!job.error.isEmpty()) {
        o.insert(QStringLiteral("error"), job.error);
    }
    return o;
}

ToolResult jobResult(const RenderJobState &job)
{
    if (job.state == QLatin1String("finished")) {
        return ToolResult::ok(jobJson(job), QStringLiteral("書き出しが終わりました: %1").arg(job.output));
    }
    if (job.state == QLatin1String("running")) {
        return ToolResult::ok(jobJson(job), QStringLiteral("書き出し中です（%1%）。render_wait でもう一度待ってください").arg(job.progress));
    }
    const QString reason = job.state == QLatin1String("aborted") ? QStringLiteral("中止されました") : QStringLiteral("失敗しました");
    return ToolResult::fail(Code::Failed,
                            QStringLiteral("書き出しが%1: %2%3").arg(reason, job.output, job.error.isEmpty() ? QString() : QStringLiteral("\n") + job.error),
                            jobJson(job));
}

void finishJob(const std::shared_ptr<RenderJobState> &job, const QString &state, const QString &error)
{
    if (!job->running()) {
        return;
    }
    job->state = state;
    job->elapsedMs = job->timer.elapsed();
    if (state == QLatin1String("finished")) {
        job->progress = 100;
    }
    if (!error.isEmpty()) {
        job->error = error;
    }
    const QList<Waiter> waiters = job->waiters;
    job->waiters.clear();
    for (const Waiter &w : waiters) {
        if (!*w.answered) {
            *w.answered = true;
            w.reply(jobResult(*job));
        }
    }
}

/** 本体の RenderServer のシグナルを、1回だけ受け取る */
bool connectRenderServer()
{
    static bool connected = false;
    if (connected) {
        return true;
    }
    if (!pCore || !pCore->window()) {
        return false;
    }
    RenderServer *server = pCore->window()->findChild<RenderServer *>();
    if (!server) {
        return false;
    }
    QObject::connect(server, &RenderServer::setRenderingProgress, qApp, [](const QString &url, int progress, int frame) {
        if (auto job = findByOutput(url)) {
            job->progress = progress;
            job->frame = frame;
        }
    });
    QObject::connect(server, &RenderServer::setRenderingFinished, qApp, [](const QString &url, int status, const QString &error) {
        auto job = findByOutput(url);
        if (!job) {
            return;
        }
        if (status == -1) {
            finishJob(job, QStringLiteral("finished"), QString());
        } else if (status == -3) {
            finishJob(job, QStringLiteral("aborted"), QString());
        } else {
            finishJob(job, QStringLiteral("failed"), error.isEmpty() ? QStringLiteral("kdenlive_render が異常終了しました（status=%1）").arg(status) : error);
        }
    });
    connected = true;
    return true;
}

/** プリセットの変数を既定値で埋めたパラメーター。encoder が gpu なら、映像のコーデックを AMF に差し替える */
bool buildParams(const QString &presetName, const QString &encoder, const QString &quality, RenderPresetParams &out, QString &vcodec, QString &error)
{
    std::unique_ptr<RenderPresetModel> &profile = RenderPresetRepository::get()->getPreset(presetName);
    out = profile->params();
    out.refreshX265Params();
    const QStringList defaults = profile->defaultValues();
    const QString q = quality.isEmpty() ? defaults.at(4) : quality;
    out.replacePlaceholder(QLatin1String("%quality"), q);
    out.replacePlaceholder(QLatin1String("%audioquality"), defaults.at(2));
    out.replacePlaceholder(QLatin1String("%audiobitrate+'k'"), QStringLiteral("%1k").arg(defaults.at(1)));
    out.replacePlaceholder(QLatin1String("%audiobitrate"), defaults.at(1));
    out.replacePlaceholder(QLatin1String("%bitrate+'k'"), QStringLiteral("%1k").arg(defaults.at(3)));
    out.replacePlaceholder(QLatin1String("%bitrate"), defaults.at(3));
    if (!defaults.first().isEmpty() && defaults.first().contains(QLatin1Char('='))) {
        out.insertFromString(defaults.first(), false);
    }

    vcodec = out.value(QStringLiteral("vcodec"));
    if (encoder == QLatin1String("gpu")) {
        QString amf;
        if (vcodec == QLatin1String("libx264")) {
            amf = QStringLiteral("h264_amf");
        } else if (vcodec == QLatin1String("libx265")) {
            amf = QStringLiteral("hevc_amf");
        } else if (vcodec == QLatin1String("h264_amf") || vcodec == QLatin1String("hevc_amf")) {
            amf = vcodec;
        } else {
            error = QStringLiteral("プリセット「%1」の映像コーデック（%2）には GPU（AMF）のエンコーダがありません。"
                                   "H.264（libx264）か H.265（libx265）のプリセットを選ぶか、encoder を cpu にしてください")
                        .arg(presetName, vcodec.isEmpty() ? QStringLiteral("指定なし") : vcodec);
            return false;
        }
        // x264/x265 だけの指定を外し、AMF の固定量子化（画質）に置き換える
        for (const QString &key : {QStringLiteral("crf"), QStringLiteral("preset"), QStringLiteral("x264opts"), QStringLiteral("x265-params"),
                                   QStringLiteral("qp"), QStringLiteral("properties"), QStringLiteral("vprofile"), QStringLiteral("profile"),
                                   QStringLiteral("vb"), QStringLiteral("b"), QStringLiteral("tune")}) {
            out.remove(key);
        }
        out.insert(QStringLiteral("vcodec"), amf);
        out.insert(QStringLiteral("rc"), QStringLiteral("cqp"));
        out.insert(QStringLiteral("qp_i"), q);
        out.insert(QStringLiteral("qp_p"), q);
        if (amf == QLatin1String("h264_amf")) {
            out.insert(QStringLiteral("qp_b"), q);
        }
        vcodec = amf;
    }
    return true;
}

// ---- render_presets ----

ToolResult toolRenderPresets(const QJsonObject &args)
{
    const QString query = argString(args, QStringLiteral("query")).toLower();
    const QString name = argString(args, QStringLiteral("name"));
    auto repository = RenderPresetRepository::get().get();
    if (!name.isEmpty()) {
        if (!repository->presetExists(name)) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("プリセット「%1」がありません。render_presets で名前を確かめてください").arg(name));
        }
        RenderPresetParams params;
        QString vcodec;
        QString error;
        if (!buildParams(name, QStringLiteral("cpu"), QString(), params, vcodec, error)) {
            return ToolResult::fail(Code::Failed, error);
        }
        std::unique_ptr<RenderPresetModel> &profile = repository->getPreset(name);
        QJsonObject o;
        o.insert(QStringLiteral("name"), name);
        o.insert(QStringLiteral("group"), profile->groupId());
        o.insert(QStringLiteral("extension"), profile->extension());
        o.insert(QStringLiteral("params"), params.toString());
        o.insert(QStringLiteral("default_quality"), profile->defaultVQuality());
        o.insert(QStringLiteral("gpu_encoder_available"), vcodec == QLatin1String("libx264") || vcodec == QLatin1String("libx265"));
        return ToolResult::ok(o);
    }
    QJsonArray list;
    const QVector<QString> names = repository->getAllPresets();
    for (const QString &n : names) {
        if (!query.isEmpty() && !n.toLower().contains(query)) {
            continue;
        }
        std::unique_ptr<RenderPresetModel> &profile = repository->getPreset(n);
        if (!profile || !profile->isValid()) {
            continue;
        }
        QJsonObject o;
        o.insert(QStringLiteral("name"), n);
        o.insert(QStringLiteral("group"), profile->groupId());
        o.insert(QStringLiteral("extension"), profile->extension());
        o.insert(QStringLiteral("vcodec"), profile->getParam(QStringLiteral("vcodec")));
        o.insert(QStringLiteral("acodec"), profile->getParam(QStringLiteral("acodec")));
        list.append(o);
    }
    QJsonObject data;
    data.insert(QStringLiteral("count"), list.size());
    data.insert(QStringLiteral("presets"), list);
    return ToolResult::ok(data, QStringLiteral("name を指定すると、そのプリセットの詳しいパラメーターを返します。render の preset に name を渡します"));
}

// ---- render ----

ToolResult toolRender(const QJsonObject &args)
{
    if (!connectRenderServer()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("本体の書き出しサーバー（RenderServer）が見つかりません。Kdenlive を起動し直してください"));
    }
    for (const auto &job : jobs()) {
        if (job->running()) {
            return ToolResult::fail(Code::Failed,
                                    QStringLiteral("別の書き出しが実行中です（job_id=%1、%2%）。render_wait で終わるのを待つか、render_abort で止めてください")
                                        .arg(job->id)
                                        .arg(job->progress),
                                    jobJson(*job));
        }
    }

    // 書き出し先
    const QString outputArg = argString(args, QStringLiteral("output"));
    if (outputArg.trimmed().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("output（書き出し先のファイルのフルパス）を指定してください"));
    }
    if (QFileInfo(outputArg).isRelative()) {
        return ToolResult::fail(
            Code::BadArgument,
            QStringLiteral("output は絶対パスで指定してください（相対パスでは Kdenlive の作業フォルダが基準になり、置き場所が分からなくなるため）"));
    }

    // プリセットとエンコーダ
    const QString presetName = hasKey(args, QStringLiteral("preset")) ? argString(args, QStringLiteral("preset")) : QStringLiteral("MP4-H264/AAC");
    auto repository = RenderPresetRepository::get().get();
    if (!repository->presetExists(presetName)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("プリセット「%1」がありません。render_presets で名前を確かめてください").arg(presetName));
    }
    const QString encoder = hasKey(args, QStringLiteral("encoder")) ? argString(args, QStringLiteral("encoder")) : QStringLiteral("cpu");
    if (encoder != QLatin1String("cpu") && encoder != QLatin1String("gpu")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("encoder は cpu（x264/x265）か gpu（AMD の AMF）にしてください"));
    }
    QString quality;
    if (hasKey(args, QStringLiteral("quality"))) {
        const int q = argInt(args, QStringLiteral("quality"), -1);
        if (q < 0 || q > 63) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("quality は 0〜63（小さいほど高画質。x264 の crf・AMF の量子化の値）にしてください"));
        }
        quality = QString::number(q);
    }
    RenderPresetParams params;
    QString vcodec;
    QString error;
    if (!buildParams(presetName, encoder, quality, params, vcodec, error)) {
        return ToolResult::fail(Code::Failed, error);
    }

    // 拡張子
    QString output = QDir::fromNativeSeparators(outputArg);
    const QString extension = repository->getPreset(presetName)->extension();
    const QString suffix = QFileInfo(output).suffix();
    if (!extension.isEmpty() && !params.isImageSequence()) {
        if (suffix.isEmpty()) {
            output += QLatin1Char('.') + extension;
        } else if (suffix.compare(extension, Qt::CaseInsensitive) != 0) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("output の拡張子（.%1）がプリセット「%2」の形式（.%3）と合っていません。拡張子を .%3 にしてください")
                                        .arg(suffix, presetName, extension));
        }
    }
    if (QFileInfo::exists(output) && !argBool(args, QStringLiteral("overwrite"), false)) {
        return ToolResult::fail(
            Code::Failed, QStringLiteral("書き出し先が既にあります: %1。上書きしてよい時だけ overwrite: true を付けるか、別の名前にしてください").arg(output));
    }
    const QString dir = QFileInfo(output).absolutePath();
    if (!QDir().mkpath(dir)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("書き出し先のフォルダを作れません: %1").arg(dir));
    }

    // 範囲
    const int duration = pCore->projectDuration();
    if (duration < 2) {
        return ToolResult::fail(Code::Failed, QStringLiteral("プロジェクトの長さが 0 です。クリップを置いてから書き出してください"));
    }
    const TimeArg in = readTime(args, QStringLiteral("in"));
    const TimeArg out = readTime(args, QStringLiteral("out"));
    if (!in.valid() || !out.valid()) {
        return ToolResult::fail(Code::BadArgument, in.valid() ? out.error : in.error);
    }
    const int first = in.present ? in.frames : 0;
    const int endExclusive = out.present ? out.frames : duration - 1;
    if (first < 0 || endExclusive > duration || endExclusive <= first) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("書き出す範囲が不正です（in=%1, out=%2, プロジェクトの長さ %3 フレーム）。in < out で、長さの内側にしてください")
                                    .arg(first)
                                    .arg(endExclusive)
                                    .arg(duration));
    }

    RenderRequest request;
    request.setBounds(first, endExclusive - 1);
    request.setOutputFile(output);
    request.setPresetParams(params);
    request.setDelayedRendering(false);
    request.setProxyRendering(false);
    request.setEmbedSubtitles(false);
    request.setTwoPass(false);
    request.setAudioFilePerTrack(false);
    request.setOverlayData(QString());
    const std::vector<RenderRequest::RenderJob> renderJobs = request.process();
    if (!request.errorMessages().isEmpty() || renderJobs.empty()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("書き出しの準備で失敗しました: %1").arg(request.errorMessages().join(QStringLiteral(" / "))));
    }
    const RenderRequest::RenderJob &renderJob = renderJobs.front();

    auto job = std::make_shared<RenderJobState>();
    job->id = QStringLiteral("render-%1").arg(++jobCounter());
    job->output = renderJob.outputPath;
    job->preset = presetName;
    job->encoder = encoder;
    job->vcodec = vcodec;
    job->totalFrames = endExclusive - first;
    job->timer.start();

    QString rendererPath = KdenliveSettings::kdenliverendererpath();
    if (rendererPath.isEmpty() || !QFileInfo::exists(rendererPath)) {
        rendererPath = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("kdenlive_render"));
#ifdef Q_OS_WIN
        rendererPath += QStringLiteral(".exe");
#endif
    }
    QStringList rendererArgs = RenderRequest::argsByJob(renderJob);
    if (KdenliveSettings::keepRenderLogFiles()) {
        rendererArgs << QStringLiteral("--debug");
    }
    auto *proc = new QProcess(qApp);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    if (!KdenliveSettings::hwDecoding().isEmpty()) {
        env.insert(QLatin1String("MLT_AVFORMAT_HWACCEL"), KdenliveSettings::hwDecoding());
    }
    proc->setProcessEnvironment(env);
    proc->setProgram(rendererPath);
    proc->setArguments(rendererArgs);
    proc->setStandardOutputFile(QProcess::nullDevice());
    proc->setStandardErrorFile(QProcess::nullDevice());
    job->process = proc;
    jobs().insert(job->id, job);

    // kdenlive_render が結果を送らずに終わった時（起動失敗・異常終了）の保険
    QObject::connect(proc, &QProcess::errorOccurred, qApp, [job, proc, rendererPath](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            finishJob(job, QStringLiteral("failed"), QStringLiteral("kdenlive_render を起動できませんでした: %1").arg(rendererPath));
            proc->deleteLater();
        }
    });
    QObject::connect(proc, &QProcess::finished, qApp, [job, proc](int exitCode, QProcess::ExitStatus exitStatus) {
        // 本体への最後の通知（ソケット）が先に届くのを少し待つ
        QTimer::singleShot(1500, qApp, [job, exitCode, exitStatus]() {
            if (job->running()) {
                const bool ok = exitStatus == QProcess::NormalExit && exitCode == 0 && QFileInfo::exists(job->output);
                finishJob(job, ok ? QStringLiteral("finished") : QStringLiteral("failed"),
                          ok ? QString()
                             : QStringLiteral("kdenlive_render が結果を返さずに終了しました（終了コード %1）。ログ: %2.log").arg(exitCode).arg(job->output));
            }
        });
        proc->deleteLater();
    });
    proc->start();

    QJsonObject data = jobJson(*job);
    data.insert(QStringLiteral("in_frame"), first);
    data.insert(QStringLiteral("out_frame"), endExclusive);
    data.insert(QStringLiteral("encoder_params"), params.toString());
    return ToolResult::ok(data, QStringLiteral("書き出しを始めました（job_id=%1）。render_wait で終わりを待てます").arg(job->id));
}

// ---- render_wait ----

void toolRenderWait(const QJsonObject &args, ToolReply reply)
{
    const QString id = argString(args, QStringLiteral("job_id"));
    auto it = jobs().constFind(id);
    if (it == jobs().constEnd()) {
        reply(ToolResult::fail(Code::NotFound, QStringLiteral("job_id=%1 の書き出しがありません。render の結果の job_id を指定してください").arg(id)));
        return;
    }
    const std::shared_ptr<RenderJobState> job = it.value();
    if (!job->running()) {
        reply(jobResult(*job));
        return;
    }
    const int seconds = std::clamp(argInt(args, QStringLiteral("timeout"), MaxWaitSeconds), 1, MaxWaitSeconds);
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

// ---- render_abort ----

ToolResult toolRenderAbort(const QJsonObject &args)
{
    const QString id = argString(args, QStringLiteral("job_id"));
    auto it = jobs().constFind(id);
    if (it == jobs().constEnd()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("job_id=%1 の書き出しがありません").arg(id));
    }
    const std::shared_ptr<RenderJobState> job = it.value();
    if (!job->running()) {
        return ToolResult::ok(jobJson(*job), QStringLiteral("この書き出しは既に終わっています（%1）").arg(job->state));
    }
    // 本体の「中止」と同じ経路（RenderServer が kdenlive_render へ abort を送る）
    Q_EMIT pCore->window()->abortRenderJob(job->output);
    // 中止の通知が来ない時のために、少し待ってからプロセスを止める
    QTimer::singleShot(5000, qApp, [job]() {
        if (job->running()) {
            if (job->process) {
                job->process->kill();
            }
            finishJob(job, QStringLiteral("aborted"), QString());
        }
    });
    return ToolResult::ok(jobJson(*job), QStringLiteral("中止を依頼しました。render_wait で結果を確かめてください"));
}

} // namespace

bool renderJobsRunning()
{
    for (const auto &job : jobs()) {
        if (job->running()) {
            return true;
        }
    }
    return false;
}

QString renderJobOutput(const QString &jobId)
{
    auto it = jobs().constFind(jobId);
    return it == jobs().constEnd() ? QString() : it.value()->output;
}

void registerRenderTools(ToolRegistry &registry)
{
    using namespace Schema;
    {
        ToolDef d;
        d.name = QStringLiteral("render_presets");
        d.description =
            QStringLiteral("書き出しのプリセット（形式・コーデックの組）の一覧を返す。query で名前を絞れる。name を指定すると、そのプリセットのパラメーターと、"
                           "GPU のエンコーダ（encoder: gpu）を使えるかを返す。render の preset に渡す名前を調べるのに使う");
        d.inputSchema = object({{QStringLiteral("query"), str(QStringLiteral("名前に含まれる文字で絞る（大文字小文字は区別しない）"))},
                                {QStringLiteral("name"), str(QStringLiteral("プリセット名。指定するとそのプリセットの詳細を返す"))}});
        d.readOnly = true;
        d.needsProject = false;
        d.sync = toolRenderPresets;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("render");
        d.description =
            QStringLiteral("プロジェクトを動画ファイルへ書き出す（別のプロセスで動く。すぐ job_id を返し、GUI も止まらない）。終わりは render_wait で待つ。"
                           "encoder で cpu（x264/x265。既定）か gpu（AMD の AMF。h264_amf / hevc_amf）を選べる。gpu は H.264 / H.265 のプリセットだけ使える。"
                           "書き出し先が既にある時は overwrite: true が無ければ失敗する（既存のファイルを上書きしない）。同時に動かせるのは 1 本だけ");
        d.inputSchema =
            object({{QStringLiteral("output"), str(QStringLiteral("書き出し先のファイルのフルパス。拡張子は省略可（プリセットの形式を付ける）"))},
                    {QStringLiteral("preset"), str(QStringLiteral("プリセット名（render_presets で調べる）。省略は MP4-H264/AAC"))},
                    {QStringLiteral("encoder"),
                     enumStr({QStringLiteral("cpu"), QStringLiteral("gpu")}, QStringLiteral("cpu は x264/x265、gpu は AMD の AMF。省略は cpu"))},
                    {QStringLiteral("quality"), integer(QStringLiteral("画質 0〜63（小さいほど高画質）。省略はプリセットの既定"))},
                    {QStringLiteral("in"), num(QStringLiteral("書き出す範囲の始まり（秒）。in_frame も可。省略は 0"))},
                    {QStringLiteral("out"), num(QStringLiteral("書き出す範囲の終わり（秒。含まない）。out_frame も可。省略はプロジェクトの終わり"))},
                    {QStringLiteral("overwrite"), boolean(QStringLiteral("書き出し先が既にあっても上書きする。省略は false"))}},
                   {QStringLiteral("output")});
        d.sync = toolRender;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("render_wait");
        d.description = QStringLiteral(
            "書き出しの終わりを待つ（最長 9 分）。終わっていれば結果（出力ファイル・大きさ・所要時間）、失敗なら理由、まだなら進み具合（progress %）を返す。"
            "途中の時は、もう一度呼ぶ");
        d.inputSchema = object({{QStringLiteral("job_id"), str(QStringLiteral("render が返した job_id"))},
                                {QStringLiteral("timeout"), integer(QStringLiteral("待つ秒数 1〜540。省略は 540"))}},
                               {QStringLiteral("job_id")});
        d.readOnly = true;
        d.needsProject = false;
        d.async = toolRenderWait;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("render_abort");
        d.description = QStringLiteral("実行中の書き出しを中止する（本体の「中止」と同じ。書きかけのファイルが残ることがある）");
        d.inputSchema = object({{QStringLiteral("job_id"), str(QStringLiteral("render が返した job_id"))}}, {QStringLiteral("job_id")});
        d.readOnly = true;
        d.needsProject = false;
        d.sync = toolRenderAbort;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
