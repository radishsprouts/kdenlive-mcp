/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 書き出した動画の検査: qc_check
 *
 * ffprobe で長さ・形式を読み、ffmpeg で 1 回通して、統合ラウドネスとトゥルーピーク（ebur128）・黒い区間（blackdetect）・
 * 止まった区間（freezedetect）・無音（silencedetect）を調べる。QProcess で動かすので、GUI は止まらない。同時に動かせるのは 1 本だけ。
 */

#include "toolcore.h"

#include "kdenlivesettings.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <memory>

namespace AiControl {

namespace {

constexpr int QcTimeoutSeconds = 540; // 中継サーバーの tools/call の待ちは 10 分まで
constexpr qint64 MaxLogBytes = 16 * 1024 * 1024;

bool &qcBusy()
{
    static bool busy = false;
    return busy;
}

QString toolPath(const QString &configured, const QString &name)
{
    if (!configured.isEmpty() && QFileInfo::exists(configured)) {
        return configured;
    }
    const QString beside = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(name);
    if (QFileInfo::exists(beside)) {
        return beside;
    }
    return QStandardPaths::findExecutable(name);
}

double round3(double v)
{
    return std::round(v * 1000.0) / 1000.0;
}

double argDouble(const QJsonObject &args, const QString &key, double fallback)
{
    const QJsonValue v = args.value(key);
    return v.isDouble() ? v.toDouble() : fallback;
}

/** "-inf" や数値の文字列を数値にする。-inf は -1000 を返す */
double dbValue(const QString &text)
{
    if (text.contains(QLatin1String("inf"))) {
        return -1000.0;
    }
    return text.toDouble();
}

QJsonObject segment(double start, double end)
{
    QJsonObject o;
    o.insert(QStringLiteral("start"), round3(start));
    o.insert(QStringLiteral("end"), round3(end));
    o.insert(QStringLiteral("duration"), round3(end - start));
    return o;
}

struct QcParams
{
    QString path;
    double expectedDuration{-1};
    double targetLufs{-14.0};
    double lufsTolerance{1.0};
    double truePeakMax{-1.0};
    double blackMin{0.5};
    double blackThreshold{0.10};
    double freezeMin{2.0};
    double freezeNoiseDb{-60.0};
    double silenceDb{-50.0};
    double silenceMin{1.0};
};

struct QcRun
{
    QcParams params;
    ToolReply reply;
    QString ffmpeg;
    QJsonObject probe; // ffprobe の結果から作った概要
    bool hasVideo{false};
    bool hasAudio{false};
    double duration{0};
    QPointer<QProcess> process;
    bool answered{false};
};

void answer(const std::shared_ptr<QcRun> &run, const ToolResult &result)
{
    if (run->answered) {
        return;
    }
    run->answered = true;
    qcBusy() = false;
    run->reply(result);
}

/** 先頭の数 MB に x264 / x265 の署名（SEI）があるか。GPU のエンコーダで書いたはずのファイルが CPU で書かれていないかの確かめに使う */
QString encoderSignature(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QString();
    }
    const QByteArray head = file.read(8 * 1024 * 1024);
    if (head.contains("x264 - core")) {
        return QStringLiteral("x264");
    }
    if (head.contains("x265 (build") || head.contains("x265 - H.265")) {
        return QStringLiteral("x265");
    }
    return QStringLiteral("none");
}

/** ffmpeg の出力から、デコードのエラー（[error] 以上の行）を数える。ログの上限とは別に、出力の全部を行ごとに見る */
struct DecodeErrors
{
    int count{0};
    QStringList first;  // 最初の数行
    QByteArray pending; // 改行までまだ届いていない行の頭

