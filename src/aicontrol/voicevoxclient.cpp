/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "voicevoxclient.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cmath>
#include <memory>

namespace AiControl {
namespace Voicevox {

namespace {

constexpr double SampleRate = 24000.0;
constexpr double FrameSamples = 256.0;
constexpr double FramesPerSecond = SampleRate / FrameSamples; // 93.75
constexpr int StartTimeoutMs = 120000;
constexpr int IdleStopMs = 10 * 60 * 1000;
constexpr int RequestTimeoutMs = 60000;

struct EngineState
{
    QPointer<QProcess> proc;
    QString log;
    bool starting{false};
    bool pollBusy{false};
    QList<std::function<void(const EngineInfo &)>> waiters;
    QString version;
    QString gpuName;
    QElapsedTimer startTimer;
    QPointer<QTimer> poll;
    QTimer *idle{nullptr};
    QNetworkAccessManager *nam{nullptr};
    bool quitHook{false};
};

EngineState &state()
{
    static EngineState s;
    return s;
}

QNetworkAccessManager *network()
{
    EngineState &s = state();
    if (!s.nam) {
        s.nam = new QNetworkAccessManager(qApp);
    }
    return s.nam;
}

void appendLog(const QByteArray &chunk)
{
    EngineState &s = state();
    s.log += QString::fromUtf8(chunk);
    if (s.log.size() > 60000) {
        s.log = s.log.right(40000);
    }
}

/** ログの「検出されたGPU」の行の後ろから GPU の名前を拾う。無ければ marker=false */
bool parseGpu(QString &gpuName)
{
    const QString &log = state().log;
    const int at = int(log.indexOf(QStringLiteral("検出されたGPU")));
    if (at < 0) {
        return false;
    }
    const QStringList lines = log.mid(at).split(QLatin1Char('\n')).mid(1, 8);
    static const QRegularExpression re(QStringLiteral("-\\s+\"([^\"]+)\"\\s*\\("));
    gpuName.clear();
    for (const QString &line : lines) {
        const QRegularExpressionMatch m = re.match(line);
        if (!m.hasMatch()) {
            continue;
        }
        const QString name = m.captured(1);
        if (name.contains(QStringLiteral("Microsoft Basic Render Driver"), Qt::CaseInsensitive)) {
            continue;
        }
        gpuName = name;
        break;
    }
    return true;
}

QString gpuLogExcerpt()
{
    const QString &log = state().log;
    const int at = int(log.indexOf(QStringLiteral("検出されたGPU")));
    QStringList lines;
    if (at >= 0) {
        lines = log.mid(at).split(QLatin1Char('\n')).mid(0, 6);
    } else {
        lines = log.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        lines = lines.mid(std::max<qsizetype>(0, lines.size() - 6));
    }
    return lines.join(QLatin1Char('\n')).trimmed();
}

void killTree(QProcess *p)
{
#ifdef Q_OS_WIN
    // run.exe が子のプロセスを持つ場合に備えて、木ごと止める
    QProcess::execute(QStringLiteral("taskkill"), {QStringLiteral("/PID"), QString::number(p->processId()), QStringLiteral("/T"), QStringLiteral("/F")});
#endif
    p->kill();
    p->waitForFinished(3000);
}

void resolveWaiters(const EngineInfo &info)
{
    EngineState &s = state();
    const auto waiters = s.waiters;
    s.waiters.clear();
    for (const auto &w : waiters) {
        w(info);
    }
}

EngineInfo failInfo(const QString &code, const QString &message, const QJsonObject &extra = QJsonObject())
{
    EngineInfo info;
    info.ok = false;
    info.code = code;
    info.message = message;
    info.extra = extra;
    return info;
}

void ensureQuitHook()
{
    EngineState &s = state();
    if (s.quitHook) {
        return;
    }
    s.quitHook = true;
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, qApp, []() { stopOwnedEngine(); });
}

void onStarted(const QString &version);

void pollOnce()
{
    EngineState &s = state();
    if (!s.starting || s.pollBusy) {
        return;
    }
    if (s.startTimer.elapsed() > StartTimeoutMs) {
        const QString tail = gpuLogExcerpt();
        stopOwnedEngine();
        QJsonObject extra;
        extra.insert(QStringLiteral("log"), tail);
        resolveWaiters(failInfo(QStringLiteral("NOT_READY"), QStringLiteral("VOICEVOX のエンジンが 120 秒たっても答えません。ログの末尾を添えます"), extra));
        return;
    }
    s.pollBusy = true;
    request("GET", QStringLiteral("/version"), QByteArray(), [](const Reply &r) {
        EngineState &st = state();
        st.pollBusy = false;
        if (!st.starting || !r.ok) {
            return;
        }
        QString version = QString::fromUtf8(r.body).trimmed();
        version.remove(QLatin1Char('"'));
        onStarted(version);
    });
}

/** 起動したエンジンが答えた。GPU で動いているかをログで確かめる */
void onStarted(const QString &version)
{
    EngineState &s = state();
    if (!s.starting) {
        return;
    }
    if (s.poll) {
        s.poll->stop();
    }
    s.starting = false;
    // GPU の行は起動の早い段階に出る。読み取りが遅れた時のために、行が無ければ少し待ってから見る
    auto judge = [version]() {
        EngineState &st = state();
        QString gpuName;
        const bool marker = parseGpu(gpuName);
        if (!marker || gpuName.isEmpty()) {
            const QString excerpt = gpuLogExcerpt();
            stopOwnedEngine();
            QJsonObject extra;
            extra.insert(QStringLiteral("log"), excerpt);
            resolveWaiters(failInfo(NotOnGpu,
                                    marker ? QStringLiteral("VOICEVOX のエンジンは GPU を見つけられず、CPU で動いています（検出された GPU が "
                                                            "Microsoft Basic Render Driver だけ）。CPU では合成しないので、エンジンを止めました。ログ: %1")
                                                 .arg(excerpt)
                                           : QStringLiteral("VOICEVOX のエンジンのログに GPU の検出の行がありません。GPU で動いていると確かめられないので、"
                                                            "CPU では合成せず、エンジンを止めました。ログ: %1")
                                                 .arg(excerpt),
                                    extra));
            return;
        }
        st.version = version;
        st.gpuName = gpuName;
        EngineInfo info;
        info.ok = true;
        info.version = version;
        info.startedByUs = true;
        info.gpuName = gpuName;
        info.gpuVerified = true;
        resolveWaiters(info);
    };
    QString probe;
    if (parseGpu(probe)) {
        judge();
    } else {
        QTimer::singleShot(1500, qApp, judge);
    }
}

void startEngine()
{
    EngineState &s = state();
    ensureQuitHook();
    const QUrl url(baseUrl());
    const QString host = url.host();
    if (host != QLatin1String("127.0.0.1") && host != QLatin1String("localhost")) {
        resolveWaiters(
            failInfo(QStringLiteral("NOT_READY"),
                     QStringLiteral("%1 のエンジンが答えません。このアドレスには窓口からエンジンを起動できません（127.0.0.1 だけ）").arg(baseUrl())));
        return;
    }
    auto *p = new QProcess(qApp);
    s.proc = p;
    s.log.clear();
    s.starting = true;
    s.pollBusy = false;
    s.startTimer.start();
    p->setProgram(enginePath());
    p->setArguments({QStringLiteral("--use_gpu"), QStringLiteral("--host"), QStringLiteral("127.0.0.1"), QStringLiteral("--port"),
                     QString::number(url.port(50021)), QStringLiteral("--output_log_utf8")});
    p->setWorkingDirectory(QFileInfo(enginePath()).absolutePath());
#ifdef Q_OS_WIN
    // 窓（コンソール）を出さない
    p->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) { args->flags |= 0x08000000UL; });
#endif
    QObject::connect(p, &QProcess::readyReadStandardError, p, [p]() { appendLog(p->readAllStandardError()); });
    QObject::connect(p, &QProcess::readyReadStandardOutput, p, [p]() { appendLog(p->readAllStandardOutput()); });
    QObject::connect(p, &QProcess::finished, p, [p](int code, QProcess::ExitStatus) {
        EngineState &st = state();
        if (st.proc != p) {
            return;
        }
        const bool wasStarting = st.starting;
        const QString tail = gpuLogExcerpt();
        st.starting = false;
        if (st.poll) {
            st.poll->stop();
        }
        st.proc = nullptr;
        p->deleteLater();
        if (wasStarting) {
            QJsonObject extra;
            extra.insert(QStringLiteral("log"), tail);
            resolveWaiters(failInfo(QStringLiteral("NOT_READY"),
                                    QStringLiteral("VOICEVOX のエンジンが起動の途中で終了しました（終了コード %1）。ログ: %2").arg(code).arg(tail), extra));
        }
    });
    p->start();
    if (!p->waitForStarted(5000)) {
        const QString err = p->errorString();
        s.proc = nullptr;
        s.starting = false;
        p->deleteLater();
        resolveWaiters(failInfo(QStringLiteral("NOT_READY"), QStringLiteral("VOICEVOX のエンジンを起動できませんでした: %1（%2）").arg(err, enginePath())));
        return;
    }
    if (!s.poll) {
        s.poll = new QTimer(qApp);
        s.poll->setInterval(500);
        QObject::connect(s.poll, &QTimer::timeout, qApp, []() { pollOnce(); });
    }
    s.poll->start();
}

} // namespace

