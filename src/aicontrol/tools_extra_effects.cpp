/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * エフェクトのツール:
 * effect_catalog / effect_keyframes / effect_move / effect_enable / effect_copy / effect_save_custom / effect_track_motion / audio_pan
 */

#include "toolhelpers.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "definitions.h"
#include "effects/effectlist/view/effectlistwidget.hpp"
#include "effects/effectsrepository.hpp"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "jobs/filtertask.h"
#include "jobs/taskmanager.h"
#include "kdenlivesettings.h"
#include "mainwindow.h"
#include "undohelper.hpp"
#include "utils/qstringutils.h"

#include <QDir>
#include <QDomDocument>
#include <QDomElement>
#include <QDomNodeList>
#include <QFile>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_map>
#include <vector>

namespace AiControl {

namespace {

using namespace H;

/** エフェクトを足す・読む・動かす相手。クリップ・トラック・マスターのどれか */
struct Target
{
    std::shared_ptr<EffectStackModel> stack;
    QString kind; // clip / track / master
    int id{-1};
    bool videoOnlyClip{false};
    bool audioOnlyClip{false};
    bool audioTrack{false};
    PlaylistState::ClipState state{PlaylistState::Disabled};
};

QJsonObject targetProps()
{
    QJsonObject props;
    props.insert(QStringLiteral("clip_id"), Schema::integer(QStringLiteral("エフェクトを持つクリップの clip_id")));
    props.insert(QStringLiteral("track_id"), Schema::integer(QStringLiteral("エフェクトを持つトラックの track_id")));
    props.insert(QStringLiteral("master"), Schema::boolean(QStringLiteral("true でマスター（全体）のエフェクト")));
    return props;
}

bool resolveTarget(const std::shared_ptr<TimelineItemModel> &tl, const QJsonObject &args, Target &t, ToolResult &fail)
{
    const bool hasClip = hasInt(args, QStringLiteral("clip_id"));
    const bool hasTrack = hasInt(args, QStringLiteral("track_id"));
    const bool master = argBool(args, QStringLiteral("master"), false);
    const int count = (hasClip ? 1 : 0) + (hasTrack ? 1 : 0) + (master ? 1 : 0);
    if (count != 1) {
        fail = ToolResult::fail(Code::BadArgument,
                                QStringLiteral("clip_id（クリップ）・track_id（トラック）・master=true（マスター）のどれか 1 つだけを指定してください"));
        return false;
    }
    if (hasClip) {
        const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
        if (!isPlacedClip(tl, clipId)) {
            fail = clipNotFound(clipId);
            return false;
        }
        t.kind = QStringLiteral("clip");
        t.id = clipId;
        t.stack = tl->getClipEffectStackModel(clipId);
        t.state = tl->getClipState(clipId).first;
        t.videoOnlyClip = t.state == PlaylistState::VideoOnly;
        t.audioOnlyClip = t.state == PlaylistState::AudioOnly;
    } else if (hasTrack) {
        const int trackId = argInt(args, QStringLiteral("track_id"), -1);
        if (!trackExists(tl, trackId) || tl->isSubtitleTrack(trackId)) {
            fail = trackNotFound(trackId);
            return false;
        }
        t.kind = QStringLiteral("track");
        t.id = trackId;
        t.audioTrack = tl->isAudioTrack(trackId);
        t.state = t.audioTrack ? PlaylistState::AudioOnly : PlaylistState::VideoOnly;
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

QJsonObject effectBrief(int row, const std::shared_ptr<EffectItemModel> &effect, bool withParams)
{
    QJsonObject e;
    e.insert(QStringLiteral("index"), row);
    const QString id = effect->getAssetId();
    e.insert(QStringLiteral("effect_id"), id);
    e.insert(QStringLiteral("name"), EffectsRepository::get()->getName(id));
    e.insert(QStringLiteral("enabled"), effect->isAssetEnabled());
    e.insert(QStringLiteral("selected"), effect->isActive());
    e.insert(QStringLiteral("built_in"), effect->isBuiltIn());
    if (withParams) {
        e.insert(QStringLiteral("params"), assetParamsJson(effect));
    }
    return e;
}

QJsonArray stackJson(const Target &t)
{
    QJsonArray list;
    const int count = t.stack->rowCount();
    for (int i = 0; i < count; ++i) {
        if (auto e = effectAt(t, i)) {
            list.append(effectBrief(i, e, false));
        }
    }
    return list;
}

bool needIndex(const QJsonObject &args, const Target &t, int &index, std::shared_ptr<EffectItemModel> &effect, ToolResult &fail)
{
    if (!hasInt(args, QStringLiteral("index"))) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("index（effect_list の index）を指定してください"));
        return false;
    }
    index = argInt(args, QStringLiteral("index"), -1);
    effect = effectAt(t, index);
    if (!effect) {
        fail = effectNotFound(index, t.stack->rowCount());
        return false;
    }
    return true;
}

// ---- effect_catalog ----

QJsonObject catalogParams(const QString &id)
{
    // パラメーターの定義は、エフェクトの定義ファイル（xml）の parameter 要素から読む
    QJsonObject out;
    QJsonArray params;
    const QDomElement xml = EffectsRepository::get()->getXml(id);
    const QDomNodeList nodes = xml.elementsByTagName(QStringLiteral("parameter"));
    for (int i = 0; i < nodes.count(); ++i) {
        const QDomElement e = nodes.item(i).toElement();
        const QString type = e.attribute(QStringLiteral("type"));
        if (type == QLatin1String("hidden") || type == QLatin1String("filterjob") || type == QLatin1String("fixed")) {
            continue;
        }
        QJsonObject p;
        p.insert(QStringLiteral("name"), e.attribute(QStringLiteral("name")));
        p.insert(QStringLiteral("label"), e.firstChildElement(QStringLiteral("name")).text());
        p.insert(QStringLiteral("type"), type);
        const QStringList attrs = {QStringLiteral("default"), QStringLiteral("min"),    QStringLiteral("max"),
                                   QStringLiteral("factor"),  QStringLiteral("suffix"), QStringLiteral("paramlist")};
        for (const QString &a : attrs) {
            if (e.hasAttribute(a)) {
                p.insert(a, e.attribute(a));
            }
        }
        const QString display = e.firstChildElement(QStringLiteral("paramlistdisplay")).text();
        if (!display.isEmpty()) {
            p.insert(QStringLiteral("paramlistdisplay"), display);
        }
        const QString comment = e.firstChildElement(QStringLiteral("comment")).text();
        if (!comment.isEmpty()) {
            p.insert(QStringLiteral("comment"), comment);
        }
        params.append(p);
    }
    out.insert(QStringLiteral("params"), params);
    return out;
}

ToolResult effectCatalog(const QJsonObject &args)
{
    auto &repo = EffectsRepository::get();
    const QString effectId = argString(args, QStringLiteral("effect_id"));
    if (!effectId.isEmpty()) {
        if (!repo->exists(effectId)) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("effect_id=%1 のエフェクトがありません。query で探してください").arg(effectId));
        }
        QJsonObject e;
        e.insert(QStringLiteral("effect_id"), effectId);
        e.insert(QStringLiteral("name"), repo->getName(effectId));
        e.insert(QStringLiteral("type"), repo->isAudioEffect(effectId) ? QStringLiteral("audio") : QStringLiteral("video"));
        e.insert(QStringLiteral("description"), repo->getDescription(effectId));
        e.insert(QStringLiteral("unique"), repo->isUnique(effectId));
        e = merge(e, catalogParams(effectId));
        QJsonObject data;
        data.insert(QStringLiteral("effect"), e);
        return ToolResult::ok(data);
    }
    const QString query = argString(args, QStringLiteral("query")).trimmed();
    const QString type = argString(args, QStringLiteral("type"));
    if (!type.isEmpty() && type != QLatin1String("video") && type != QLatin1String("audio")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("type は \"video\" か \"audio\" にしてください"));
    }
    const bool withParams = argBool(args, QStringLiteral("params"), false);
    const int limit = std::clamp(argInt(args, QStringLiteral("limit"), 50), 1, 1000);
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
        if (withParams) {
            e = merge(e, catalogParams(id));
        }
        list.append(e);
    }
    QJsonObject data;
    data.insert(QStringLiteral("effects"), list);
    data.insert(QStringLiteral("count"), list.size());
    data.insert(QStringLiteral("total"), total);
    return ToolResult::ok(data,
                          total > list.size()
                              ? QStringLiteral("一致が %1 件あり、先頭の %2 件だけ返しました。query・type・limit で絞ってください").arg(total).arg(list.size())
                              : QString());
}

