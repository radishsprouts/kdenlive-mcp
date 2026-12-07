/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 字幕のツール: subtitle_import / subtitle_add / subtitle_edit / subtitle_remove / subtitle_list / subtitle_style
 */

#include "toolcore.h"

#include "titlexml.h"

#include "bin/model/subtitlemodel.hpp"
#include "core.h"
#include "definitions.h"
#include "kdenlivesettings.h"
#include "mainwindow.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "utils/gentime.h"

#include <QColor>
#include <QFileInfo>
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <vector>

namespace AiControl {

namespace {

std::shared_ptr<TimelineItemModel> currentTimeline()
{
    return pCore->projectManager()->getTimeline();
}

bool hasKey(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && !args.value(key).isNull();
}

/** 字幕のモデルを返す。create なら無い時に作る（画面の「字幕トラックを表示」と同じ手順） */
std::shared_ptr<SubtitleModel> subtitleModel(const std::shared_ptr<TimelineItemModel> &tl, bool create)
{
    if (!tl->hasSubtitleModel() && create && pCore->window()) {
        pCore->window()->slotEditSubtitle();
    }
    return tl->hasSubtitleModel() ? tl->getSubtitleModel() : nullptr;
}

ToolResult noSubtitleModel()
{
    return ToolResult::fail(Code::Failed, QStringLiteral("字幕のトラックを用意できませんでした"));
}

ToolResult lockedResult()
{
    return ToolResult::fail(Code::Failed, QStringLiteral("字幕トラックがロックされています。ロックを外してからやり直してください"));
}

ToolResult subtitleNotFound(int id)
{
    return ToolResult::fail(Code::NotFound, QStringLiteral("subtitle_id=%1 の字幕がありません。subtitle_list で subtitle_id を確かめてください").arg(id));
}

int framesOf(const GenTime &t)
{
    return t.frames(pCore->getCurrentFps());
}

GenTime timeOf(int frames)
{
    return GenTime(frames, pCore->getCurrentFps());
}

QJsonObject subtitleJson(const std::shared_ptr<SubtitleModel> &model, int id)
{
    const int layer = model->getLayerForId(id);
    const GenTime start = model->getStartPosForId(id);
    const SubtitleEvent event = model->getSubtitle(layer, start);
    QJsonObject o;
    o.insert(QStringLiteral("subtitle_id"), id);
    o.insert(QStringLiteral("layer"), layer);
    putTime(o, QStringLiteral("start"), framesOf(start));
    putTime(o, QStringLiteral("end"), framesOf(event.endTime()));
    putTime(o, QStringLiteral("duration"), framesOf(event.endTime()) - framesOf(start));
    o.insert(QStringLiteral("text"), event.text());
    o.insert(QStringLiteral("style"), event.styleName());
    return o;
}

/** 同じ層で、[start, end) と重なる字幕があるか（ignoreId は自分自身） */
bool overlaps(const std::shared_ptr<SubtitleModel> &model, int layer, int start, int end, int ignoreId)
{
    const auto all = model->getAllSubtitles();
    for (const auto &entry : all) {
        if (entry.first.first != layer) {
            continue;
        }
        const int id = model->getIdForStartPos(layer, entry.first.second);
        if (id == ignoreId) {
            continue;
        }
        const int s = framesOf(entry.first.second);
        const int e = framesOf(entry.second.endTime());
        if (start < e && end > s) {
            return true;
        }
    }
    return false;
}

// ---- subtitle_list ----

ToolResult subtitleList(const QJsonObject &args)
{
    auto tl = currentTimeline();
    QJsonObject data;
    QJsonArray list;
    auto model = subtitleModel(tl, false);
    if (!model) {
        data.insert(QStringLiteral("subtitles"), list);
        data.insert(QStringLiteral("count"), 0);
        return ToolResult::ok(data, QStringLiteral("このタイムラインには字幕がありません"));
    }
    const bool filterLayer = hasKey(args, QStringLiteral("layer"));
    const int layer = argInt(args, QStringLiteral("layer"), 0);
    const auto all = model->getAllSubtitles();
    std::vector<int> ids;
    for (const auto &entry : all) {
        if (filterLayer && entry.first.first != layer) {
            continue;
        }
        const int id = model->getIdForStartPos(entry.first.first, entry.first.second);
        if (id >= 0) {
            ids.push_back(id);
        }
    }
    std::sort(ids.begin(), ids.end(), [&](int a, int b) {
        const int la = model->getLayerForId(a);
        const int lb = model->getLayerForId(b);
        if (la != lb) {
            return la < lb;
        }
        return framesOf(model->getStartPosForId(a)) < framesOf(model->getStartPosForId(b));
    });
    for (int id : ids) {
        list.append(subtitleJson(model, id));
    }
    QJsonArray styles;
    for (const auto &style : model->getAllSubtitleStyles(false)) {
        styles.append(style.first);
    }
    data.insert(QStringLiteral("subtitles"), list);
    data.insert(QStringLiteral("count"), list.size());
    data.insert(QStringLiteral("layers"), model->getMaxLayer() + 1);
    data.insert(QStringLiteral("styles"), styles);
    data.insert(QStringLiteral("locked"), model->isLocked());
    return ToolResult::ok(data);
}

// ---- subtitle_import ----

ToolResult subtitleImport(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const QString path = argString(args, QStringLiteral("path"));
    if (path.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("path（字幕ファイルのパス）を指定してください"));
    }
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("ファイルがありません: %1").arg(path));
    }
    const QString suffix = info.suffix().toLower();
    if (suffix != QLatin1String("srt") && suffix != QLatin1String("ass") && suffix != QLatin1String("vtt") && suffix != QLatin1String("sbv")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("読めるのは .srt・.ass・.vtt・.sbv のファイルです"));
    }
    const TimeArg offset = readTime(args, QStringLiteral("offset"));
    if (!offset.valid()) {
        return ToolResult::fail(Code::BadArgument, offset.error);
    }
    auto model = subtitleModel(tl, true);
    if (!model) {
        return noSubtitleModel();
    }
    if (model->isLocked()) {
        return lockedResult();
    }
    QByteArray encoding = argString(args, QStringLiteral("encoding")).toUtf8();
    if (encoding.isEmpty()) {
        bool confident = false;
        encoding = SubtitleModel::guessFileEncoding(path, &confident);
        if (encoding.isEmpty()) {
            encoding = "UTF-8";
        }
    }
    const int before = model->getAllSubtitles().size();
    const float fps = float(pCore->getCurrentFps());
    model->importSubtitle(path, offset.present ? offset.frames : 0, true, fps, fps, encoding);
    const int imported = model->getAllSubtitles().size() - before;
    if (imported <= 0) {
        return ToolResult::fail(Code::Failed, QStringLiteral("字幕を 1 件も読み込めませんでした。ファイルの中身と文字コード（encoding）を確かめてください"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("imported"), imported);
    data.insert(QStringLiteral("encoding"), QString::fromUtf8(encoding));
    data.insert(QStringLiteral("total"), before + imported);
    return ToolResult::ok(data, QStringLiteral("字幕を %1 件読み込みました").arg(imported));
}

// ---- subtitle_add ----

ToolResult subtitleAdd(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const QString text = argString(args, QStringLiteral("text"));
    if (text.trimmed().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("text（字幕の文字）を指定してください"));
    }
    const TimeArg start = readTime(args, QStringLiteral("start"));
    const TimeArg end = readTime(args, QStringLiteral("end"));
    const TimeArg duration = readTime(args, QStringLiteral("duration"));
    for (const TimeArg &t : {start, end, duration}) {
        if (!t.valid()) {
            return ToolResult::fail(Code::BadArgument, t.error);
        }
    }
    if (!start.present) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("start（秒。start_frame でフレーム指定も可）を指定してください"));
    }
    int endFrames = 0;
    if (end.present) {
        endFrames = end.frames;
    } else if (duration.present) {
        endFrames = start.frames + duration.frames;
    } else {
        endFrames = start.frames + pCore->getDurationFromString(KdenliveSettings::subtitle_duration());
    }
    if (start.frames < 0 || endFrames <= start.frames) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("end（または duration）は start より後にしてください"));
    }
    auto model = subtitleModel(tl, true);
    if (!model) {
        return noSubtitleModel();
    }
    if (model->isLocked()) {
        return lockedResult();
    }
    const int layer = argInt(args, QStringLiteral("layer"), 0);
    if (layer < 0 || layer > model->getMaxLayer()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("layer は 0 から %1 の間にしてください").arg(model->getMaxLayer()));
    }
    QString style = argString(args, QStringLiteral("style"));
    if (style.isEmpty()) {
        style = model->getLayerDefaultStyle(layer);
    }
    if (model->getAllSubtitleStyles(false).count(style) == 0) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("style=%1 というスタイルがありません。subtitle_list の styles で確かめてください").arg(style));
    }
    if (overlaps(model, layer, start.frames, endFrames, -1)) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("同じ層（layer=%1）のその時間に、すでに字幕があります。別の時間にするか、layer を変えてください").arg(layer));
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    const SubtitleEvent event(true, timeOf(endFrames), style, QString(), 0, 0, 0, QString(), text);
    if (!model->addSubtitle({layer, timeOf(start.frames)}, event, undo, redo, true)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("字幕を足せませんでした"));
    }
    pCore->pushUndo(undo, redo, QStringLiteral("字幕を追加"));
    const int id = model->getIdForStartPos(layer, timeOf(start.frames));
    QJsonObject data;
    data.insert(QStringLiteral("subtitle"), id >= 0 ? subtitleJson(model, id) : QJsonObject());
    return ToolResult::ok(data, QStringLiteral("字幕を足しました"));
}

