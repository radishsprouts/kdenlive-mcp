/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * つなぎのツール: transition_list / transition_set / mix_set / mix_remove
 */

#include "toolhelpers.h"

#include "definitions.h"
#include "timeline2/model/timelinefunctions.hpp"
#include "transitions/transitionsrepository.hpp"

#include <QDomElement>
#include <QDomNodeList>
#include <algorithm>

namespace AiControl {

namespace {

using namespace H;

QString kindName(const QString &id)
{
    auto &repo = TransitionsRepository::get();
    // mix は MLT が内部で使う非表示のオーディオミックス（AssetType::Hidden）。mix_set / mix_remove が扱う相手なので音声として数える
    if (id == QLatin1String("mix") || repo->isAudio(id)) {
        return QStringLiteral("audio_mix");
    }
    if (repo->isLuma(id)) {
        return QStringLiteral("luma");
    }
    if (repo->isComposition(id)) {
        return QStringLiteral("composition");
    }
    return QStringLiteral("video_transition");
}

// ---- transition_list ----

ToolResult transitionList(const QJsonObject &args)
{
    const QString query = argString(args, QStringLiteral("query")).trimmed();
    const QString kind = argString(args, QStringLiteral("kind"));
    if (!kind.isEmpty() && kind != QLatin1String("composition") && kind != QLatin1String("luma") && kind != QLatin1String("audio_mix") &&
        kind != QLatin1String("video_transition")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("kind は composition・luma・audio_mix・video_transition のどれかにしてください"));
    }
    const bool withParams = argBool(args, QStringLiteral("params"), false);
    const int limit = std::clamp(argInt(args, QStringLiteral("limit"), 200), 1, 1000);
    auto &repo = TransitionsRepository::get();
    QVector<QPair<QString, QString>> names = repo->getNames();
    // getNames は非表示（Hidden）を省くので、音声ミックスの mix だけ足す
    if (repo->exists(QStringLiteral("mix")) &&
        std::none_of(names.cbegin(), names.cend(), [](const QPair<QString, QString> &p) { return p.first == QLatin1String("mix"); })) {
        names.push_back({QStringLiteral("mix"), repo->getName(QStringLiteral("mix"))});
    }
    std::sort(names.begin(), names.end(), [](const QPair<QString, QString> &a, const QPair<QString, QString> &b) { return a.first < b.first; });
    QJsonArray list;
    int total = 0;
    for (const auto &pair : std::as_const(names)) {
        const QString &id = pair.first;
        const QString k = kindName(id);
        if (!kind.isEmpty() && k != kind) {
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
        QJsonObject t;
        t.insert(QStringLiteral("transition_id"), id);
        t.insert(QStringLiteral("name"), pair.second);
        t.insert(QStringLiteral("kind"), k);
        t.insert(QStringLiteral("description"), description);
        if (withParams) {
            QJsonArray params;
            const QDomElement xml = repo->getXml(id);
            const QDomNodeList nodes = xml.elementsByTagName(QStringLiteral("parameter"));
            for (int i = 0; i < nodes.count(); ++i) {
                const QDomElement e = nodes.item(i).toElement();
                QJsonObject p;
                p.insert(QStringLiteral("name"), e.attribute(QStringLiteral("name")));
                p.insert(QStringLiteral("type"), e.attribute(QStringLiteral("type")));
                if (e.hasAttribute(QStringLiteral("default"))) {
                    p.insert(QStringLiteral("default"), e.attribute(QStringLiteral("default")));
                }
                if (e.hasAttribute(QStringLiteral("min"))) {
                    p.insert(QStringLiteral("min"), e.attribute(QStringLiteral("min")));
                }
                if (e.hasAttribute(QStringLiteral("max"))) {
                    p.insert(QStringLiteral("max"), e.attribute(QStringLiteral("max")));
                }
                params.append(p);
            }
            t.insert(QStringLiteral("params"), params);
        }
        list.append(t);
    }
    QJsonObject data;
    data.insert(QStringLiteral("transitions"), list);
    data.insert(QStringLiteral("count"), list.size());
    data.insert(QStringLiteral("total"), total);
    return ToolResult::ok(data,
                          total > list.size()
                              ? QStringLiteral("一致が %1 件あり、先頭の %2 件だけ返しました。query・kind・limit で絞ってください").arg(total).arg(list.size())
                              : QString());
}

// ---- transition_set（コンポジション） ----

QJsonObject compositionJson(const std::shared_ptr<TimelineItemModel> &tl, int cid)
{
    QJsonObject o;
    o.insert(QStringLiteral("composition_id"), cid);
    o.insert(QStringLiteral("track_id"), tl->getCompositionTrackId(cid));
    putTime(o, QStringLiteral("position"), tl->getCompositionPosition(cid));
    putTime(o, QStringLiteral("duration"), tl->getCompositionPlaytime(cid));
    if (auto model = tl->getCompositionParameterModel(cid)) {
        o.insert(QStringLiteral("type"), model->getAssetId());
        o.insert(QStringLiteral("params"), assetParamsJson(model));
    }
    if (auto compo = AiControlAccess::composition(tl, cid)) {
        const int a = compo->getATrack();
        o.insert(QStringLiteral("track_a_auto"), compo->getForcedTrack() == -1);
        const int aTid = a < 1 ? -1 : tl->getTrackIndexFromPosition(a - 1);
        if (aTid > -1) {
            o.insert(QStringLiteral("track_a"), aTid);
        }
    }
    return o;
}

ToolResult transitionSet(const QJsonObject &args)
{
    auto tl = timeline();
    int cid = argInt(args, QStringLiteral("composition_id"), -1);
    if (!tl->isComposition(cid)) {
        return ToolResult::fail(
            Code::NotFound,
            QStringLiteral("composition_id=%1 のコンポジションがありません。timeline_state の compositions で composition_id を確かめてください").arg(cid));
    }
    const bool hasType = hasKey(args, QStringLiteral("type"));
    const bool hasTrackA = hasInt(args, QStringLiteral("track_a")) || hasKey(args, QStringLiteral("track_a_auto"));
    const QJsonObject params = args.value(QStringLiteral("params")).toObject();
    if (!hasType && !hasTrackA && params.isEmpty()) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("type（種類）・track_a / track_a_auto（相手のトラック）・params（パラメーター）のどれかを指定してください"));
    }
    const int trackId = tl->getCompositionTrackId(cid);
    const int position = tl->getCompositionPosition(cid);

