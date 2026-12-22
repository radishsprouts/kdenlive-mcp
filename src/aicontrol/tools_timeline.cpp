/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * タイムラインのツール: track_list / track_add / track_mute / timeline_insert / timeline_move / timeline_trim / timeline_cut /
 * timeline_delete / timeline_speed / build_sequence / timeline_state / guide_add
 */

#include "toolcore.h"

#include "timelinejson.h"

#include "bin/model/markerlistmodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "mainwindow.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelinefunctions.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "timeline2/view/timelinecontroller.h"
#include "timeline2/view/timelinewidget.h"
#include "utils/gentime.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <vector>

namespace AiControl {

namespace {

std::shared_ptr<TimelineItemModel> currentTimeline()
{
    return pCore->projectManager()->getTimeline();
}

/** 時刻の引数を必須として読む。失敗なら理由を fail に入れる */
bool needTime(const QJsonObject &args, const QString &key, int &frames, ToolResult &fail)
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
    if (t.frames < 0) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("%1 は 0 以上にしてください").arg(key));
        return false;
    }
    frames = t.frames;
    return true;
}

bool hasIntArg(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && args.value(key).isDouble();
}

/** 挿入済みのクリップ（トラック上にあるもの）か */
bool isPlacedClip(const std::shared_ptr<TimelineItemModel> &tl, int clipId)
{
    return tl->isClip(clipId) && tl->getClipTrackId(clipId) != -1;
}

ToolResult clipNotFound(int clipId)
{
    return ToolResult::fail(Code::NotFound,
                            QStringLiteral("clip_id=%1 のクリップがタイムラインにありません。timeline_state で clip_id を確かめてください").arg(clipId));
}

ToolResult trackNotFound(int trackId)
{
    return ToolResult::fail(Code::NotFound, QStringLiteral("track_id=%1 のトラックがありません。track_list で track_id を確かめてください").arg(trackId));
}

bool trackExists(const std::shared_ptr<TimelineItemModel> &tl, int trackId)
{
    const auto all = tl->getAllTracksIds();
    return all.find(trackId) != all.end();
}

/** クリップ（と、グループの相方）の JSON の配列 */
QJsonArray groupJson(const std::shared_ptr<TimelineItemModel> &tl, int clipId)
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

// ---- track_* ----

ToolResult trackList(const QJsonObject &)
{
    auto tl = currentTimeline();
    QJsonArray tracks;
    const int count = tl->getTracksCount();
    for (int pos = count - 1; pos >= 0; --pos) {
        const int id = tl->getTrackIndexFromPosition(pos);
        if (tl->isSubtitleTrack(id)) {
            continue;
        }
        QJsonObject t = timelineTrackJson(*tl, id);
        t.insert(QStringLiteral("clip_count"), tl->getTrackClipsCount(id));
        tracks.append(t);
    }
    QJsonObject data;
    data.insert(QStringLiteral("tracks"), tracks);
    return ToolResult::ok(data, QStringLiteral("トラックは上から順に並んでいます"));
}

ToolResult trackAdd(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const QString type = argString(args, QStringLiteral("type"));
    if (type != QLatin1String("video") && type != QLatin1String("audio")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("type は \"video\" か \"audio\" にしてください"));
    }
    const bool audio = type == QLatin1String("audio");
    int id = -1;
    // 映像は一番上へ、音声は一番下へ足す（トラックの並びは下が 0 番）
    const int position = audio ? 0 : -1;
    if (!tl->requestTrackInsertion(position, id, argString(args, QStringLiteral("name")), audio) || id < 0) {
        return ToolResult::fail(Code::Failed, QStringLiteral("トラックを追加できませんでした"));
    }
    QJsonObject data = timelineTrackJson(*tl, id);
    return ToolResult::ok(data, QStringLiteral("%1 トラックを追加しました（track_id=%2）").arg(type).arg(id));
}