    void feed(const QByteArray &chunk)
    {
        pending.append(chunk);
        int from = 0;
        for (;;) {
            int nl = pending.indexOf('\n', from);
            if (nl < 0) {
                break;
            }
            line(pending.mid(from, nl - from));
            from = nl + 1;
        }
        pending.remove(0, from);
        if (pending.size() > 65536) {
            pending.clear(); // 改行の無い異常に長い出力
        }
    }
    void finish()
    {
        if (!pending.isEmpty()) {
            line(pending);
            pending.clear();
        }
    }
    void line(const QByteArray &raw)
    {
        // -loglevel level+info の行には、[error] のようにレベルが付く
        if (raw.contains("[error]") || raw.contains("[fatal]") || raw.contains("[panic]")) {
            ++count;
            if (first.size() < 5) {
                first << QString::fromUtf8(raw).trimmed().left(300);
            }
        }
    }
};

QJsonObject decodeErrorsJson(const DecodeErrors &e)
{
    QJsonObject o;
    o.insert(QStringLiteral("count"), e.count);
    o.insert(QStringLiteral("first"), QJsonArray::fromStringList(e.first));
    return o;
}

QJsonObject parseAnalysis(const QString &log, const std::shared_ptr<QcRun> &run)
{
    QJsonObject data;

    // 黒い区間
    {
        QJsonArray list;
        static const QRegularExpression rx(QStringLiteral("black_start:([\\d.]+)\\s+black_end:([\\d.]+)\\s+black_duration:([\\d.]+)"));
        auto it = rx.globalMatch(log);
        while (it.hasNext()) {
            const auto m = it.next();
            list.append(segment(m.captured(1).toDouble(), m.captured(2).toDouble()));
        }
        data.insert(QStringLiteral("black"), list);
    }
    // 止まった区間
    {
        QJsonArray list;
        static const QRegularExpression rx(QStringLiteral("freeze_(start|duration|end):\\s*([\\d.]+)"));
        double start = -1;
        auto it = rx.globalMatch(log);
        while (it.hasNext()) {
            const auto m = it.next();
            const QString kind = m.captured(1);
            const double value = m.captured(2).toDouble();
            if (kind == QLatin1String("start")) {
                if (start >= 0) {
                    list.append(segment(start, run->duration)); // 終わりが無いまま次が始まった（最後まで続く）
                }
                start = value;
            } else if (kind == QLatin1String("end") && start >= 0) {
                list.append(segment(start, value));
                start = -1;
            }
        }
        if (start >= 0) {
            list.append(segment(start, run->duration));
        }
        data.insert(QStringLiteral("freeze"), list);
    }
    // 無音
    {
        QJsonArray list;
        static const QRegularExpression rx(QStringLiteral("silence_(start|end):\\s*(-?[\\d.]+)"));
        double start = -1;
        bool open = false;
        auto it = rx.globalMatch(log);
        while (it.hasNext()) {
            const auto m = it.next();
            const double value = m.captured(2).toDouble();
            if (m.captured(1) == QLatin1String("start")) {
                start = std::max(0.0, value);
                open = true;
            } else if (open) {
                list.append(segment(start, value));
                open = false;
            }
        }
        if (open) {
            list.append(segment(start, run->duration)); // 最後まで続く無音
        }
        data.insert(QStringLiteral("silence"), list);
    }
    // ラウドネス（ebur128 の最後のまとめ）
    {
        const int summary = int(log.lastIndexOf(QLatin1String("Summary:")));
        if (summary >= 0) {
            const QString tail = log.mid(summary);
            static const QRegularExpression integrated(QStringLiteral("I:\\s+(-?[\\d.]+|-?inf)\\s+LUFS"));
            static const QRegularExpression range(QStringLiteral("LRA:\\s+(-?[\\d.]+)\\s+LU"));
            static const QRegularExpression peak(QStringLiteral("Peak:\\s+(-?[\\d.]+|-?inf)\\s+dBFS"));
            QJsonObject loud;
            if (auto m = integrated.match(tail); m.hasMatch()) {
                loud.insert(QStringLiteral("integrated_lufs"), dbValue(m.captured(1)));
            }
            if (auto m = range.match(tail); m.hasMatch()) {
                loud.insert(QStringLiteral("range_lu"), m.captured(1).toDouble());
            }
            if (auto m = peak.match(tail); m.hasMatch()) {
                loud.insert(QStringLiteral("true_peak_dbtp"), dbValue(m.captured(1)));
            }
            data.insert(QStringLiteral("loudness"), loud);
        }
    }
    return data;
}

/** 解析の結果から、問題の一覧と合否を作る */
void judge(QJsonObject &data, const std::shared_ptr<QcRun> &run)
{
    const QcParams &p = run->params;
    QJsonArray problems;
    auto addProblem = [&](const QString &text) { problems.append(text); };

    if (p.expectedDuration >= 0) {
        const double diff = run->duration - p.expectedDuration;
        data.insert(QStringLiteral("duration_diff_seconds"), round3(diff));
        if (std::abs(diff) > 0.25) {
            addProblem(QStringLiteral("長さが期待と違います（%1 秒。期待は %2 秒）").arg(round3(run->duration)).arg(p.expectedDuration));
        }
    }
    if (run->hasAudio) {
        const QJsonObject loud = data.value(QStringLiteral("loudness")).toObject();
        if (loud.contains(QStringLiteral("integrated_lufs"))) {
            const double lufs = loud.value(QStringLiteral("integrated_lufs")).toDouble();
            if (lufs < -900) {
                addProblem(QStringLiteral("音声が無音です（統合ラウドネスが測れません）"));
            } else if (std::abs(lufs - p.targetLufs) > p.lufsTolerance) {
                addProblem(QStringLiteral("統合ラウドネスが %1 LUFS です（目標 %2 LUFS ±%3）").arg(lufs).arg(p.targetLufs).arg(p.lufsTolerance));
            }
        } else {
            addProblem(QStringLiteral("ラウドネスを測れませんでした"));
        }
        if (loud.contains(QStringLiteral("true_peak_dbtp")) && loud.value(QStringLiteral("true_peak_dbtp")).toDouble() > p.truePeakMax) {
            addProblem(QStringLiteral("トゥルーピークが %1 dBTP です（上限 %2 dBTP。音が割れる恐れがあります）")
                           .arg(loud.value(QStringLiteral("true_peak_dbtp")).toDouble())
                           .arg(p.truePeakMax));
        }
        for (const QJsonValue &v : data.value(QStringLiteral("silence")).toArray()) {
            const QJsonObject s = v.toObject();
            addProblem(QStringLiteral("無音の区間があります（%1〜%2 秒）")
                           .arg(s.value(QStringLiteral("start")).toDouble())
                           .arg(s.value(QStringLiteral("end")).toDouble()));
        }
    } else {
        addProblem(QStringLiteral("音声のトラックがありません"));
    }
    if (run->hasVideo) {
        for (const QJsonValue &v : data.value(QStringLiteral("black")).toArray()) {
            const QJsonObject s = v.toObject();
            addProblem(QStringLiteral("黒い区間があります（%1〜%2 秒）")
                           .arg(s.value(QStringLiteral("start")).toDouble())
                           .arg(s.value(QStringLiteral("end")).toDouble()));
        }
        for (const QJsonValue &v : data.value(QStringLiteral("freeze")).toArray()) {
            const QJsonObject s = v.toObject();
            addProblem(QStringLiteral("映像が止まっている区間があります（%1〜%2 秒）")
                           .arg(s.value(QStringLiteral("start")).toDouble())
                           .arg(s.value(QStringLiteral("end")).toDouble()));
        }
    } else {
        addProblem(QStringLiteral("映像のトラックがありません"));
    }
    // 動画全体をデコードして数えたエラー。壊れていれば不合格にする
    const QJsonObject decode = data.value(QStringLiteral("decode_errors")).toObject();
    if (decode.value(QStringLiteral("count")).toInt() > 0) {
        QStringList lines;
        for (const QJsonValue &v : decode.value(QStringLiteral("first")).toArray()) {
            lines << v.toString();
        }
        addProblem(QStringLiteral("デコードのエラーが %1 件あります（ファイルが壊れている可能性があります）。最初の行: %2")
                       .arg(decode.value(QStringLiteral("count")).toInt())
                       .arg(lines.join(QStringLiteral(" / "))));
    }
    data.insert(QStringLiteral("ok"), problems.isEmpty());
    data.insert(QStringLiteral("problems"), problems);
}

void startAnalysis(const std::shared_ptr<QcRun> &run)
{
    const QcParams &p = run->params;
    QStringList args = {QStringLiteral("-hide_banner"),
                        QStringLiteral("-nostdin"),
                        QStringLiteral("-nostats"),
                        QStringLiteral("-loglevel"),
                        QStringLiteral("level+info"),
                        QStringLiteral("-i"),
                        p.path};
    if (run->hasVideo) {
        args << QStringLiteral("-vf")
             << QStringLiteral("blackdetect=d=%1:pix_th=%2,freezedetect=n=%3dB:d=%4")
                    .arg(p.blackMin)
                    .arg(p.blackThreshold)
                    .arg(p.freezeNoiseDb)
                    .arg(p.freezeMin);
    } else {
        args << QStringLiteral("-vn");
    }
    if (run->hasAudio) {
        args << QStringLiteral("-af") << QStringLiteral("ebur128=peak=true,silencedetect=n=%1dB:d=%2").arg(p.silenceDb).arg(p.silenceMin);
    } else {
        args << QStringLiteral("-an");
    }
    args << QStringLiteral("-f") << QStringLiteral("null") << QStringLiteral("-");

    auto *proc = new QProcess(qApp);
    run->process = proc;
    proc->setProcessChannelMode(QProcess::MergedChannels);
    auto log = std::make_shared<QByteArray>();
    auto decodeErrors = std::make_shared<DecodeErrors>();
    QObject::connect(proc, &QProcess::readyRead, qApp, [proc, log, decodeErrors]() {
        const QByteArray chunk = proc->readAll();
        decodeErrors->feed(chunk);
        if (log->size() < MaxLogBytes) {
            log->append(chunk);
        }
    });
    QObject::connect(proc, &QProcess::errorOccurred, qApp, [run, proc](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            answer(run, ToolResult::fail(Code::Failed, QStringLiteral("ffmpeg を起動できませんでした: %1").arg(run->ffmpeg)));
            proc->deleteLater();
        }
    });
    QObject::connect(proc, &QProcess::finished, qApp, [run, proc, log, decodeErrors](int exitCode, QProcess::ExitStatus status) {
        proc->deleteLater();
        decodeErrors->feed(proc->readAll());
        decodeErrors->finish();
        if (run->answered) {
            return;
        }
        const QString text = QString::fromUtf8(*log);
        if (status != QProcess::NormalExit || exitCode != 0) {
            answer(run,
                   ToolResult::fail(Code::Failed, QStringLiteral("ffmpeg の解析が失敗しました（終了コード %1）。\n%2").arg(exitCode).arg(text.right(1200))));
            return;
        }
        QJsonObject data = parseAnalysis(text, run);
        data.insert(QStringLiteral("decode_errors"), decodeErrorsJson(*decodeErrors));
        judge(data, run);
        data.insert(QStringLiteral("path"), run->params.path);
        data.insert(QStringLiteral("file"), run->probe);
        const bool ok = data.value(QStringLiteral("ok")).toBool();
        answer(run,
               ToolResult::ok(data, ok ? QStringLiteral("検査に合格しました")
                                       : QStringLiteral("検査で %1 件の問題が見つかりました").arg(data.value(QStringLiteral("problems")).toArray().size())));
    });
    QTimer::singleShot(QcTimeoutSeconds * 1000, qApp, [run]() {
        if (!run->answered) {
            if (run->process) {
                run->process->kill();
            }
            answer(run, ToolResult::fail(Code::Failed, QStringLiteral("検査が 9 分で終わりませんでした。ファイルが長すぎる可能性があります")));
        }
    });
    proc->start(run->ffmpeg, args);
}