    if (hasTrackA) {
        int aMlt = -1; // 負で自動
        if (hasInt(args, QStringLiteral("track_a"))) {
            const int aTid = argInt(args, QStringLiteral("track_a"), -1);
            if (!trackExists(tl, aTid)) {
                return trackNotFound(aTid);
            }
            if (tl->isAudioTrack(aTid) || tl->isSubtitleTrack(aTid)) {
                return ToolResult::fail(Code::BadArgument, QStringLiteral("track_a は映像トラックにしてください"));
            }
            aMlt = tl->getTrackMltIndex(aTid);
            if (aMlt >= tl->getTrackMltIndex(trackId)) {
                return ToolResult::fail(Code::BadArgument, QStringLiteral("track_a は、コンポジションを置いているトラックより下の映像トラックにしてください"));
            }
        } else if (!argBool(args, QStringLiteral("track_a_auto"), true)) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("track_a_auto=false の時は track_a（相手のトラック）も指定してください"));
        }
        TimelineFunctions::setCompositionATrack(tl, cid, aMlt);
    }
    if (hasType) {
        const QString type = argString(args, QStringLiteral("type"));
        auto &repo = TransitionsRepository::get();
        const bool placeable = repo->exists(type) && !repo->isAudio(type);
        if (!placeable) {
            return ToolResult::fail(
                Code::BadArgument, QStringLiteral("type=%1 はコンポジションの種類にできません。transition_list で transition_id を確かめてください").arg(type));
        }
        auto current = tl->getCompositionParameterModel(cid);
        if (!current || current->getAssetId() != type) {
            tl->switchComposition(cid, type);
            cid = tl->getCompositionByPosition(trackId, position);
            if (!tl->isComposition(cid)) {
                return ToolResult::fail(Code::Failed,
                                        QStringLiteral("種類を変えられませんでした。グループに入っているコンポジションは、先にグループを解除してください"));
            }
        }
    }
    if (!params.isEmpty()) {
        auto model = tl->getCompositionParameterModel(cid);
        if (!model) {
            return ToolResult::fail(Code::Failed, QStringLiteral("コンポジションのパラメーターを取り出せませんでした"));
        }
        ToolResult fail;
        if (!applyAssetParams(model, params, fail)) {
            return fail;
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("composition"), compositionJson(tl, cid));
    return ToolResult::ok(data, QStringLiteral("コンポジションを変えました（composition_id=%1）").arg(cid));
}

// ---- mix_set / mix_remove ----

QString alignName(MixAlignment a)
{
    switch (a) {
    case MixAlignment::AlignLeft:
        return QStringLiteral("left");
    case MixAlignment::AlignRight:
        return QStringLiteral("right");
    case MixAlignment::AlignCenter:
        return QStringLiteral("center");
    default:
        return QStringLiteral("none");
    }
}

