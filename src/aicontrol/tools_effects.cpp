/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * エフェクトのツール: effect_available / effect_add / effect_set / effect_list / effect_remove / fade / audio_volume
 */

#include "toolcore.h"

#include "timelinejson.h"

#include "assets/model/assetcommand.hpp"
#include "assets/model/assetparametermodel.hpp"
#include "core.h"
#include "definitions.h"
#include "effects/effectsrepository.hpp"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "mainwindow.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QSet>
#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace AiControl {

namespace {

std::shared_ptr<TimelineItemModel> currentTimeline()
{
    return pCore->projectManager()->getTimeline();
}

bool hasNumber(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && args.value(key).isDouble();
}

/** エフェクトを足す・読む・消す相手。クリップ・トラック・マスターのどれか */
struct Target
{
    std::shared_ptr<EffectStackModel> stack;
    QString kind; // clip / track / master
    int id{-1};
    bool videoOnlyClip{false}; // クリップの状態が映像だけ
    bool audioOnlyClip{false}; // クリップの状態が音声だけ
    bool audioTrack{false};    // track のとき、音声トラックか
};

bool resolveTarget(const std::shared_ptr<TimelineItemModel> &tl, const QJsonObject &args, Target &t, ToolResult &fail)
{
    const bool hasClip = hasNumber(args, QStringLiteral("clip_id"));
    const bool hasTrack = hasNumber(args, QStringLiteral("track_id"));
    const bool master = argBool(args, QStringLiteral("master"), false);
    const int count = (hasClip ? 1 : 0) + (hasTrack ? 1 : 0) + (master ? 1 : 0);
    if (count != 1) {
        fail = ToolResult::fail(Code::BadArgument,
                                QStringLiteral("clip_id（クリップ）・track_id（トラック）・master=true（マスター）のどれか 1 つだけを指定してください"));
        return false;
    }
    if (hasClip) {
        const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
        if (!tl->isClip(clipId) || tl->getClipTrackId(clipId) == -1) {
            fail = ToolResult::fail(
                Code::NotFound, QStringLiteral("clip_id=%1 のクリップがタイムラインにありません。timeline_state で clip_id を確かめてください").arg(clipId));
            return false;
        }
        t.kind = QStringLiteral("clip");
        t.id = clipId;
        t.stack = tl->getClipEffectStackModel(clipId);
        const PlaylistState::ClipState state = tl->getClipState(clipId).first;
        t.videoOnlyClip = state == PlaylistState::VideoOnly;
        t.audioOnlyClip = state == PlaylistState::AudioOnly;
    } else if (hasTrack) {
        const int trackId = argInt(args, QStringLiteral("track_id"), -1);
        const auto all = tl->getAllTracksIds();
        if (all.find(trackId) == all.end() || tl->isSubtitleTrack(trackId)) {
            fail =
                ToolResult::fail(Code::NotFound, QStringLiteral("track_id=%1 のトラックがありません。track_list で track_id を確かめてください").arg(trackId));
            return false;
        }
        t.kind = QStringLiteral("track");
        t.id = trackId;
        t.audioTrack = tl->isAudioTrack(trackId);
        t.stack = tl->getTrackEffectStackModel(trackId);
    } else {
        t.kind = QStringLiteral("master");
        t.stack = tl->getMasterEffectStackModel();
    }
    if (!t.stack) {
        fail = ToolResult::fail(Code::Failed, QStringLiteral("エフェクトの一覧を取り出せませんでした"));
        return false;
    }
    return true;
}

QString typeName(ParamType type)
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

QJsonObject paramJson(const std::shared_ptr<AssetParameterModel> &model, int row)
{
    const QModelIndex ix = model->index(row, 0);
    QJsonObject p;
    p.insert(QStringLiteral("name"), model->data(ix, AssetParameterModel::NameRole).toString());
    p.insert(QStringLiteral("label"), model->data(ix, Qt::DisplayRole).toString());
    const ParamType type = model->data(ix, AssetParameterModel::TypeRole).value<ParamType>();
    p.insert(QStringLiteral("type"), typeName(type));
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

QJsonObject effectJson(int row, const std::shared_ptr<EffectItemModel> &effect, bool withParams)
{
    QJsonObject e;
    e.insert(QStringLiteral("index"), row);
    const QString id = effect->getAssetId();
    e.insert(QStringLiteral("effect_id"), id);
    e.insert(QStringLiteral("name"), EffectsRepository::get()->getName(id));
    e.insert(QStringLiteral("enabled"), effect->isActive());
    e.insert(QStringLiteral("built_in"), effect->isBuiltIn());
    if (withParams) {
        QJsonArray params;
        const std::shared_ptr<AssetParameterModel> model = effect;
        const int rows = model->rowCount();
        for (int r = 0; r < rows; ++r) {
            const ParamType type = model->data(model->index(r, 0), AssetParameterModel::TypeRole).value<ParamType>();
            if (type == ParamType::Hidden) {
                continue;
            }
            params.append(paramJson(model, r));
        }
        e.insert(QStringLiteral("params"), params);
    }
    return e;
}

std::shared_ptr<EffectItemModel> effectAt(const Target &t, int row)
{
    if (row < 0 || row >= t.stack->rowCount()) {
        return nullptr;
    }
    return std::dynamic_pointer_cast<EffectItemModel>(t.stack->getEffectStackRow(row));
}

ToolResult effectNotFound(int index, int count)
{
    return ToolResult::fail(
        Code::NotFound,
        QStringLiteral("index=%1 のエフェクトがありません（0 から %2 まで）。effect_list で index を確かめてください").arg(index).arg(count - 1));
}

QString valueText(const QJsonValue &v)
{
    if (v.isBool()) {
        return v.toBool() ? QStringLiteral("1") : QStringLiteral("0");
    }
    if (v.isDouble()) {
        return QString::number(v.toDouble(), 'g', 12);
    }
    return v.toString();
}

/** パラメーター 1 つを undo つきで変える（AssetCommand）。数値だけを渡された動くパラメーターは、0 フレーム目の 1 点にする */
bool setParam(const std::shared_ptr<AssetParameterModel> &model, const QString &name, QString value, ToolResult &fail)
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

bool applyParams(const std::shared_ptr<AssetParameterModel> &model, const QJsonObject &params, ToolResult &fail)
{
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (!setParam(model, it.key(), valueText(it.value()), fail)) {
            return false;
        }
    }
    return true;
}

/** 音声のエフェクトを、この相手へ付けてよいか */
std::optional<ToolResult> checkCompatible(const Target &t, const QString &effectId)
{
    const bool audio = EffectsRepository::get()->isAudioEffect(effectId);
    if (t.kind == QLatin1String("clip")) {
        if (t.videoOnlyClip && audio) {
            return ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("音声エフェクトは映像だけのクリップへ付けられません。音声トラック側のクリップ（グループの相方）の clip_id を指定してください"));
        }
        if (t.audioOnlyClip && !audio) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("映像エフェクトは音声のクリップへ付けられません。映像トラック側のクリップの clip_id を指定してください"));
        }
    } else if (t.kind == QLatin1String("track")) {
        if (t.audioTrack != audio) {
            return ToolResult::fail(Code::BadArgument, audio ? QStringLiteral("音声エフェクトは音声トラックへだけ付けられます")
                                                             : QStringLiteral("映像エフェクトは映像トラックへだけ付けられます"));
        }
    }
    return std::nullopt;
}