// ---- effect_keyframes ----

struct Keyframe
{
    int frame{0};
    QString op; // 補間の記号。"" 線形、"|" 離散、"~" 滑らか、"$" 自然な滑らか
    QString value;
};

QString interpolationName(const QString &op)
{
    if (op.isEmpty()) {
        return QStringLiteral("linear");
    }
    if (op == QLatin1String("|")) {
        return QStringLiteral("discrete");
    }
    if (op == QLatin1String("~")) {
        return QStringLiteral("smooth");
    }
    if (op == QLatin1String("$")) {
        return QStringLiteral("smooth_natural");
    }
    return QStringLiteral("other(%1)").arg(op);
}

bool interpolationOp(const QString &name, QString &op)
{
    if (name.isEmpty() || name == QLatin1String("linear")) {
        op = QString();
    } else if (name == QLatin1String("discrete")) {
        op = QStringLiteral("|");
    } else if (name == QLatin1String("smooth")) {
        op = QStringLiteral("~");
    } else if (name == QLatin1String("smooth_natural")) {
        op = QStringLiteral("$");
    } else {
        return false;
    }
    return true;
}

bool parseKeyframes(const QString &text, std::vector<Keyframe> &out, QString &error)
{
    out.clear();
    static const QRegularExpression re(QStringLiteral("^\\s*(-?\\d+)([^=]*)=(.*)$"));
    const QStringList parts = text.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        const QRegularExpressionMatch m = re.match(part);
        if (!m.hasMatch()) {
            error = QStringLiteral("キーフレームの文字列「%1」を読めません。フレーム番号の形式（例 0=1;50=0.5）だけ扱えます").arg(part);
            return false;
        }
        Keyframe k;
        k.frame = m.captured(1).toInt();
        k.op = m.captured(2).trimmed();
        k.value = m.captured(3);
        out.push_back(k);
    }
    std::sort(out.begin(), out.end(), [](const Keyframe &a, const Keyframe &b) { return a.frame < b.frame; });
    return true;
}

QString joinKeyframes(const std::vector<Keyframe> &list)
{
    QStringList parts;
    for (const Keyframe &k : list) {
        parts << QStringLiteral("%1%2=%3").arg(k.frame).arg(k.op, k.value);
    }
    return parts.join(QLatin1Char(';'));
}

QJsonArray keyframesJson(const std::vector<Keyframe> &list)
{
    QJsonArray array;
    for (const Keyframe &k : list) {
        QJsonObject o;
        o.insert(QStringLiteral("frame"), k.frame);
        o.insert(QStringLiteral("value"), k.value);
        o.insert(QStringLiteral("interpolation"), interpolationName(k.op));
        array.append(o);
    }
    return array;
}