// ---- 公開の関数 ----

QJsonObject EngineInfo::toJson() const
{
    QJsonObject o;
    o.insert(QStringLiteral("version"), version);
    o.insert(QStringLiteral("started_by_aicontrol"), startedByUs);
    o.insert(QStringLiteral("gpu_verified"), gpuVerified);
    if (!gpuName.isEmpty()) {
        o.insert(QStringLiteral("gpu"), gpuName);
    }
    if (!gpuVerified) {
        o.insert(QStringLiteral("gpu_note"),
                 QStringLiteral("窓口が起動したエンジンではないので、GPU で動いているかはログで確かめられません（利用者のアプリが起動したエンジン）"));
    }
    return o;
}

QString baseUrl()
{
    const QString env = qEnvironmentVariable("KDENLIVE_AI_VOICEVOX_URL");
    QString url = env.isEmpty() ? QStringLiteral("http://127.0.0.1:50021") : env.trimmed();
    while (url.endsWith(QLatin1Char('/'))) {
        url.chop(1);
    }
    return url;
}

QString enginePath()
{
    const QString env = qEnvironmentVariable("KDENLIVE_AI_VOICEVOX_ENGINE");
    QString path = env.isEmpty() ? QStringLiteral("C:/Program Files/VOICEVOX/run.exe") : env.trimmed();
    // フォルダを渡された時は、その中の run.exe を使う
    if (QFileInfo(path).isDir()) {
        path = QFileInfo(path).absoluteFilePath() + QStringLiteral("/run.exe");
    }
    return path;
}