void toolQcCheck(const QJsonObject &args, ToolReply reply)
{
    QcParams p;
    QString path = argString(args, QStringLiteral("path"));
    if (path.isEmpty() && !argString(args, QStringLiteral("job_id")).isEmpty()) {
        path = renderJobOutput(argString(args, QStringLiteral("job_id")));
        if (path.isEmpty()) {
            reply(ToolResult::fail(Code::NotFound, QStringLiteral("job_id=%1 の書き出しがありません").arg(argString(args, QStringLiteral("job_id")))));
            return;
        }
    }
    if (path.isEmpty()) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("path（検査する動画のフルパス）か job_id（render の結果）を指定してください")));
        return;
    }
    p.path = QDir::fromNativeSeparators(path);
    if (!QFileInfo::exists(p.path)) {
        reply(ToolResult::fail(Code::NotFound, QStringLiteral("ファイルがありません: %1").arg(p.path)));
        return;
    }
    p.expectedDuration = argDouble(args, QStringLiteral("expected_duration"), -1);
    p.targetLufs = argDouble(args, QStringLiteral("target_lufs"), p.targetLufs);
    p.lufsTolerance = argDouble(args, QStringLiteral("lufs_tolerance"), p.lufsTolerance);
    p.truePeakMax = argDouble(args, QStringLiteral("true_peak_max"), p.truePeakMax);
    p.blackMin = std::max(0.04, argDouble(args, QStringLiteral("black_min_duration"), p.blackMin));
    p.freezeMin = std::max(0.1, argDouble(args, QStringLiteral("freeze_min_duration"), p.freezeMin));
    p.silenceDb = argDouble(args, QStringLiteral("silence_threshold_db"), p.silenceDb);
    p.silenceMin = std::max(0.1, argDouble(args, QStringLiteral("silence_min_duration"), p.silenceMin));

    if (qcBusy()) {
        QJsonObject busyInfo;
        busyInfo.insert(QStringLiteral("kind"), QStringLiteral("qc_check"));
        busyInfo.insert(QStringLiteral("retry_after_seconds"), 5);
        reply(ToolResult::fail(Code::Busy, QStringLiteral("別の検査が実行中です（qc_check）。終わってからもう一度呼んでください"), busyInfo));
        return;
    }
    auto run = std::make_shared<QcRun>();
    run->params = p;
    run->reply = reply;
    run->ffmpeg = toolPath(KdenliveSettings::ffmpegpath(), QStringLiteral("ffmpeg"));
    const QString ffprobe = toolPath(KdenliveSettings::ffprobepath(), QStringLiteral("ffprobe"));
    if (run->ffmpeg.isEmpty() || ffprobe.isEmpty()) {
        reply(ToolResult::fail(Code::NotReady, QStringLiteral("ffmpeg / ffprobe が見つかりません。Kdenlive の設定（環境）でパスを確かめてください")));
        return;
    }
    qcBusy() = true;

    // まず ffprobe で形式を読む
    auto *probe = new QProcess(qApp);
    probe->setProcessChannelMode(QProcess::SeparateChannels);
    QObject::connect(probe, &QProcess::errorOccurred, qApp, [run, probe, ffprobe](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            answer(run, ToolResult::fail(Code::Failed, QStringLiteral("ffprobe を起動できませんでした: %1").arg(ffprobe)));
            probe->deleteLater();
        }
    });
    QObject::connect(probe, &QProcess::finished, qApp, [run, probe](int exitCode, QProcess::ExitStatus status) {
        const QByteArray out = probe->readAllStandardOutput();
        const QString err = QString::fromUtf8(probe->readAllStandardError());
        probe->deleteLater();
        if (run->answered) {
            return;
        }
        const QJsonObject json = QJsonDocument::fromJson(out).object();
        if (status != QProcess::NormalExit || exitCode != 0 || json.isEmpty()) {
            answer(run,
                   ToolResult::fail(Code::Failed,
                                    QStringLiteral("ファイルを読めません（動画ではない、または壊れています）: %1\n%2").arg(run->params.path, err.left(600))));
            return;
        }
        QJsonObject file;
        const QJsonObject format = json.value(QStringLiteral("format")).toObject();
        run->duration = format.value(QStringLiteral("duration")).toString().toDouble();
        file.insert(QStringLiteral("duration_seconds"), round3(run->duration));
        file.insert(QStringLiteral("format"), format.value(QStringLiteral("format_name")).toString());
        file.insert(QStringLiteral("size_bytes"), format.value(QStringLiteral("size")).toString().toDouble());
        file.insert(QStringLiteral("bit_rate"), format.value(QStringLiteral("bit_rate")).toString().toDouble());
        for (const QJsonValue &v : json.value(QStringLiteral("streams")).toArray()) {
            const QJsonObject s = v.toObject();
            const QString type = s.value(QStringLiteral("codec_type")).toString();
            QJsonObject info;
            info.insert(QStringLiteral("codec"), s.value(QStringLiteral("codec_name")).toString());
            if (type == QLatin1String("video") && !run->hasVideo) {
                run->hasVideo = true;
                info.insert(QStringLiteral("width"), s.value(QStringLiteral("width")).toInt());
                info.insert(QStringLiteral("height"), s.value(QStringLiteral("height")).toInt());
                info.insert(QStringLiteral("pix_fmt"), s.value(QStringLiteral("pix_fmt")).toString());
                info.insert(QStringLiteral("profile"), s.value(QStringLiteral("profile")).toString());
                const QStringList rate = s.value(QStringLiteral("r_frame_rate")).toString().split(QLatin1Char('/'));
                if (rate.size() == 2 && rate.at(1).toDouble() > 0) {
                    info.insert(QStringLiteral("fps"), round3(rate.at(0).toDouble() / rate.at(1).toDouble()));
                }
                info.insert(QStringLiteral("frames"), s.value(QStringLiteral("nb_frames")).toString().toInt());
                file.insert(QStringLiteral("video"), info);
            } else if (type == QLatin1String("audio") && !run->hasAudio) {
                run->hasAudio = true;
                info.insert(QStringLiteral("sample_rate"), s.value(QStringLiteral("sample_rate")).toString().toInt());
                info.insert(QStringLiteral("channels"), s.value(QStringLiteral("channels")).toInt());
                file.insert(QStringLiteral("audio"), info);
            }
        }
        file.insert(QStringLiteral("encoder_signature"), encoderSignature(run->params.path));
        run->probe = file;
        if (!run->hasVideo && !run->hasAudio) {
            answer(run, ToolResult::fail(Code::Failed, QStringLiteral("映像も音声も見つかりません: %1").arg(run->params.path)));
            return;
        }
        startAnalysis(run);
    });
    probe->start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-print_format"), QStringLiteral("json"),
                           QStringLiteral("-show_format"), QStringLiteral("-show_streams"), p.path});
}

} // namespace