ToolResult effectKeyframes(const QJsonObject &args)
{
    auto tl = timeline();
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, args, t, fail)) {
        return fail;
    }
    int index = -1;
    std::shared_ptr<EffectItemModel> effect;
    if (!needIndex(args, t, index, effect, fail)) {
        return fail;
    }
    const QString param = argString(args, QStringLiteral("param"));
    const QModelIndex ix = effect->getParamIndexFromName(param);
    if (param.isEmpty() || !ix.isValid()) {
        QStringList names;
        for (int r = 0; r < effect->rowCount(); ++r) {
            const QModelIndex rix = effect->index(r, 0);
            if (AssetParameterModel::isAnimated(effect->data(rix, AssetParameterModel::TypeRole).value<ParamType>())) {
                names << effect->data(rix, AssetParameterModel::NameRole).toString();
            }
        }
        return ToolResult::fail(
            Code::NotFound,
            QStringLiteral("param=「%1」のパラメーターがありません。キーフレームを打てるのは: %2").arg(param, names.join(QStringLiteral("、"))));
    }
    const ParamType type = effect->data(ix, AssetParameterModel::TypeRole).value<ParamType>();
    if (!AssetParameterModel::isAnimated(type)) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("「%1」はキーフレームを持てないパラメーターです。effect_set で値を変えてください").arg(param));
    }
    QString action = argString(args, QStringLiteral("action"));
    if (action.isEmpty()) {
        action = QStringLiteral("list");
    }
    std::vector<Keyframe> list;
    QString error;
    if (!parseKeyframes(effect->data(ix, AssetParameterModel::ValueRole).toString(), list, error)) {
        return ToolResult::fail(Code::Failed, error);
    }
    QJsonObject data;
    data.insert(QStringLiteral("param"), param);
    if (action == QLatin1String("list")) {
        data.insert(QStringLiteral("keyframes"), keyframesJson(list));
        data.insert(QStringLiteral("raw"), joinKeyframes(list));
        return ToolResult::ok(data, QStringLiteral("フレームは素材の先頭からの数です（クリップの途中を切ったクリップでも、素材の先頭が 0）"));
    }

    // 入力のキーフレーム
    std::vector<Keyframe> input;
    const QJsonArray given = args.value(QStringLiteral("keyframes")).toArray();
    for (const QJsonValue &v : given) {
        const QJsonObject o = v.toObject();
        if (!hasInt(o, QStringLiteral("frame")) || !o.contains(QStringLiteral("value"))) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("keyframes の各要素に frame（フレーム）と value（値）を指定してください"));
        }
        Keyframe k;
        k.frame = argInt(o, QStringLiteral("frame"), 0);
        k.value = assetValueText(o.value(QStringLiteral("value")));
        if (!interpolationOp(argString(o, QStringLiteral("interpolation")), k.op)) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("interpolation は linear・discrete・smooth・smooth_natural のどれかにしてください"));
        }
        input.push_back(k);
    }
    std::vector<Keyframe> result = list;
    if (action == QLatin1String("set")) {
        if (input.empty()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("action=set には keyframes（1 つ以上）が要ります"));
        }
        result = input;
    } else if (action == QLatin1String("add")) {
        if (input.empty()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("action=add には keyframes が要ります"));
        }
        for (const Keyframe &k : input) {
            auto it = std::find_if(result.begin(), result.end(), [&k](const Keyframe &r) { return r.frame == k.frame; });
            if (it != result.end()) {
                *it = k;
            } else {
                result.push_back(k);
            }
        }
    } else if (action == QLatin1String("remove")) {
        const std::vector<int> frames = readIntArray(args, QStringLiteral("frames"));
        if (frames.empty()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("action=remove には frames（消すキーフレームのフレーム番号の配列）が要ります"));
        }
        for (int f : frames) {
            auto it = std::find_if(result.begin(), result.end(), [f](const Keyframe &r) { return r.frame == f; });
            if (it == result.end()) {
                return ToolResult::fail(Code::NotFound, QStringLiteral("frame=%1 にキーフレームがありません。action=list で位置を確かめてください").arg(f));
            }
            result.erase(it);
        }
        if (result.empty()) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("キーフレームを全部は消せません。最後の 1 つは値を持つので、action=clear で 1 点にしてください"));
        }
    } else if (action == QLatin1String("move")) {
        if (!hasInt(args, QStringLiteral("from_frame")) || !hasInt(args, QStringLiteral("to_frame"))) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("action=move には from_frame と to_frame が要ります"));
        }
        const int from = argInt(args, QStringLiteral("from_frame"), 0);
        const int to = argInt(args, QStringLiteral("to_frame"), 0);
        auto it = std::find_if(result.begin(), result.end(), [from](const Keyframe &r) { return r.frame == from; });
        if (it == result.end()) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("frame=%1 にキーフレームがありません。action=list で位置を確かめてください").arg(from));
        }
        if (from != to && std::any_of(result.begin(), result.end(), [to](const Keyframe &r) { return r.frame == to; })) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("to_frame=%1 には、すでにキーフレームがあります").arg(to));
        }
        it->frame = to;
    } else if (action == QLatin1String("clear")) {
        if (result.empty()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("キーフレームがありません"));
        }
        Keyframe keep = result.front();
        keep.frame = 0;
        keep.op.clear();
        result = {keep};
    } else {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("action は list・set・add・remove・move・clear のどれかにしてください"));
    }
    std::sort(result.begin(), result.end(), [](const Keyframe &a, const Keyframe &b) { return a.frame < b.frame; });
    pCore->pushUndo(new AssetCommand(effect, ix, joinKeyframes(result)));
    data.insert(QStringLiteral("keyframes"), keyframesJson(result));
    data.insert(QStringLiteral("raw"), joinKeyframes(result));
    return ToolResult::ok(data, QStringLiteral("キーフレームを変えました（%1 個）").arg(result.size()));
}

// ---- effect_move / effect_enable ----

ToolResult effectMove(const QJsonObject &args)
{
    auto tl = timeline();
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, args, t, fail)) {
        return fail;
    }
    int index = -1;
    std::shared_ptr<EffectItemModel> effect;
    if (!needIndex(args, t, index, effect, fail)) {
        return fail;
    }
    if (!hasInt(args, QStringLiteral("to_index"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("to_index（動かした後の index）を指定してください"));
    }
    const int to = argInt(args, QStringLiteral("to_index"), -1);
    const int count = t.stack->rowCount();
    if (to < 0 || to >= count) {
        return effectNotFound(to, count);
    }
    if (to == index) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("to_index が今の index と同じです"));
    }
    const QString id = effect->getAssetId();
    t.stack->moveEffect(to > index ? to + 1 : to, effect);
    const auto moved = effectAt(t, to);
    if (!moved || moved->getAssetId() != id) {
        return ToolResult::fail(Code::Failed, QStringLiteral("動かせませんでした。組み込みのエフェクトより前へは動かせません"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("effects"), stackJson(t));
    return ToolResult::ok(data, QStringLiteral("エフェクトを index=%1 へ動かしました").arg(to));
}

ToolResult effectEnable(const QJsonObject &args)
{
    auto tl = timeline();
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, args, t, fail)) {
        return fail;
    }
    if (!args.contains(QStringLiteral("enabled")) || !args.value(QStringLiteral("enabled")).isBool()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("enabled（true で有効、false で無効）を指定してください"));
    }
    const bool enabled = argBool(args, QStringLiteral("enabled"), true);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    int changed = 0;
    if (hasInt(args, QStringLiteral("index"))) {
        int index = -1;
        std::shared_ptr<EffectItemModel> effect;
        if (!needIndex(args, t, index, effect, fail)) {
            return fail;
        }
        effect->markEnabled(enabled, undo, redo, true);
        changed = 1;
    } else {
        const int count = t.stack->rowCount();
        for (int i = 0; i < count; ++i) {
            if (auto e = effectAt(t, i)) {
                e->markEnabled(enabled, undo, redo, true);
                ++changed;
            }
        }
    }
    if (changed == 0) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("エフェクトがありません"));
    }
    pCore->pushUndo(undo, redo, enabled ? QStringLiteral("エフェクトを有効にする") : QStringLiteral("エフェクトを無効にする"));
    QJsonObject data;
    data.insert(QStringLiteral("effects"), stackJson(t));
    return ToolResult::ok(data, QStringLiteral("%1 個のエフェクトを%2にしました").arg(changed).arg(enabled ? QStringLiteral("有効") : QStringLiteral("無効")));
}

