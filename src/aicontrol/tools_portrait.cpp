/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 立ち絵のツール: portrait_register と、tts_script の portraits: true が使う並べ方（buildPortraits）。
 *
 * 立ち絵は、キャラクターごとに映像トラックを 2 本使う。
 * - 下のトラック: 口を閉じた絵（closed）を、台本の全長に 1 つのクリップで置く
 * - 上のトラック: 口を開ける間だけ、母音ごとの絵（a i u e o。無ければ open）のクリップを重ねる。目パチ（blink）も同じトラック
 * 口・目の絵は、差分の PNG を切り替えるだけ（コードで絵を描かない）。
 * 位置・大きさ・跳ねる動きは、クリップの Transform（qtblend）の rect のキーフレームで付ける。
 */

#include "ttscommon.h"

#include "assets/model/assetcommand.hpp"
#include "assets/model/assetparametermodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace AiControl {

namespace {

const QString PortraitProperty = QStringLiteral("aicontrol:portraits");

const QStringList &partNames()
{
    static const QStringList names = {QStringLiteral("closed"), QStringLiteral("open"), QStringLiteral("a"), QStringLiteral("i"),
                                      QStringLiteral("u"),      QStringLiteral("e"),    QStringLiteral("o"), QStringLiteral("blink")};
    return names;
}

QJsonObject specToJson(const PortraitSpec &s)
{
    QJsonObject parts;
    for (auto it = s.parts.constBegin(); it != s.parts.constEnd(); ++it) {
        parts.insert(it.key(), it.value());
    }
    QJsonObject o;
    o.insert(QStringLiteral("name"), s.name);
    o.insert(QStringLiteral("position"), s.side);
    o.insert(QStringLiteral("height_ratio"), s.heightRatio);
    o.insert(QStringLiteral("width"), s.width);
    o.insert(QStringLiteral("height"), s.height);
    o.insert(QStringLiteral("parts"), parts);
    if (!s.expressions.isEmpty()) {
        QJsonObject expressions;
        for (auto e = s.expressions.constBegin(); e != s.expressions.constEnd(); ++e) {
            QJsonObject ep;
            for (auto it = e.value().constBegin(); it != e.value().constEnd(); ++it) {
                ep.insert(it.key(), it.value());
            }
            expressions.insert(e.key(), ep);
        }
        o.insert(QStringLiteral("expressions"), expressions);
    }
    return o;
}

PortraitSpec specFromJson(const QString &name, const QJsonObject &o)
{
    PortraitSpec s;
    s.name = name;
    s.side = o.value(QStringLiteral("position")).toString(QStringLiteral("left"));
    s.heightRatio = o.value(QStringLiteral("height_ratio")).toDouble(0.4);
    s.width = o.value(QStringLiteral("width")).toInt();
    s.height = o.value(QStringLiteral("height")).toInt();
    const QJsonObject parts = o.value(QStringLiteral("parts")).toObject();
    for (auto it = parts.begin(); it != parts.end(); ++it) {
        s.parts.insert(it.key(), it.value().toString());
    }
    const QJsonObject expressions = o.value(QStringLiteral("expressions")).toObject();
    for (auto e = expressions.begin(); e != expressions.end(); ++e) {
        QMap<QString, QString> ep;
        const QJsonObject eo = e.value().toObject();
        for (auto it = eo.begin(); it != eo.end(); ++it) {
            ep.insert(it.key(), it.value().toString());
        }
        s.expressions.insert(e.key(), ep);
    }
    return s;
}

QJsonObject loadRaw()
{
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc) {
        return QJsonObject();
    }
    return QJsonDocument::fromJson(doc->getDocumentProperty(PortraitProperty).toUtf8()).object();
}

// ---- portrait_register ----