// ---- effect_available ----

ToolResult effectAvailable(const QJsonObject &args)
{
    const QString query = argString(args, QStringLiteral("query")).trimmed();
    const QString type = argString(args, QStringLiteral("type"));
    if (!type.isEmpty() && type != QLatin1String("video") && type != QLatin1String("audio")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("type は \"video\" か \"audio\" にしてください"));
    }
    const int limit = std::clamp(argInt(args, QStringLiteral("limit"), 100), 1, 1000);
    auto &repo = EffectsRepository::get();
    QVector<QPair<QString, QString>> names = repo->getNames();
    std::sort(names.begin(), names.end(), [](const QPair<QString, QString> &a, const QPair<QString, QString> &b) { return a.first < b.first; });
    QJsonArray list;
    int total = 0;
    for (const auto &pair : std::as_const(names)) {
        const QString &id = pair.first;
        const bool audio = repo->isAudioEffect(id);
        if (!type.isEmpty() && audio != (type == QLatin1String("audio"))) {
            continue;
        }
        const QString description = repo->getDescription(id);
        if (!query.isEmpty() && !id.contains(query, Qt::CaseInsensitive) && !pair.second.contains(query, Qt::CaseInsensitive) &&
            !description.contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        ++total;
        if (list.size() >= limit) {
            continue;
        }
        QJsonObject e;
        e.insert(QStringLiteral("effect_id"), id);
        e.insert(QStringLiteral("name"), pair.second);
        e.insert(QStringLiteral("type"), audio ? QStringLiteral("audio") : QStringLiteral("video"));
        e.insert(QStringLiteral("description"), description);
        if (repo->isUnique(id)) {
            e.insert(QStringLiteral("unique"), true);
        }
        list.append(e);
    }
    QJsonObject data;
    data.insert(QStringLiteral("effects"), list);
    data.insert(QStringLiteral("count"), list.size());
    data.insert(QStringLiteral("total"), total);
    return ToolResult::ok(
        data, total > list.size() ? QStringLiteral("一致が %1 件あり、先頭の %2 件だけ返しました。query か limit で絞ってください").arg(total).arg(list.size())
                                  : QString());
}