// ---- effect_copy ----

ToolResult effectCopy(const QJsonObject &args)
{
    auto tl = timeline();
    Target from;
    Target to;
    ToolResult fail;
    if (!resolveTarget(tl, args.value(QStringLiteral("from")).toObject(), from, fail)) {
        return ToolResult::fail(fail.data.value(QStringLiteral("code")).toString(),
                                QStringLiteral("from: ") + fail.data.value(QStringLiteral("message")).toString());
    }
    if (!resolveTarget(tl, args.value(QStringLiteral("to")).toObject(), to, fail)) {
        return ToolResult::fail(fail.data.value(QStringLiteral("code")).toString(),
                                QStringLiteral("to: ") + fail.data.value(QStringLiteral("message")).toString());
    }
    std::vector<int> rows;
    if (hasInt(args, QStringLiteral("index"))) {
        int index = -1;
        std::shared_ptr<EffectItemModel> effect;
        if (!needIndex(args, from, index, effect, fail)) {
            return fail;
        }
        rows.push_back(index);
    } else {
        // 省略は、組み込みでないエフェクトを全部
        const int count = from.stack->rowCount();
        for (int i = 0; i < count; ++i) {
            if (auto e = effectAt(from, i)) {
                if (!e->isBuiltIn()) {
                    rows.push_back(i);
                }
            }
        }
    }
    if (rows.empty()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("写すエフェクトがありません"));
    }
    if (from.stack == to.stack) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("写し元と写し先が同じです。同じクリップへは写せません"));
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    int copied = 0;
    for (int row : rows) {
        auto source = from.stack->getEffectStackRow(row);
        if (source && to.stack->copyEffectWithUndo(source, to.state, undo, redo)) {
            ++copied;
        }
    }
    if (copied == 0) {
        undo();
        return ToolResult::fail(Code::Failed, QStringLiteral("写せませんでした。映像のエフェクトは映像側、音声のエフェクトは音声側にだけ写せます"));
    }
    pCore->pushUndo(undo, redo, QStringLiteral("エフェクトを写す"));
    QJsonObject data;
    data.insert(QStringLiteral("copied"), copied);
    data.insert(QStringLiteral("requested"), int(rows.size()));
    data.insert(QStringLiteral("effects"), stackJson(to));
    return ToolResult::ok(
        data, copied < int(rows.size())
                  ? QStringLiteral("%1 個のうち %2 個を写しました。写せなかったものは種類（映像・音声）が合わないものです").arg(rows.size()).arg(copied)
                  : QStringLiteral("%1 個のエフェクトを写しました").arg(copied));
}

// ---- effect_save_custom ----

