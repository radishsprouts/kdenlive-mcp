/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "toolcore.h"

#include "timelinejson.h"

#include "assets/model/assetcommand.hpp"
#include "assets/model/assetparametermodel.hpp"
#include "bin/model/markerlistmodel.hpp"
#include "core.h"
#include "project/projectmanager.h"
#include "timeline2/model/clipmodel.hpp"
#include "timeline2/model/compositionmodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "timeline2/model/trackmodel.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <unordered_set>
#include <vector>

/** @file
 * 追加のツール（tools_extra_*）が共有する部品（引数の読み取り・見つからない時の失敗・JSON Schema の部品）。
 * ほかのツールの匿名名前空間にある同名の部品とは別に持つ。
 */

/** TimelineModel の protected な getClipPtr / getCompositionPtr を、窓口のためだけに開ける（timelinemodel.hpp で friend 宣言している） */
struct AiControlAccess
{
    static std::shared_ptr<ClipModel> clip(const std::shared_ptr<TimelineItemModel> &tl, int clipId) { return tl->getClipPtr(clipId); }
    static std::shared_ptr<CompositionModel> composition(const std::shared_ptr<TimelineItemModel> &tl, int compoId) { return tl->getCompositionPtr(compoId); }
    static std::shared_ptr<TrackModel> track(const std::shared_ptr<TimelineItemModel> &tl, int trackId)
    {
        return std::const_pointer_cast<TrackModel>(tl->getTrackById_const(trackId));
    }
    static bool hasStartMix(const std::shared_ptr<TrackModel> &track, int clipId) { return track->hasStartMix(clipId); }
    static bool hasEndMix(const std::shared_ptr<TrackModel> &track, int clipId) { return track->hasEndMix(clipId); }
    static int secondMixPartner(const std::shared_ptr<TrackModel> &track, int clipId) { return track->getSecondMixPartner(clipId); }
    /** タイムラインの長さ（黒いトラック）を更新する。画面のシーケンス作成が呼ぶ updateDuration と同じ */
    static void updateDuration(const std::shared_ptr<TimelineItemModel> &tl) { tl->updateDuration(); }
    /** マーカーの追加（undo を呼び出し側でまとめるための版。MarkerListModel の protected を開ける） */
    static bool addMarker(const std::shared_ptr<MarkerListModel> &model, GenTime pos, const QString &comment, int type, Fun &undo, Fun &redo)
    {
        return model->addMarker(pos, comment, type, undo, redo);
    }
    static bool addRangeMarker(const std::shared_ptr<MarkerListModel> &model, GenTime pos, GenTime duration, const QString &comment, int type, Fun &undo,
                               Fun &redo)
    {
        return model->addRangeMarker(pos, duration, comment, type, undo, redo);
    }
};

namespace AiControl {
namespace H {

inline std::shared_ptr<TimelineItemModel> timeline()
{
    return pCore->projectManager()->getTimeline();
}

inline bool hasInt(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && args.value(key).isDouble();
}

inline bool hasKey(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && !args.value(key).isNull();
}

/** 時刻の引数を必須として読む。失敗なら理由を fail に入れる */
inline bool needTime(const QJsonObject &args, const QString &key, int &frames, ToolResult &fail)
{
    const TimeArg t = readTime(args, key);
    if (!t.valid()) {
        fail = ToolResult::fail(Code::BadArgument, t.error);
        return false;
    }
    if (!t.present) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("%1（秒）か %1_frame（フレーム）を指定してください").arg(key));
        return false;
    }
    frames = t.frames;
    return true;
}

/** 時刻の引数（任意）。無ければ present=false のまま。失敗なら fail に入れて false */
inline bool optTime(const QJsonObject &args, const QString &key, TimeArg &out, ToolResult &fail)
{
    out = readTime(args, key);
    if (!out.valid()) {
        fail = ToolResult::fail(Code::BadArgument, out.error);
        return false;
    }
    return true;
}