ToolResult trackMute(const QJsonObject &args)
{
    auto tl = currentTimeline();
    if (!hasIntArg(args, QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id を指定してください"));
    }
    const int trackId = argInt(args, QStringLiteral("track_id"), -1);
    if (!trackExists(tl, trackId)) {
        return trackNotFound(trackId);
    }
    const bool muted = argBool(args, QStringLiteral("muted"), true);
    MainWindow *window = pCore->window();
    TimelineWidget *widget = window ? window->getCurrentTimeline() : nullptr;
    if (!widget || !widget->controller()) {
        return ToolResult::fail(Code::NotReady, QStringLiteral("タイムラインの画面がまだ用意できていません"));
    }
    // TimelineController::hideTrack の第 2 引数は「有効にする」側の意味（画面の isDisabled をそのまま渡す作り）。無効にするなら false を渡す
    widget->controller()->hideTrack(trackId, !muted);
    QJsonObject data = timelineTrackJson(*tl, trackId);
    return ToolResult::ok(data, muted ? QStringLiteral("トラックを無効（ミュート・非表示）にしました") : QStringLiteral("トラックを有効に戻しました"));
}

// ---- timeline_insert ----

struct InsertRequest
{
    QString binId;
    QString mode{QStringLiteral("both")};
    int trackId{-1};
    int position{0};
    bool hasRange{false};
    int in{0};
    int outExclusive{0};
};

/** 挿入する。成功したら clipId に主のクリップを入れる。失敗は理由つきの fail */
std::optional<ToolResult> insertOne(const std::shared_ptr<TimelineItemModel> &tl, const InsertRequest &req, int &clipId)
{
    auto model = pCore->projectItemModel();
    if (req.binId.isEmpty() || !model->hasClip(req.binId)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("bin_id=%1 の素材がありません。media_list で確かめてください").arg(req.binId));
    }
    auto bin = model->getClipByBinID(req.binId);
    if (!bin || !bin->statusReady()) {
        return ToolResult::fail(Code::NotReady,
                                QStringLiteral("素材 bin_id=%1 の読み込みがまだ終わっていません。少し待ってからもう一度呼んでください").arg(req.binId));
    }
    if (!trackExists(tl, req.trackId)) {
        return trackNotFound(req.trackId);
    }
    const bool audioTrack = tl->isAudioTrack(req.trackId);
    if (req.mode == QLatin1String("audio") && !audioTrack) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("mode が audio の時、track_id は音声トラックにしてください（track_list の type=audio）"));
    }
    if (req.mode != QLatin1String("audio") && audioTrack) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("音声トラックには mode=\"audio\" でだけ挿入できます。映像トラックの track_id を指定してください"));
    }
    QString spec = req.binId;
    if (req.mode == QLatin1String("video")) {
        spec.prepend(QLatin1Char('V'));
    } else if (req.mode == QLatin1String("audio")) {
        spec.prepend(QLatin1Char('A'));
    }
    if (req.hasRange) {
        // Kdenlive の out は「最後のフレーム」。AI からは「含まない終わり」で受けている
        spec += QStringLiteral("/%1/%2").arg(req.in).arg(req.outExclusive - 1);
    }
    int id = -1;
    // useTargets=false: 指定したトラックへそのまま入れる（ダイアログも出さない）。映像付きなら対になる音声が下のトラックへ入る
    if (!tl->requestClipInsertion(spec, req.trackId, req.position, id, true, true, false) || id < 0) {
        return ToolResult::fail(Code::Failed, QStringLiteral("挿入できませんでした。挿入位置が他のクリップと重なっている、トラックがロックされている、または対"
                                                             "になる音声トラックが足りない可能性があります"));
    }
    clipId = id;
    return std::nullopt;
}

bool readRange(const QJsonObject &args, InsertRequest &req, ToolResult &fail)
{
    const TimeArg in = readTime(args, QStringLiteral("in"));
    const TimeArg out = readTime(args, QStringLiteral("out"));
    if (!in.valid()) {
        fail = ToolResult::fail(Code::BadArgument, in.error);
        return false;
    }
    if (!out.valid()) {
        fail = ToolResult::fail(Code::BadArgument, out.error);
        return false;
    }
    if (in.present || out.present) {
        req.hasRange = true;
        req.in = in.present ? in.frames : 0;
        if (out.present) {
            req.outExclusive = out.frames;
        } else {
            auto bin = pCore->projectItemModel()->getClipByBinID(req.binId);
            req.outExclusive = bin ? int(bin->frameDuration()) : 0;
        }
        if (req.in < 0 || req.outExclusive <= req.in) {
            fail = ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("in と out の関係が正しくありません（out は in より後。out は区間の終わりで、その位置を含みません）"));
            return false;
        }
    }
    return true;
}