ToolResult effectSaveCustom(const QJsonObject &args)
{
    auto tl = timeline();
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, args, t, fail)) {
        return fail;
    }
    int index = -1;
    std::shared_ptr<EffectItemModel> effect;
    if (!needIndex(args, t, index, effect, fail)) {
        return fail;
    }
    const QString name = argString(args, QStringLiteral("name")).simplified();
    if (name.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("name（保存する名前）を指定してください"));
    }
    const QString description = argString(args, QStringLiteral("description"));
    const bool overwrite = argBool(args, QStringLiteral("overwrite"), false);
    const QString fileName = QStringUtils::getCleanFileName(name);
    QDir dir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/effects/"));
    if (!dir.exists()) {
        dir.mkpath(QStringLiteral("."));
    }
    const bool fileExists = dir.exists(fileName + QStringLiteral(".xml"));
    if ((fileExists || EffectsRepository::get()->exists(name)) && !overwrite) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」はすでにあります。上書きするなら overwrite=true にしてください").arg(name));
    }

    QDomDocument doc;
    const QString effectId = effect->getAssetId();
    QDomElement xml = EffectsRepository::get()->getXml(effectId);
    const QVector<QPair<QString, QVariant>> currentValues = effect->getAllParameters();
    QMap<QString, QString> values;
    for (const auto &param : currentValues) {
        values.insert(param.first, param.second.toString());
    }
    QDomNodeList params = xml.elementsByTagName(QStringLiteral("parameter"));
    for (int i = 0; i < params.count(); ++i) {
        QDomElement p = params.item(i).toElement();
        const QString paramName = p.attribute(QStringLiteral("name"));
        const QString paramType = p.attribute(QStringLiteral("type"));
        if (paramType == QLatin1String("fixed") || !values.contains(paramName)) {
            continue;
        }
        if (paramType == QLatin1String("multiswitch")) {
            p.setAttribute(QStringLiteral("value"), effect->getParamFromName(paramName).toString());
            continue;
        }
        p.setAttribute(QStringLiteral("value"), values.value(paramName));
    }
    doc.appendChild(doc.importNode(xml, true));
    xml = doc.firstChild().toElement();
    xml.removeAttribute(QStringLiteral("kdenlive_ix"));
    QString namedId = name;
    const QString sourceId = xml.attribute(QStringLiteral("id"));
    if (sourceId.startsWith(QStringLiteral("fade_to_"))) {
        namedId.prepend(QStringLiteral("fade_to_"));
    } else if (sourceId.startsWith(QStringLiteral("fade_from_"))) {
        namedId.prepend(QStringLiteral("fade_from_"));
    }
    if (sourceId.startsWith(QStringLiteral("fadein"))) {
        namedId.prepend(QStringLiteral("fadein_"));
    }
    if (sourceId.startsWith(QStringLiteral("fadeout"))) {
        namedId.prepend(QStringLiteral("fadeout_"));
    }
    xml.setAttribute(QStringLiteral("id"), namedId);
    if (effect->isBuiltIn()) {
        xml.setAttribute(QStringLiteral("buildtin"), QStringLiteral("1"));
    }
    xml.setAttribute(QStringLiteral("type"), effect->isAudio() ? QStringLiteral("customAudio") : QStringLiteral("customVideo"));
    QDomElement nameElement = xml.firstChildElement(QStringLiteral("name"));
    xml.removeChild(nameElement);
    nameElement = doc.createElement(QStringLiteral("name"));
    nameElement.appendChild(doc.createTextNode(name));
    xml.insertBefore(nameElement, QDomNode());
    QDomElement props = xml.firstChildElement(QStringLiteral("properties"));
    props.setAttribute(QStringLiteral("id"), name);
    props.setAttribute(QStringLiteral("type"), QStringLiteral("custom"));
    if (!description.trimmed().isEmpty()) {
        QDomElement root = doc.documentElement();
        QDomElement old = root.firstChildElement(QStringLiteral("description"));
        QDomElement fresh = doc.createElement(QStringLiteral("description"));
        fresh.appendChild(doc.createTextNode(description));
        if (old.isNull()) {
            root.appendChild(fresh);
        } else {
            root.replaceChild(fresh, old);
        }
    }
    const QString path = dir.absoluteFilePath(fileName + QStringLiteral(".xml"));
    QFile file(path);
    if (!file.open(QFile::WriteOnly | QFile::Truncate)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("ファイルへ書けませんでした: %1").arg(path));
    }
    QTextStream out(&file);
    out << doc.toString();
    file.close();

    // エフェクトの一覧へ入れる（画面の一覧があれば一覧も更新する）
    if (auto *list = pCore->window() ? pCore->window()->findChild<EffectListWidget *>() : nullptr) {
        list->reloadCustomEffect(path);
    } else {
        EffectsRepository::get()->reloadCustom(path);
    }
    QJsonObject data;
    data.insert(QStringLiteral("effect_id"), namedId);
    data.insert(QStringLiteral("name"), name);
    data.insert(QStringLiteral("path"), path);
    data.insert(QStringLiteral("overwritten"), fileExists);
    return ToolResult::ok(data, QStringLiteral("自作エフェクト「%1」を保存しました。effect_add の effect_id=%2 で使えます").arg(name, namedId));
}

// ---- audio_pan ----

ToolResult audioPan(const QJsonObject &args)
{
    auto tl = timeline();
    QJsonObject resolved = args;
    if (hasInt(args, QStringLiteral("clip_id"))) {
        const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
        if (isPlacedClip(tl, clipId) && tl->getClipState(clipId).first == PlaylistState::VideoOnly) {
            const int partner = tl->getClipSplitPartner(clipId);
            if (partner < 0 || !isPlacedClip(tl, partner)) {
                return ToolResult::fail(Code::BadArgument, QStringLiteral("このクリップには音声がありません"));
            }
            resolved.insert(QStringLiteral("clip_id"), partner);
        }
    }
    Target t;
    ToolResult fail;
    if (!resolveTarget(tl, resolved, t, fail)) {
        return fail;
    }
    if ((t.kind == QLatin1String("clip") && t.videoOnlyClip) || (t.kind == QLatin1String("track") && !t.audioTrack)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("パンは音声のクリップ・音声トラックに付けます"));
    }
    if (!args.value(QStringLiteral("pan")).isDouble()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("pan（-1.0 が左いっぱい、0 が中央、1.0 が右いっぱい）を数値で指定してください"));
    }
    const double pan = args.value(QStringLiteral("pan")).toDouble();
    if (pan < -1.0 || pan > 1.0) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("pan は -1.0 から 1.0 にしてください"));
    }
    QString mode = argString(args, QStringLiteral("mode"));
    if (mode.isEmpty()) {
        mode = QStringLiteral("pan");
    }
    if (mode != QLatin1String("pan") && mode != QLatin1String("balance")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("mode は pan（片方の声を左右へ振る）か balance（左右の音量の釣り合い）にしてください"));
    }
    const QString effectId = mode == QLatin1String("pan") ? QStringLiteral("audiopan") : QStringLiteral("audiobalance");
    const QString paramName = mode == QLatin1String("pan") ? QStringLiteral("start") : QStringLiteral("split");
    if (!EffectsRepository::get()->exists(effectId)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("エフェクト %1 がありません").arg(effectId));
    }
    // すでにあるものを使い、無ければ足す
    std::shared_ptr<EffectItemModel> effect;
    int row = -1;
    const int count = t.stack->rowCount();
    QSet<int> before;
    for (int i = 0; i < count; ++i) {
        auto e = effectAt(t, i);
        if (e) {
            before.insert(e->getId());
            if (!effect && e->getAssetId() == effectId) {
                effect = e;
                row = i;
            }
        }
    }
    if (!effect) {
        if (!t.stack->appendEffect(effectId, false)) {
            return ToolResult::fail(Code::Failed, QStringLiteral("パンのエフェクトを付けられませんでした"));
        }
        const int after = t.stack->rowCount();
        for (int i = 0; i < after; ++i) {
            auto e = effectAt(t, i);
            if (e && !before.contains(e->getId())) {
                effect = e;
                row = i;
            }
        }
        if (!effect) {
            return ToolResult::fail(Code::Failed, QStringLiteral("付けたエフェクトを一覧から見つけられませんでした"));
        }
    }
    if (mode == QLatin1String("pan")) {
        // channel=0（左）の位置を 0..1 で振る。0.5 が中央
        if (!setAssetParam(effect, QStringLiteral("channel"), QStringLiteral("0"), fail)) {
            return fail;
        }
    }
    if (!setAssetParam(effect, paramName, QString::number((pan + 1.0) / 2.0, 'g', 6), fail)) {
        return fail;
    }
    QJsonObject data;
    data.insert(QStringLiteral("effect"), effectBrief(row, effect, true));
    data.insert(QStringLiteral("target"), t.kind);
    if (t.id >= 0) {
        data.insert(t.kind == QLatin1String("clip") ? QStringLiteral("clip_id") : QStringLiteral("track_id"), t.id);
    }
    return ToolResult::ok(data, QStringLiteral("パンを %1 にしました（-1 が左、1 が右）").arg(pan));
}