ToolResult portraitRegister(const QJsonObject &args)
{
    const QString name = argString(args, QStringLiteral("name")).trimmed();
    if (name.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("name（キャラクター名。話者のキャラクター名と同じ。例: ずんだもん）を指定してください"));
    }
    PortraitSpec spec;
    spec.name = name;
    // expression を渡すと、登録済みの立ち絵の「表情」の差分として登録する（位置・大きさ・既定の差分は変えない）
    const QString expression = argString(args, QStringLiteral("expression")).trimmed();
    const PortraitSpec previous = loadPortraits().value(name);
    if (!expression.isEmpty()) {
        if (!pCore->currentDoc()) {
            return ToolResult::fail(Code::NoProject, QStringLiteral("プロジェクトが開かれていません"));
        }
        if (previous.name.isEmpty() || previous.parts.isEmpty()) {
            return ToolResult::fail(
                Code::NotFound,
                QStringLiteral("立ち絵「%1」が登録されていません。先に expression なしで既定の差分（closed・open）を登録してください").arg(name));
        }
        spec = previous;
    } else {
        spec.side = argString(args, QStringLiteral("position"));
        if (spec.side.isEmpty()) {
            spec.side = QStringLiteral("left");
        }
        if (spec.side != QLatin1String("left") && spec.side != QLatin1String("right")) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("position は \"left\"（左下）か \"right\"（右下）にしてください"));
        }
        spec.heightRatio = args.value(QStringLiteral("height_ratio")).isDouble() ? args.value(QStringLiteral("height_ratio")).toDouble() : 0.4;
        if (spec.heightRatio <= 0.05 || spec.heightRatio > 1.0) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("height_ratio（画面の高さに対する割合）は 0.05 より大きく 1 以下にしてください。例: 0.4"));
        }
    }
    // 差分の登録先（表情の登録なら、その表情の差分。既定の差分は previous のまま）
    QMap<QString, QString> target;
    // dir（差分の PNG が入ったフォルダ。closed.png・open.png・a.png … blink.png）と、差分ごとのパスの両方を受ける
    const QString dir = argString(args, QStringLiteral("dir"));
    if (!dir.isEmpty() && !QFileInfo(dir).isDir()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("dir のフォルダがありません: %1").arg(dir));
    }
    for (const QString &part : partNames()) {
        QString path = argString(args, part);
        if (path.isEmpty() && !dir.isEmpty()) {
            const QString candidate = QFileInfo(dir).absoluteFilePath() + QLatin1Char('/') + part + QStringLiteral(".png");
            if (QFileInfo::exists(candidate)) {
                path = candidate;
            }
        }
        if (path.isEmpty()) {
            continue;
        }
        const QFileInfo info(path);
        if (!info.isAbsolute() || !info.isFile()) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("%1 の画像がありません（絶対パスで指定してください）: %2").arg(part, path));
        }
        QImageReader reader(info.absoluteFilePath());
        const QSize size = reader.size();
        if (!size.isValid()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("%1 の画像を読めません（PNG などの画像にしてください）: %2").arg(part, path));
        }
        if (spec.width == 0) {
            spec.width = size.width();
            spec.height = size.height();
        } else if (size.width() != spec.width || size.height() != spec.height) {
            return ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("差分の画像の大きさがそろっていません（%1 は %2x%3、ほかは %4x%5）。全差分を同じ大きさ・同じ位置合わせにしてください")
                    .arg(part)
                    .arg(size.width())
                    .arg(size.height())
                    .arg(spec.width)
                    .arg(spec.height));
        }
        target.insert(part, info.absoluteFilePath());
    }
    if (!target.contains(QStringLiteral("closed")) || !target.contains(QStringLiteral("open"))) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("closed（口を閉じた絵）と open（口を開けた絵）は必須です。dir に closed.png と open.png を置くか、"
                                               "closed・open にパスを指定してください。a i u e o（母音ごとの口）と blink（目パチ）は任意です"));
    }
    QStringList droppedExpressions;
    if (expression.isEmpty()) {
        spec.parts = target;
        // 既定の差分の大きさが変わったら、大きさの違う表情の絵は使えないので外す
        for (auto e = previous.expressions.constBegin(); e != previous.expressions.constEnd(); ++e) {
            bool sameSize = true;
            for (auto it = e.value().constBegin(); it != e.value().constEnd(); ++it) {
                const QSize size = QImageReader(it.value()).size();
                if (size.width() != spec.width || size.height() != spec.height) {
                    sameSize = false;
                }
            }
            if (sameSize) {
                spec.expressions.insert(e.key(), e.value());
            } else {
                droppedExpressions << e.key();
            }
        }
    } else {
        spec.expressions.insert(expression, target);
    }
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc) {
        return ToolResult::fail(Code::NoProject, QStringLiteral("プロジェクトが開かれていません"));
    }
    const QString before = doc->getDocumentProperty(PortraitProperty);
    QJsonObject all = QJsonDocument::fromJson(before.toUtf8()).object();
    const bool replaced = expression.isEmpty() ? all.contains(name) : previous.expressions.contains(expression);
    all.insert(name, specToJson(spec));
    const QString after = QString::fromUtf8(QJsonDocument(all).toJson(QJsonDocument::Compact));
    Fun redo = [after]() {
        if (KdenliveDoc *d = pCore->currentDoc()) {
            d->setDocumentProperty(PortraitProperty, after);
        }
        return true;
    };
    Fun undo = [before]() {
        if (KdenliveDoc *d = pCore->currentDoc()) {
            d->setDocumentProperty(PortraitProperty, before);
        }
        return true;
    };
    redo();
    pCore->pushUndo(undo, redo, QStringLiteral("立ち絵を登録"));

    QJsonObject data = specToJson(spec);
    data.insert(QStringLiteral("replaced"), replaced);
    data.insert(QStringLiteral("has_vowel_mouths"), target.contains(QStringLiteral("a")) && target.contains(QStringLiteral("i")) &&
                                                        target.contains(QStringLiteral("u")) && target.contains(QStringLiteral("e")) &&
                                                        target.contains(QStringLiteral("o")));
    data.insert(QStringLiteral("has_blink"), target.contains(QStringLiteral("blink")));
    data.insert(QStringLiteral("expression_names"), QJsonArray::fromStringList(spec.expressions.keys()));
    if (!expression.isEmpty()) {
        data.insert(QStringLiteral("registered_expression"), expression);
        return ToolResult::ok(data, QStringLiteral("立ち絵「%1」の表情「%2」を登録しました").arg(name, expression));
    }
    if (!droppedExpressions.isEmpty()) {
        data.insert(QStringLiteral("dropped_expressions"), QJsonArray::fromStringList(droppedExpressions));
        return ToolResult::ok(data, QStringLiteral("立ち絵「%1」を登録しました（大きさが変わったので、表情 %2 は外しました。登録し直してください）")
                                        .arg(name, droppedExpressions.join(QStringLiteral("・"))));
    }
    return ToolResult::ok(data, QStringLiteral("立ち絵「%1」を登録しました").arg(name));
}