QString encodeQuery(const QString &text)
{
    return QString::fromLatin1(QUrl::toPercentEncoding(text));
}

void request(const QByteArray &method, const QString &pathAndQuery, const QByteArray &body, std::function<void(const Reply &)> done)
{
    QNetworkRequest req(QUrl::fromEncoded((baseUrl() + pathAndQuery).toUtf8()));
    req.setTransferTimeout(RequestTimeoutMs);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    QNetworkReply *reply = method == "POST" ? network()->post(req, body) : network()->get(req);
    QObject::connect(reply, &QNetworkReply::finished, reply, [reply, done]() {
        Reply r;
        r.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        r.body = reply->readAll();
        r.ok = reply->error() == QNetworkReply::NoError && r.status >= 200 && r.status < 300;
        if (!r.ok) {
            r.error = reply->error() == QNetworkReply::NoError ? QStringLiteral("HTTP %1").arg(r.status) : reply->errorString();
            if (!r.body.isEmpty() && r.status >= 400) {
                r.error += QStringLiteral(" ") + QString::fromUtf8(r.body.left(300));
            }
        }
        reply->deleteLater();
        done(r);
    });
}

void ensureEngine(std::function<void(const EngineInfo &)> done)
{
    request("GET", QStringLiteral("/version"), QByteArray(), [done](const Reply &r) {
        EngineState &s = state();
        if (r.ok && !s.starting) {
            QString version = QString::fromUtf8(r.body).trimmed();
            version.remove(QLatin1Char('"'));
            EngineInfo info;
            info.ok = true;
            info.version = version;
            if (s.proc && s.proc->state() != QProcess::NotRunning) {
                // 窓口が起動したエンジン。起動の時に確かめた GPU を返す
                info.startedByUs = true;
                info.gpuName = s.gpuName;
                info.gpuVerified = !s.gpuName.isEmpty();
            }
            touchIdle();
            done(info);
            return;
        }
        if (!QFileInfo::exists(enginePath())) {
            done(failInfo(QStringLiteral("NOT_READY"),
                          QStringLiteral("VOICEVOX のエンジンがありません: %1。環境変数 KDENLIVE_AI_VOICEVOX_ENGINE で run.exe の場所を指定できます。"
                                         "VOICEVOX の取得・更新は窓口では行いません")
                              .arg(enginePath())));
            return;
        }
        s.waiters.append(done);
        if (!s.starting) {
            startEngine();
        }
    });
}