/** ミックスのどちらか側のクリップから、後ろ側のクリップ（ミックスの持ち主）を探す */
bool findMix(const std::shared_ptr<TimelineItemModel> &tl, int clipId, int &second, ToolResult &fail)
{
    if (!isPlacedClip(tl, clipId)) {
        fail = clipNotFound(clipId);
        return false;
    }
    auto track = AiControlAccess::track(tl, tl->getClipTrackId(clipId));
    if (AiControlAccess::hasStartMix(track, clipId)) {
        second = clipId;
        return true;
    }
    if (AiControlAccess::hasEndMix(track, clipId)) {
        second = AiControlAccess::secondMixPartner(track, clipId);
        if (second > -1) {
            return true;
        }
    }
    fail = ToolResult::fail(
        Code::NotFound,
        QStringLiteral("clip_id=%1 にミックスがありません。timeline_state で mix_duration があるクリップ（ミックスの後ろ側）を確かめてください").arg(clipId));
    return false;
}

QJsonObject mixJson(const std::shared_ptr<TimelineItemModel> &tl, int second)
{
    const int tid = tl->getClipTrackId(second);
    auto track = AiControlAccess::track(tl, tid);
    QJsonObject o;
    o.insert(QStringLiteral("clip_id"), second);
    o.insert(QStringLiteral("first_clip_id"), track->getMixInfo(second).first.firstClipId);
    o.insert(QStringLiteral("track_id"), tid);
    putTime(o, QStringLiteral("duration"), tl->getMixDuration(second));
    o.insert(QStringLiteral("alignment"), alignName(tl->getMixAlign(second)));
    if (auto model = track->mixModel(second)) {
        o.insert(QStringLiteral("type"), model->getAssetId());
        o.insert(QStringLiteral("params"), assetParamsJson(model));
    }
    return o;
}

ToolResult mixSet(const QJsonObject &args)
{
    auto tl = timeline();
    int second = -1;
    ToolResult fail;
    if (!findMix(tl, argInt(args, QStringLiteral("clip_id"), -1), second, fail)) {
        return fail;
    }
    const int tid = tl->getClipTrackId(second);
    TimeArg duration;
    if (!optTime(args, QStringLiteral("duration"), duration, fail)) {
        return fail;
    }
    const QString alignText = argString(args, QStringLiteral("alignment"));
    MixAlignment align = MixAlignment::AlignNone;
    if (!alignText.isEmpty()) {
        if (alignText == QLatin1String("left")) {
            align = MixAlignment::AlignLeft;
        } else if (alignText == QLatin1String("right")) {
            align = MixAlignment::AlignRight;
        } else if (alignText == QLatin1String("center")) {
            align = MixAlignment::AlignCenter;
        } else {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("alignment は left（前のクリップ側）・right（後ろのクリップ側）・center にしてください"));
        }
    }
    const bool hasType = hasKey(args, QStringLiteral("type"));
    const QJsonObject params = args.value(QStringLiteral("params")).toObject();
    if (!duration.present && alignText.isEmpty() && !hasType && params.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("type（種類）・duration（長さ）・alignment（寄せ方）・params のどれかを指定してください"));
    }
    if (duration.present && duration.frames < 2) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("duration は 2 フレーム以上にしてください"));
    }

    auto track = AiControlAccess::track(tl, tid);
    if (hasType) {
        const QString type = argString(args, QStringLiteral("type"));
        auto &repo = TransitionsRepository::get();
        if (!repo->exists(type)) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("type=%1 というトランジションがありません。transition_list で transition_id を確かめてください").arg(type));
        }
        auto model = track->mixModel(second);
        if (!model || model->getAssetId() != type) {
            tl->switchComposition(second, type);
        }
    }
    if (duration.present || !alignText.isEmpty()) {
        const MixAlignment current = tl->getMixAlign(second);
        if (alignText.isEmpty() && current == MixAlignment::AlignNone) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("今の寄せ方が left・right・center のどれでもないので、alignment も指定してください"));
        }
        const int frames = duration.present ? duration.frames : tl->getMixDuration(second);
        const MixAlignment want = alignText.isEmpty() ? current : align;
        tl->requestResizeMix(second, frames, want);
        if (tl->getMixDuration(second) != frames || tl->getMixAlign(second) != want) {
            return ToolResult::fail(
                Code::Failed, QStringLiteral("ミックスの長さ・寄せ方を変えられませんでした。素材の余りが足りない、または隣のクリップに当たる可能性があります"));
        }
    }
    if (!params.isEmpty()) {
        auto model = track->mixModel(second);
        if (!model) {
            return ToolResult::fail(Code::Failed, QStringLiteral("ミックスのパラメーターを取り出せませんでした"));
        }
        if (!applyAssetParams(model, params, fail)) {
            return fail;
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("mix"), mixJson(tl, second));
    return ToolResult::ok(data, QStringLiteral("ミックスを変えました"));
}