// ---- 並べる部品 ----

struct Interval
{
    int start{0};
    int end{0}; // 含まない
    QString part;
    QString expression; // この口を置く時の表情（空は既定の絵）
};

using Span = std::pair<int, int>; // [first, second)

/** 重なる区間・隣り合う区間をまとめ、空の区間を捨てる */
std::vector<Span> mergeSpans(std::vector<Span> spans)
{
    std::sort(spans.begin(), spans.end());
    std::vector<Span> out;
    for (const Span &s : spans) {
        if (s.second <= s.first) {
            continue;
        }
        if (!out.empty() && s.first <= out.back().second) {
            out.back().second = std::max(out.back().second, s.second);
        } else {
            out.push_back(s);
        }
    }
    return out;
}

/** from の各区間から remove の区間を取り除く */
std::vector<Span> subtractSpans(const std::vector<Span> &from, std::vector<Span> remove)
{
    remove = mergeSpans(std::move(remove));
    std::vector<Span> out;
    for (const Span &f : from) {
        int cursor = f.first;
        for (const Span &r : remove) {
            if (r.second <= cursor) {
                continue;
            }
            if (r.first >= f.second) {
                break;
            }
            if (r.first > cursor) {
                out.push_back({cursor, r.first});
            }
            cursor = std::max(cursor, r.second);
            if (cursor >= f.second) {
                break;
            }
        }
        if (cursor < f.second) {
            out.push_back({cursor, f.second});
        }
    }
    return out;
}

bool coversFrame(const std::vector<Span> &spans, int t)
{
    for (const Span &s : spans) {
        if (t >= s.first && t < s.second) {
            return true;
        }
    }
    return false;
}

bool touchesSpan(const std::vector<Span> &spans, int a, int b)
{
    for (const Span &s : spans) {
        if (a < s.second && b > s.first) {
            return true;
        }
    }
    return false;
}

/** 跳ねる動き。話し始めの s フレームで 0 → 上へ height × 倍率 → 0（長さ length フレーム、上がるのは up フレーム）。倍率が負なら沈む */
struct Bounce
{
    struct Start
    {
        int frame{0};
        double scale{1.0};
    };
    std::vector<Start> starts;
    int length{6};
    int up{2};
    int height{1};