bool stopOwnedEngine()
{
    EngineState &s = state();
    QProcess *p = s.proc;
    s.starting = false;
    if (s.poll) {
        s.poll->stop();
    }
    if (!p) {
        return false;
    }
    s.proc = nullptr;
    s.gpuName.clear();
    p->disconnect();
    if (p->state() != QProcess::NotRunning) {
        killTree(p);
    }
    delete p;
    return true;
}

void touchIdle()
{
    EngineState &s = state();
    if (!s.proc) {
        return; // 窓口が起動したエンジンだけを止める
    }
    if (!s.idle) {
        s.idle = new QTimer(qApp);
        s.idle->setSingleShot(true);
        QObject::connect(s.idle, &QTimer::timeout, qApp, []() { stopOwnedEngine(); });
    }
    s.idle->start(IdleStopMs);
}

// ---- モーラの時刻 ----

MoraTimeline moraTimeline(const QJsonObject &q)
{
    MoraTimeline out;
    double speed = q.value(QStringLiteral("speedScale")).toDouble(1.0);
    if (speed <= 0.0) {
        speed = 1.0;
    }
    // Python の round と同じ丸め（偶数丸め）にする。実測の wav の長さと一致する
    auto frames = [speed](double length) { return int(std::nearbyint(length / speed * FramesPerSecond)); };
    int frame = frames(q.value(QStringLiteral("prePhonemeLength")).toDouble());
    auto seconds = [](int f) { return double(f) * FrameSamples / SampleRate; };

    const QJsonArray phrases = q.value(QStringLiteral("accent_phrases")).toArray();
    for (const QJsonValue &pv : phrases) {
        const QJsonObject phrase = pv.toObject();
        const QJsonArray moras = phrase.value(QStringLiteral("moras")).toArray();
        QString lastVowel;
        double lastPitch = 0.0;
        for (const QJsonValue &mv : moras) {
            const QJsonObject m = mv.toObject();
            Mora mora;
            mora.text = m.value(QStringLiteral("text")).toString();
            mora.vowel = m.value(QStringLiteral("vowel")).toString();
            const int begin = frame;
            if (!m.value(QStringLiteral("consonant_length")).isNull() && m.contains(QStringLiteral("consonant_length"))) {
                frame += frames(m.value(QStringLiteral("consonant_length")).toDouble());
            }
            frame += frames(m.value(QStringLiteral("vowel_length")).toDouble());
            mora.start = seconds(begin);
            mora.end = seconds(frame);
            mora.closed = mora.vowel == QLatin1String("N") || mora.vowel == QLatin1String("cl") || mora.vowel == QLatin1String("pau");
            out.moras.append(mora);
            lastVowel = mora.vowel;
            lastPitch = m.value(QStringLiteral("pitch")).toDouble();
        }
        if (phrase.value(QStringLiteral("is_interrogative")).toBool(false) && !moras.isEmpty() && lastPitch != 0.0) {
            // 疑問文の語尾の上げ。エンジンが合成の時にだけ足す（audio_query の結果には入らない）
            Mora up;
            up.text = QStringLiteral("ー");
            up.vowel = lastVowel;
            const int begin = frame;
            frame += frames(0.15);
            up.start = seconds(begin);
            up.end = seconds(frame);
            up.closed = lastVowel == QLatin1String("N") || lastVowel == QLatin1String("cl") || lastVowel == QLatin1String("pau");
            out.moras.append(up);
            ++out.upspeakMoras;
        }
        const QJsonValue pause = phrase.value(QStringLiteral("pause_mora"));
        if (pause.isObject()) {
            Mora p;
            p.text = pause.toObject().value(QStringLiteral("text")).toString();
            p.vowel = QStringLiteral("pau");
            p.closed = true;
            const int begin = frame;
            frame += frames(pause.toObject().value(QStringLiteral("vowel_length")).toDouble());
            p.start = seconds(begin);
            p.end = seconds(frame);
            out.moras.append(p);
        }
    }
    frame += frames(q.value(QStringLiteral("postPhonemeLength")).toDouble());
    out.totalFrames = frame;
    out.seconds = seconds(frame);
    return out;
}