/** 符号つきの時間のずれ（スリップ・空白の量など）。`<key>`（秒。負も可）か `<key>_frame`（フレーム） */
inline bool signedFrames(const QJsonObject &args, const QString &key, int &frames, bool &present, ToolResult &fail)
{
    present = false;
    const QString frameKey = key + QStringLiteral("_frame");
    const bool hasSec = hasKey(args, key);
    const bool hasFrame = hasKey(args, frameKey);
    if (hasSec && hasFrame) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」（秒）と「%2」（フレーム）は同時に指定できません").arg(key, frameKey));
        return false;
    }
    if (hasFrame) {
        if (!args.value(frameKey).isDouble()) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」は整数（フレーム数）で指定してください").arg(frameKey));
            return false;
        }
        const double value = args.value(frameKey).toDouble();
        if (!std::isfinite(value) || value < double(INT_MIN) || value > double(INT_MAX)) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」は有限の整数（int の範囲）で指定してください").arg(frameKey));
            return false;
        }
        frames = int(std::llround(value));
        present = true;
    } else if (hasSec) {
        if (!args.value(key).isDouble()) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」は秒（数値。負も可）で指定してください").arg(key));
            return false;
        }
        const double fps = pCore->getCurrentFps() > 0 ? pCore->getCurrentFps() : 25.0;
        const double value = args.value(key).toDouble() * fps;
        if (!std::isfinite(value) || value < double(INT_MIN) || value > double(INT_MAX)) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」は有限で、フレーム数が int の範囲に収まる秒で指定してください").arg(key));
            return false;
        }
        frames = int(std::llround(value));
        present = true;
    }
    return true;
}

/** 挿入済みのクリップ（トラック上にあるもの）か */
inline bool isPlacedClip(const std::shared_ptr<TimelineItemModel> &tl, int clipId)
{
    return tl->isClip(clipId) && tl->getClipTrackId(clipId) != -1;
}

inline ToolResult clipNotFound(int clipId)
{
    return ToolResult::fail(Code::NotFound,
                            QStringLiteral("clip_id=%1 のクリップがタイムラインにありません。timeline_state で clip_id を確かめてください").arg(clipId));
}

inline ToolResult trackNotFound(int trackId)
{
    return ToolResult::fail(Code::NotFound, QStringLiteral("track_id=%1 のトラックがありません。track_list で track_id を確かめてください").arg(trackId));
}

inline bool trackExists(const std::shared_ptr<TimelineItemModel> &tl, int trackId)
{
    const auto all = tl->getAllTracksIds();
    return all.find(trackId) != all.end();
}

/** クリップ（と、グループの相方）の JSON の配列 */
inline QJsonArray groupJson(const std::shared_ptr<TimelineItemModel> &tl, int clipId)
{
    std::unordered_set<int> group = tl->getGroupElements(clipId);
    group.insert(clipId);
    std::vector<int> ids(group.begin(), group.end());
    std::sort(ids.begin(), ids.end());
    QJsonArray array;
    for (int id : ids) {
        if (tl->isClip(id)) {
            array.append(timelineClipJson(*tl, id));
        }
    }
    return array;
}

inline QJsonObject timeProps(const QString &key, const QString &what)
{
    QJsonObject props;
    props.insert(key, Schema::num(QStringLiteral("%1（秒。\"00:00:12.5\" の文字列も可）").arg(what)));
    props.insert(key + QStringLiteral("_frame"), Schema::integer(QStringLiteral("%1（フレーム。秒の代わりに指定）").arg(what)));
    return props;
}

inline QJsonObject merge(QJsonObject base, const QJsonObject &more)
{
    for (auto it = more.begin(); it != more.end(); ++it) {
        base.insert(it.key(), it.value());
    }
    return base;
}

inline QJsonObject clipIdProp(const QString &description = QStringLiteral("タイムライン上のクリップの id（timeline_state の clip_id）"))
{
    return Schema::integer(description);
}

/** clip_ids（配列）か clip_id（1件）から id の並びを読む。無ければ空 */
inline std::vector<int> readClipIds(const QJsonObject &args)
{
    std::vector<int> ids;
    if (args.value(QStringLiteral("clip_ids")).isArray()) {
        for (const QJsonValue &v : args.value(QStringLiteral("clip_ids")).toArray()) {
            ids.push_back(v.toInt(-1));
        }
    } else if (hasInt(args, QStringLiteral("clip_id"))) {
        ids.push_back(argInt(args, QStringLiteral("clip_id"), -1));
    }
    return ids;
}

/** 数値の配列（整数）を読む */
inline std::vector<int> readIntArray(const QJsonObject &args, const QString &key)
{
    std::vector<int> ids;
    if (args.value(key).isArray()) {
        for (const QJsonValue &v : args.value(key).toArray()) {
            ids.push_back(v.toInt(-1));
        }
    }
    return ids;
}

// ---- エフェクト・トランジションのパラメーター（AssetParameterModel）の部品 ----