ToolResult mixRemove(const QJsonObject &args)
{
    auto tl = timeline();
    int second = -1;
    ToolResult fail;
    if (!findMix(tl, argInt(args, QStringLiteral("clip_id"), -1), second, fail)) {
        return fail;
    }
    if (!tl->removeMix(second)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("ミックスを外せませんでした"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("clip_id"), second);
    return ToolResult::ok(data, QStringLiteral("ミックスを外しました"));
}

} // namespace

void registerExtraTransitionTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("transition_list");
        d.description =
            QStringLiteral("使えるトランジション（コンポジション・ミックス・ワイプなど）の一覧。transition_id を transition_add の type・mix_type と "
                           "transition_set・mix_set の type へ渡す。"
                           "kind は composition（トラックをまたぐ合成）・luma（ワイプ・ディゾルブの形）・video_transition・audio_mix（音声のミックス）");
        d.inputSchema = Schema::object(
            {{QStringLiteral("query"), Schema::str(QStringLiteral("id・名前・説明に含まれる文字で絞る"))},
             {QStringLiteral("kind"),
              Schema::enumStr({QStringLiteral("composition"), QStringLiteral("luma"), QStringLiteral("video_transition"), QStringLiteral("audio_mix")},
                              QStringLiteral("種類で絞る"))},
             {QStringLiteral("params"), Schema::boolean(QStringLiteral("パラメーターの定義（name・type・default・min・max）も返す。省略は false"))},
             {QStringLiteral("limit"), Schema::integer(QStringLiteral("返す件数の上限。省略は 200"))}},
            {});
        d.readOnly = true;
        d.needsProject = false; // 種類の一覧はアプリ全体のもの。プロジェクトが無くても読める
        d.sync = transitionList;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("transition_set");
        d.description = QStringLiteral(
            "置いてあるコンポジションの種類（type）・相手のトラック（track_a。track_a_auto=true で下の映像トラックに自動）・パラメーター（params）を変える。"
            "種類を変えると composition_id が変わるので、結果の composition.composition_id を使うこと。コンポジションがグループに入っている時は先に解除する");
        d.inputSchema =
            Schema::object({{QStringLiteral("composition_id"), Schema::integer(QStringLiteral("コンポジションの id（timeline_state の compositions）"))},
                            {QStringLiteral("type"), Schema::str(QStringLiteral("新しい種類（transition_list の transition_id）"))},
                            {QStringLiteral("track_a"), Schema::integer(QStringLiteral("合成の相手（下側）の映像トラックの track_id"))},
                            {QStringLiteral("track_a_auto"), Schema::boolean(QStringLiteral("true で相手のトラックを自動（すぐ下の映像トラック）に戻す"))},
                            {QStringLiteral("params"), Schema::any(QStringLiteral("パラメーター名 → 値。名前と範囲は結果の composition.params で分かる"))}},
                           {QStringLiteral("composition_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("コンポジションを変更");
        d.sync = transitionSet;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("mix_set");
        d.description =
            QStringLiteral("同じトラックで隣り合うクリップのミックス（ディゾルブ・クロスフェード）の種類・長さ・寄せ方・パラメーターを変える。"
                           "clip_id はミックスの前後どちらのクリップでもよい。alignment は left（前のクリップ側に寄せる）・right（後ろのクリップ側）・center");
        d.inputSchema =
            Schema::object(merge({{QStringLiteral("clip_id"), clipIdProp(QStringLiteral("ミックスの前か後ろのクリップの clip_id"))},
                                  {QStringLiteral("type"), Schema::str(QStringLiteral("新しい種類（transition_list の transition_id）"))},
                                  {QStringLiteral("alignment"), Schema::enumStr({QStringLiteral("left"), QStringLiteral("right"), QStringLiteral("center")},
                                                                                QStringLiteral("ミックスをクリップの切れ目のどちらに寄せるか"))},
                                  {QStringLiteral("params"), Schema::any(QStringLiteral("パラメーター名 → 値。名前は結果の mix.params で分かる"))}},
                                 timeProps(QStringLiteral("duration"), QStringLiteral("ミックスの長さ"))),
                           {QStringLiteral("clip_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("ミックスを変更");
        d.sync = mixSet;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("mix_remove");
        d.description = QStringLiteral("クリップ間のミックスを外す。クリップは重なりを保ったまま残り、つなぎだけが無くなる");
        d.inputSchema =
            Schema::object({{QStringLiteral("clip_id"), clipIdProp(QStringLiteral("ミックスの前か後ろのクリップの clip_id"))}}, {QStringLiteral("clip_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("ミックスを外す");
        d.sync = mixRemove;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