double wavSeconds(const QByteArray &wav, int *sampleRateOut)
{
    auto u32 = [&](int at) -> quint32 {
        return quint32(quint8(wav[at])) | (quint32(quint8(wav[at + 1])) << 8) | (quint32(quint8(wav[at + 2])) << 16) | (quint32(quint8(wav[at + 3])) << 24);
    };
    auto u16 = [&](int at) -> quint32 { return quint32(quint8(wav[at])) | (quint32(quint8(wav[at + 1])) << 8); };
    if (wav.size() < 44 || wav.mid(0, 4) != "RIFF" || wav.mid(8, 4) != "WAVE") {
        return -1;
    }
    int pos = 12;
    quint32 rate = 0;
    quint32 channels = 0;
    quint32 bits = 0;
    while (pos + 8 <= wav.size()) {
        const QByteArray id = wav.mid(pos, 4);
        const quint32 size = u32(pos + 4);
        if (id == "fmt " && pos + 8 + 16 <= wav.size()) {
            channels = u16(pos + 10);
            rate = u32(pos + 12);
            bits = u16(pos + 22);
        } else if (id == "data") {
            if (rate == 0 || channels == 0 || bits == 0) {
                return -1;
            }
            // ストリームで書かれた wav は data の大きさが 0xFFFFFFFF のことがある。実際に残っている分を使う
            const quint32 remain = quint32(wav.size() - (pos + 8));
            const quint32 bytes = size > remain ? remain : size;
            if (sampleRateOut) {
                *sampleRateOut = int(rate);
            }
            return double(bytes) / (double(channels) * double(bits) / 8.0) / double(rate);
        }
        pos += 8 + int(size) + int(size & 1);
    }
    return -1;
}

} // namespace Voicevox
} // namespace AiControl
