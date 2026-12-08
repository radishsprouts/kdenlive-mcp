/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 字幕のツール: subtitle_export / subtitle_layer / subtitle_move / subtitle_split
 */

#include "toolhelpers.h"

#include "bin/model/subtitlemodel.hpp"
#include "undohelper.hpp"
#include "utils/gentime.h"

#include <QDir>
#include <QFileInfo>
#include <algorithm>
#include <memory>

namespace AiControl {

namespace {

using namespace H;

std::shared_ptr<SubtitleModel> subtitles()
{
    auto tl = timeline();
    return tl && tl->hasSubtitleModel() ? tl->getSubtitleModel() : nullptr;
}

ToolResult noSubtitles()
{
    return ToolResult::fail(Code::NotFound, QStringLiteral("このタイムラインには字幕がありません。subtitle_add か subtitle_import で作ってください"));
}

ToolResult locked()
{
    return ToolResult::fail(Code::Failed, QStringLiteral("字幕トラックがロックされています。ロックを外してからやり直してください"));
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
    o.insert(QStringLiteral("text"), event.text());
    o.insert(QStringLiteral("style"), event.styleName());
    return o;
}

// ---- subtitle_export ----

ToolResult subtitleExport(const QJsonObject &args)
{
    auto model = subtitles();
    if (!model) {
        return noSubtitles();
    }
    const QString file = argString(args, QStringLiteral("file"));
    if (file.trimmed().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("file（書き出す字幕ファイルのフルパス。.srt か .ass）を指定してください"));
    }
    if (QFileInfo(file).isRelative()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("file は絶対パスで指定してください"));
    }
    const QString suffix = QFileInfo(file).suffix().toLower();
    if (suffix != QLatin1String("srt") && suffix != QLatin1String("ass")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("file の拡張子は .srt か .ass にしてください（.ass は層・スタイルも残る）"));
    }
    if (QFileInfo::exists(file) && !argBool(args, QStringLiteral("overwrite"), false)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("書き出し先が既にあります: %1。上書きするなら overwrite: true にしてください").arg(file));
    }
    const QJsonArray data = model->toJson();
    if (data.isEmpty()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("書き出す字幕がありません"));
    }
    QDir().mkpath(QFileInfo(file).absolutePath());
    const int lines = model->saveSubtitleData(data, file);
    if (lines <= 0 || !QFileInfo::exists(file)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("字幕ファイルを書けませんでした: %1").arg(file));
    }
    QJsonObject out;
    out.insert(QStringLiteral("file"), file);
    out.insert(QStringLiteral("count"), lines);
    out.insert(QStringLiteral("size_bytes"), double(QFileInfo(file).size()));
    return ToolResult::ok(out, QStringLiteral("字幕を %1 件、書き出しました").arg(lines));
}

// ---- subtitle_layer ----

QJsonObject layersJson(const std::shared_ptr<SubtitleModel> &model)
{
    QJsonObject o;
    QJsonArray layers;
    for (int i = 0; i <= model->getMaxLayer(); ++i) {
        QJsonObject l;
        l.insert(QStringLiteral("layer"), i);
        l.insert(QStringLiteral("default_style"), model->getLayerDefaultStyle(i));
        layers.append(l);
    }
    o.insert(QStringLiteral("layers"), layers);
    o.insert(QStringLiteral("active_layer"), model->activeSubLayer());
    return o;
}

ToolResult subtitleLayer(const QJsonObject &args)
{
    auto model = subtitles();
    if (!model) {
        return noSubtitles();
    }
    const QString action = argString(args, QStringLiteral("action")).isEmpty() ? QStringLiteral("list") : argString(args, QStringLiteral("action"));
    const int layer = argInt(args, QStringLiteral("layer"), model->activeSubLayer());
    if (action == QLatin1String("list")) {
        return ToolResult::ok(layersJson(model));
    }
    if (model->isLocked()) {
        return locked();
    }
    if (action == QLatin1String("add")) {
        const int copied = hasInt(args, QStringLiteral("copy_from")) ? argInt(args, QStringLiteral("copy_from"), -1) : -1;
        if (copied > model->getMaxLayer()) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("copy_from=%1 の層がありません（0〜%2）").arg(copied).arg(model->getMaxLayer()));
        }
        const int before = model->getMaxLayer();
        model->requestCreateLayer(copied, -1);
        if (model->getMaxLayer() <= before) {
            return ToolResult::fail(Code::Failed, QStringLiteral("層を足せませんでした"));
        }
        return ToolResult::ok(layersJson(model), QStringLiteral("層 %1 を足しました").arg(model->getMaxLayer()));
    }
    if (layer < 0 || layer > model->getMaxLayer()) {
        return ToolResult::fail(
            Code::NotFound,
            QStringLiteral("layer=%1 の層がありません（0〜%2）。subtitle_layer の list で確かめてください").arg(layer).arg(model->getMaxLayer()));
    }
    if (action == QLatin1String("delete")) {
        if (model->getMaxLayer() == 0) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("最後の 1 層は消せません"));
        }
        model->requestDeleteLayer(layer);
        return ToolResult::ok(layersJson(model), QStringLiteral("層 %1 を消しました（その層の字幕も消えます。元に戻せます）").arg(layer));
    }
    if (action == QLatin1String("active")) {
        model->setActiveSubLayer(layer);
        return ToolResult::ok(layersJson(model), QStringLiteral("作業する層を %1 にしました（subtitle_add の既定の層）").arg(layer));
    }
    if (action == QLatin1String("default_style")) {
        const QString style = argString(args, QStringLiteral("style"));
        if (style.isEmpty() || model->getAllSubtitleStyles(false).count(style) == 0) {
            return ToolResult::fail(Code::NotFound,
                                    QStringLiteral("style=%1 というスタイルがありません。subtitle_list の styles で確かめてください").arg(style));
        }
        model->setLayerDefaultStyle(layer, style);
        return ToolResult::ok(layersJson(model), QStringLiteral("層 %1 の既定のスタイルを「%2」にしました").arg(layer).arg(style));
    }
    return ToolResult::fail(Code::BadArgument, QStringLiteral("action は list・add・delete・active・default_style のどれかにしてください"));
}