// ---- effect_add / effect_set / effect_list / effect_remove ----

ToolResult effectAdd(const QJsonObject &args)
{
    auto tl = currentTimeline();
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, args, t, fail)) {
        return fail;
    }
    const QString effectId = argString(args, QStringLiteral("effect_id"));
    auto &repo = EffectsRepository::get();
    if (effectId.isEmpty() || !repo->exists(effectId)) {
        return ToolResult::fail(Code::NotFound,
                                QStringLiteral("effect_id=%1 のエフェクトがありません。effect_available で effect_id を確かめてください").arg(effectId));
    }
    if (auto problem = checkCompatible(t, effectId)) {
        return *problem;
    }
    if (t.kind != QLatin1String("master") && pCore->window() && pCore->window()->effectIsMasterOnly(effectId)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("このエフェクトはマスター（master=true）へだけ付けられます"));
    }
    if (t.kind == QLatin1String("clip") && repo->isUnique(effectId) && t.stack->hasFilter(effectId)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("このエフェクトは 1 つのクリップに 1 つしか付けられません"));
    }
    const QJsonObject params = args.value(QStringLiteral("params")).toObject();
    QSet<int> before;
    const int beforeCount = t.stack->rowCount();
    for (int i = 0; i < beforeCount; ++i) {
        if (auto item = t.stack->getEffectStackRow(i)) {
            before.insert(item->getId());
        }
    }
    if (!t.stack->appendEffect(effectId, false)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("エフェクトを付けられませんでした"));
    }
    std::shared_ptr<EffectItemModel> added;
    int addedRow = -1;
    const int afterCount = t.stack->rowCount();
    for (int i = 0; i < afterCount; ++i) {
        auto item = t.stack->getEffectStackRow(i);
        if (item && !before.contains(item->getId())) {
            added = std::dynamic_pointer_cast<EffectItemModel>(item);
            addedRow = i;
        }
    }
    if (!added) {
        return ToolResult::fail(Code::Failed, QStringLiteral("付けたエフェクトを一覧から見つけられませんでした"));
    }
    if (!applyParams(added, params, fail)) {
        return fail;
    }
    QJsonObject data;
    data.insert(QStringLiteral("effect"), effectJson(addedRow, added, true));
    return ToolResult::ok(data, QStringLiteral("エフェクト「%1」を付けました（index=%2）").arg(repo->getName(effectId)).arg(addedRow));
}