    int offset(int t) const
    {
        for (const Start &s : starts) {
            if (t < s.frame || t >= s.frame + length) {
                continue;
            }
            const int d = t - s.frame;
            const double h = double(height) * s.scale;
            if (d <= up) {
                return -int(std::lround(h * d / up));
            }
            return -int(std::lround(h * (1.0 - double(d - up) / double(length - up))));
        }
        return 0;
    }
    /** [from, to) の中にある折れ曲がりのフレーム */
    std::vector<int> breakpoints(int from, int to) const
    {
        std::vector<int> out;
        for (const Start &s : starts) {
            for (int p : {s.frame, s.frame + up, s.frame + length}) {
                if (p > from && p < to) {
                    out.push_back(p);
                }
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }
};

struct Geometry
{
    int x{0};
    int y{0};
    int w{0};
    int h{0};
};

QString rectText(const Geometry &g, int yOffset)
{
    return QStringLiteral("%1 %2 %3 %4 1").arg(g.x).arg(g.y + yOffset).arg(g.w).arg(g.h);
}

/** クリップ（タイムライン上の [pos, pos+length)）の rect のキーフレームの文字列 */
QString rectKeyframes(const Geometry &g, const Bounce &bounce, int pos, int length, int sourceIn)
{
    QMap<int, int> points;
    points.insert(pos, bounce.offset(pos));
    for (int p : bounce.breakpoints(pos, pos + length)) {
        points.insert(p, bounce.offset(p));
    }
    if (length > 1) {
        points.insert(pos + length - 1, bounce.offset(pos + length - 1));
    }
    QStringList parts;
    for (auto it = points.constBegin(); it != points.constEnd(); ++it) {
        parts << QStringLiteral("%1=%2").arg(sourceIn + it.key() - pos).arg(rectText(g, it.value()));
    }
    return parts.join(QLatin1Char(';'));
}

std::shared_ptr<EffectItemModel> appendEffect(const std::shared_ptr<EffectStackModel> &stack, const QString &effectId)
{
    if (!stack) {
        return nullptr;
    }
    QSet<int> before;
    const int count = stack->rowCount();
    for (int i = 0; i < count; ++i) {
        if (auto item = stack->getEffectStackRow(i)) {
            before.insert(item->getId());
        }
    }
    if (!stack->appendEffect(effectId, false)) {
        return nullptr;
    }
    std::shared_ptr<EffectItemModel> added;
    const int after = stack->rowCount();
    for (int i = 0; i < after; ++i) {
        auto item = stack->getEffectStackRow(i);
        if (item && !before.contains(item->getId())) {
            added = std::dynamic_pointer_cast<EffectItemModel>(item);
        }
    }
    return added;
}

bool setParam(const std::shared_ptr<AssetParameterModel> &model, const QString &name, const QString &value)
{
    const QModelIndex ix = model->getParamIndexFromName(name);
    if (!ix.isValid()) {
        return false;
    }
    pCore->pushUndo(new AssetCommand(model, ix, value));
    return true;
}

/** 画像のクリップを置く。ビンの画像は 1 フレームで置いてから、右の端を伸ばして length にする（画像は長さに上限が無い） */
bool placeImage(const std::shared_ptr<TimelineItemModel> &tl, const QString &binId, int trackId, int pos, int length, int &clipId, QString &error)
{
    int id = -1;
    if (!tl->requestClipInsertion(QStringLiteral("%1/0/0").arg(binId), trackId, pos, id, true, true, false) || id < 0) {
        error =
            QStringLiteral(
                "立ち絵のクリップを置けませんでした（track_id=%1・位置 %2 フレーム）。トラックがロックされている、他のクリップと重なっている可能性があります")
                .arg(trackId)
                .arg(pos);
        return false;
    }
    if (length > 1 && tl->requestItemResize(id, length, true, true, -1, false) < 0) {
        error = QStringLiteral("立ち絵のクリップを %1 フレームに伸ばせませんでした（track_id=%2・位置 %3 フレーム）").arg(length).arg(trackId).arg(pos);
        return false;
    }
    clipId = id;
    return true;
}

bool setTransform(const std::shared_ptr<TimelineItemModel> &tl, int clipId, const QString &rect, QString &error)
{
    auto effect = appendEffect(tl->getClipEffectStackModel(clipId), QStringLiteral("qtblend"));
    if (!effect || !setParam(effect, QStringLiteral("rect"), rect)) {
        error = QStringLiteral("立ち絵に Transform（qtblend）のエフェクトを付けられませんでした（clip_id=%1）").arg(clipId);
        return false;
    }
    return true;
}

bool setBrightness(const std::shared_ptr<TimelineItemModel> &tl, int clipId, const QString &level, QString &error)
{
    auto effect = appendEffect(tl->getClipEffectStackModel(clipId), QStringLiteral("brightness"));
    if (!effect || !setParam(effect, QStringLiteral("level"), level)) {
        error = QStringLiteral("立ち絵に明るさ（brightness）のエフェクトを付けられませんでした（clip_id=%1）").arg(clipId);
        return false;
    }
    return true;
}

QString partForVowel(const QMap<QString, QString> &parts, const QString &vowel)
{
    const QString v = vowel.toLower();
    if (parts.contains(v) && v.size() == 1) {
        return v;
    }
    return QStringLiteral("open");
}

/** 1 行ぶんのモーラから、口を開ける区間（タイムラインのフレーム）を作る。parts は、その行の表情（空なら既定）の差分 */
void mouthIntervals(const PlacedLine &line, const QMap<QString, QString> &parts, const QString &expression, double fps, std::vector<Interval> &out)
{
    std::vector<Interval> local;
    for (const Voicevox::Mora &m : line.timeline.moras) {
        if (m.closed) {
            continue;
        }
        Interval iv;
        iv.start = std::max(line.startFrame, line.startFrame + int(std::lround(m.start * fps)));
        iv.end = std::min(line.endFrame, line.startFrame + int(std::lround(m.end * fps)));
        iv.part = partForVowel(parts, m.vowel);
        iv.expression = expression;
        if (iv.end > iv.start) {
            local.push_back(iv);
        }
    }
    std::sort(local.begin(), local.end(), [](const Interval &a, const Interval &b) { return a.start < b.start; });
    std::vector<Interval> merged;
    for (Interval iv : local) {
        if (!merged.empty()) {
            Interval &prev = merged.back();
            if (iv.start < prev.end) {
                iv.start = prev.end;
            }
            if (iv.end <= iv.start) {
                continue;
            }
            // 1 フレームだけの閉じは、口を開けたままにする（ちらつかせない）
            if (iv.start - prev.end < 2) {
                if (prev.part == iv.part) {
                    prev.end = iv.end;
                    continue;
                }
                prev.end = iv.start;
            }
        }
        merged.push_back(iv);
    }
    for (const Interval &iv : merged) {
        if (iv.end > iv.start) {
            out.push_back(iv);
        }
    }
}

/** 表情を保つ区間（その行の頭から、次の行の頭まで） */
struct ExprSpan
{
    int start{0};
    int end{0};
    QString name;
};

struct CharacterPlan
{
    QString name;
    PortraitSpec spec;
    std::vector<const PlacedLine *> lines;
    Geometry geometry;
    int baseTrack{-1};
    int mouthTrack{-1};
    std::vector<Span> hidden;        // 立ち絵を出さない区間
    std::vector<ExprSpan> exprSpans; // 表情を保つ区間（既定の絵の区間は持たない）

    /** フレーム t の表情（既定の絵は空） */
    QString exprAt(int t) const
    {
        for (const ExprSpan &e : exprSpans) {
            if (t >= e.start && t < e.end) {
                return e.name;
            }
        }
        return QString();
    }
    /** 表情 e（空は既定）の差分 */
    QMap<QString, QString> partsOf(const QString &e) const { return e.isEmpty() ? spec.parts : spec.expressions.value(e); }
};

} // namespace

QMap<QString, PortraitSpec> loadPortraits()
{
    QMap<QString, PortraitSpec> out;
    const QJsonObject raw = loadRaw();
    for (auto it = raw.begin(); it != raw.end(); ++it) {
        out.insert(it.key(), specFromJson(it.key(), it.value().toObject()));
    }
    return out;
}

QStringList portraitFiles(const PortraitSpec &spec, const QStringList &expressions)
{
    QStringList files;
    for (auto it = spec.parts.constBegin(); it != spec.parts.constEnd(); ++it) {
        files << it.value();
    }
    for (const QString &e : expressions) {
        if (!spec.expressions.contains(e)) {
            continue;
        }
        const QMap<QString, QString> parts = spec.expressions.value(e);
        for (auto it = parts.constBegin(); it != parts.constEnd(); ++it) {
            if (!files.contains(it.value())) {
                files << it.value();
            }
        }
    }
    return files;
}

ToolResult buildPortraits(const QList<PlacedLine> &lines, const QMap<QString, QString> &binIds, const PortraitOptions &options, QJsonObject &info)
{
    auto tl = pCore->projectManager()->getTimeline();
    const double fps = pCore->getCurrentFps() > 0 ? pCore->getCurrentFps() : 25.0;
    const QSize frame = pCore->getCurrentFrameSize();
    if (lines.isEmpty() || !frame.isValid()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵を並べる行がありません"));
    }
    const QMap<QString, PortraitSpec> registered = loadPortraits();

    // キャラクターごとの行（登場の順）
    QList<CharacterPlan> plans;
    int start = lines.first().startFrame;
    int end = lines.first().endFrame;
    for (const PlacedLine &line : lines) {
        start = std::min(start, line.startFrame);
        end = std::max(end, line.endFrame);
        int index = -1;
        for (int i = 0; i < plans.size(); ++i) {
            if (plans[i].name == line.character) {
                index = i;
            }
        }
        if (index < 0) {
            if (!registered.contains(line.character)) {
                return ToolResult::fail(
                    Code::NotFound, QStringLiteral("キャラクター「%1」の立ち絵が登録されていません。portrait_register で登録してください").arg(line.character));
            }
            CharacterPlan plan;
            plan.name = line.character;
            plan.spec = registered.value(line.character);
            plans.append(plan);
            index = int(plans.size()) - 1;
        }
        plans[index].lines.push_back(&line);
    }
    const int total = end - start;
    if (total < 1) {
        return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵を置く範囲の長さが 0 です"));
    }

    // 行を時間の順に並べる（表情を保つ区間は「次の行の頭まで」）
    std::vector<const PlacedLine *> ordered;
    for (const PlacedLine &line : lines) {
        ordered.push_back(&line);
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const PlacedLine *a, const PlacedLine *b) { return a->startFrame < b->startFrame; });