// ---- subtitle_edit ----

ToolResult subtitleEdit(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const int id = argInt(args, QStringLiteral("subtitle_id"), -1);
    auto model = subtitleModel(tl, false);
    if (!model || !model->hasSubtitle(id)) {
        return subtitleNotFound(id);
    }
    if (model->isLocked()) {
        return lockedResult();
    }
    const TimeArg start = readTime(args, QStringLiteral("start"));
    const TimeArg end = readTime(args, QStringLiteral("end"));
    const TimeArg duration = readTime(args, QStringLiteral("duration"));
    for (const TimeArg &t : {start, end, duration}) {
        if (!t.valid()) {
            return ToolResult::fail(Code::BadArgument, t.error);
        }
    }
    const bool hasText = hasKey(args, QStringLiteral("text"));
    const QString style = argString(args, QStringLiteral("style"));
    if (!hasText && !start.present && !end.present && !duration.present && style.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("変えるものを指定してください（text・start・end・duration・style のどれか）"));
    }
    if (hasText && argString(args, QStringLiteral("text")).trimmed().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("text が空です。字幕を消したい時は subtitle_remove を使ってください"));
    }
    if (!style.isEmpty() && model->getAllSubtitleStyles(false).count(style) == 0) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("style=%1 というスタイルがありません。subtitle_list の styles で確かめてください").arg(style));
    }

    const int layer = model->getLayerForId(id);
    const int curStart = framesOf(model->getStartPosForId(id));
    const SubtitleEvent curEvent = model->getSubtitle(layer, model->getStartPosForId(id));
    const int curEnd = framesOf(curEvent.endTime());
    int newStart = start.present ? start.frames : curStart;
    int newEnd = curEnd;
    if (end.present) {
        newEnd = end.frames;
    } else if (duration.present) {
        newEnd = newStart + duration.frames;
    } else {
        newEnd = newStart + (curEnd - curStart);
    }
    if (newStart < 0 || newEnd <= newStart) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("end（または duration）は start より後にしてください"));
    }
    if ((newStart != curStart || newEnd != curEnd) && overlaps(model, layer, newStart, newEnd, id)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("同じ層のその時間に、ほかの字幕があります"));
    }

    // 長さ → 位置の順に変える（長さの変更は今の開始位置で行う）
    if (newEnd - newStart != curEnd - curStart) {
        model->resizeSubtitle(layer, curStart, curStart + (newEnd - newStart), curEnd, true);
    }
    if (newStart != curStart) {
        model->requestSubtitleMove(id, layer, timeOf(newStart));
        if (framesOf(model->getStartPosForId(id)) != newStart) {
            return ToolResult::fail(Code::Failed, QStringLiteral("字幕を動かせませんでした"));
        }
    }
    if (hasText) {
        model->editSubtitle(id, argString(args, QStringLiteral("text")), curEvent.text());
    }
    if (!style.isEmpty() && style != curEvent.styleName()) {
        const QString oldStyle = curEvent.styleName();
        Fun redo = [model, id, style]() {
            model->setStyleName(id, style);
            return true;
        };
        Fun undo = [model, id, oldStyle]() {
            model->setStyleName(id, oldStyle);
            return true;
        };
        redo();
        pCore->pushUndo(undo, redo, QStringLiteral("字幕のスタイルを変更"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("subtitle"), subtitleJson(model, id));
    return ToolResult::ok(data, QStringLiteral("字幕を変えました"));
}

// ---- subtitle_remove ----

ToolResult subtitleRemove(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const int id = argInt(args, QStringLiteral("subtitle_id"), -1);
    auto model = subtitleModel(tl, false);
    if (!model || !model->hasSubtitle(id)) {
        return subtitleNotFound(id);
    }
    if (model->isLocked()) {
        return lockedResult();
    }
    const int layer = model->getLayerForId(id);
    const GenTime start = model->getStartPosForId(id);
    const SubtitleEvent event = model->getSubtitle(layer, start);
    const QJsonObject removed = subtitleJson(model, id);
    // 元に戻す時は、同じ id・同じスタイルで書き戻す（deleteSubtitle の undo は Default スタイルになってしまう）
    Fun redo = [model, id]() { return model->removeSubtitle(id); };
    Fun undo = [model, id, layer, start, event]() { return model->addSubtitle(id, {layer, start}, event, false, true); };
    if (!redo()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("字幕を消せませんでした"));
    }
    pCore->pushUndo(undo, redo, QStringLiteral("字幕を削除"));
    QJsonObject data;
    data.insert(QStringLiteral("removed"), removed);
    return ToolResult::ok(data, QStringLiteral("字幕を消しました"));
}