ToolResult effectSet(const QJsonObject &args)
{
    auto tl = currentTimeline();
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, args, t, fail)) {
        return fail;
    }
    if (!hasNumber(args, QStringLiteral("index"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("index（effect_list の index）を指定してください"));
    }
    const int index = argInt(args, QStringLiteral("index"), -1);
    auto effect = effectAt(t, index);
    if (!effect) {
        return effectNotFound(index, t.stack->rowCount());
    }
    const QJsonObject params = args.value(QStringLiteral("params")).toObject();
    if (params.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("params（パラメーター名 → 値）を指定してください。名前は effect_list で分かります"));
    }
    if (!applyParams(effect, params, fail)) {
        return fail;
    }
    QJsonObject data;
    data.insert(QStringLiteral("effect"), effectJson(index, effect, true));
    return ToolResult::ok(data, QStringLiteral("パラメーターを変えました"));
}

ToolResult effectList(const QJsonObject &args)
{
    auto tl = currentTimeline();
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, args, t, fail)) {
        return fail;
    }
    QJsonArray list;
    const int count = t.stack->rowCount();
    for (int i = 0; i < count; ++i) {
        if (auto effect = effectAt(t, i)) {
            list.append(effectJson(i, effect, argBool(args, QStringLiteral("params"), true)));
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("target"), t.kind);
    if (t.id >= 0) {
        data.insert(t.kind == QLatin1String("clip") ? QStringLiteral("clip_id") : QStringLiteral("track_id"), t.id);
    }
    data.insert(QStringLiteral("effects"), list);
    return ToolResult::ok(data);
}

ToolResult effectRemove(const QJsonObject &args)
{
    auto tl = currentTimeline();
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, args, t, fail)) {
        return fail;
    }
    if (!hasNumber(args, QStringLiteral("index"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("index（effect_list の index）を指定してください"));
    }
    const int index = argInt(args, QStringLiteral("index"), -1);
    auto effect = effectAt(t, index);
    if (!effect) {
        return effectNotFound(index, t.stack->rowCount());
    }
    if (effect->isBuiltIn()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("組み込みのエフェクトは消せません。値を戻したい時は effect_set を使ってください"));
    }
    const QString id = effect->getAssetId();
    t.stack->removeEffect(effect);
    QJsonObject data;
    data.insert(QStringLiteral("removed"), id);
    data.insert(QStringLiteral("remaining"), t.stack->rowCount());
    return ToolResult::ok(data, QStringLiteral("エフェクト「%1」を消しました").arg(EffectsRepository::get()->getName(id)));
}

// ---- fade ----

QJsonObject fadeState(const std::shared_ptr<TimelineItemModel> &tl, int clipId)
{
    QJsonObject o;
    o.insert(QStringLiteral("clip_id"), clipId);
    auto stack = tl->getClipEffectStackModel(clipId);
    const bool hasIn = stack && (stack->hasFilter(QStringLiteral("fadein")) || stack->hasFilter(QStringLiteral("fade_from_black")));
    const bool hasOut = stack && (stack->hasFilter(QStringLiteral("fadeout")) || stack->hasFilter(QStringLiteral("fade_to_black")));
    putTime(o, QStringLiteral("fade_in"), hasIn ? stack->getFadePosition(true) : 0);
    putTime(o, QStringLiteral("fade_out"), hasOut ? stack->getFadePosition(false) : 0);
    return o;
}