    // 出し入れの指示（時刻順。同じ時刻は並びの順）
    QList<PortraitEvent> events = options.events;
    std::stable_sort(events.begin(), events.end(), [](const PortraitEvent &a, const PortraitEvent &b) { return a.frame < b.frame; });

    const int bounceFrames = std::max(2, int(std::lround(options.bounceSeconds * fps)));
    Bounce bounceTemplate;
    bounceTemplate.length = bounceFrames;
    bounceTemplate.up = std::max(1, bounceFrames / 3);
    bounceTemplate.height = std::max(1, int(std::lround(options.bounceHeight * frame.height())));

    QJsonArray summary;
    QStringList unknownExpressions; // 登録が無く、既定の絵のままにした表情（「キャラクター/表情」）
    for (CharacterPlan &plan : plans) {
        const PortraitSpec &spec = plan.spec;

        // 表情を保つ区間
        for (size_t i = 0; i < ordered.size(); ++i) {
            const PlacedLine *line = ordered[i];
            if (line->character != plan.name || line->expression.isEmpty()) {
                continue;
            }
            if (!spec.expressions.contains(line->expression)) {
                const QString label = QStringLiteral("%1/%2").arg(plan.name, line->expression);
                if (!unknownExpressions.contains(label)) {
                    unknownExpressions << label;
                }
                continue;
            }
            const int until =
                i + 1 < ordered.size() ? std::max(ordered[i + 1]->startFrame, line->startFrame + 1) : std::max(line->endFrame, line->startFrame + 1);
            if (!plan.exprSpans.empty() && plan.exprSpans.back().end == line->startFrame && plan.exprSpans.back().name == line->expression) {
                plan.exprSpans.back().end = until;
            } else {
                plan.exprSpans.push_back({line->startFrame, until, line->expression});
            }
        }
        // 立ち絵を出さない区間: 台本の「隠す / 出す」（全員宛て・このキャラ宛て）と、行ごとの portrait の指定
        {
            std::vector<Span> hidden;
            bool hiding = false;
            int from = start;
            for (const PortraitEvent &e : std::as_const(events)) {
                if (!e.character.isEmpty() && e.character != plan.name) {
                    continue;
                }
                if (e.hide && !hiding) {
                    hiding = true;
                    from = e.frame;
                } else if (!e.hide && hiding) {
                    hiding = false;
                    hidden.push_back({from, e.frame});
                }
            }
            if (hiding) {
                hidden.push_back({from, end});
            }
            std::vector<Span> shown;
            for (const PlacedLine *line : plan.lines) {
                if (line->portrait == 1) {
                    hidden.push_back({line->startFrame, line->endFrame});
                } else if (line->portrait == 2) {
                    shown.push_back({line->startFrame, line->endFrame});
                }
            }
            hidden = subtractSpans(mergeSpans(hidden), shown);
            // 置く範囲の内側だけにする
            std::vector<Span> clipped;
            for (const Span &h : hidden) {
                clipped.push_back({std::max(h.first, start), std::min(h.second, end)});
            }
            plan.hidden = mergeSpans(clipped);
        }

        // 画像のパスから bin_id を引けること
        QStringList usedExpressions;
        for (const PlacedLine *line : plan.lines) {
            if (!line->expression.isEmpty() && !usedExpressions.contains(line->expression)) {
                usedExpressions << line->expression;
            }
        }
        for (const QString &path : portraitFiles(spec, usedExpressions)) {
            if (!binIds.contains(path)) {
                return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵の画像がビンにありません: %1").arg(path));
            }
        }
        // 位置と大きさ。画面の下端に、左右どちらかへ寄せる
        const int h = std::max(1, int(std::lround(spec.heightRatio * frame.height())));
        const int w = std::max(1, int(std::lround(double(spec.width) * h / std::max(1, spec.height))));
        const int margin = int(std::lround(frame.width() * 0.02));
        plan.geometry.w = w;
        plan.geometry.h = h;
        plan.geometry.y = frame.height() - h;
        plan.geometry.x = spec.side == QLatin1String("right") ? frame.width() - w - margin : margin;

        // トラック
        const QJsonObject given = options.trackMap.value(plan.name).toObject();
        if (given.value(QStringLiteral("base")).isDouble() && given.value(QStringLiteral("mouth")).isDouble()) {
            plan.baseTrack = given.value(QStringLiteral("base")).toInt(-1);
            plan.mouthTrack = given.value(QStringLiteral("mouth")).toInt(-1);
            for (int id : {plan.baseTrack, plan.mouthTrack}) {
                const auto all = tl->getAllTracksIds();
                if (all.find(id) == all.end() || tl->isAudioTrack(id)) {
                    return ToolResult::fail(Code::NotFound,
                                            QStringLiteral("portrait_tracks の track_id=%1 が映像トラックにありません。track_list で確かめてください").arg(id));
                }
            }
        } else {
            if (!tl->requestTrackInsertion(-1, plan.baseTrack, QStringLiteral("立ち絵 %1").arg(plan.name), false) || plan.baseTrack < 0 ||
                !tl->requestTrackInsertion(-1, plan.mouthTrack, QStringLiteral("口パク %1").arg(plan.name), false) || plan.mouthTrack < 0) {
                return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵のトラックを追加できませんでした"));
            }
        }

        // 跳ね（行ごとの倍率。0 の行は跳ねない）
        Bounce bounce = bounceTemplate;
        for (const PlacedLine *line : plan.lines) {
            if (line->bounceScale != 0.0) {
                bounce.starts.push_back({line->startFrame, line->bounceScale});
            }
        }
        std::sort(bounce.starts.begin(), bounce.starts.end(), [](const Bounce::Start &a, const Bounce::Start &b) { return a.frame < b.frame; });

        QString error;
        // 話している区間（行の音声の区間）
        std::vector<Span> speaking;
        for (const PlacedLine *line : plan.lines) {
            speaking.push_back({line->startFrame, line->endFrame});
        }
        std::sort(speaking.begin(), speaking.end());
        auto isSpeaking = [&](int a, int b) {
            for (const auto &s : speaking) {
                if (a >= s.first && b <= s.second) {
                    return 1; // 話している間に収まる
                }
                if (a < s.second && b > s.first) {
                    return -1; // 境目をまたぐ
                }
            }
            return 0; // 話していない
        };
        const QString dimText = QString::number(options.dimLevel, 'g', 4);

        // 口を閉じた絵（全長）。表情の切り替え・立ち絵を出さない区間で区切る
        struct Segment
        {
            int a{0};
            int b{0};
            QString expression;
        };
        std::vector<int> cuts{start, end};
        for (const ExprSpan &e : plan.exprSpans) {
            cuts.push_back(std::clamp(e.start, start, end));
            cuts.push_back(std::clamp(e.end, start, end));
        }
        for (const Span &hs : plan.hidden) {
            cuts.push_back(hs.first);
            cuts.push_back(hs.second);
        }
        std::sort(cuts.begin(), cuts.end());
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
        std::vector<Segment> segments;
        for (size_t k = 0; k + 1 < cuts.size(); ++k) {
            const int a = cuts[k];
            const int b = cuts[k + 1];
            if (b <= a || coversFrame(plan.hidden, a)) {
                continue;
            }
            const QString e = plan.exprAt(a);
            if (!segments.empty() && segments.back().b == a && segments.back().expression == e) {
                segments.back().b = b;
            } else {
                segments.push_back({a, b, e});
            }
        }
        int baseClip = -1;
        int baseClips = 0;
        for (const Segment &seg : segments) {
            int clip = -1;
            const QString closedPath = plan.partsOf(seg.expression).value(QStringLiteral("closed"));
            if (!placeImage(tl, binIds.value(closedPath), plan.baseTrack, seg.a, seg.b - seg.a, clip, error)) {
                return ToolResult::fail(Code::Failed, error);
            }
            if (baseClip < 0) {
                baseClip = clip;
            }
            ++baseClips;
            const int clipIn = tl->getClipIn(clip);
            if (!setTransform(tl, clip, rectKeyframes(plan.geometry, bounce, seg.a, seg.b - seg.a, clipIn), error)) {
                return ToolResult::fail(Code::Failed, error);
            }
            // 話していない間は暗くする（任意）。話している区間（行の音声の区間）の外が暗い
            if (options.dimInactive) {
                auto levelAt = [&](int t) { return coversFrame(speaking, t) ? QStringLiteral("1") : dimText; };
                QMap<int, QString> levels;
                levels.insert(seg.a, levelAt(seg.a));
                for (const auto &s : speaking) {
                    for (int x : {s.first, s.second}) {
                        if (x > seg.a && x < seg.b) {
                            levels.insert(x, levelAt(x));
                        }
                    }
                }
                // 全部のキーを離散（「|=」。次のキーまで値を保つ）にする。最初のキーだけ線形（「=」）だと、
                // 最初のキー（暗い）から最初の話し始め（明るい）までが線形に補間されて、話していない間にだんだん明るくなる
                QStringList parts;
                for (auto it = levels.constBegin(); it != levels.constEnd(); ++it) {
                    parts << QStringLiteral("%1|=%2").arg(clipIn + it.key() - seg.a).arg(it.value());
                }
                auto effect = appendEffect(tl->getClipEffectStackModel(clip), QStringLiteral("brightness"));
                if (!effect || !setParam(effect, QStringLiteral("level"), parts.join(QLatin1Char(';')))) {
                    return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵に明るさ（brightness）のエフェクトを付けられませんでした"));
                }
            }
        }

        // 口パク（口を開ける間だけ重ねる）。立ち絵を出さない区間は置かない
        std::vector<Interval> rawMouths;
        for (const PlacedLine *line : plan.lines) {
            const QString e = plan.exprAt(line->startFrame);
            mouthIntervals(*line, plan.partsOf(e), e, fps, rawMouths);
        }
        std::vector<Interval> mouths;
        for (const Interval &iv : rawMouths) {
            for (const Span &sp : subtractSpans({{iv.start, iv.end}}, plan.hidden)) {
                Interval c = iv;
                c.start = sp.first;
                c.end = sp.second;
                mouths.push_back(c);
            }
        }
        std::sort(mouths.begin(), mouths.end(), [](const Interval &a, const Interval &b) { return a.start < b.start; });
        int mouthClips = 0;
        for (const Interval &iv : mouths) {
            int clip = -1;
            if (!placeImage(tl, binIds.value(plan.partsOf(iv.expression).value(iv.part)), plan.mouthTrack, iv.start, iv.end - iv.start, clip, error)) {
                return ToolResult::fail(Code::Failed, error);
            }
            if (!setTransform(tl, clip, rectKeyframes(plan.geometry, bounce, iv.start, iv.end - iv.start, tl->getClipIn(clip)), error)) {
                return ToolResult::fail(Code::Failed, error);
            }
            ++mouthClips;
        }

        // 目パチ（口を閉じた絵で目を閉じた差分）。口パクのクリップと重ならない所に置く。
        // 表情の間は、その表情の blink を使い、無ければ目パチを置かない（顔が変わってしまうため）
        int blinkClips = 0;
        if (options.blinkInterval > 0.0 && options.blinkFrames > 0) {
            double cursor = double(start) / fps + options.blinkInterval * 0.5;
            int index = 0;
            while (true) {
                int a = int(std::lround(cursor * fps));
                if (a + options.blinkFrames > start + total) {
                    break;
                }
                // 口パクのクリップと重なる時は、その後ろへ動かす（最大 3 回）
                for (int attempt = 0; attempt < 3; ++attempt) {
                    bool moved = false;
                    for (const Interval &iv : mouths) {
                        if (a < iv.end && a + options.blinkFrames > iv.start) {
                            a = iv.end;
                            moved = true;
                        }
                    }
                    if (!moved) {
                        break;
                    }
                }
                bool overlap = false;
                for (const Interval &iv : mouths) {
                    if (a < iv.end && a + options.blinkFrames > iv.start) {
                        overlap = true;
                    }
                }
                const int b = a + options.blinkFrames;
                const QString blinkExpression = plan.exprAt(a);
                const QString blinkPath = plan.partsOf(blinkExpression).value(QStringLiteral("blink"));
                // 立ち絵を出さない区間・表情の切り替わりをまたぐ所には置かない
                if (touchesSpan(plan.hidden, a, b) || plan.exprAt(b - 1) != blinkExpression) {
                    overlap = true;
                }
                const int speakingState = isSpeaking(a, b);
                if (!blinkPath.isEmpty() && !overlap && b <= start + total && (!options.dimInactive || speakingState >= 0)) {
                    int clip = -1;
                    if (!placeImage(tl, binIds.value(blinkPath), plan.mouthTrack, a, options.blinkFrames, clip, error)) {
                        return ToolResult::fail(Code::Failed, error);
                    }
                    if (!setTransform(tl, clip, rectKeyframes(plan.geometry, bounce, a, options.blinkFrames, tl->getClipIn(clip)), error)) {
                        return ToolResult::fail(Code::Failed, error);
                    }
                    if (options.dimInactive && speakingState == 0 && !setBrightness(tl, clip, dimText, error)) {
                        return ToolResult::fail(Code::Failed, error);
                    }
                    ++blinkClips;
                }
                // 間隔に少しばらつきを付ける（決まった並びで、毎回同じ結果になる）
                const double jitter = 0.75 + 0.5 * double((index * 7 + 3) % 11) / 10.0;
                cursor = double(std::max(a, int(std::lround(cursor * fps)))) / fps + options.blinkInterval * jitter;
                ++index;
            }
        }

        QJsonObject s;
        s.insert(QStringLiteral("character"), plan.name);
        s.insert(QStringLiteral("position"), spec.side);
        s.insert(QStringLiteral("base_track_id"), plan.baseTrack);
        s.insert(QStringLiteral("mouth_track_id"), plan.mouthTrack);
        s.insert(QStringLiteral("base_clip_id"), baseClip);
        s.insert(QStringLiteral("base_clips"), baseClips);
        s.insert(QStringLiteral("mouth_clips"), mouthClips);
        s.insert(QStringLiteral("blink_clips"), blinkClips);
        s.insert(QStringLiteral("bounces"), int(bounce.starts.size()));
        s.insert(QStringLiteral("expression_spans"), int(plan.exprSpans.size()));
        s.insert(QStringLiteral("hidden_spans"), int(plan.hidden.size()));
        s.insert(QStringLiteral("rect"), QStringLiteral("%1,%2 %3x%4").arg(plan.geometry.x).arg(plan.geometry.y).arg(plan.geometry.w).arg(plan.geometry.h));
        summary.append(s);
    }
    info.insert(QStringLiteral("portraits"), summary);
    info.insert(QStringLiteral("bounce_frames"), bounceTemplate.length);
    info.insert(QStringLiteral("bounce_height_px"), bounceTemplate.height);
    if (!unknownExpressions.isEmpty()) {
        // 登録が無い表情は、エラーにせず既定の絵のままにした（AI が気付けるよう返す）
        info.insert(QStringLiteral("unknown_expressions"), QJsonArray::fromStringList(unknownExpressions));
    }
    return ToolResult::ok(info);
}