// ---- subtitle_move ----

ToolResult subtitleMove(const QJsonObject &args)
{
    auto model = subtitles();
    const int id = argInt(args, QStringLiteral("subtitle_id"), -1);
    if (!model || !model->hasSubtitle(id)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("subtitle_id=%1 の字幕がありません。subtitle_list で subtitle_id を確かめてください").arg(id));
    }
    if (model->isLocked()) {
        return locked();
    }
    ToolResult fail;
    TimeArg start;
    if (!optTime(args, QStringLiteral("start"), start, fail)) {
        return fail;
    }
    const int oldLayer = model->getLayerForId(id);
    const int newLayer = hasInt(args, QStringLiteral("layer")) ? argInt(args, QStringLiteral("layer"), oldLayer) : oldLayer;
    if (!start.present && newLayer == oldLayer) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("動かし先を指定してください（start（秒）か、layer）"));
    }
    if (newLayer < 0 || newLayer > model->getMaxLayer()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("layer=%1 の層がありません（0〜%2）").arg(newLayer).arg(model->getMaxLayer()));
    }
    const int oldStart = framesOf(model->getStartPosForId(id));
    const int newStart = start.present ? start.frames : oldStart;
    const int length = framesOf(model->getSubtitle(oldLayer, model->getStartPosForId(id)).endTime()) - oldStart;
    if (newStart < 0) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("start は 0 以上にしてください"));
    }
    // 動かし先に、ほかの字幕が重なっていないか
    for (const auto &entry : model->getAllSubtitles()) {
        if (entry.first.first != newLayer) {
            continue;
        }
        const int otherId = model->getIdForStartPos(entry.first.first, entry.first.second);
        if (otherId == id) {
            continue;
        }
        const int s = framesOf(entry.first.second);
        const int e = framesOf(entry.second.endTime());
        if (newStart < e && newStart + length > s) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("動かし先の層 %1 の %2〜%3 フレームに、ほかの字幕があります").arg(newLayer).arg(s).arg(e));
        }
    }
    model->requestSubtitleMove(id, newLayer, timeOf(newStart));
    if (model->getLayerForId(id) != newLayer || framesOf(model->getStartPosForId(id)) != newStart) {
        return ToolResult::fail(Code::Failed, QStringLiteral("字幕を動かせませんでした"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("subtitle"), subtitleJson(model, id));
    return ToolResult::ok(data, QStringLiteral("字幕を動かしました"));
}

// ---- subtitle_split ----

ToolResult subtitleSplit(const QJsonObject &args)
{
    auto model = subtitles();
    if (!model) {
        return noSubtitles();
    }
    if (model->isLocked()) {
        return locked();
    }
    int position = 0;
    ToolResult fail;
    if (!needTime(args, QStringLiteral("position"), position, fail)) {
        return fail;
    }
    int layer = -1;
    if (hasInt(args, QStringLiteral("subtitle_id"))) {
        const int id = argInt(args, QStringLiteral("subtitle_id"), -1);
        if (!model->hasSubtitle(id)) {
            return ToolResult::fail(Code::NotFound,
                                    QStringLiteral("subtitle_id=%1 の字幕がありません。subtitle_list で subtitle_id を確かめてください").arg(id));
        }
        layer = model->getLayerForId(id);
    } else {
        layer = hasInt(args, QStringLiteral("layer")) ? argInt(args, QStringLiteral("layer"), 0) : model->activeSubLayer();
    }
    // 切る位置にある字幕を探す
    int target = -1;
    for (const auto &entry : model->getAllSubtitles()) {
        if (entry.first.first != layer) {
            continue;
        }
        const int s = framesOf(entry.first.second);
        const int e = framesOf(entry.second.endTime());
        if (position > s && position < e) {
            target = model->getIdForStartPos(layer, entry.first.second);
            break;
        }
    }
    if (target < 0) {
        return ToolResult::fail(Code::NotFound,
                                QStringLiteral("層 %1 の位置 %2 フレームに、切れる字幕がありません（字幕の内側にしてください）").arg(layer).arg(position));
    }
    const bool hasLeft = args.contains(QStringLiteral("left_text"));
    const bool hasRight = args.contains(QStringLiteral("right_text"));
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    // 既定では、両側に同じ文字を残す（文字を分けたい時は left_text / right_text）
    const int rightId = model->cutSubtitle(layer, position, undo, redo, true);
    if (rightId < 0) {
        undo();
        return ToolResult::fail(Code::Failed, QStringLiteral("字幕を切れませんでした"));
    }
    pCore->pushUndo(undo, redo, QStringLiteral("字幕を切る"));
    if (hasLeft) {
        model->editSubtitle(target, argString(args, QStringLiteral("left_text")), model->getText(target));
    }
    if (hasRight) {
        model->editSubtitle(rightId, argString(args, QStringLiteral("right_text")), model->getText(rightId));
    }
    QJsonObject data;
    data.insert(QStringLiteral("left"), subtitleJson(model, target));
    data.insert(QStringLiteral("right"), subtitleJson(model, rightId));
    return ToolResult::ok(data, QStringLiteral("字幕を位置 %1 フレームで 2 つに切りました").arg(position));
}

} // namespace

void registerExtraSubtitleTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_export");
        d.description = QStringLiteral(
            "字幕をファイルへ書き出す（.srt は文字と時間だけ、.ass は層・スタイルも残る）。既にあるファイルは overwrite: true が無ければ上書きしない");
        d.inputSchema = Schema::object({{QStringLiteral("file"), Schema::str(QStringLiteral("書き出す字幕ファイルのフルパス（.srt か .ass）"))},
                                        {QStringLiteral("overwrite"), Schema::boolean(QStringLiteral("既にあるファイルを上書きする。省略は false"))}},
                                       {QStringLiteral("file")});
        d.readOnly = true;
        d.sideEffects = true;
        d.sync = subtitleExport;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_layer");
        d.description = QStringLiteral(
            "字幕の層（重ねて出す字幕の段）を扱う。action: list（層の一覧と作業中の層。省略時）・add（層を足す。copy_from で、その層の字幕ごと複製）・"
            "delete（層とその字幕を消す）・active（作業する層を layer にする。subtitle_add の既定の層）・default_style（layer の既定のスタイルを style "
            "にする）");
        d.inputSchema = Schema::object({{QStringLiteral("action"), Schema::enumStr({QStringLiteral("list"), QStringLiteral("add"), QStringLiteral("delete"),
                                                                                    QStringLiteral("active"), QStringLiteral("default_style")},
                                                                                   QStringLiteral("省略は list"))},
                                        {QStringLiteral("layer"), Schema::integer(QStringLiteral("対象の層（0 から）。省略は作業中の層"))},
                                        {QStringLiteral("copy_from"), Schema::integer(QStringLiteral("add で、字幕ごと複製する元の層"))},
                                        {QStringLiteral("style"), Schema::str(QStringLiteral("default_style の時のスタイル名（subtitle_list の styles）"))}});
        d.edits = true;
        d.undoTitle = QStringLiteral("字幕の層を変更");
        d.sync = subtitleLayer;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_move");
        d.description =
            QStringLiteral("字幕を別の時刻・別の層へ動かす（長さは変わらない）。動かし先に他の字幕があれば失敗する。長さも変えるなら subtitle_edit");
        QJsonObject props = merge({{QStringLiteral("subtitle_id"), Schema::integer(QStringLiteral("subtitle_list の subtitle_id"))},
                                   {QStringLiteral("layer"), Schema::integer(QStringLiteral("動かし先の層。省略は今の層のまま"))}},
                                  timeProps(QStringLiteral("start"), QStringLiteral("動かし先の開始位置。省略は今の位置のまま")));
        d.inputSchema = Schema::object(props, {QStringLiteral("subtitle_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("字幕を動かす");
        d.sync = subtitleMove;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("subtitle_split");
        d.description = QStringLiteral("字幕を position で 2 つに切る。subtitle_id か layer（省略は作業中の層）で、その位置にある字幕を探す。"
                                       "文字は両側に同じものが残るので、left_text / right_text で分けて書き換えられる");
        QJsonObject props = merge({{QStringLiteral("subtitle_id"), Schema::integer(QStringLiteral("切る字幕。省略は layer の position にある字幕"))},
                                   {QStringLiteral("layer"), Schema::integer(QStringLiteral("subtitle_id を使わない時の層"))},
                                   {QStringLiteral("left_text"), Schema::str(QStringLiteral("前半の字幕の文字"))},
                                   {QStringLiteral("right_text"), Schema::str(QStringLiteral("後半の字幕の文字"))}},
                                  timeProps(QStringLiteral("position"), QStringLiteral("切る位置（字幕の内側）")));
        d.inputSchema = Schema::object(props, {});
        d.edits = true;
        d.undoTitle = QStringLiteral("字幕を切る");
        d.sync = subtitleSplit;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