ToolResult timelineInsert(const QJsonObject &args)
{
    auto tl = currentTimeline();
    InsertRequest req;
    req.binId = argString(args, QStringLiteral("bin_id"));
    req.mode = argString(args, QStringLiteral("mode"));
    if (req.mode.isEmpty()) {
        req.mode = QStringLiteral("both");
    }
    if (req.mode != QLatin1String("both") && req.mode != QLatin1String("video") && req.mode != QLatin1String("audio")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("mode は both・video・audio のどれかにしてください"));
    }
    if (!hasIntArg(args, QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id を指定してください"));
    }
    req.trackId = argInt(args, QStringLiteral("track_id"), -1);
    ToolResult fail;
    if (!needTime(args, QStringLiteral("position"), req.position, fail)) {
        return fail;
    }
    if (!readRange(args, req, fail)) {
        return fail;
    }
    int clipId = -1;
    const auto tracksBefore = tl->getAllTracksIds();
    if (auto problem = insertOne(tl, req, clipId)) {
        return *problem;
    }
    QJsonObject data;
    data.insert(QStringLiteral("clip_id"), clipId);
    data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
    QString message = QStringLiteral("クリップを挿入しました（clip_id=%1）").arg(clipId);
    QJsonArray created;
    const auto tracksAfter = tl->getAllTracksIds();
    for (int id : tracksAfter) {
        if (tracksBefore.count(id) == 0) {
            created.append(id);
        }
    }
    if (!created.isEmpty()) {
        data.insert(QStringLiteral("created_audio_tracks"), created);
        message += QStringLiteral("。音声の行き先が足りないので、音声トラックを %1 本作りました").arg(created.size());
    }
    return ToolResult::ok(data, message);
}

// ---- 編集 ----

ToolResult timelineMove(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, clipId)) {
        return clipNotFound(clipId);
    }
    int position = 0;
    ToolResult fail;
    if (!needTime(args, QStringLiteral("position"), position, fail)) {
        return fail;
    }
    const int trackId = hasIntArg(args, QStringLiteral("track_id")) ? argInt(args, QStringLiteral("track_id"), -1) : tl->getClipTrackId(clipId);
    if (!trackExists(tl, trackId)) {
        return trackNotFound(trackId);
    }
    if (!tl->requestClipMove(clipId, trackId, position, true, true, true)) {
        return ToolResult::fail(Code::Failed,
                                QStringLiteral("移動できませんでした。移動先が他のクリップと重なっている、またはトラックがロックされている可能性があります"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
    return ToolResult::ok(data, QStringLiteral("クリップを移動しました"));
}

ToolResult timelineTrim(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, clipId)) {
        return clipNotFound(clipId);
    }
    const QString edge = argString(args, QStringLiteral("edge"));
    if (edge != QLatin1String("start") && edge != QLatin1String("end")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("edge は \"start\"（頭）か \"end\"（尻）にしてください"));
    }
    int at = 0;
    ToolResult fail;
    if (!needTime(args, QStringLiteral("at"), at, fail)) {
        return fail;
    }
    const int start = tl->getClipPosition(clipId);
    const int end = start + tl->getClipPlaytime(clipId);
    const bool right = edge == QLatin1String("end");
    // 引数の at は「新しい端のタイムライン上の位置」。Kdenlive の resize は「新しい長さ」を受ける
    const int size = right ? at - start : end - at;
    if (size < 1) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("トリム後の長さが 1 フレーム未満になります（クリップは %1〜%2 フレーム）").arg(start).arg(end));
    }
    const int result = tl->requestItemResize(clipId, size, right, true, -1, false);
    if (result < 0) {
        return ToolResult::fail(Code::Failed,
                                QStringLiteral("トリムできませんでした。素材の長さを超えている、隣のクリップと重なる、またはロックされている可能性があります"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
    return ToolResult::ok(data, QStringLiteral("クリップをトリムしました"));
}

ToolResult timelineCut(const QJsonObject &args)
{
    auto tl = currentTimeline();
    int position = 0;
    ToolResult fail;
    if (!needTime(args, QStringLiteral("position"), position, fail)) {
        return fail;
    }
    if (argBool(args, QStringLiteral("all_tracks"), false)) {
        // 位置にあるすべてのトラックのクリップを一度に切る（画面の「すべてのトラックを切る」と同じ）
        if (position <= 0 || position >= tl->duration()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("切る位置はタイムラインの内側にしてください（0 〜 %1 フレーム）").arg(tl->duration()));
        }
        QList<int> before;
        for (int id : tl->getItemsInRange(-1, position, position + 1, false)) {
            if (tl->isClip(id) && tl->getClipPosition(id) < position && tl->getClipPosition(id) + tl->getClipPlaytime(id) > position) {
                before.append(id);
            }
        }
        if (before.isEmpty()) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("位置 %1 フレームに、切れるクリップがありません").arg(position));
        }
        if (!TimelineFunctions::requestClipCutAll(tl, position)) {
            return ToolResult::fail(Code::Failed, QStringLiteral("切れませんでした。トラックがロックされている可能性があります"));
        }
        QJsonArray right;
        for (int id : tl->getItemsInRange(-1, position, position + 1, false)) {
            if (tl->isClip(id) && tl->getClipPosition(id) == position) {
                right.append(timelineClipJson(*tl, id));
            }
        }
        QJsonObject data;
        data.insert(QStringLiteral("cut_count"), int(before.size()));
        data.insert(QStringLiteral("right_clips"), right);
        return ToolResult::ok(data, QStringLiteral("すべてのトラックの位置 %1 フレームを切りました").arg(position));
    }
    int clipId = -1;
    int trackId = -1;
    if (hasIntArg(args, QStringLiteral("clip_id"))) {
        clipId = argInt(args, QStringLiteral("clip_id"), -1);
        if (!isPlacedClip(tl, clipId)) {
            return clipNotFound(clipId);
        }
        trackId = tl->getClipTrackId(clipId);
    } else if (hasIntArg(args, QStringLiteral("track_id"))) {
        trackId = argInt(args, QStringLiteral("track_id"), -1);
        if (!trackExists(tl, trackId)) {
            return trackNotFound(trackId);
        }
        for (int id : tl->getItemsInRange(trackId, position, position + 1, false)) {
            if (tl->isClip(id)) {
                clipId = id;
                break;
            }
        }
        if (clipId < 0) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("track_id=%1 の位置 %2 フレームにクリップがありません").arg(trackId).arg(position));
        }
    } else {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("clip_id か track_id のどちらかを指定してください"));
    }
    const int start = tl->getClipPosition(clipId);
    const int end = start + tl->getClipPlaytime(clipId);
    if (position <= start || position >= end) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("切る位置はクリップの内側にしてください（clip_id=%1 は %2〜%3 フレーム）").arg(clipId).arg(start).arg(end));
    }
    if (!TimelineFunctions::requestClipCut(tl, clipId, position)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("切れませんでした。トラックがロックされている可能性があります"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("left_clips"), groupJson(tl, clipId));
    // 切った位置から始まるクリップ（右側）を、同じトラックから探す
    QJsonArray right;
    for (int id : tl->getItemsInRange(trackId, position, position + 1, false)) {
        if (tl->isClip(id) && tl->getClipPosition(id) == position) {
            right.append(timelineClipJson(*tl, id));
        }
    }
    data.insert(QStringLiteral("right_clips"), right);
    return ToolResult::ok(data, QStringLiteral("クリップを切りました"));
}