// ---- effect_track_motion ----

void effectTrackMotion(const QJsonObject &args, ToolReply reply)
{
    auto tl = timeline();
    if (!tl) {
        reply(ToolResult::fail(Code::NoProject, QStringLiteral("プロジェクトが開かれていません")));
        return;
    }
    if (!EffectsRepository::get()->exists(QStringLiteral("opencv.tracker"))) {
        reply(ToolResult::fail(Code::NotReady,
                               QStringLiteral("モーショントラッカー（opencv.tracker）がこの Kdenlive の MLT にありません。OpenCV つきの MLT が要ります")));
        return;
    }
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, clipId)) {
        reply(clipNotFound(clipId));
        return;
    }
    if (tl->getClipState(clipId).first == PlaylistState::AudioOnly) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("追跡は映像のクリップにだけできます。映像側のクリップの clip_id を指定してください")));
        return;
    }
    // 追う四角（ピクセル。画面の左上が 0,0）
    QString rect;
    if (args.value(QStringLiteral("rect")).isArray()) {
        const QJsonArray a = args.value(QStringLiteral("rect")).toArray();
        if (a.size() != 4) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("rect は [x, y, 幅, 高さ]（ピクセル）の 4 つの数にしてください")));
            return;
        }
        rect = QStringLiteral("%1 %2 %3 %4").arg(int(a[0].toDouble())).arg(int(a[1].toDouble())).arg(int(a[2].toDouble())).arg(int(a[3].toDouble()));
    } else {
        rect = argString(args, QStringLiteral("rect")).simplified();
    }
    if (rect.isEmpty() || rect.split(QLatin1Char(' ')).size() != 4) {
        reply(ToolResult::fail(Code::BadArgument,
                               QStringLiteral("rect（追いかける四角。[x, y, 幅, 高さ] のピクセル）を指定してください。frame_get などで見た画面の座標です")));
        return;
    }
    QString algo = argString(args, QStringLiteral("algo"));
    if (algo.isEmpty()) {
        algo = QStringLiteral("KCF");
    }
    Target t;
    ToolResult fail;
    QJsonObject targetArgs;
    targetArgs.insert(QStringLiteral("clip_id"), clipId);
    if (!resolveTarget(tl, targetArgs, t, fail)) {
        reply(fail);
        return;
    }
    // 追跡のエフェクトを、あれば使い、無ければ足す
    std::shared_ptr<EffectItemModel> effect;
    const int count = t.stack->rowCount();
    QSet<int> before;
    for (int i = 0; i < count; ++i) {
        auto e = effectAt(t, i);
        if (e) {
            before.insert(e->getId());
            if (!effect && e->getAssetId() == QLatin1String("opencv.tracker")) {
                effect = e;
            }
        }
    }
    UndoMacro macro(QStringLiteral("モーショントラッキング"));
    if (!effect) {
        if (!t.stack->appendEffect(QStringLiteral("opencv.tracker"), false)) {
            reply(ToolResult::fail(Code::Failed, QStringLiteral("追跡のエフェクトを付けられませんでした")));
            return;
        }
        for (int i = 0; i < t.stack->rowCount(); ++i) {
            auto e = effectAt(t, i);
            if (e && !before.contains(e->getId())) {
                effect = e;
            }
        }
    }
    if (!effect) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("付けたエフェクトを一覧から見つけられませんでした")));
        return;
    }
    QJsonObject params;
    params.insert(QStringLiteral("algo"), algo);
    if (hasInt(args, QStringLiteral("steps"))) {
        params.insert(QStringLiteral("steps"), argInt(args, QStringLiteral("steps"), 5));
    }
    if (!applyAssetParams(effect, params, fail)) {
        reply(fail);
        return;
    }
    // 解析の引数は、エフェクトの画面のボタンと同じ組み立てにする
    const QModelIndex jobIx = effect->getParamIndexFromName(QStringLiteral("filterjob"));
    if (!jobIx.isValid()) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("追跡の解析の定義（filterjob）を読めませんでした")));
        return;
    }
    const QVariantList filterData = effect->data(jobIx, AssetParameterModel::FilterJobParamsRole).toList();
    const QStringList addedParams = effect->data(jobIx, AssetParameterModel::FilterParamsRole).toString().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const QStringList consumerParams =
        effect->data(jobIx, AssetParameterModel::FilterConsumerParamsRole).toString().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    std::unordered_map<QString, QString> fData;
    for (const QVariant &job : filterData) {
        const QStringList d = job.toStringList();
        if (d.size() == 2) {
            fData.insert({d.at(0), d.at(1)});
        }
    }
    std::unordered_map<QString, QVariant> fParams;
    for (const auto &param : effect->getAllParameters()) {
        if (param.first != QLatin1String("results") && param.first != QLatin1String("rect")) {
            fParams.insert({param.first, param.second});
        }
    }
    fParams.insert({QStringLiteral("rect"), rect});
    for (const QString &p : addedParams) {
        if (p.contains(QLatin1Char('='))) {
            fParams.insert({p.section(QLatin1Char('='), 0, 0), p.section(QLatin1Char('='), 1)});
        }
    }
    const ObjectId owner = effect->getOwnerId();
    const int in = pCore->getItemIn(owner);
    const int out = in + pCore->getItemDuration(owner);
    const QString binId = pCore->getTimelineClipBinId(owner);
    const int timeoutMs = qBound(1, argInt(args, QStringLiteral("timeout_seconds"), 600), 3600) * 1000;
    std::weak_ptr<AssetParameterModel> weak = effect;
    macro.commit(); // エフェクトを付けて値を決めるところまでが undo の 1 回。解析の結果の書き込みは、画面のボタンと同じく undo に積まれない
    FilterTask::start(owner, binId, weak, QStringLiteral("opencv.tracker"), in, out, fParams, fData, consumerParams, pCore.get());

    auto done = std::make_shared<bool>(false);
    auto *context = new QObject;
    auto finish = [done, context, reply, weak, clipId, owner](bool timedOut) {
        if (*done) {
            return;
        }
        *done = true;
        context->deleteLater();
        QTimer::singleShot(0, [weak, reply, clipId, timedOut]() {
            QJsonObject data;
            data.insert(QStringLiteral("clip_id"), clipId);
            data.insert(QStringLiteral("timed_out"), timedOut);
            if (auto model = weak.lock()) {
                std::vector<Keyframe> list;
                QString error;
                const QString results = model->getParamFromName(QStringLiteral("results")).toString();
                if (parseKeyframes(results, list, error)) {
                    data.insert(QStringLiteral("keyframes"), int(list.size()));
                    if (list.size() > 1) {
                        data.insert(QStringLiteral("first"), QStringLiteral("%1=%2").arg(list.front().frame).arg(list.front().value));
                        data.insert(QStringLiteral("last"), QStringLiteral("%1=%2").arg(list.back().frame).arg(list.back().value));
                    }
                }
                if (timedOut) {
                    reply(ToolResult::ok(
                        data,
                        QStringLiteral(
                            "待つ上限の時間になりました。解析はまだ実行中です。media_job_wait ではなく、もう一度 effect_list で results を確かめてください")));
                } else if (data.value(QStringLiteral("keyframes")).toInt() > 1) {
                    reply(ToolResult::ok(
                        data,
                        QStringLiteral("追跡が終わりました。エフェクトの results に動きのキーフレームが入っています。ぼかし・図形の位置もこれに従います")));
                } else {
                    reply(ToolResult::fail(
                        Code::Failed, QStringLiteral("追跡の結果が入りませんでした。追いかける四角が画面の外・小さすぎる、または別の algo を試してください")));
                }
            } else {
                reply(ToolResult::fail(Code::Failed, QStringLiteral("エフェクトが消えました")));
            }
        });
    };
    auto pendingNow = [owner]() { return pCore->taskManager.hasPendingJob(owner); };
    if (!pendingNow()) {
        finish(false);
        return;
    }
    // jobCount は TaskManager が書き込みロックを持ったまま送るので、ここで hasPendingJob（読みロック）を呼ぶと自分で自分を待って固まる。次のイベントへ回す
    QObject::connect(&pCore->taskManager, &TaskManager::jobCount, context, [pendingNow, finish, context](int) {
        QTimer::singleShot(0, context, [pendingNow, finish]() {
            if (!pendingNow()) {
                finish(false);
            }
        });
    });
    QTimer::singleShot(timeoutMs, context, [finish]() { finish(true); });
}

} // namespace

void registerExtraEffectTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("effect_catalog");
        d.description =
            QStringLiteral("エフェクトの一覧を、パラメーターの定義（名前・種類・既定値・範囲・選択肢）つきで返す。effect_id を渡すとその 1 件の定義を全部返す。"
                           "params=true で一覧にも定義を付ける。値を変える時は effect_set、時間で動かす時は effect_keyframes");
        d.inputSchema =
            Schema::object({{QStringLiteral("effect_id"), Schema::str(QStringLiteral("1 件の完全な定義を見たい effect_id"))},
                            {QStringLiteral("query"), Schema::str(QStringLiteral("effect_id・名前・説明に含まれる語で絞る"))},
                            {QStringLiteral("type"), Schema::enumStr({QStringLiteral("video"), QStringLiteral("audio")}, QStringLiteral("映像か音声で絞る"))},
                            {QStringLiteral("params"), Schema::boolean(QStringLiteral("一覧にもパラメーターの定義を付ける。省略は false"))},
                            {QStringLiteral("limit"), Schema::integer(QStringLiteral("返す最大件数。省略は 50"))}},
                           {});
        d.readOnly = true;
        d.needsProject = false;
        d.sync = effectCatalog;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_keyframes");
        d.description = QStringLiteral(
            "エフェクトのパラメーターのキーフレームを読む・打つ・動かす・消す。action は list・set（全部置き換え）・add（足す・同じフレームは上書き）・"
            "remove（frames で指定）・move（from_frame → to_frame）・clear（1 点に戻す）。frame "
            "は素材の先頭からのフレーム数（クリップの頭を切っていても、素材の先頭が 0）。"
            "interpolation は linear・discrete・smooth・smooth_natural。値が矩形の時は \"x y 幅 高さ 不透明度\" の文字列");
        d.inputSchema = Schema::object(
            merge(
                targetProps(),
                {{QStringLiteral("index"), Schema::integer(QStringLiteral("effect_list の index"))},
                 {QStringLiteral("param"), Schema::str(QStringLiteral("パラメーター名（動かせるもの）"))},
                 {QStringLiteral("action"), Schema::enumStr({QStringLiteral("list"), QStringLiteral("set"), QStringLiteral("add"), QStringLiteral("remove"),
                                                             QStringLiteral("move"), QStringLiteral("clear")},
                                                            QStringLiteral("操作。省略は list"))},
                 {QStringLiteral("keyframes"),
                  Schema::array(Schema::object({{QStringLiteral("frame"), Schema::integer(QStringLiteral("素材の先頭からのフレーム"))},
                                                {QStringLiteral("value"), Schema::any(QStringLiteral("値（数値か文字列）"))},
                                                {QStringLiteral("interpolation"), Schema::enumStr({QStringLiteral("linear"), QStringLiteral("discrete"),
                                                                                                   QStringLiteral("smooth"), QStringLiteral("smooth_natural")},
                                                                                                  QStringLiteral("補間。省略は linear"))}},
                                               {QStringLiteral("frame"), QStringLiteral("value")}),
                                QStringLiteral("set・add で打つキーフレーム"))},
                 {QStringLiteral("frames"), Schema::array(Schema::integer(QStringLiteral("frame")), QStringLiteral("remove で消すキーフレームのフレーム番号"))},
                 {QStringLiteral("from_frame"), Schema::integer(QStringLiteral("move で動かすキーフレームのフレーム"))},
                 {QStringLiteral("to_frame"), Schema::integer(QStringLiteral("move の動かし先のフレーム"))}}),
            {QStringLiteral("index"), QStringLiteral("param")});
        d.edits = true;
        d.undoTitle = QStringLiteral("キーフレームを変更");
        d.sync = effectKeyframes;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_move");
        d.description = QStringLiteral("エフェクトの順番を変える。index のエフェクトを to_index の位置へ動かす（エフェクトは上から順に掛かる）");
        d.inputSchema = Schema::object(merge(targetProps(), {{QStringLiteral("index"), Schema::integer(QStringLiteral("動かすエフェクトの index"))},
                                                             {QStringLiteral("to_index"), Schema::integer(QStringLiteral("動かした後の index"))}}),
                                       {QStringLiteral("index"), QStringLiteral("to_index")});
        d.edits = true;
        d.undoTitle = QStringLiteral("エフェクトを並べ替え");
        d.sync = effectMove;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_enable");
        d.description =
            QStringLiteral("エフェクトを有効・無効にする（消さずに一時的に切る）。index を省略すると、そのクリップ・トラックの全部のエフェクトを切り替える");
        d.inputSchema = Schema::object(merge(targetProps(), {{QStringLiteral("index"), Schema::integer(QStringLiteral("エフェクトの index。省略は全部"))},
                                                             {QStringLiteral("enabled"), Schema::boolean(QStringLiteral("true で有効、false で無効"))}}),
                                       {QStringLiteral("enabled")});
        d.edits = true;
        d.undoTitle = QStringLiteral("エフェクトの有効・無効");
        d.sync = effectEnable;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_copy");
        d.description = QStringLiteral("エフェクトを、別のクリップ・トラック・マスターへ写す（パラメーター・キーフレームごと）。from と to に、それぞれ "
                                       "clip_id・track_id・master のどれかを持つオブジェクトを渡す。"
                                       "index を省略すると、組み込みでないエフェクトを全部写す");
        d.inputSchema = Schema::object({{QStringLiteral("from"), Schema::object(targetProps(), {}, QStringLiteral("写し元"))},
                                        {QStringLiteral("to"), Schema::object(targetProps(), {}, QStringLiteral("写し先"))},
                                        {QStringLiteral("index"), Schema::integer(QStringLiteral("写し元のエフェクトの index。省略は全部"))}},
                                       {QStringLiteral("from"), QStringLiteral("to")});
        d.edits = true;
        d.undoTitle = QStringLiteral("エフェクトを写す");
        d.sync = effectCopy;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_save_custom");
        d.description =
            QStringLiteral("今のエフェクト（パラメーターの値ごと）を、自作エフェクトとして保存する。保存したものは effect_add の effect_id で呼べる。"
                           "保存先は Kdenlive の設定の effects フォルダ。undo の対象ではない（ファイルを作る）");
        d.inputSchema =
            Schema::object(merge(targetProps(), {{QStringLiteral("index"), Schema::integer(QStringLiteral("保存するエフェクトの index"))},
                                                 {QStringLiteral("name"), Schema::str(QStringLiteral("保存する名前（表示名。ファイル名にもなる）"))},
                                                 {QStringLiteral("description"), Schema::str(QStringLiteral("説明"))},
                                                 {QStringLiteral("overwrite"), Schema::boolean(QStringLiteral("同じ名前があれば上書きする。省略は false"))}}),
                           {QStringLiteral("index"), QStringLiteral("name")});
        d.sync = effectSaveCustom;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("audio_pan");
        d.description = QStringLiteral(
            "音声の左右の位置を決める。pan は -1.0（左いっぱい）〜 1.0（右いっぱい）。mode=pan は音を左右へ振る、balance は左右の音量の釣り合いを取る。"
            "クリップ（映像側を渡すと音声の相方）かトラックへ。すでにパンのエフェクトがあれば値だけ変える");
        d.inputSchema =
            Schema::object({{QStringLiteral("clip_id"), Schema::integer(QStringLiteral("音声のクリップの clip_id（映像側でもよい）"))},
                            {QStringLiteral("track_id"), Schema::integer(QStringLiteral("音声トラックの track_id"))},
                            {QStringLiteral("pan"), Schema::num(QStringLiteral("-1.0（左）から 1.0（右）。0 が中央"))},
                            {QStringLiteral("mode"), Schema::enumStr({QStringLiteral("pan"), QStringLiteral("balance")}, QStringLiteral("省略は pan"))}},
                           {QStringLiteral("pan")});
        d.edits = true;
        d.undoTitle = QStringLiteral("パンを変更");
        d.sync = audioPan;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("effect_track_motion");
        d.description =
            QStringLiteral("映像の中の動くものを追跡する（モーショントラッカー）。クリップに追跡のエフェクトを付け、rect で指した四角が動く跡を解析して、"
                           "エフェクトの results にキーフレームとして入れる。終わるまで待つ。追跡結果は、同じエフェクトのぼかし・図形がそのまま使う。"
                           "rect は clip の先頭のフレームでの [x, y, 幅, 高さ]（ピクセル）。algo は KCF（既定）・CSRT・MOSSE・MIL・MEDIANFLOW");
        d.inputSchema = Schema::object(
            {{QStringLiteral("clip_id"), Schema::integer(QStringLiteral("映像のクリップの clip_id"))},
             {QStringLiteral("rect"), Schema::array(Schema::num(QStringLiteral("数")), QStringLiteral("追う四角 [x, y, 幅, 高さ]（ピクセル）"))},
             {QStringLiteral("algo"),
              Schema::enumStr({QStringLiteral("KCF"), QStringLiteral("CSRT"), QStringLiteral("MOSSE"), QStringLiteral("MIL"), QStringLiteral("MEDIANFLOW")},
                              QStringLiteral("追跡の方式。省略は KCF"))},
             {QStringLiteral("steps"), Schema::integer(QStringLiteral("キーフレームを打つ間隔（フレーム）。省略は 5"))},
             {QStringLiteral("timeout_seconds"), Schema::integer(QStringLiteral("待つ上限の秒数。省略は 600"))}},
            {QStringLiteral("clip_id"), QStringLiteral("rect")});
        d.async = effectTrackMotion;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
