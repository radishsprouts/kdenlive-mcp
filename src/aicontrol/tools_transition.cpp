/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * トランジションのツール: transition_add（同じトラックのクリップ同士はミックス、トラックをまたぐ時はコンポジション）
 */

#include "toolcore.h"

#include "timelinejson.h"

#include "core.h"
#include "kdenlivesettings.h"
#include "mlt++/MltProperties.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"
#include "transitions/transitionsrepository.hpp"
#include "utils/timecode.h"

#include <algorithm>
#include <memory>
#include <set>
#include <vector>

namespace AiControl {

namespace {

bool trackIdExists(const std::shared_ptr<TimelineItemModel> &tl, int trackId)
{
    const auto all = tl->getAllTracksIds();
    return all.find(trackId) != all.end();
}

/** 設定のミックスの長さを、呼び出しの間だけ差し替える（設定ファイルには保存しない） */
class MixDurationScope
{
public:
    explicit MixDurationScope(int frames)
        : m_previous(KdenliveSettings::mix_duration())
    {
        KdenliveSettings::setMix_duration(pCore->timecode().getTimecodeFromFrames(frames));
    }
    ~MixDurationScope() { KdenliveSettings::setMix_duration(m_previous); }

private:
    QString m_previous;
};

ToolResult addMix(const std::shared_ptr<TimelineItemModel> &tl, const QJsonObject &args)
{
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!tl->isClip(clipId) || tl->getClipTrackId(clipId) == -1) {
        return ToolResult::fail(Code::NotFound,
                                QStringLiteral("clip_id=%1 のクリップがタイムラインにありません。timeline_state で clip_id を確かめてください").arg(clipId));
    }
    const int trackId = tl->getClipTrackId(clipId);
    const QString side = argString(args, QStringLiteral("side"));
    if (!side.isEmpty() && side != QLatin1String("end") && side != QLatin1String("start")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("side は \"end\"（次のクリップとの間）か \"start\"（前のクリップとの間）にしてください"));
    }
    QString mixType = argString(args, QStringLiteral("mix_type"));
    if (mixType.isEmpty()) {
        mixType = QStringLiteral("luma");
    }
    if (!TransitionsRepository::get()->exists(mixType)) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("mix_type=%1 というトランジションがありません。省略すると luma（ディゾルブ）になります").arg(mixType));
    }
    const TimeArg duration = readTime(args, QStringLiteral("duration"));
    if (!duration.valid()) {
        return ToolResult::fail(Code::BadArgument, duration.error);
    }
    int frames = duration.present ? duration.frames : pCore->getDurationFromString(KdenliveSettings::mix_duration());
    if (frames < 2) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("duration は 2 フレーム以上にしてください"));
    }

    // 前後に隣のクリップがあるか（Kdenlive の mixClip と同じ見方）
    const int position = tl->getClipPosition(clipId);
    const int length = tl->getClipPlaytime(clipId);
    const int next = tl->getClipByPosition(trackId, position + length + 1);
    const int previous = position > 0 ? tl->getClipByPosition(trackId, position - 1) : -1;
    if (side == QLatin1String("end") && next == -1) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("このクリップの後ろに、隙間なく続くクリップがありません。ミックスは隣り合うクリップの間にだけ作れます"));
    }
    if (side == QLatin1String("start") && previous == -1) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("このクリップの前に、隙間なく続くクリップがありません。ミックスは隣り合うクリップの間にだけ作れます"));
    }
    if (side.isEmpty() && next == -1 && previous == -1) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("このクリップの前後に、隙間なく続くクリップがありません。ミックスは隣り合うクリップの間にだけ作れます"));
    }

    const int delta = side == QLatin1String("end") ? 1 : (side == QLatin1String("start") ? -1 : 0);
    bool made = false;
    {
        MixDurationScope scope(frames);
        made = tl->mixClip(clipId, mixType, delta);
    }
    if (!made) {
        return ToolResult::fail(
            Code::Failed,
            QStringLiteral("ミックスを作れませんでした。すでにミックスがある、クリップの前後に足りないフレームがない、またはトラックが無効の可能性があります"));
    }
    std::set<int> involved = {clipId};
    if (next != -1) {
        involved.insert(next);
    }
    if (previous != -1) {
        involved.insert(previous);
    }
    QJsonArray clips;
    for (int id : involved) {
        clips.append(timelineClipJson(*tl, id));
    }
    QJsonObject data;
    data.insert(QStringLiteral("kind"), QStringLiteral("mix"));
    data.insert(QStringLiteral("clips"), clips);
    return ToolResult::ok(data, QStringLiteral("ミックスを作りました（clips の mix_duration があるクリップが、ミックスの後ろ側）"));
}