void registerPortraitTools(ToolRegistry &registry)
{
    using namespace Schema;
    ToolDef d;
    d.name = QStringLiteral("portrait_register");
    d.description = QStringLiteral(
        "解説動画の立ち絵（キャラクターの差分の画像）をプロジェクトに登録する。登録しておくと、tts_script の portraits: true で、話者ごとに立ち絵を画面の"
        "下の左右へ置き、話している間は口パク・話し始めに跳ね、目パチを付ける。差分は、closed（口を閉じた絵）と open（口を開けた絵）が必須で、"
        "a i u e o（母音ごとの口）と blink（口を閉じて目を閉じた絵）は任意。全差分は同じ大きさ・同じ位置合わせの透過 PNG にする。素材は "
        "video-assets/characters/ に"
        "ある。dir にフォルダを渡すと、closed.png・open.png・a.png … blink.png を拾う。"
        "expression（表情名。例: 驚き）を付けると、登録済みの立ち絵の「表情」の差分として登録する（先に expression なしで既定の差分を登録しておく。"
        "表情ごとに closed と open が必須で、a i u e o・blink は任意。blink の無い表情の間は目パチを置かない）。"
        "tts_script の行の expression にこの名前を書くと、その行の頭から次の行の頭まで、その表情の絵になる。登録の無い表情名は既定の絵のまま");
    d.inputSchema = object(
        {{QStringLiteral("name"), str(QStringLiteral("キャラクター名（話者のキャラクター名と同じ。例: ずんだもん・四国めたん）"))},
         {QStringLiteral("expression"),
          str(QStringLiteral("表情名。指定すると、登録済みの立ち絵の表情の差分として登録する（position・height_ratio は既存のまま）。省略は既定の差分"))},
         {QStringLiteral("dir"), str(QStringLiteral("差分の PNG が入ったフォルダ（絶対パス）。個別のパスを渡した差分はそちらが優先"))},
         {QStringLiteral("closed"), str(QStringLiteral("口を閉じた絵（絶対パス）"))},
         {QStringLiteral("open"), str(QStringLiteral("口を開けた絵（母音ごとの絵が無い時に使う）"))},
         {QStringLiteral("a"), str(QStringLiteral("「あ」の口"))},
         {QStringLiteral("i"), str(QStringLiteral("「い」の口"))},
         {QStringLiteral("u"), str(QStringLiteral("「う」の口"))},
         {QStringLiteral("e"), str(QStringLiteral("「え」の口"))},
         {QStringLiteral("o"), str(QStringLiteral("「お」の口"))},
         {QStringLiteral("blink"), str(QStringLiteral("口を閉じたまま目を閉じた絵（目パチ）"))},
         {QStringLiteral("position"), enumStr({QStringLiteral("left"), QStringLiteral("right")}, QStringLiteral("画面の下のどちらへ置くか。省略は left"))},
         {QStringLiteral("height_ratio"),
          num(QStringLiteral("立ち絵の高さ（画面の高さに対する割合）。省略は 0.4（仮の値。frame_export で字幕・図に被らないか確かめて決める）"))}},
        {QStringLiteral("name")});
    d.edits = true;
    d.undoTitle = QStringLiteral("立ち絵を登録");
    d.sync = portraitRegister;
    registry.add(std::move(d));
}

} // namespace AiControl
