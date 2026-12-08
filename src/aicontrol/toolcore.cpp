/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "toolcore.h"

#include "ttscommon.h"

#include "core.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>

namespace AiControl {

// ---- ToolResult ----

ToolResult ToolResult::ok(const QJsonObject &data, const QString &summary)
{
    ToolResult r;
    r.data = data;
    r.summary = summary;
    return r;
}

ToolResult ToolResult::fail(const QString &code, const QString &message, const QJsonObject &extra)
{
    ToolResult r;
    r.isError = true;
    r.data = extra;
    r.data.insert(QStringLiteral("code"), code);
    r.data.insert(QStringLiteral("message"), message);
    return r;
}

QJsonObject ToolResult::toMcp() const
{
    QString text;
    if (isError) {
        text = QStringLiteral("[%1] %2").arg(data.value(QStringLiteral("code")).toString(), data.value(QStringLiteral("message")).toString());
        // 符号とメッセージ以外の付加情報（ダイアログの題名など）も読めるように添える
        QJsonObject extra = data;
        extra.remove(QStringLiteral("code"));
        extra.remove(QStringLiteral("message"));
        if (!extra.isEmpty()) {
            text += QLatin1Char('\n') + QString::fromUtf8(QJsonDocument(extra).toJson(QJsonDocument::Compact));
        }
    } else {
        if (!summary.isEmpty()) {
            text = summary + QLatin1Char('\n');
        }
        text += QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact));
    }
    QJsonArray content;
    QJsonObject textItem;
    textItem.insert(QStringLiteral("type"), QStringLiteral("text"));
    textItem.insert(QStringLiteral("text"), text);
    content.append(textItem);
    for (const QJsonValue &v : extraContent) {
        content.append(v);
    }
    QJsonObject result;
    result.insert(QStringLiteral("content"), content);
    result.insert(QStringLiteral("structuredContent"), data);
    result.insert(QStringLiteral("isError"), isError);
    return result;
}

// ---- ToolRegistry ----

ToolRegistry &ToolRegistry::instance()
{
    static ToolRegistry registry;
    return registry;
}

void ToolRegistry::add(ToolDef def)
{
    if (m_index.contains(def.name)) {
        qWarning() << "[ai-control] ツールが重複して登録されました:" << def.name;
        return;
    }
    m_index.insert(def.name, int(m_tools.size()));
    m_tools.append(std::move(def));
}

const ToolDef *ToolRegistry::find(const QString &name) const
{
    auto it = m_index.constFind(name);
    return it == m_index.constEnd() ? nullptr : &m_tools.at(it.value());
}

QJsonArray ToolRegistry::toolsListJson() const
{
    QJsonArray list;
    for (const ToolDef &def : m_tools) {
        QJsonObject tool;
        tool.insert(QStringLiteral("name"), def.name);
        tool.insert(QStringLiteral("description"), def.description);
        tool.insert(QStringLiteral("inputSchema"), def.inputSchema);
        QJsonObject annotations;
        annotations.insert(QStringLiteral("readOnlyHint"), def.readOnly && !def.sideEffects);
        annotations.insert(QStringLiteral("openWorldHint"), false);
        tool.insert(QStringLiteral("annotations"), annotations);
        list.append(tool);
    }
    return list;
}

void registerAllTools(ToolRegistry &registry)
{
    if (!registry.all().isEmpty()) {
        return;
    }
    registerProjectTools(registry);
    registerBinTools(registry);
    registerTimelineTools(registry);
    registerTitleTools(registry);
    registerTransitionTools(registry);
    registerEffectTools(registry);
    registerSubtitleTools(registry);
    registerFrameTools(registry);
    registerRenderTools(registry);
    registerQcTools(registry);
    registerAnalysisTools(registry);
    registerExtraTimelineTools(registry);
    registerExtraProjectTools(registry);
    registerExtraBinTools(registry);
    registerExtraTransitionTools(registry);
    registerExtraEffectTools(registry);
    registerExtraMarkerTools(registry);
    registerExtraSubtitleTools(registry);
    registerExtraMediaTools(registry);
    registerExtraMiscTools(registry);
    registerTtsTools(registry);
    registerPortraitTools(registry);
}

namespace {
QString tempDirPath()
{
    QString base = qEnvironmentVariable("LOCALAPPDATA");
    if (base.isEmpty()) {
        base = QDir::homePath() + QStringLiteral("/.cache");
    }
    const QString dir = QDir(base).absoluteFilePath(QStringLiteral("kdenlive-ai-control/tmp"));
    QDir().mkpath(dir);
    return dir;
}

/** 前に掃除した時刻（ミリ秒）。動いている間も、一時フォルダを使うついでに1時間に1回だけ古いファイルを消す（タイマーは持たない） */
std::atomic<qint64> g_lastCleanup{0};
constexpr qint64 CleanupIntervalMs = 60LL * 60 * 1000;

void removeOldFiles(const QString &dir)
{
    const QDateTime limit = QDateTime::currentDateTime().addDays(-1);
    QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        if (QFileInfo(path).lastModified() < limit) {
            QFile::remove(path);
        }
    }
}
} // namespace