ToolResult addComposition(const std::shared_ptr<TimelineItemModel> &tl, const QJsonObject &args)
{
    QString type = argString(args, QStringLiteral("type"));
    if (type.isEmpty()) {
        type = QStringLiteral("dissolve");
    }
    auto &repo = TransitionsRepository::get();
    // dissolve・slide は VideoTransition 種別なので isComposition には当たらない。音声のトランジション（mix）だけ除く
    const bool placeable =
        repo->exists(type) && (repo->isComposition(type) || repo->isLuma(type) || repo->getType(type) == AssetListType::AssetType::VideoTransition);
    if (!placeable) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("type=%1 はコンポジションにできません。dissolve・composite・wipe・slide などを指定してください").arg(type));
    }
    if (!args.contains(QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id（コンポジションを置く、上側の映像トラック）を指定してください"));
    }
    const int trackId = argInt(args, QStringLiteral("track_id"), -1);
    if (!trackIdExists(tl, trackId)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("track_id=%1 のトラックがありません。track_list で track_id を確かめてください").arg(trackId));
    }
    if (tl->isAudioTrack(trackId) || tl->isSubtitleTrack(trackId)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("コンポジションは映像トラックにだけ置けます"));
    }
    const TimeArg position = readTime(args, QStringLiteral("position"));
    const TimeArg duration = readTime(args, QStringLiteral("duration"));
    if (!position.valid()) {
        return ToolResult::fail(Code::BadArgument, position.error);
    }
    if (!duration.valid()) {
        return ToolResult::fail(Code::BadArgument, duration.error);
    }
    if (!position.present || !duration.present) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("position と duration（秒。_frame でフレーム指定も可）を指定してください"));
    }
    if (position.frames < 0 || duration.frames < 2) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("position は 0 以上、duration は 2 フレーム以上にしてください"));
    }

    // 上のクリップが先に終わるなら、向きを逆にする（Kdenlive の画面から挿入する時と同じ）
    const int a_track = tl->getPreviousVideoTrackPos(trackId);
    const int topClip = tl->getClipByPosition(trackId, position.frames);
    int bottomClip = -1;
    if (a_track > 0) {
        const int bottomTid = tl->getTrackIndexFromPosition(a_track - 1);
        if (bottomTid > -1) {
            bottomClip = tl->getClipByPosition(bottomTid, position.frames);
        }
    }
    bool reverse = false;
    if (topClip > -1 && bottomClip > -1) {
        reverse = tl->getClipPosition(topClip) + tl->getClipPlaytime(topClip) < tl->getClipPosition(bottomClip) + tl->getClipPlaytime(bottomClip);
    }
    std::unique_ptr<Mlt::Properties> props;
    QString transitionId = type;
    if (repo->isLuma(transitionId)) {
        props = std::make_unique<Mlt::Properties>();
        props->set("resource", transitionId.toUtf8().constData());
        transitionId = QStringLiteral("dissolve");
    }
    if (reverse) {
        if (!props) {
            props = std::make_unique<Mlt::Properties>();
        }
        if (transitionId == QLatin1String("dissolve")) {
            props->set("reverse", 1);
        } else if (transitionId == QLatin1String("composite")) {
            props->set("invert", 1);
        } else if (transitionId == QLatin1String("wipe")) {
            props->set("geometry", "0=0% 0% 100% 100% 100%;-1=0% 0% 100% 100% 0%");
        } else if (transitionId == QLatin1String("slide")) {
            props->set("rect", "0=0% 0% 100% 100% 100%;-1=100% 0% 100% 100% 100%");
        }
    }
    int id = -1;
    if (!tl->requestCompositionInsertion(transitionId, trackId, position.frames, duration.frames, std::move(props), id, true) || id < 0) {
        return ToolResult::fail(
            Code::Failed,
            QStringLiteral(
                "コンポジションを置けませんでした。この位置・長さに他のコンポジションがある、または一番下の映像トラックを指定している可能性があります"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("kind"), QStringLiteral("composition"));
    data.insert(QStringLiteral("composition_id"), id);
    data.insert(QStringLiteral("type"), type);
    data.insert(QStringLiteral("track_id"), trackId);
    putTime(data, QStringLiteral("position"), position.frames);
    putTime(data, QStringLiteral("duration"), duration.frames);
    data.insert(QStringLiteral("reversed"), reverse);
    return ToolResult::ok(data, QStringLiteral("コンポジションを置きました（composition_id=%1）").arg(id));
}

ToolResult transitionAdd(const QJsonObject &args)
{
    auto tl = pCore->projectManager()->getTimeline();
    const QString kind = argString(args, QStringLiteral("kind"));
    if (kind == QLatin1String("mix")) {
        return addMix(tl, args);
    }
    if (kind == QLatin1String("composition")) {
        return addComposition(tl, args);
    }
    return ToolResult::fail(Code::BadArgument,
                            QStringLiteral("kind は \"mix\"（同じトラックの隣り合うクリップ）か \"composition\"（トラックをまたぐ）にしてください"));
}

} // namespace