/** フェードを 1 つのクリップへ。長さ 0 は消す。undo は必ず 1 回以上積まれる */
void fadeOne(const std::shared_ptr<TimelineItemModel> &tl, int clipId, bool fromStart, int duration)
{
    auto stack = tl->getClipEffectStackModel(clipId);
    const QString audioId = fromStart ? QStringLiteral("fadein") : QStringLiteral("fadeout");
    const QString videoId = fromStart ? QStringLiteral("fade_from_black") : QStringLiteral("fade_to_black");
    bool exists = stack && (stack->hasFilter(audioId) || stack->hasFilter(videoId));
    if (duration <= 0) {
        if (exists) {
            tl->removeFade(clipId, fromStart);
        }
        return;
    }
    int current = exists ? stack->getFadePosition(fromStart) : 0;
    if (exists && current <= 0) {
        // 長さ 0 で残っているフェードは、いったん消してから付け直す（長さ 0 のままの変更は undo に積まれないため）
        tl->removeFade(clipId, fromStart);
        exists = false;
        current = 0;
    }
    // 新しく付ける時は、エフェクトを足す操作が undo に積まれる。すでにあるフェードは、元の長さを渡すと「フェードの調整」が undo に積まれる
    tl->adjustEffectLength(clipId, audioId, duration, exists ? current : 0);
}

ToolResult fade(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!tl->isClip(clipId) || tl->getClipTrackId(clipId) == -1) {
        return ToolResult::fail(Code::NotFound,
                                QStringLiteral("clip_id=%1 のクリップがタイムラインにありません。timeline_state で clip_id を確かめてください").arg(clipId));
    }
    const QString side = argString(args, QStringLiteral("side"));
    if (side != QLatin1String("in") && side != QLatin1String("out")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("side は \"in\"（フェードイン）か \"out\"（フェードアウト）にしてください"));
    }
    const TimeArg duration = readTime(args, QStringLiteral("duration"));
    if (!duration.valid()) {
        return ToolResult::fail(Code::BadArgument, duration.error);
    }
    if (!duration.present) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("duration（秒。duration_frame でフレーム指定も可）を指定してください。0 でフェードを消します"));
    }
    const bool fromStart = side == QLatin1String("in");
    const int length = tl->getClipPlaytime(clipId);
    const int frames = std::min(duration.frames, length);

    std::vector<int> targets = {clipId};
    if (argBool(args, QStringLiteral("with_partner"), true)) {
        // 映像と音声がグループになっている時は、相方にも同じフェードを付ける
        const int partner = tl->getClipSplitPartner(clipId);
        if (partner > -1 && tl->isClip(partner) && tl->getClipTrackId(partner) != -1) {
            targets.push_back(partner);
        }
    }
    for (int id : targets) {
        fadeOne(tl, id, fromStart, frames);
    }
    QJsonArray clips;
    for (int id : targets) {
        clips.append(fadeState(tl, id));
    }
    QJsonObject data;
    data.insert(QStringLiteral("clips"), clips);
    data.insert(QStringLiteral("side"), side);
    putTime(data, QStringLiteral("duration"), frames);
    return ToolResult::ok(data, frames > 0 ? QStringLiteral("フェード%1を付けました").arg(fromStart ? QStringLiteral("イン") : QStringLiteral("アウト"))
                                           : QStringLiteral("フェード%1を消しました").arg(fromStart ? QStringLiteral("イン") : QStringLiteral("アウト")));
}

// ---- audio_volume ----