QString findMediaTool(const QString &configured, const QString &name)
{
    return toolPath(configured, name);
}

void registerQcTools(ToolRegistry &registry)
{
    using namespace Schema;
    ToolDef d;
    d.name = QStringLiteral("qc_check");
    d.description = QStringLiteral(
        "書き出した動画を ffmpeg で検査する。長さ・形式、統合ラウドネス（LUFS）とトゥルーピーク（dBTP）、黒い区間、止まった区間、無音の区間、"
        "動画全体を読み通して数えたデコードのエラー（decode_errors: count と最初の数行。1 件でもあれば problems に入れて ok を false にする）を調べ、"
        "問題の一覧（problems）と合否（ok）を返す。別のプロセスで動くので GUI は止まらない（最長 9 分）。"
        "file.encoder_signature は x264 / x265 の署名で、GPU（AMF）で書いたはずのファイルに x264 と出たら CPU で書かれている。"
        "目標値は target_lufs（既定 -14）・true_peak_max（既定 -1.0）で変えられる");
    d.inputSchema = object({{QStringLiteral("path"), str(QStringLiteral("検査する動画のフルパス"))},
                            {QStringLiteral("job_id"), str(QStringLiteral("path の代わりに、render が返した job_id（その出力先を検査する）"))},
                            {QStringLiteral("expected_duration"), num(QStringLiteral("期待する長さ（秒）。ずれが 0.25 秒を超えたら問題にする"))},
                            {QStringLiteral("target_lufs"), num(QStringLiteral("目標の統合ラウドネス（LUFS）。省略は -14"))},
                            {QStringLiteral("lufs_tolerance"), num(QStringLiteral("目標からの許容差（LU）。省略は 1.0"))},
                            {QStringLiteral("true_peak_max"), num(QStringLiteral("トゥルーピークの上限（dBTP）。省略は -1.0"))},
                            {QStringLiteral("black_min_duration"), num(QStringLiteral("黒い区間として数える最短の長さ（秒）。省略は 0.5"))},
                            {QStringLiteral("freeze_min_duration"), num(QStringLiteral("止まった区間として数える最短の長さ（秒）。省略は 2"))},
                            {QStringLiteral("silence_threshold_db"), num(QStringLiteral("無音とみなす音量（dB）。省略は -50"))},
                            {QStringLiteral("silence_min_duration"), num(QStringLiteral("無音として数える最短の長さ（秒）。省略は 1"))}});
    d.readOnly = true;
    d.sideEffects = true;
    d.needsProject = false;
    d.async = toolQcCheck;
    registry.add(std::move(d));
}

} // namespace AiControl