ToolResult timelineDelete(const QJsonObject &args)
{
    auto tl = currentTimeline();
    std::vector<int> ids;
    if (args.value(QStringLiteral("clip_ids")).isArray()) {
        for (const QJsonValue &v : args.value(QStringLiteral("clip_ids")).toArray()) {
            ids.push_back(v.toInt(-1));
        }
    } else if (hasIntArg(args, QStringLiteral("clip_id"))) {
        ids.push_back(argInt(args, QStringLiteral("clip_id"), -1));
    }
    if (ids.empty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("clip_ids（クリップの id の配列）か clip_id を指定してください"));
    }
    for (int id : ids) {
        if (!isPlacedClip(tl, id)) {
            return clipNotFound(id);
        }
    }
    const bool ripple = argBool(args, QStringLiteral("ripple"), false);
    // 後で隙間を詰めるため、消す前の場所を覚えておく
    std::set<std::pair<int, int>> gaps;
    if (ripple) {
        for (int id : ids) {
            gaps.insert({tl->getClipTrackId(id), tl->getClipPosition(id)});
        }
    }
    int deleted = 0;
    for (int id : ids) {
        if (!tl->isClip(id)) {
            continue; // グループで一緒に消えた
        }
        if (!tl->requestItemDeletion(id, true)) {
            return ToolResult::fail(Code::Failed, QStringLiteral("clip_id=%1 を削除できませんでした。トラックがロックされている可能性があります").arg(id));
        }
        ++deleted;
    }
    int closed = 0;
    // 後ろの位置から詰める（前を詰めると後ろの位置がずれるため）
    for (auto it = gaps.rbegin(); it != gaps.rend(); ++it) {
        if (TimelineFunctions::requestDeleteBlankAt(tl, it->first, it->second, false)) {
            ++closed;
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("deleted"), deleted);
    if (ripple) {
        data.insert(QStringLiteral("gaps_closed"), closed);
    }
    return ToolResult::ok(data, QStringLiteral("%1 件のクリップを削除しました").arg(deleted));
}