ToolResult audioVolume(const QJsonObject &args)
{
    auto tl = currentTimeline();
    if (!hasNumber(args, QStringLiteral("db"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("db（音量。デシベル。0 が元の音量、-6 で半分ほど）を数値で指定してください"));
    }
    const double db = args.value(QStringLiteral("db")).toDouble();
    if (db < -100.0 || db > 50.0) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("db は -100 から 50 の間にしてください"));
    }
    // 映像側のクリップを渡された時は、音声の相方へ付ける
    QJsonObject resolvedArgs = args;
    if (hasNumber(args, QStringLiteral("clip_id"))) {
        const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
        if (tl->isClip(clipId) && tl->getClipTrackId(clipId) != -1 && tl->getClipState(clipId).first == PlaylistState::VideoOnly) {
            const int partner = tl->getClipSplitPartner(clipId);
            if (partner < 0 || !tl->isClip(partner) || tl->getClipTrackId(partner) == -1) {
                return ToolResult::fail(Code::BadArgument, QStringLiteral("このクリップには音声がありません"));
            }
            resolvedArgs.insert(QStringLiteral("clip_id"), partner);
        }
    }
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, resolvedArgs, t, fail)) {
        return fail;
    }
    if (t.kind == QLatin1String("track") && !t.audioTrack) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("音量を変えられるのは音声トラックです。track_list の type=audio の track_id を指定してください"));
    }

    // すでにある音量のエフェクト（トラック・マスターは組み込みのもの）を探し、なければ足す
    std::shared_ptr<EffectItemModel> volume;
    int row = -1;
    const int count = t.stack->rowCount();
    for (int i = 0; i < count; ++i) {
        auto e = effectAt(t, i);
        if (e && e->getAssetId() == QLatin1String("volume")) {
            volume = e;
            row = i;
            break;
        }
    }
    if (!volume) {
        QSet<int> before;
        for (int i = 0; i < count; ++i) {
            if (auto item = t.stack->getEffectStackRow(i)) {
                before.insert(item->getId());
            }
        }
        if (!t.stack->appendEffect(QStringLiteral("volume"), false)) {
            return ToolResult::fail(Code::Failed, QStringLiteral("音量のエフェクトを付けられませんでした"));
        }
        const int after = t.stack->rowCount();
        for (int i = 0; i < after; ++i) {
            auto item = t.stack->getEffectStackRow(i);
            if (item && !before.contains(item->getId())) {
                volume = std::dynamic_pointer_cast<EffectItemModel>(item);
                row = i;
            }
        }
        if (!volume) {
            return ToolResult::fail(Code::Failed, QStringLiteral("付けた音量のエフェクトを一覧から見つけられませんでした"));
        }
    }
    if (!setParam(volume, QStringLiteral("level"), QString::number(db, 'g', 10), fail)) {
        return fail;
    }
    QJsonObject data;
    data.insert(QStringLiteral("target"), t.kind);
    if (t.id >= 0) {
        data.insert(t.kind == QLatin1String("clip") ? QStringLiteral("clip_id") : QStringLiteral("track_id"), t.id);
    }
    data.insert(QStringLiteral("db"), db);
    data.insert(QStringLiteral("effect"), effectJson(row, volume, true));
    return ToolResult::ok(data, QStringLiteral("音量を %1 dB にしました").arg(db));
}

QJsonObject targetProps()
{
    return {{QStringLiteral("clip_id"), Schema::integer(QStringLiteral("クリップへ（timeline_state の clip_id）"))},
            {QStringLiteral("track_id"), Schema::integer(QStringLiteral("トラックへ（track_list の track_id）"))},
            {QStringLiteral("master"), Schema::boolean(QStringLiteral("true でマスター（全体）へ"))}};
}

QJsonObject merge(QJsonObject a, const QJsonObject &b)
{
    for (auto it = b.begin(); it != b.end(); ++it) {
        a.insert(it.key(), it.value());
    }
    return a;
}

} // namespace

void registerEffectTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("effect_available");
        d.description = QStringLiteral("付けられるエフェクトの一覧（effect_id・名前・種類・説明）。query で名前・説明を検索できる");
        d.inputSchema =
            Schema::object({{QStringLiteral("query"), Schema::str(QStringLiteral("絞り込みの語（effect_id・名前・説明に含まれるもの）"))},
                            {QStringLiteral("type"), Schema::enumStr({QStringLiteral("video"), QStringLiteral("audio")}, QStringLiteral("種類で絞る"))},
                            {QStringLiteral("limit"), Schema::integer(QStringLiteral("返す最大件数。省略は 100"))}});
        d.readOnly = true;
        d.needsProject = false;
        d.sync = effectAvailable;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_add");
        d.description = QStringLiteral("エフェクトを、クリップ・トラック・マスターのどれかに付ける。params "
                                       "で付けると同時にパラメーターを決められる。映像のエフェクトは映像、音声のエフェクトは音声のクリップ・トラックへ");
        d.inputSchema =
            Schema::object(merge(targetProps(), {{QStringLiteral("effect_id"), Schema::str(QStringLiteral("effect_available の effect_id"))},
                                                 {QStringLiteral("params"), Schema::any(QStringLiteral("パラメーター名 → 値。名前は effect_list で分かる"))}}),
                           {QStringLiteral("effect_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("エフェクトを付ける");
        d.sync = effectAdd;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_set");
        d.description = QStringLiteral("付いているエフェクトのパラメーターを変える。数値は動かない 1 つの値になる（動くパラメーターは 0 フレーム目の 1 "
                                       "点）。キーフレームは \"0=0;50=1\" のような文字列で渡せる");
        d.inputSchema = Schema::object(merge(targetProps(), {{QStringLiteral("index"), Schema::integer(QStringLiteral("effect_list の index"))},
                                                             {QStringLiteral("params"), Schema::any(QStringLiteral("パラメーター名 → 値"))}}),
                                       {QStringLiteral("index"), QStringLiteral("params")});
        d.edits = true;
        d.undoTitle = QStringLiteral("エフェクトのパラメーターを変える");
        d.sync = effectSet;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_list");
        d.description = QStringLiteral("クリップ・トラック・マスターに付いているエフェクトの一覧（index・effect_id・有効か・パラメーターと現在値）");
        d.inputSchema = Schema::object(merge(targetProps(), {{QStringLiteral("params"), Schema::boolean(QStringLiteral("パラメーターも返す。省略は true"))}}));
        d.readOnly = true;
        d.sync = effectList;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_remove");
        d.description = QStringLiteral("付いているエフェクトを 1 つ消す。組み込みのエフェクト（トラックの音量など）は消せない");
        d.inputSchema = Schema::object(merge(targetProps(), {{QStringLiteral("index"), Schema::integer(QStringLiteral("effect_list の index"))}}),
                                       {QStringLiteral("index")});
        d.edits = true;
        d.undoTitle = QStringLiteral("エフェクトを消す");
        d.sync = effectRemove;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("fade");
        d.description = QStringLiteral("クリップの頭のフェードイン・終わりのフェードアウトを付ける・変える・消す（映像は黒から・黒へ、音声は音量）。映像と音声"
                                       "がグループの時は相方にも付く。duration=0 で消す");
        d.inputSchema =
            Schema::object({{QStringLiteral("clip_id"), Schema::integer(QStringLiteral("timeline_state の clip_id"))},
                            {QStringLiteral("side"), Schema::enumStr({QStringLiteral("in"), QStringLiteral("out")}, QStringLiteral("in は頭、out は終わり"))},
                            {QStringLiteral("duration"),
                             Schema::num(QStringLiteral("フェードの長さ（秒。duration_frame も可）。クリップより長い時はクリップの長さになる。0 で消す"))},
                            {QStringLiteral("with_partner"), Schema::boolean(QStringLiteral("映像と音声の相方にも付ける。省略は true"))}},
                           {QStringLiteral("clip_id"), QStringLiteral("side"), QStringLiteral("duration")});
        d.edits = true;
        d.undoTitle = QStringLiteral("フェードを変える");
        d.sync = fade;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("audio_volume");
        d.description =
            QStringLiteral("音量をデシベルで決める。クリップ（音声側。映像側の clip_id を渡すと相方の音声へ）・音声トラック・マスターのどれか。0 が元の音量");
        d.inputSchema = Schema::object(
            merge(targetProps(), {{QStringLiteral("db"), Schema::num(QStringLiteral("音量（dB）。-100 から 50。0 が元の音量、-6 で約半分、-100 でほぼ無音"))}}),
            {QStringLiteral("db")});
        d.edits = true;
        d.undoTitle = QStringLiteral("音量を変える");
        d.sync = audioVolume;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