inline QString assetTypeName(ParamType type)
{
    switch (type) {
    case ParamType::Double:
        return QStringLiteral("number");
    case ParamType::KeyframeParam:
        return QStringLiteral("animated_number");
    case ParamType::Bool:
    case ParamType::Switch:
        return QStringLiteral("bool");
    case ParamType::List:
    case ParamType::ListWithDependency:
        return QStringLiteral("list");
    case ParamType::Color:
    case ParamType::FixedColor:
        return QStringLiteral("color");
    case ParamType::Url:
    case ParamType::UrlList:
        return QStringLiteral("file");
    case ParamType::Position:
        return QStringLiteral("frame");
    default:
        return QStringLiteral("other");
    }
}

inline QJsonObject assetParamJson(const std::shared_ptr<AssetParameterModel> &model, int row)
{
    const QModelIndex ix = model->index(row, 0);
    QJsonObject p;
    p.insert(QStringLiteral("name"), model->data(ix, AssetParameterModel::NameRole).toString());
    p.insert(QStringLiteral("label"), model->data(ix, Qt::DisplayRole).toString());
    const ParamType type = model->data(ix, AssetParameterModel::TypeRole).value<ParamType>();
    p.insert(QStringLiteral("type"), assetTypeName(type));
    p.insert(QStringLiteral("animated"), AssetParameterModel::isAnimated(type));
    p.insert(QStringLiteral("value"), model->data(ix, AssetParameterModel::ValueRole).toString());
    const QVariant def = model->data(ix, AssetParameterModel::DefaultRole);
    if (def.isValid() && !def.toString().isEmpty()) {
        p.insert(QStringLiteral("default"), def.toString());
    }
    const QVariant min = model->data(ix, AssetParameterModel::MinRole);
    const QVariant max = model->data(ix, AssetParameterModel::MaxRole);
    if (min.isValid() && !min.toString().isEmpty()) {
        p.insert(QStringLiteral("min"), min.toString());
    }
    if (max.isValid() && !max.toString().isEmpty()) {
        p.insert(QStringLiteral("max"), max.toString());
    }
    return p;
}

/** 隠しパラメーターを除いた、パラメーターの定義と今の値の配列 */
inline QJsonArray assetParamsJson(const std::shared_ptr<AssetParameterModel> &model)
{
    QJsonArray params;
    const int rows = model->rowCount();
    for (int r = 0; r < rows; ++r) {
        const ParamType type = model->data(model->index(r, 0), AssetParameterModel::TypeRole).value<ParamType>();
        if (type == ParamType::Hidden) {
            continue;
        }
        params.append(assetParamJson(model, r));
    }
    return params;
}

inline QString assetValueText(const QJsonValue &v)
{
    if (v.isBool()) {
        return v.toBool() ? QStringLiteral("1") : QStringLiteral("0");
    }
    if (v.isDouble()) {
        return QString::number(v.toDouble(), 'g', 12);
    }
    return v.toString();
}

/** パラメーター 1 つを undo つきで変える。数値だけを渡された動くパラメーターは、0 フレーム目の 1 点にする */
inline bool setAssetParam(const std::shared_ptr<AssetParameterModel> &model, const QString &name, QString value, ToolResult &fail)
{
    const QModelIndex ix = model->getParamIndexFromName(name);
    if (!ix.isValid()) {
        QStringList names;
        const int rows = model->rowCount();
        for (int r = 0; r < rows; ++r) {
            names << model->data(model->index(r, 0), AssetParameterModel::NameRole).toString();
        }
        fail = ToolResult::fail(Code::NotFound, QStringLiteral("パラメーター「%1」がありません。使えるのは: %2").arg(name, names.join(QStringLiteral("、"))));
        return false;
    }
    const ParamType type = model->data(ix, AssetParameterModel::TypeRole).value<ParamType>();
    if (type == ParamType::KeyframeParam) {
        bool numeric = false;
        value.toDouble(&numeric);
        if (numeric) {
            value = QStringLiteral("0=") + value;
        }
    }
    pCore->pushUndo(new AssetCommand(model, ix, value));
    return true;
}

inline bool applyAssetParams(const std::shared_ptr<AssetParameterModel> &model, const QJsonObject &params, ToolResult &fail)
{
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (!setAssetParam(model, it.key(), assetValueText(it.value()), fail)) {
            return false;
        }
    }
    return true;
}

} // namespace H
} // namespace AiControl