ToolResult timelineSpeed(const QJsonObject &args)
{
    auto tl = currentTimeline();
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, clipId)) {
        return clipNotFound(clipId);
    }
    const TimeArg newDuration = readTime(args, QStringLiteral("duration"));
    if (!newDuration.valid()) {
        return ToolResult::fail(Code::BadArgument, newDuration.error);
    }
    {
        // 色・画像・タイトルのように長さに制限が無い素材は、速度を変えられない（画面でも使えない）。理由を出し分ける
        const auto binClip = pCore->projectItemModel()->getClipByBinID(tl->getClipBinId(clipId));
        if (binClip && !binClip->hasLimitedDuration()) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("このクリップ（色・画像・タイトルなど、長さに制限が無い素材）は再生速度を変えられません。"
                                                   "長さを変えたい時は timeline_trim を使ってください。速度を変えられるのは映像・音声の素材のクリップです"));
        }
    }
    if (newDuration.present) {
        // 長さを決め、速度は（指定が無ければ）その長さに収まる倍率にする。画面の Alt を押したままのリサイズと同じ
        if (newDuration.frames <= 0) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("duration は 0 より大きくしてください"));
        }
        const int curLen = tl->getClipPlaytime(clipId);
        const double curSpeed = std::abs(tl->getClipSpeed(clipId));
        const double target = args.value(QStringLiteral("speed")).isDouble() ? args.value(QStringLiteral("speed")).toDouble(0)
                                                                             : curSpeed * double(curLen) / double(newDuration.frames);
        if (!(target >= 0.05 && target <= 100.0)) {
            return ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("その長さにするには倍率 %1 が要りますが、0.05〜100 の範囲に収まりません。duration を変えてください").arg(target));
        }
        const bool fromEnd = argString(args, QStringLiteral("edge")) != QLatin1String("start");
        const int got = tl->requestClipResizeAndTimeWarp(clipId, newDuration.frames, fromEnd, -1, true, target * 100.0);
        if (got < 0) {
            return ToolResult::fail(
                Code::Failed,
                QStringLiteral("長さと速度を同時に変えられませんでした。伸ばした先が他のクリップと重なる、またはロックされている可能性があります"));
        }
        QJsonObject data;
        data.insert(QStringLiteral("speed"), target);
        data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
        return ToolResult::ok(data, QStringLiteral("長さを %1 フレーム、速度を %2 倍にしました").arg(newDuration.frames).arg(target));
    }
    const double speed = args.value(QStringLiteral("speed")).toDouble(0);
    if (!(speed >= 0.05 && speed <= 100.0)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("speed は倍率で、0.05〜100 の数にしてください（2 なら 2 倍速、0.5 なら半分の速さ）"));
    }
    const bool pitch = argBool(args, QStringLiteral("pitch_compensation"), false);
    // resize は change_duration と同じ意味（画面の「速度に合わせてクリップをリサイズする」）。両方あれば resize を使う
    const bool changeDuration =
        args.contains(QStringLiteral("resize")) ? argBool(args, QStringLiteral("resize"), true) : argBool(args, QStringLiteral("change_duration"), true);
    if (!tl->requestClipTimeWarp(clipId, speed * 100.0, pitch, changeDuration)) {
        return ToolResult::fail(
            Code::Failed, QStringLiteral("速度を変えられませんでした。伸ばした先が他のクリップと重なる、またはこの種類のクリップには使えない可能性があります"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
    return ToolResult::ok(data, QStringLiteral("再生速度を %1 倍にしました").arg(speed));
}

// ---- build_sequence ----

ToolResult buildSequence(const QJsonObject &args)
{
    auto tl = currentTimeline();
    if (!hasIntArg(args, QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id（並べる映像トラック）を指定してください"));
    }
    const int trackId = argInt(args, QStringLiteral("track_id"), -1);
    if (!trackExists(tl, trackId)) {
        return trackNotFound(trackId);
    }
    if (!args.value(QStringLiteral("items")).isArray() || args.value(QStringLiteral("items")).toArray().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("items（素材の区間の配列。[{bin_id, in, out}, …]）を指定してください"));
    }
    int cursor = 0;
    const TimeArg startArg = readTime(args, QStringLiteral("start"));
    if (!startArg.valid()) {
        return ToolResult::fail(Code::BadArgument, startArg.error);
    }
    cursor = startArg.present ? std::max(0, startArg.frames) : 0;
    const QString mode = argString(args, QStringLiteral("mode")).isEmpty() ? QStringLiteral("both") : argString(args, QStringLiteral("mode"));
    if (mode != QLatin1String("both") && mode != QLatin1String("video")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("mode は both か video にしてください"));
    }
    QJsonArray placed;
    int index = 0;
    for (const QJsonValue &value : args.value(QStringLiteral("items")).toArray()) {
        const QJsonObject item = value.toObject();
        InsertRequest req;
        req.binId = argString(item, QStringLiteral("bin_id"));
        req.mode = mode;
        req.trackId = trackId;
        req.position = cursor;
        ToolResult fail;
        if (!readRange(item, req, fail)) {
            QJsonObject extra = fail.data;
            extra.insert(QStringLiteral("failed_index"), index);
            return ToolResult::fail(Code::BadArgument, QStringLiteral("items[%1]: %2").arg(index).arg(fail.data.value(QStringLiteral("message")).toString()),
                                    extra);
        }
        int clipId = -1;
        if (auto problem = insertOne(tl, req, clipId)) {
            QJsonObject extra = problem->data;
            extra.insert(QStringLiteral("failed_index"), index);
            const QString message = problem->data.value(QStringLiteral("message")).toString();
            return ToolResult::fail(problem->data.value(QStringLiteral("code")).toString(Code::Failed),
                                    QStringLiteral("items[%1]: %2（全体を取り消しました）").arg(index).arg(message), extra);
        }
        const int length = tl->getClipPlaytime(clipId);
        QJsonObject p;
        p.insert(QStringLiteral("index"), index);
        p.insert(QStringLiteral("clip_id"), clipId);
        putTime(p, QStringLiteral("position"), cursor);
        putTime(p, QStringLiteral("duration"), length);
        placed.append(p);
        cursor += length;
        ++index;
    }
    QJsonObject data;
    data.insert(QStringLiteral("placed"), placed);
    putTime(data, QStringLiteral("end"), cursor);
    return ToolResult::ok(data, QStringLiteral("%1 件を隙間なく並べました").arg(placed.size()));
}

// ---- timeline_state / guide_add ----

ToolResult timelineState(const QJsonObject &)
{
    return ToolResult::ok(timelineStateJson(*currentTimeline()));
}

ToolResult guideAdd(const QJsonObject &args)
{
    auto tl = currentTimeline();
    int position = 0;
    ToolResult fail;
    if (!needTime(args, QStringLiteral("position"), position, fail)) {
        return fail;
    }
    auto guides = tl->getGuideModel();
    if (!guides) {
        return ToolResult::fail(Code::NotReady, QStringLiteral("ガイドを扱える状態ではありません"));
    }
    int category = -1;
    if (hasIntArg(args, QStringLiteral("category"))) {
        category = argInt(args, QStringLiteral("category"), -1);
        if (!pCore->markerTypes.contains(category)) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("category=%1 というガイドの種類はありません").arg(category));
        }
    }
    const QString comment = argString(args, QStringLiteral("comment"));
    // 公開されている addMarker は、自分で undo を積む（編集ツールのマクロの中なので、題名は「AI: 」になる）
    if (!guides->addMarker(GenTime(position, pCore->getCurrentFps()), comment, category)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("ガイドを追加できませんでした"));
    }
    QJsonObject data;
    putTime(data, QStringLiteral("position"), position);
    data.insert(QStringLiteral("comment"), comment);
    return ToolResult::ok(data, QStringLiteral("ガイドを追加しました"));
}