// ---- subtitle_style ----

QJsonObject styleJson(const QString &name, const SubtitleStyle &s)
{
    QJsonObject o;
    o.insert(QStringLiteral("name"), name);
    o.insert(QStringLiteral("font"), s.fontName());
    o.insert(QStringLiteral("size"), s.fontSize());
    o.insert(QStringLiteral("bold"), s.bold());
    o.insert(QStringLiteral("italic"), s.italic());
    o.insert(QStringLiteral("underline"), s.underline());
    o.insert(QStringLiteral("color"), s.primaryColour().name(QColor::HexArgb));
    o.insert(QStringLiteral("outline_color"), s.outlineColour().name(QColor::HexArgb));
    o.insert(QStringLiteral("back_color"), s.backColour().name(QColor::HexArgb));
    o.insert(QStringLiteral("outline"), s.outline());
    o.insert(QStringLiteral("shadow"), s.shadow());
    o.insert(QStringLiteral("spacing"), s.spacing());
    o.insert(QStringLiteral("alignment"), s.alignment());
    o.insert(QStringLiteral("margin_left"), s.marginL());
    o.insert(QStringLiteral("margin_right"), s.marginR());
    o.insert(QStringLiteral("margin_vertical"), s.marginV());
    return o;
}

bool readStyleColor(const QJsonObject &args, const QString &key, QColor &out, ToolResult &fail)
{
    if (!hasKey(args, key)) {
        return true;
    }
    QColor c(args.value(key).toString());
    if (!c.isValid()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("%1 を色として読めません。\"#rrggbb\"・\"#aarrggbb\"・色名で指定してください").arg(key));
        return false;
    }
    out = c;
    return true;
}