QString aiTempDir()
{
    const QString dir = tempDirPath();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    qint64 last = g_lastCleanup.load();
    if (last != 0 && now - last >= CleanupIntervalMs && g_lastCleanup.compare_exchange_strong(last, now)) {
        removeOldFiles(dir);
    }
    return dir;
}

void cleanupAiTemp()
{
    g_lastCleanup.store(QDateTime::currentMSecsSinceEpoch());
    removeOldFiles(tempDirPath());
}

// ---- Schema ----

namespace Schema {
static QJsonObject typed(const char *type, const QString &description)
{
    QJsonObject o;
    o.insert(QStringLiteral("type"), QLatin1String(type));
    if (!description.isEmpty()) {
        o.insert(QStringLiteral("description"), description);
    }
    return o;
}
QJsonObject str(const QString &description)
{
    return typed("string", description);
}
QJsonObject num(const QString &description)
{
    return typed("number", description);
}
QJsonObject integer(const QString &description)
{
    return typed("integer", description);
}
QJsonObject boolean(const QString &description)
{
    return typed("boolean", description);
}
QJsonObject enumStr(const QStringList &values, const QString &description)
{
    QJsonObject o = typed("string", description);
    QJsonArray a;
    for (const QString &v : values) {
        a.append(v);
    }
    o.insert(QStringLiteral("enum"), a);
    return o;
}
QJsonObject integerRange(const QString &description, int minimum, int maximum)
{
    QJsonObject o = typed("integer", description);
    o.insert(QStringLiteral("minimum"), minimum);
    o.insert(QStringLiteral("maximum"), maximum);
    return o;
}
QJsonObject array(const QJsonObject &items, const QString &description)
{
    QJsonObject o = typed("array", description);
    o.insert(QStringLiteral("items"), items);
    return o;
}
QJsonObject any(const QString &description)
{
    QJsonObject o;
    if (!description.isEmpty()) {
        o.insert(QStringLiteral("description"), description);
    }
    return o;
}
QJsonObject object(const QJsonObject &properties, const QStringList &required, const QString &description)
{
    QJsonObject o = typed("object", description);
    o.insert(QStringLiteral("properties"), properties);
    if (!required.isEmpty()) {
        QJsonArray a;
        for (const QString &r : required) {
            a.append(r);
        }
        o.insert(QStringLiteral("required"), a);
    }
    return o;
}
} // namespace Schema

// ---- 引数 ----

static double fpsOrDefault()
{
    double fps = pCore ? pCore->getCurrentFps() : 25.0;
    return fps > 0 ? fps : 25.0;
}

/** 有限で、int の範囲に収まる値だけをフレーム数にする（llround の前に確かめる。範囲外は未定義の動きになる） */
static bool roundToInt(double value, int &out)
{
    if (!std::isfinite(value) || value < double(INT_MIN) || value > double(INT_MAX)) {
        return false;
    }
    out = int(std::llround(value));
    return true;
}

TimeArg readTime(const QJsonObject &args, const QString &key)
{
    TimeArg t;
    const QString frameKey = key + QStringLiteral("_frame");
    const QJsonValue secValue = args.value(key);
    const QJsonValue frameValue = args.value(frameKey);
    const bool hasSec = !secValue.isUndefined() && !secValue.isNull();
    const bool hasFrame = !frameValue.isUndefined() && !frameValue.isNull();
    if (hasSec && hasFrame) {
        t.error = QStringLiteral("「%1」（秒）と「%2」（フレーム）は同時に指定できません。どちらか一方にしてください").arg(key, frameKey);
        return t;
    }
    if (hasFrame) {
        if (!frameValue.isDouble()) {
            t.error = QStringLiteral("「%1」は整数（フレーム数）で指定してください").arg(frameKey);
            return t;
        }
        if (!roundToInt(frameValue.toDouble(), t.frames)) {
            t.error = QStringLiteral("「%1」は有限の整数（int の範囲）で指定してください").arg(frameKey);
            return t;
        }
        t.present = true;
    } else if (hasSec) {
        double seconds = 0;
        if (secValue.isDouble()) {
            seconds = secValue.toDouble();
        } else if (secValue.isString()) {
            // "SS.s" / "MM:SS.s" / "HH:MM:SS.s"
            const QStringList parts = secValue.toString().trimmed().split(QLatin1Char(':'));
            if (parts.size() < 1 || parts.size() > 3) {
                t.error = QStringLiteral("「%1」の時刻の書式が読めません: %2").arg(key, secValue.toString());
                return t;
            }
            double scale = 1;
            for (int i = int(parts.size()) - 1; i >= 0; --i) {
                bool ok = false;
                const double v = parts.at(i).toDouble(&ok);
                if (!ok || !std::isfinite(v) || v < 0) {
                    t.error = QStringLiteral("「%1」の時刻の書式が読めません: %2").arg(key, secValue.toString());
                    return t;
                }
                seconds += v * scale;
                scale *= 60;
            }
        } else {
            t.error = QStringLiteral("「%1」は秒（数値か \"00:01:02.5\" の文字列）で指定してください").arg(key);
            return t;
        }
        if (!std::isfinite(seconds) || !roundToInt(seconds * fpsOrDefault(), t.frames)) {
            t.error = QStringLiteral("「%1」の秒が大きすぎるか、数ではありません（有限で、フレーム数が int の範囲に収まる値にしてください）").arg(key);
            return t;
        }
        t.present = true;
    }
    if (t.present && t.frames < 0) {
        t.error = QStringLiteral("「%1」は 0 以上にしてください").arg(key);
    }
    return t;
}