QJsonObject clipIdProp(const QString &description = QStringLiteral("タイムライン上のクリップの id（timeline_state の clip_id）"))
{
    return Schema::integer(description);
}

QJsonObject timeProps(const QString &key, const QString &what)
{
    QJsonObject props;
    props.insert(key, Schema::num(QStringLiteral("%1（秒。\"00:00:12.5\" の文字列も可）").arg(what)));
    props.insert(key + QStringLiteral("_frame"), Schema::integer(QStringLiteral("%1（フレーム。秒の代わりに指定）").arg(what)));
    return props;
}

QJsonObject merge(QJsonObject base, const QJsonObject &more)
{
    for (auto it = more.begin(); it != more.end(); ++it) {
        base.insert(it.key(), it.value());
    }
    return base;
}

} // namespace

void registerTimelineTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("track_list");
        d.description = QStringLiteral("トラックの一覧（track_id・種類・名前・ロック・無効・クリップ数）。上のトラックから順");
        d.inputSchema = Schema::object({});
        d.readOnly = true;
        d.sync = trackList;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("track_add");
        d.description = QStringLiteral("トラックを追加する。映像は一番上へ、音声は一番下へ入る");
        d.inputSchema =
            Schema::object({{QStringLiteral("type"), Schema::enumStr({QStringLiteral("video"), QStringLiteral("audio")}, QStringLiteral("トラックの種類"))},
                            {QStringLiteral("name"), Schema::str(QStringLiteral("トラックの名前（省略可）"))}},
                           {QStringLiteral("type")});
        d.edits = true;
        d.undoTitle = QStringLiteral("トラックを追加");
        d.sync = trackAdd;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("track_mute");
        d.description = QStringLiteral("トラックを無効にする（映像は非表示、音声はミュート）か、有効に戻す");
        d.inputSchema = Schema::object({{QStringLiteral("track_id"), Schema::integer(QStringLiteral("track_list の track_id"))},
                                        {QStringLiteral("muted"), Schema::boolean(QStringLiteral("true で無効、false で有効に戻す。省略は true"))}},
                                       {QStringLiteral("track_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("トラックの有効・無効");
        d.sync = trackMute;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_insert");
        d.description = QStringLiteral("ビンの素材をタイムラインへ置く。映像付きの素材は、対になる音声が下の音声トラックへ入る（グループになる）。対になる音声"
                                       "トラックが無ければ作り、created_audio_tracks に track_id を返す"
                                       "（作りたくない時は mode: video）。位置が他のクリップと重なると失敗する");
        d.inputSchema = Schema::object(
            merge(merge(merge({{QStringLiteral("bin_id"), Schema::str(QStringLiteral("素材の bin_id（media_list）"))},
                               {QStringLiteral("track_id"), Schema::integer(QStringLiteral("置くトラック。both・video は映像トラック、audio は音声トラック"))},
                               {QStringLiteral("mode"), Schema::enumStr({QStringLiteral("both"), QStringLiteral("video"), QStringLiteral("audio")},
                                                                        QStringLiteral("both: 映像と音声（既定）、video: 映像だけ、audio: 音声だけ"))}},
                              timeProps(QStringLiteral("position"), QStringLiteral("置く位置（タイムライン上）"))),
                        timeProps(QStringLiteral("in"), QStringLiteral("素材の使い始め（省略は頭から）"))),
                  timeProps(QStringLiteral("out"), QStringLiteral("素材の使い終わり。その位置は含まない（省略は最後まで）"))),
            {QStringLiteral("bin_id"), QStringLiteral("track_id")}, QString());
        d.edits = true;
        d.undoTitle = QStringLiteral("クリップを挿入");
        d.sync = timelineInsert;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_move");
        d.description = QStringLiteral("クリップを移動する。グループの相方（映像と音声）も一緒に動く");
        d.inputSchema = Schema::object(merge({{QStringLiteral("clip_id"), clipIdProp()},
                                              {QStringLiteral("track_id"), Schema::integer(QStringLiteral("移動先のトラック（省略は今のトラックのまま）"))}},
                                             timeProps(QStringLiteral("position"), QStringLiteral("新しい開始位置"))),
                                       {QStringLiteral("clip_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("クリップを移動");
        d.sync = timelineMove;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_trim");
        d.description = QStringLiteral("クリップの頭か尻を、タイムライン上の指定した位置まで縮める・伸ばす（素材の範囲内）");
        d.inputSchema = Schema::object(
            merge({{QStringLiteral("clip_id"), clipIdProp()},
                   {QStringLiteral("edge"), Schema::enumStr({QStringLiteral("start"), QStringLiteral("end")}, QStringLiteral("start: 頭、end: 尻"))}},
                  timeProps(QStringLiteral("at"), QStringLiteral("その端の新しい位置（タイムライン上）"))),
            {QStringLiteral("clip_id"), QStringLiteral("edge")});
        d.edits = true;
        d.undoTitle = QStringLiteral("クリップをトリム");
        d.sync = timelineTrim;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_cut");
        d.description = QStringLiteral("クリップを指定した位置で 2 つに切る。clip_id か、track_id と位置のどちらかで対象を決める。all_tracks: true "
                                       "なら、位置にあるすべてのトラックのクリップを一度に切る");
        d.inputSchema = Schema::object(
            merge({{QStringLiteral("clip_id"), clipIdProp()},
                   {QStringLiteral("track_id"), Schema::integer(QStringLiteral("clip_id の代わりに、このトラックの position にあるクリップを切る"))},
                   {QStringLiteral("all_tracks"),
                    Schema::boolean(QStringLiteral("true で、clip_id・track_id を使わず、position にあるすべてのトラックのクリップを切る。省略は false"))}},
                  timeProps(QStringLiteral("position"), QStringLiteral("切る位置（タイムライン上）"))));
        d.edits = true;
        d.undoTitle = QStringLiteral("クリップを切る");
        d.sync = timelineCut;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_delete");
        d.description = QStringLiteral("クリップを削除する。ripple が true なら、消した跡の隙間を詰める");
        d.inputSchema =
            Schema::object({{QStringLiteral("clip_ids"), Schema::array(Schema::integer(QStringLiteral("clip_id")), QStringLiteral("消すクリップの id の配列"))},
                            {QStringLiteral("clip_id"), clipIdProp(QStringLiteral("1 件だけ消す時は、配列の代わりにこちら"))},
                            {QStringLiteral("ripple"), Schema::boolean(QStringLiteral("true で隙間を詰める。省略は false"))}});
        d.edits = true;
        d.undoTitle = QStringLiteral("クリップを削除");
        d.sync = timelineDelete;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_speed");
        d.description = QStringLiteral(
            "クリップの再生速度を変える（倍率）。速くすると短くなり、遅くすると長くなる。duration（秒。duration_frame も可）を付けると、"
            "クリップの長さをその長さに合わせたうえで速度を決める（speed を省けば、その長さに収まる倍率にする。画面で Alt を押したままリサイズするのと同じ）");
        QJsonObject speedProps = merge(
            {{QStringLiteral("clip_id"), clipIdProp()},
             {QStringLiteral("speed"), Schema::num(QStringLiteral("倍率。2 なら 2 倍速、0.5 なら半分の速さ（0.05〜100）。duration を付ける時は省略できる"))},
             {QStringLiteral("pitch_compensation"), Schema::boolean(QStringLiteral("音の高さを保つ。省略は false"))},
             {QStringLiteral("change_duration"), Schema::boolean(QStringLiteral("速度に合わせてクリップの長さを変える。省略は true"))},
             {QStringLiteral("resize"),
              Schema::boolean(QStringLiteral("change_duration と同じ（画面の「速度に合わせてリサイズ」）。false なら長さを保ち、使う素材の範囲が変わる"))},
             {QStringLiteral("edge"), Schema::enumStr({QStringLiteral("end"), QStringLiteral("start")},
                                                      QStringLiteral("duration を付ける時、どちら側を動かすか。省略は end（終わりを動かす）"))}},
            timeProps(QStringLiteral("duration"), QStringLiteral("クリップの新しい長さ。speed と同時に長さを決める時に使う")));
        d.inputSchema = Schema::object(speedProps, {QStringLiteral("clip_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("再生速度を変更");
        d.sync = timelineSpeed;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("build_sequence");
        d.description = QStringLiteral("素材の区間の並びを受け、指定した映像トラックへ隙間なく順に並べる（undo は 1 回。1 件でも失敗したら全体を取り消す）");
        QJsonObject itemProps = merge(merge({{QStringLiteral("bin_id"), Schema::str(QStringLiteral("素材の bin_id"))}},
                                            timeProps(QStringLiteral("in"), QStringLiteral("素材の使い始め（省略は頭から）"))),
                                      timeProps(QStringLiteral("out"), QStringLiteral("素材の使い終わり。その位置は含まない（省略は最後まで）")));
        d.inputSchema = Schema::object(merge({{QStringLiteral("track_id"), Schema::integer(QStringLiteral("並べる映像トラック"))},
                                              {QStringLiteral("items"), Schema::array(Schema::object(itemProps, {QStringLiteral("bin_id")}),
                                                                                      QStringLiteral("並べる素材の区間（上から順）"))},
                                              {QStringLiteral("mode"), Schema::enumStr({QStringLiteral("both"), QStringLiteral("video")},
                                                                                       QStringLiteral("both: 映像と音声（既定）、video: 映像だけ"))}},
                                             timeProps(QStringLiteral("start"), QStringLiteral("並べ始める位置（省略は 0）"))),
                                       {QStringLiteral("track_id"), QStringLiteral("items")});
        d.edits = true;
        d.undoTitle = QStringLiteral("素材を並べる");
        d.sync = buildSequence;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_state");
        d.description = QStringLiteral("タイムライン全体の状態（トラック・クリップ・合成・ミックス・エフェクト・字幕・ガイド・長さ・fps）");
        d.inputSchema = Schema::object({});
        d.readOnly = true;
        d.sync = timelineState;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("guide_add");
        d.description = QStringLiteral("タイムラインにガイド（印）を追加する。同じ位置に既にあれば、題名と種類を置き換える");
        d.inputSchema = Schema::object(merge({{QStringLiteral("comment"), Schema::str(QStringLiteral("ガイドの名前"))},
                                              {QStringLiteral("category"), Schema::integer(QStringLiteral("ガイドの種類の番号（省略は既定の種類）"))}},
                                             timeProps(QStringLiteral("position"), QStringLiteral("ガイドの位置"))));
        d.edits = true;
        d.undoTitle = QStringLiteral("ガイドを追加");
        d.sync = guideAdd;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