ToolResult subtitleStyle(const QJsonObject &args)
{
    auto tl = currentTimeline();
    QString name = argString(args, QStringLiteral("name"));
    if (name.isEmpty()) {
        name = QStringLiteral("Default");
    }
    auto model = subtitleModel(tl, true);
    if (!model) {
        return noSubtitleModel();
    }
    const auto &styles = model->getAllSubtitleStyles(false);
    const auto found = styles.find(name);
    const bool existed = found != styles.end();
    SubtitleStyle style;
    if (existed) {
        style = found->second;
    } else if (styles.count(QStringLiteral("Default")) > 0) {
        // 新しいスタイルは Default を土台にする
        style = styles.at(QStringLiteral("Default"));
        style.setFontName(resolveTitleFont(QString()));
    } else {
        style.setFontName(resolveTitleFont(QString()));
    }
    const SubtitleStyle original = style;

    bool changed = !existed;
    ToolResult fail;
    QColor color;
    QColor outlineColor;
    QColor backColor;
    if (!readStyleColor(args, QStringLiteral("color"), color, fail) || !readStyleColor(args, QStringLiteral("outline_color"), outlineColor, fail) ||
        !readStyleColor(args, QStringLiteral("back_color"), backColor, fail)) {
        return fail;
    }
    if (hasKey(args, QStringLiteral("font"))) {
        style.setFontName(argString(args, QStringLiteral("font")));
        changed = true;
    }
    if (hasKey(args, QStringLiteral("size"))) {
        const double size = args.value(QStringLiteral("size")).toDouble();
        if (size < 1.0 || size > 1000.0) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("size は 1 から 1000 にしてください（字幕の画面の高さに対する大きさ）"));
        }
        style.setFontSize(size);
        changed = true;
    }
    if (hasKey(args, QStringLiteral("bold"))) {
        style.setBold(argBool(args, QStringLiteral("bold"), false));
        changed = true;
    }
    if (hasKey(args, QStringLiteral("italic"))) {
        style.setItalic(argBool(args, QStringLiteral("italic"), false));
        changed = true;
    }
    if (hasKey(args, QStringLiteral("underline"))) {
        style.setUnderline(argBool(args, QStringLiteral("underline"), false));
        changed = true;
    }
    if (color.isValid()) {
        style.setPrimaryColour(color);
        changed = true;
    }
    if (outlineColor.isValid()) {
        style.setOutlineColour(outlineColor);
        changed = true;
    }
    if (backColor.isValid()) {
        style.setBackColour(backColor);
        changed = true;
    }
    if (hasKey(args, QStringLiteral("outline"))) {
        style.setOutline(std::max(0.0, args.value(QStringLiteral("outline")).toDouble()));
        changed = true;
    }
    if (hasKey(args, QStringLiteral("shadow"))) {
        style.setShadow(std::max(0.0, args.value(QStringLiteral("shadow")).toDouble()));
        changed = true;
    }
    if (hasKey(args, QStringLiteral("spacing"))) {
        style.setSpacing(args.value(QStringLiteral("spacing")).toDouble());
        changed = true;
    }
    if (hasKey(args, QStringLiteral("alignment"))) {
        const int alignment = argInt(args, QStringLiteral("alignment"), 2);
        if (alignment < 1 || alignment > 9) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("alignment は 1 から 9（テンキーの配置。2 が下の中央、8 が上の中央、5 が真ん中）にしてください"));
        }
        style.setAlignment(alignment);
        changed = true;
    }
    if (hasKey(args, QStringLiteral("margin_left"))) {
        style.setMarginL(std::max(0, argInt(args, QStringLiteral("margin_left"), 0)));
        changed = true;
    }
    if (hasKey(args, QStringLiteral("margin_right"))) {
        style.setMarginR(std::max(0, argInt(args, QStringLiteral("margin_right"), 0)));
        changed = true;
    }
    if (hasKey(args, QStringLiteral("margin_vertical"))) {
        style.setMarginV(std::max(0, argInt(args, QStringLiteral("margin_vertical"), 0)));
        changed = true;
    }
    if (changed) {
        if (model->isLocked()) {
            return lockedResult();
        }
        // スタイルの変更には undo が無いので、前の値を持つ undo を自分で作る
        Fun redo = [model, name, style]() {
            model->setSubtitleStyle(name, style, false);
            return true;
        };
        Fun undo = [model, name, original, existed]() {
            if (existed) {
                model->setSubtitleStyle(name, original, false);
            } else {
                model->deleteSubtitleStyle(name, false);
            }
            return true;
        };
        redo();
        pCore->pushUndo(undo, redo, QStringLiteral("字幕のスタイルを変更"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("style"), styleJson(name, model->getSubtitleStyle(name, false)));
    data.insert(QStringLiteral("created"), !existed);
    return ToolResult::ok(data, changed ? (existed ? QStringLiteral("スタイルを変えました") : QStringLiteral("スタイルを作りました"))
                                        : QStringLiteral("変更はありません（今の値を返します）"));
}

} // namespace

void registerSubtitleTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_import");
        d.description = QStringLiteral("字幕ファイル（.srt・.ass・.vtt・.sbv）を読み込み、字幕トラックへ足す。字幕トラックが無ければ作る");
        d.inputSchema = Schema::object({{QStringLiteral("path"), Schema::str(QStringLiteral("字幕ファイルのパス"))},
                                        {QStringLiteral("offset"), Schema::num(QStringLiteral("全部の字幕をずらす秒数（省略は 0。offset_frame も可）"))},
                                        {QStringLiteral("encoding"), Schema::str(QStringLiteral("文字コード（UTF-8・Shift_JIS など）。省略は自動判定"))}},
                                       {QStringLiteral("path")});
        d.edits = true;
        d.undoTitle = QStringLiteral("字幕を読み込む");
        d.sync = subtitleImport;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_add");
        d.description = QStringLiteral("字幕を 1 つ足す（タイムラインの時間で指定）。字幕トラックが無ければ作る。日本語を出すには、先に subtitle_style で font "
                                       "に日本語のフォントを決める");
        d.inputSchema =
            Schema::object({{QStringLiteral("text"), Schema::str(QStringLiteral("字幕の文字。改行は \\n"))},
                            {QStringLiteral("start"), Schema::num(QStringLiteral("表示を始める時刻（秒。start_frame も可）"))},
                            {QStringLiteral("end"), Schema::num(QStringLiteral("表示を終える時刻（秒。end_frame も可）"))},
                            {QStringLiteral("duration"), Schema::num(QStringLiteral("表示する長さ（秒）。end と二者択一。どちらも無ければ設定の既定の長さ"))},
                            {QStringLiteral("layer"), Schema::integer(QStringLiteral("字幕の層。省略は 0"))},
                            {QStringLiteral("style"), Schema::str(QStringLiteral("スタイル名。省略は層の既定（Default）"))}},
                           {QStringLiteral("text"), QStringLiteral("start")});
        d.edits = true;
        d.undoTitle = QStringLiteral("字幕を追加");
        d.sync = subtitleAdd;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_edit");
        d.description = QStringLiteral("字幕の文字・時間・スタイルを変える。start だけなら長さを保って動かし、end か duration があれば長さも変わる");
        d.inputSchema = Schema::object({{QStringLiteral("subtitle_id"), Schema::integer(QStringLiteral("subtitle_list の subtitle_id"))},
                                        {QStringLiteral("text"), Schema::str(QStringLiteral("新しい文字"))},
                                        {QStringLiteral("start"), Schema::num(QStringLiteral("新しい開始時刻（秒。start_frame も可）"))},
                                        {QStringLiteral("end"), Schema::num(QStringLiteral("新しい終了時刻（秒）"))},
                                        {QStringLiteral("duration"), Schema::num(QStringLiteral("新しい長さ（秒）"))},
                                        {QStringLiteral("style"), Schema::str(QStringLiteral("スタイル名"))}},
                                       {QStringLiteral("subtitle_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("字幕を変更");
        d.sync = subtitleEdit;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_remove");
        d.description = QStringLiteral("字幕を 1 つ消す");
        d.inputSchema =
            Schema::object({{QStringLiteral("subtitle_id"), Schema::integer(QStringLiteral("subtitle_list の subtitle_id"))}}, {QStringLiteral("subtitle_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("字幕を削除");
        d.sync = subtitleRemove;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_list");
        d.description = QStringLiteral("字幕の一覧（subtitle_id・層・開始・終了・文字・スタイル）と、使えるスタイル名");
        d.inputSchema = Schema::object({{QStringLiteral("layer"), Schema::integer(QStringLiteral("この層だけに絞る"))}});
        d.readOnly = true;
        d.sync = subtitleList;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_style");
        d.description = QStringLiteral("字幕のスタイル（フォント・大きさ・色・縁・影・位置）を変える。name が無いスタイルなら新しく作る（Default "
                                       "を土台にする）。何も指定しなければ今の値を返す。"
                                       "新しいスタイルのフォントは日本語のフォント（Noto Sans JP）になる");
        d.inputSchema =
            Schema::object({{QStringLiteral("name"), Schema::str(QStringLiteral("スタイル名。省略は Default"))},
                            {QStringLiteral("font"), Schema::str(QStringLiteral("フォント名"))},
                            {QStringLiteral("size"), Schema::num(QStringLiteral("文字の大きさ（字幕の座標系でのピクセル。画面の高さが基準）"))},
                            {QStringLiteral("bold"), Schema::boolean(QStringLiteral("太字"))},
                            {QStringLiteral("italic"), Schema::boolean(QStringLiteral("斜体"))},
                            {QStringLiteral("underline"), Schema::boolean(QStringLiteral("下線"))},
                            {QStringLiteral("color"), Schema::str(QStringLiteral("文字の色（\"#rrggbb\"・色名）"))},
                            {QStringLiteral("outline_color"), Schema::str(QStringLiteral("縁の色"))},
                            {QStringLiteral("back_color"), Schema::str(QStringLiteral("影・背景の色"))},
                            {QStringLiteral("outline"), Schema::num(QStringLiteral("縁の太さ"))},
                            {QStringLiteral("shadow"), Schema::num(QStringLiteral("影の大きさ"))},
                            {QStringLiteral("spacing"), Schema::num(QStringLiteral("字間"))},
                            {QStringLiteral("alignment"), Schema::integer(QStringLiteral("配置（テンキーの 1〜9。2 が下の中央、8 が上の中央、5 が真ん中）"))},
                            {QStringLiteral("margin_left"), Schema::integer(QStringLiteral("左の余白"))},
                            {QStringLiteral("margin_right"), Schema::integer(QStringLiteral("右の余白"))},
                            {QStringLiteral("margin_vertical"), Schema::integer(QStringLiteral("上下の余白"))}});
        d.edits = true;
        d.undoTitle = QStringLiteral("字幕のスタイルを変更");
        d.sync = subtitleStyle;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