void putTime(QJsonObject &object, const QString &key, int frames)
{
    const double fps = fpsOrDefault();
    object.insert(key, std::round(double(frames) / fps * 1000.0) / 1000.0);
    object.insert(key + QStringLiteral("_frame"), frames);
}

QString timecode(int frames)
{
    const double fps = fpsOrDefault();
    const double total = double(frames) / fps;
    const int h = int(total / 3600);
    const int m = int((total - h * 3600) / 60);
    const double s = total - h * 3600 - m * 60;
    return QStringLiteral("%1:%2:%3").arg(h, 2, 10, QLatin1Char('0')).arg(m, 2, 10, QLatin1Char('0')).arg(s, 6, 'f', 3, QLatin1Char('0'));
}

bool isUnsafeNamePart(const QString &name)
{
    if (name.contains(QStringLiteral(".."))) {
        return true;
    }
    for (const QChar c : name) {
        if (c == QLatin1Char('/') || c == QLatin1Char('\\') || c == QLatin1Char(':') || c == QLatin1Char('*') || c == QLatin1Char('?') ||
            c == QLatin1Char('"') || c == QLatin1Char('<') || c == QLatin1Char('>') || c == QLatin1Char('|') || c.unicode() < 0x20) {
            return true;
        }
    }
    return false;
}

QString argString(const QJsonObject &args, const QString &key)
{
    return args.value(key).toString();
}

bool argBool(const QJsonObject &args, const QString &key, bool fallback)
{
    const QJsonValue v = args.value(key);
    return v.isBool() ? v.toBool() : fallback;
}

int argInt(const QJsonObject &args, const QString &key, int fallback)
{
    const QJsonValue v = args.value(key);
    if (!v.isDouble()) {
        return fallback;
    }
    // 範囲外は int の端へ収める（llround に範囲外の値を渡さない）。範囲を拒否したい引数は、schema の integerRange で呼ぶ前に BAD_ARGUMENT になる
    const double d = v.toDouble();
    if (!std::isfinite(d)) {
        return fallback;
    }
    return int(std::llround(std::clamp(d, double(INT_MIN), double(INT_MAX))));
}

std::optional<ToolResult> validateArguments(const ToolDef &def, const QJsonObject &args)
{
    const QJsonObject props = def.inputSchema.value(QStringLiteral("properties")).toObject();
    if (def.inputSchema.value(QStringLiteral("additionalProperties")).toBool(false)) {
        return std::nullopt;
    }
    static const QStringList ignored = {QStringLiteral("owner"), QStringLiteral("instance")};
    for (auto it = args.begin(); it != args.end(); ++it) {
        const QString key = it.key();
        if (!props.contains(key)) {
            // 時間の引数は「名前_frame」でフレーム数でも渡せる（readTime）。名前の方がスキーマにあれば通す
            if (key.endsWith(QLatin1String("_frame")) && props.contains(key.chopped(6))) {
                continue;
            }
            if (ignored.contains(key)) {
                continue;
            }
            const QStringList names = props.keys();
            return ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」はツール %2 の引数にありません（綴りの間違いかもしれません）。使える引数: %3")
                                                           .arg(key, def.name, names.isEmpty() ? QStringLiteral("なし") : names.join(QStringLiteral("、"))));
        }
        const QJsonObject prop = props.value(key).toObject();
        if (it.value().isNull() || prop.value(QStringLiteral("type")).toString() != QLatin1String("integer")) {
            continue;
        }
        const int minimum = prop.contains(QStringLiteral("minimum")) ? prop.value(QStringLiteral("minimum")).toInt(INT_MIN) : INT_MIN;
        const int maximum = prop.contains(QStringLiteral("maximum")) ? prop.value(QStringLiteral("maximum")).toInt(INT_MAX) : INT_MAX;
        const QString range = QStringLiteral("%1〜%2").arg(minimum).arg(maximum);
        if (!it.value().isDouble()) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("「%1」は整数（%2）で指定してください。文字列・真偽値・配列は使えません").arg(key, range));
        }
        const double d = it.value().toDouble();
        if (!std::isfinite(d) || d < double(minimum) || d > double(maximum)) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」は整数（%2）で指定してください。今の値は範囲の外です").arg(key, range));
        }
    }
    return std::nullopt;
}

} // namespace AiControl