void registerTransitionTools(ToolRegistry &registry)
{
    ToolDef d;
    d.name = QStringLiteral("transition_add");
    d.description = QStringLiteral(
        "トランジションを足す。kind=mix は同じトラックで隣り合う 2 つのクリップの間をつなぐ（clip_id と "
        "side。映像はディゾルブ、付いている音声もクロスフェード）。"
        "kind=composition は上下のトラックのクリップの重なりに置く（track_id・position・duration。type は dissolve・composite・wipe・slide など）");
    d.inputSchema = Schema::object(
        {{QStringLiteral("kind"), Schema::enumStr({QStringLiteral("mix"), QStringLiteral("composition")}, QStringLiteral("mix か composition"))},
         {QStringLiteral("clip_id"), Schema::integer(QStringLiteral("kind=mix: どちらか一方のクリップ"))},
         {QStringLiteral("side"),
          Schema::enumStr({QStringLiteral("end"), QStringLiteral("start")},
                          QStringLiteral("kind=mix: end はそのクリップと次のクリップの間、start は前のクリップとの間。省略は次があれば end、なければ start"))},
         {QStringLiteral("mix_type"), Schema::str(QStringLiteral("kind=mix: トランジションの id。省略は luma"))},
         {QStringLiteral("track_id"), Schema::integer(QStringLiteral("kind=composition: コンポジションを置く、上側の映像トラック"))},
         {QStringLiteral("type"), Schema::str(QStringLiteral("kind=composition: 種類。省略は dissolve"))},
         {QStringLiteral("position"), Schema::num(QStringLiteral("kind=composition: 始まりの位置（秒。position_frame も可）"))},
         {QStringLiteral("duration"), Schema::num(QStringLiteral("長さ（秒。duration_frame も可）。mix の省略は設定の既定（1 秒）、composition は必須"))}},
        {QStringLiteral("kind")});
    d.edits = true;
    d.undoTitle = QStringLiteral("トランジションを追加");
    d.sync = transitionAdd;
    registry.add(std::move(d));
}

} // namespace AiControl
