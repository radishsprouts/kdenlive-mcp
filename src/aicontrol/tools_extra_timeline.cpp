/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * タイムライン編集のツール:
 * timeline_ripple_trim / timeline_slip / timeline_roll / timeline_time_remap / timeline_insert_zone / timeline_extract_zone /
 * timeline_space / timeline_split_av / timeline_enable / timeline_group / timeline_copy / timeline_paste /
 * track_delete / track_move / track_set
 */

#include "toolhelpers.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "definitions.h"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "macros.hpp"
#include "mlt++/MltProperties.h"
#include "timeline2/model/clipmodel.hpp"
#include "timeline2/model/timelinefunctions.hpp"
#include "undohelper.hpp"
#include "utils/gentime.h"

#include <QDomDocument>
#include <QHash>
#include <QMap>
#include <QPoint>
#include <QVector>
#include <memory>
#include <set>

namespace AiControl {

namespace {

using namespace H;

// ---- timeline_ripple_trim ----

ToolResult timelineRippleTrim(const QJsonObject &args)
{
    auto tl = timeline();
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, clipId)) {
        return clipNotFound(clipId);
    }
    const QString edge = argString(args, QStringLiteral("edge"));
    if (edge != QLatin1String("start") && edge != QLatin1String("end")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("edge は \"start\"（頭）か \"end\"（尻）にしてください"));
    }
    int size = 0;
    ToolResult fail;
    if (!needTime(args, QStringLiteral("duration"), size, fail)) {
        return fail;
    }
    if (size < 1) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("duration（トリム後のクリップの長さ）は 1 フレーム以上にしてください"));
    }
    const bool right = edge == QLatin1String("end");
    const int result = tl->requestItemRippleResize(tl, clipId, size, right, true, argBool(args, QStringLiteral("move_guides"), false), -1, false);
    if (result < 0) {
        return ToolResult::fail(
            Code::Failed,
            QStringLiteral("リップルトリムできませんでした。素材の長さを超えている、ロックされたトラックがある、またはクリップが他と重なる可能性があります"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
    return ToolResult::ok(data, QStringLiteral("リップルトリムしました（後ろのクリップが詰まる・ずれる）"));
}

// ---- timeline_slip ----

ToolResult timelineSlip(const QJsonObject &args)
{
    auto tl = timeline();
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, clipId)) {
        return clipNotFound(clipId);
    }
    int offset = 0;
    bool present = false;
    ToolResult fail;
    if (!signedFrames(args, QStringLiteral("offset"), offset, present, fail)) {
        return fail;
    }
    if (!present || offset == 0) {
        return ToolResult::fail(
            Code::BadArgument, QStringLiteral("offset（素材の中身をずらす量。秒で、負なら前へ。offset_frame でフレーム指定も可。0 は不可）を指定してください"));
    }
    // 画面のスリップ（requestClipSlip）の向きは「素材の中身を後ろへずらす量」で、正だと使い始めが前へ戻る。
    // この窓口の offset は「使う区間を素材の後ろへ進める量」（正で使い始めが進む）なので、符号を反転して渡す
    const int inBefore = tl->getClipIn(clipId);
    const int outBefore = inBefore + tl->getClipPlaytime(clipId) - 1;
    const auto binClip = pCore->projectItemModel()->getClipByBinID(tl->getClipBinId(clipId));
    const int sourceLength = binClip && binClip->hasLimitedDuration() ? int(binClip->frameDuration()) : -1;
    if (inBefore + offset < 0 || (sourceLength > 0 && outBefore + offset > sourceLength - 1)) {
        QString range = QStringLiteral("使い始めが素材の頭（0）より前");
        if (inBefore + offset >= 0) {
            range = QStringLiteral("使い終わりが素材の終わり（%1 フレーム）より後ろ").arg(sourceLength);
        }
        return ToolResult::fail(
            Code::BadArgument,
            QStringLiteral("その量（%1 フレーム）ずらすと%2になります。今の使う区間は素材の %3〜%4 フレームです。offset は %5〜%6 フレームの範囲にしてください")
                .arg(offset)
                .arg(range)
                .arg(inBefore)
                .arg(outBefore)
                .arg(-inBefore)
                .arg(sourceLength > 0 ? sourceLength - 1 - outBefore : 0));
    }
    const int real = tl->requestClipSlip(clipId, -offset, true, false);
    if (real == 0) {
        return ToolResult::fail(Code::Failed, QStringLiteral("スリップできませんでした。トラックがロックされている可能性があります"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("requested_offset_frame"), offset);
    data.insert(QStringLiteral("applied_offset_frame"), -real);
    data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
    return ToolResult::ok(data, QStringLiteral("使う区間を素材の %1 フレーム後ろへずらしました（クリップの位置と長さは変わりません）").arg(-real));
}

// ---- timeline_roll ----

ToolResult timelineRoll(const QJsonObject &args)
{
    auto tl = timeline();
    const int leftId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, leftId)) {
        return clipNotFound(leftId);
    }
    int at = 0;
    ToolResult fail;
    if (!needTime(args, QStringLiteral("at"), at, fail)) {
        return fail;
    }
    const int trackId = tl->getClipTrackId(leftId);
    const int leftStart = tl->getClipPosition(leftId);
    const int boundary = leftStart + tl->getClipPlaytime(leftId);
    const int rightId = tl->getClipByPosition(trackId, boundary);
    if (rightId < 0 || !tl->isClip(rightId) || tl->getClipPosition(rightId) != boundary) {
        return ToolResult::fail(
            Code::BadArgument,
            QStringLiteral("clip_id のクリップの直後に、隙間なく続くクリップがありません。ロールは隣り合う 2 つのクリップの境目を動かす操作です"));
    }
    const int rightEnd = boundary + tl->getClipPlaytime(rightId);
    if (at <= leftStart || at >= rightEnd) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("at は 2 つのクリップの内側にしてください（%1〜%2 フレームの間）").arg(leftStart).arg(rightEnd));
    }
    if (at == boundary) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("at が今の境目（%1 フレーム）と同じです").arg(boundary));
    }
    const int leftSize = at - leftStart;
    const int rightSize = rightEnd - at;
    bool ok = true;
    if (at > boundary) {
        // 境目を後ろへ。重ならないよう、右を先に縮め、その後に左を伸ばす
        ok = tl->requestItemResize(rightId, rightSize, false, true, -1, false) >= 0 && tl->requestItemResize(leftId, leftSize, true, true, -1, false) >= 0;
    } else {
        // 境目を前へ。左を先に縮め、その後に右を伸ばす
        ok = tl->requestItemResize(leftId, leftSize, true, true, -1, false) >= 0 && tl->requestItemResize(rightId, rightSize, false, true, -1, false) >= 0;
    }
    if (!ok) {
        return ToolResult::fail(Code::Failed, QStringLiteral("ロールできませんでした。素材の長さを超える、またはトラックがロックされている可能性があります"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("left"), timelineClipJson(*tl, leftId));
    data.insert(QStringLiteral("right"), timelineClipJson(*tl, rightId));
    return ToolResult::ok(data, QStringLiteral("境目を %1 フレームへ動かしました").arg(at));
}

// ---- timeline_time_remap ----

QString remapMapData(const QMap<int, int> &keyframes)
{
    QStringList result;
    Mlt::Properties props;
    props.set("_profile", pCore->getProjectProfile().get_profile(), 0);
    for (auto it = keyframes.cbegin(); it != keyframes.cend(); ++it) {
        // 最後のキーフレームの at は「クリップの終わり（長さ）」で、Kdenlive の画面が最後のキーフレームを
        // 「最後のフレームの 1 つ後ろ」に保存するのと同じ値になる。途中のキーフレームは画面と同じフレーム位置
        result << QStringLiteral("%1=%2").arg(props.frames_to_time(it.key(), mlt_time_clock)).arg(GenTime(it.value(), pCore->getCurrentFps()).seconds());
    }
    return result.join(QLatin1Char(';'));
}

ToolResult timelineTimeRemap(const QJsonObject &args)
{
    auto tl = timeline();
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, clipId)) {
        return clipNotFound(clipId);
    }
    const bool enabled = argBool(args, QStringLiteral("enabled"), true);
    auto clip = AiControlAccess::clip(tl, clipId);
    if (!enabled) {
        if (!clip->hasTimeRemap()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("このクリップにタイムリマップは付いていません"));
        }
        if (!tl->requestClipTimeRemap(clipId, false)) {
            return ToolResult::fail(Code::Failed, QStringLiteral("タイムリマップを外せませんでした"));
        }
        QJsonObject data;
        data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
        return ToolResult::ok(data, QStringLiteral("タイムリマップを外しました"));
    }

    // キーフレームを先に検証する（有効にしてから失敗して取り消すより、前もって弾く）
    const QJsonArray frames = args.value(QStringLiteral("keyframes")).toArray();
    QMap<int, int> keyframes; // クリップの先頭からのフレーム → 素材の先頭からのフレーム
    for (int i = 0; i < frames.size(); ++i) {
        const QJsonObject kf = frames.at(i).toObject();
        const TimeArg at = readTime(kf, QStringLiteral("at"));
        const TimeArg source = readTime(kf, QStringLiteral("source"));
        if (!at.valid() || !source.valid()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("keyframes[%1]: %2").arg(i).arg(!at.valid() ? at.error : source.error));
        }
        if (!at.present || !source.present) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("keyframes[%1]: at（クリップの先頭からの位置）と source（素材の先頭からの位置）を指定してください").arg(i));
        }
        keyframes.insert(at.frames, source.frames);
    }
    if (!keyframes.isEmpty() && keyframes.size() < 2) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("keyframes は 2 点以上にしてください（最初と最後を含める）"));
    }

    if (!clip->hasTimeRemap() && !tl->requestClipTimeRemap(clipId, true)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("タイムリマップを有効にできませんでした。このクリップの種類には使えない可能性があります"));
    }
    if (keyframes.isEmpty()) {
        QJsonObject data;
        data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
        data.insert(QStringLiteral("time_map"), AiControlAccess::clip(tl, clipId)->getRemapValues().value(QStringLiteral("time_map")));
        return ToolResult::ok(data, QStringLiteral("タイムリマップを有効にしました（keyframes を渡すと速度を変えられます）"));
    }

    clip = AiControlAccess::clip(tl, clipId);
    const int in = tl->getClipIn(clipId);
    // Kdenlive のキーフレームは、クリップの先頭ではなく素材の先頭からのフレームで持つ
    QMap<int, int> absolute;
    for (auto it = keyframes.cbegin(); it != keyframes.cend(); ++it) {
        absolute.insert(in + it.key(), it.value());
    }
    const QString oldData = clip->getRemapValues().value(QStringLiteral("time_map"));
    const QString newData = remapMapData(absolute);
    std::vector<int> targets = {clipId};
    const int partner = tl->getClipSplitPartner(clipId);
    if (partner > -1 && tl->isClip(partner) && tl->getClipTrackId(partner) != -1) {
        if (!AiControlAccess::clip(tl, partner)->hasTimeRemap() && !tl->requestClipTimeRemap(partner, true)) {
            return ToolResult::fail(Code::Failed, QStringLiteral("音声側のクリップのタイムリマップを有効にできませんでした"));
        }
        targets.push_back(partner);
    }

    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    const int newLength = keyframes.lastKey();
    if (newLength != tl->getClipPlaytime(clipId)) {
        // 先に長さを合わせる（後からだと、新しい速度のキーフレームが切られる）
        for (int id : targets) {
            int size = newLength;
            if (!tl->requestItemResize(id, size, true, true, undo, redo)) {
                undo();
                return ToolResult::fail(
                    Code::Failed,
                    QStringLiteral("キーフレームの最後の位置にクリップの長さを合わせられませんでした（後ろに他のクリップがある可能性があります）"));
            }
        }
    }
    std::weak_ptr<TimelineItemModel> weak = tl;
    auto setData = [weak, targets](const QString &data) {
        auto model = weak.lock();
        if (!model) {
            return false;
        }
        for (int id : targets) {
            if (model->isClip(id)) {
                AiControlAccess::clip(model, id)->setRemapValue(QStringLiteral("time_map"), data);
            }
        }
        return true;
    };
    Fun localRedo = [setData, newData]() { return setData(newData); };
    Fun localUndo = [setData, oldData]() { return setData(oldData); };
    localRedo();
    PUSH_LAMBDA(localRedo, redo);
    PUSH_FRONT_LAMBDA(localUndo, undo);
    pCore->pushUndo(undo, redo, QStringLiteral("タイムリマップのキーフレーム"));

    QJsonObject data;
    data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
    data.insert(QStringLiteral("time_map"), clip->getRemapValues().value(QStringLiteral("time_map")));
    return ToolResult::ok(data, QStringLiteral("タイムリマップのキーフレームを %1 点打ちました").arg(keyframes.size()));
}

// ---- timeline_insert_zone / timeline_extract_zone ----

bool readTrackIds(const QJsonObject &args, QList<int> &ids, ToolResult &fail)
{
    const std::vector<int> v = readIntArray(args, QStringLiteral("track_ids"));
    if (v.empty()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("track_ids（対象のトラックの id の配列）を指定してください"));
        return false;
    }
    auto tl = timeline();
    for (int id : v) {
        if (!trackExists(tl, id) || tl->isSubtitleTrack(id)) {
            fail = trackNotFound(id);
            return false;
        }
        ids.append(id);
    }
    return true;
}

bool readZone(const QJsonObject &args, QPoint &zone, ToolResult &fail)
{
    int in = 0;
    int out = 0;
    if (!needTime(args, QStringLiteral("in"), in, fail) || !needTime(args, QStringLiteral("out"), out, fail)) {
        return false;
    }
    if (out <= in) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("out は in より後にしてください（out はその位置を含みません）"));
        return false;
    }
    zone = QPoint(in, out);
    return true;
}

ToolResult timelineInsertZone(const QJsonObject &args)
{
    auto tl = timeline();
    const QString binId = argString(args, QStringLiteral("bin_id"));
    auto model = pCore->projectItemModel();
    if (binId.isEmpty() || !model->hasClip(binId)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("bin_id=%1 の素材がありません。media_list で確かめてください").arg(binId));
    }
    auto bin = model->getClipByBinID(binId);
    if (!bin || !bin->statusReady()) {
        return ToolResult::fail(Code::NotReady, QStringLiteral("素材 bin_id=%1 の読み込みがまだ終わっていません").arg(binId));
    }
    QList<int> tracks;
    ToolResult fail;
    if (!readTrackIds(args, tracks, fail)) {
        return fail;
    }
    int position = 0;
    if (!needTime(args, QStringLiteral("position"), position, fail)) {
        return fail;
    }
    QPoint zone;
    if (!readZone(args, zone, fail)) {
        return fail;
    }
    if (zone.y() > int(bin->frameDuration())) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("out が素材の長さ（%1 フレーム）を超えています").arg(int(bin->frameDuration())));
    }
    const bool overwrite = argBool(args, QStringLiteral("overwrite"), false);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    // useTargets=false: 指定したトラックだけを使う（画面で選んでいるターゲットのトラックは見ない）
    const bool done = TimelineFunctions::insertZone(tl, tracks, binId, position, zone, overwrite, false, undo, redo);
    if (!done) {
        undo();
        return ToolResult::fail(
            Code::Failed,
            QStringLiteral("区間を挿入できませんでした。トラックがロックされている、または映像と音声のトラックの組み合わせが合っていない可能性があります"));
    }
    pCore->pushUndo(undo, redo, overwrite ? QStringLiteral("区間を上書き") : QStringLiteral("区間を挿入"));
    QJsonObject data;
    putTime(data, QStringLiteral("position"), position);
    putTime(data, QStringLiteral("duration"), zone.y() - zone.x());
    data.insert(QStringLiteral("overwrite"), overwrite);
    return ToolResult::ok(data, overwrite ? QStringLiteral("区間を上書きしました") : QStringLiteral("区間を挿入しました（後ろのクリップはずれます）"));
}

ToolResult timelineExtractZone(const QJsonObject &args)
{
    auto tl = timeline();
    QList<int> tracks;
    ToolResult fail;
    if (!readTrackIds(args, tracks, fail)) {
        return fail;
    }
    QPoint zone;
    if (!readZone(args, zone, fail)) {
        return fail;
    }
    const bool liftOnly = argBool(args, QStringLiteral("lift_only"), false);
    QVector<int> vec(tracks.begin(), tracks.end());
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    const bool done = TimelineFunctions::extractZoneWithUndo(tl, vec, zone, liftOnly, -1, {}, undo, redo);
    if (!done) {
        undo();
        return ToolResult::fail(Code::Failed, QStringLiteral("区間を取り除けませんでした。グループやロックされたトラックが邪魔している可能性があります"));
    }
    pCore->pushUndo(undo, redo, liftOnly ? QStringLiteral("区間を持ち上げ") : QStringLiteral("区間を抜き取り"));
    QJsonObject data;
    putTime(data, QStringLiteral("in"), zone.x());
    putTime(data, QStringLiteral("out"), zone.y());
    data.insert(QStringLiteral("lift_only"), liftOnly);
    return ToolResult::ok(data,
                          liftOnly ? QStringLiteral("区間を持ち上げました（跡は空白のまま）") : QStringLiteral("区間を抜き取りました（後ろが詰まります）"));
}

// ---- timeline_space ----

ToolResult timelineSpace(const QJsonObject &args)
{
    auto tl = timeline();
    const QString action = argString(args, QStringLiteral("action"));
    ToolResult fail;
    if (action == QLatin1String("insert") || action == QLatin1String("remove")) {
        int position = 0;
        int duration = 0;
        if (!needTime(args, QStringLiteral("position"), position, fail) || !needTime(args, QStringLiteral("duration"), duration, fail)) {
            return fail;
        }
        if (duration < 1) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("duration は 1 フレーム以上にしてください"));
        }
        QVector<int> tracks;
        for (int id : readIntArray(args, QStringLiteral("track_ids"))) {
            if (!trackExists(tl, id) || tl->isSubtitleTrack(id)) {
                return trackNotFound(id);
            }
            tracks << id;
        }
        if (action == QLatin1String("remove") && tracks.isEmpty()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("remove では track_ids（空白を詰めるトラック）を指定してください"));
        }
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        bool done = false;
        if (action == QLatin1String("insert")) {
            // track_ids を省くと全トラック
            done = TimelineFunctions::requestInsertSpace(tl, QPoint(position, position + duration), undo, redo, tracks);
        } else {
            done = TimelineFunctions::removeSpace(tl, QPoint(position, position + duration), undo, redo, tracks, false);
        }
        if (!done) {
            undo();
            return ToolResult::fail(Code::Failed,
                                    QStringLiteral("空白を操作できませんでした。ロックされたトラックがある、または詰める範囲に空白が足りない可能性があります"));
        }
        pCore->pushUndo(undo, redo, action == QLatin1String("insert") ? QStringLiteral("空白を挿入") : QStringLiteral("空白を削除"));
        QJsonObject data;
        putTime(data, QStringLiteral("position"), position);
        putTime(data, QStringLiteral("duration"), duration);
        return ToolResult::ok(data, action == QLatin1String("insert") ? QStringLiteral("空白を挿入しました") : QStringLiteral("空白を削除しました"));
    }
    if (action == QLatin1String("close_gap") || action == QLatin1String("close_gaps_from")) {
        if (!hasInt(args, QStringLiteral("track_id"))) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id を指定してください"));
        }
        const int trackId = argInt(args, QStringLiteral("track_id"), -1);
        if (!trackExists(tl, trackId)) {
            return trackNotFound(trackId);
        }
        int position = 0;
        if (!needTime(args, QStringLiteral("position"), position, fail)) {
            return fail;
        }
        bool done = false;
        if (action == QLatin1String("close_gap")) {
            done = TimelineFunctions::requestDeleteBlankAt(tl, trackId, position, argBool(args, QStringLiteral("all_tracks"), false));
        } else {
            done = TimelineFunctions::requestDeleteAllBlanksFrom(tl, trackId, position);
        }
        if (!done) {
            return ToolResult::fail(
                Code::Failed,
                QStringLiteral("隙間を詰められませんでした。その位置が空白でない、トラックがロックされている、または前後にクリップがない可能性があります"));
        }
        QJsonObject data;
        data.insert(QStringLiteral("track_id"), trackId);
        putTime(data, QStringLiteral("position"), position);
        return ToolResult::ok(data, QStringLiteral("隙間を詰めました"));
    }
    return ToolResult::fail(Code::BadArgument, QStringLiteral("action は insert・remove・close_gap・close_gaps_from のどれかにしてください"));
}

// ---- timeline_split_av ----

ToolResult timelineSplitAv(const QJsonObject &args)
{
    auto tl = timeline();
    const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
    if (!isPlacedClip(tl, clipId)) {
        return clipNotFound(clipId);
    }
    const QString mode = argString(args, QStringLiteral("mode"));
    if (mode == QLatin1String("extract_audio")) {
        QList<int> targets;
        for (int id : readIntArray(args, QStringLiteral("audio_track_ids"))) {
            if (!trackExists(tl, id) || !tl->isAudioTrack(id)) {
                return ToolResult::fail(Code::BadArgument, QStringLiteral("audio_track_ids に音声トラックでない id があります: %1").arg(id));
            }
            targets << id;
        }
        if (targets.isEmpty()) {
            // 省略は、映像トラックの対になる音声トラック
            const int mirror = tl->getMirrorAudioTrackId(tl->getClipTrackId(clipId));
            if (mirror > -1) {
                targets << mirror;
            }
        }
        if (targets.isEmpty()) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("音声を置くトラックが決められません。audio_track_ids（音声トラックの id）を指定してください"));
        }
        if (!TimelineFunctions::requestSplitAudio(tl, clipId, targets)) {
            return ToolResult::fail(
                Code::Failed,
                QStringLiteral(
                    "音声を取り出せませんでした。音声のないクリップ、すでに音声だけのクリップ、または置き場所のトラックが空いていない可能性があります"));
        }
    } else if (mode == QLatin1String("extract_video")) {
        const int target = hasInt(args, QStringLiteral("video_track_id")) ? argInt(args, QStringLiteral("video_track_id"), -1) : -1;
        if (target >= 0 && (!trackExists(tl, target) || tl->isAudioTrack(target))) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("video_track_id が映像トラックではありません"));
        }
        if (!TimelineFunctions::requestSplitVideo(tl, clipId, target)) {
            return ToolResult::fail(Code::Failed, QStringLiteral("映像を取り出せませんでした"));
        }
    } else if (mode == QLatin1String("video_only") || mode == QLatin1String("audio_only")) {
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        const PlaylistState::ClipState state = mode == QLatin1String("video_only") ? PlaylistState::VideoOnly : PlaylistState::AudioOnly;
        if (!TimelineFunctions::changeClipState(tl, clipId, state, undo, redo)) {
            undo();
            return ToolResult::fail(Code::Failed, QStringLiteral("クリップの状態を変えられませんでした。映像（音声）を持たないクリップは変えられません"));
        }
        pCore->pushUndo(undo, redo, mode == QLatin1String("video_only") ? QStringLiteral("映像だけにする") : QStringLiteral("音声だけにする"));
    } else {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("mode は extract_audio・extract_video・video_only・audio_only のどれかにしてください"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("clips"), groupJson(tl, clipId));
    return ToolResult::ok(data, QStringLiteral("映像と音声の分けかたを変えました（%1）").arg(mode));
}

// ---- timeline_enable ----

ToolResult timelineEnable(const QJsonObject &args)
{
    auto tl = timeline();
    const std::vector<int> ids = readClipIds(args);
    if (ids.empty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("clip_ids（クリップの id の配列）か clip_id を指定してください"));
    }
    if (!hasKey(args, QStringLiteral("enabled")) || !args.value(QStringLiteral("enabled")).isBool()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("enabled（true で有効、false で無効）を指定してください"));
    }
    const bool enabled = argBool(args, QStringLiteral("enabled"), true);
    for (int id : ids) {
        if (!isPlacedClip(tl, id)) {
            return clipNotFound(id);
        }
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QJsonArray changed;
    for (int id : ids) {
        const PlaylistState::ClipState current = tl->getClipState(id).first;
        const bool isDisabled = current == PlaylistState::Disabled;
        if (enabled == !isDisabled) {
            continue;
        }
        const PlaylistState::ClipState state =
            enabled ? (tl->isAudioTrack(tl->getClipTrackId(id)) ? PlaylistState::AudioOnly : PlaylistState::VideoOnly) : PlaylistState::Disabled;
        if (!TimelineFunctions::changeClipState(tl, id, state, undo, redo)) {
            undo();
            return ToolResult::fail(Code::Failed, QStringLiteral("clip_id=%1 の有効・無効を切り替えられませんでした").arg(id));
        }
        changed.append(id);
    }
    if (!changed.isEmpty()) {
        pCore->pushUndo(undo, redo, enabled ? QStringLiteral("クリップを有効にする") : QStringLiteral("クリップを無効にする"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("changed"), changed);
    data.insert(QStringLiteral("enabled"), enabled);
    return ToolResult::ok(data,
                          QStringLiteral("%1 件のクリップを%2にしました").arg(changed.size()).arg(enabled ? QStringLiteral("有効") : QStringLiteral("無効")));
}

// ---- timeline_group ----

ToolResult timelineGroup(const QJsonObject &args)
{
    auto tl = timeline();
    const QString action = argString(args, QStringLiteral("action"));
    const std::vector<int> ids = readClipIds(args);
    if (ids.empty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("clip_ids（クリップの id の配列）を指定してください"));
    }
    for (int id : ids) {
        if (!isPlacedClip(tl, id)) {
            return clipNotFound(id);
        }
    }
    QJsonObject data;
    if (action == QLatin1String("group")) {
        if (ids.size() < 2) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("グループにするには clip_ids に 2 つ以上のクリップが要ります"));
        }
        const std::unordered_set<int> set(ids.begin(), ids.end());
        const int groupId = tl->requestClipsGroup(set, true, GroupType::Normal);
        if (groupId < 0) {
            return ToolResult::fail(Code::Failed, QStringLiteral("グループにできませんでした"));
        }
        data.insert(QStringLiteral("group_id"), groupId);
        data.insert(QStringLiteral("clips"), groupJson(tl, ids.front()));
        return ToolResult::ok(data, QStringLiteral("グループにしました（移動・削除が一緒に効きます）"));
    }
    if (action == QLatin1String("ungroup")) {
        for (int id : ids) {
            if (tl->getGroupElements(id).size() < 2) {
                continue;
            }
            if (!tl->requestClipUngroup(id, true)) {
                return ToolResult::fail(Code::Failed, QStringLiteral("clip_id=%1 のグループを解除できませんでした").arg(id));
            }
        }
        data.insert(QStringLiteral("clips"), groupJson(tl, ids.front()));
        return ToolResult::ok(data, QStringLiteral("グループを解除しました"));
    }
    return ToolResult::fail(Code::BadArgument, QStringLiteral("action は group か ungroup にしてください"));
}

// ---- timeline_copy / timeline_paste ----

QHash<QString, QString> &clipboards()
{
    static QHash<QString, QString> store;
    return store;
}

QString &lastClipboardId()
{
    static QString id;
    return id;
}

ToolResult timelineCopy(const QJsonObject &args)
{
    auto tl = timeline();
    const std::vector<int> ids = readClipIds(args);
    if (ids.empty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("clip_ids（コピーするクリップの id の配列）を指定してください"));
    }
    std::unordered_set<int> set;
    for (int id : ids) {
        if (!isPlacedClip(tl, id)) {
            return clipNotFound(id);
        }
        set.insert(id);
        // グループの相方（映像と音声）も一緒にコピーする
        for (int partner : tl->getGroupElements(id)) {
            set.insert(partner);
        }
    }
    const QString text = TimelineFunctions::copyClips(tl, set, ids.front());
    if (text.isEmpty()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("コピーできませんでした"));
    }
    static int counter = 0;
    const QString copyId = QStringLiteral("copy%1").arg(++counter);
    clipboards().insert(copyId, text);
    lastClipboardId() = copyId;
    // 古いものを溜め込まない（直近の 8 件だけ持つ）
    if (clipboards().size() > 8) {
        QStringList keys = clipboards().keys();
        std::sort(keys.begin(), keys.end(), [](const QString &a, const QString &b) { return a.mid(4).toInt() < b.mid(4).toInt(); });
        while (keys.size() > 8) {
            clipboards().remove(keys.takeFirst());
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("copy_id"), copyId);
    data.insert(QStringLiteral("clip_count"), int(set.size()));
    return ToolResult::ok(data, QStringLiteral("%1 件のクリップをコピーしました（copy_id=%2。timeline_paste で貼れます）").arg(set.size()).arg(copyId));
}

ToolResult timelinePaste(const QJsonObject &args)
{
    auto tl = timeline();
    QString copyId = argString(args, QStringLiteral("copy_id"));
    if (copyId.isEmpty()) {
        copyId = lastClipboardId();
    }
    if (copyId.isEmpty() || !clipboards().contains(copyId)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("copy_id=%1 のコピーがありません。先に timeline_copy を呼んでください").arg(copyId));
    }
    if (!hasInt(args, QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("track_id（貼り付ける先のトラック。コピー元の主なクリップが入っていたトラックに対応する側）を指定してください"));
    }
    const int trackId = argInt(args, QStringLiteral("track_id"), -1);
    if (!trackExists(tl, trackId)) {
        return trackNotFound(trackId);
    }
    int position = 0;
    ToolResult fail;
    if (!needTime(args, QStringLiteral("position"), position, fail)) {
        return fail;
    }
    // requestItemCopy は undo を捨てるので使わず、undo を溜める版で貼る
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!TimelineFunctions::pasteClips(tl, clipboards().value(copyId), trackId, position, undo, redo, 0, -1, false)) {
        undo();
        QDomDocument copied;
        copied.setContent(clipboards().value(copyId));
        const QString sourceFps = copied.documentElement().attribute(QStringLiteral("fps"));
        const QString currentFps = QString::number(pCore->getCurrentFps());
        if (!sourceFps.isEmpty() && sourceFps != currentFps) {
            return ToolResult::fail(Code::Failed, QStringLiteral("コピー元のプロジェクト（%1 fps）と今のプロジェクト（%2 fps）のフレームレートが違うので、"
                                                                 "貼り付けませんでした。同じフレームレートのプロジェクトで貼ってください")
                                                      .arg(sourceFps, currentFps));
        }
        return ToolResult::fail(
            Code::Failed, QStringLiteral("貼り付けられませんでした。貼る位置が他のクリップと重なっている、またはトラックの種類が合わない可能性があります"));
    }
    pCore->pushUndo(undo, redo, QStringLiteral("クリップを貼り付け"));
    QJsonObject data;
    data.insert(QStringLiteral("copy_id"), copyId);
    data.insert(QStringLiteral("track_id"), trackId);
    putTime(data, QStringLiteral("position"), position);
    return ToolResult::ok(data, QStringLiteral("貼り付けました。新しい clip_id は timeline_state で確かめてください"));
}

// ---- track_delete / track_move / track_set ----

ToolResult trackDelete(const QJsonObject &args)
{
    auto tl = timeline();
    if (!hasInt(args, QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id を指定してください"));
    }
    const int trackId = argInt(args, QStringLiteral("track_id"), -1);
    if (!trackExists(tl, trackId) || tl->isSubtitleTrack(trackId)) {
        return trackNotFound(trackId);
    }
    const int clipCount = tl->getTrackClipsCount(trackId);
    if (clipCount > 0 && !argBool(args, QStringLiteral("force"), false)) {
        QJsonObject extra;
        extra.insert(QStringLiteral("clip_count"), clipCount);
        return ToolResult::fail(
            Code::Failed,
            QStringLiteral("このトラックには %1 件のクリップがあり、トラックと一緒に消えます。消してよいなら force: true を付けてください（undo で戻せます）")
                .arg(clipCount),
            extra);
    }
    if (!tl->requestTrackDeletion(trackId)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("トラックを削除できませんでした。最後の映像トラック・音声トラックは消せません"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("deleted_track_id"), trackId);
    data.insert(QStringLiteral("deleted_clips"), clipCount);
    return ToolResult::ok(data, QStringLiteral("トラックを削除しました"));
}

ToolResult trackMove(const QJsonObject &args)
{
    auto tl = timeline();
    if (!hasInt(args, QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id を指定してください"));
    }
    const int trackId = argInt(args, QStringLiteral("track_id"), -1);
    if (!trackExists(tl, trackId) || tl->isSubtitleTrack(trackId)) {
        return trackNotFound(trackId);
    }
    const QString direction = argString(args, QStringLiteral("direction"));
    if (direction != QLatin1String("up") && direction != QLatin1String("down")) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("direction は \"up\"（上）か \"down\"（下）にしてください。同じ種類のトラックの中で 1 つ動かします"));
    }
    if (!tl->requestTrackMove(tl, trackId, direction == QLatin1String("up"), true)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("トラックを動かせませんでした。同じ種類のトラックの端にある可能性があります"));
    }
    QJsonObject data = timelineTrackJson(*tl, trackId);
    return ToolResult::ok(data, QStringLiteral("トラックを動かしました"));
}

ToolResult trackSet(const QJsonObject &args)
{
    auto tl = timeline();
    if (!hasInt(args, QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id を指定してください"));
    }
    const int trackId = argInt(args, QStringLiteral("track_id"), -1);
    if (!trackExists(tl, trackId) || tl->isSubtitleTrack(trackId)) {
        return trackNotFound(trackId);
    }
    const bool hasLocked = hasKey(args, QStringLiteral("locked"));
    const bool hasName = hasKey(args, QStringLiteral("name"));
    const bool hasEffects = hasKey(args, QStringLiteral("effects_enabled"));
    const bool hasSolo = hasKey(args, QStringLiteral("solo"));
    if (!hasLocked && !hasName && !hasEffects && !hasSolo) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("locked・name・effects_enabled・solo のどれかを指定してください"));
    }
    if (hasLocked) {
        const bool lock = argBool(args, QStringLiteral("locked"), false);
        const bool now = tl->getTrackProperty(trackId, QStringLiteral("kdenlive:locked_track")).toInt() != 0;
        if (lock != now) {
            tl->setTrackLockedState(trackId, lock);
        }
    }
    if (hasName) {
        tl->setTrackName(trackId, argString(args, QStringLiteral("name")));
    }
    if (hasEffects) {
        const bool enable = argBool(args, QStringLiteral("effects_enabled"), true);
        auto stack = tl->getTrackEffectStackModel(trackId);
        if (stack && stack->isStackEnabled() != enable) {
            tl->setTrackStackEnabled(trackId, enable);
        }
    }
    if (hasSolo) {
        if (!tl->isAudioTrack(trackId)) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("solo は音声トラックにだけ使えます"));
        }
        const bool solo = argBool(args, QStringLiteral("solo"), true);
        // ミキサーのソロと同じく、ほかの音声トラックの "hide" を使う（"3" が無効、"1" が有効）。ミキサーの画面のボタンの表示は変わらない
        QMap<int, QString> before;
        QMap<int, QString> after;
        for (int id : tl->getTracksIds(true)) {
            before.insert(id, tl->getTrackProperty(id, QStringLiteral("hide")).toString());
            after.insert(id, (!solo || id == trackId) ? QStringLiteral("1") : QStringLiteral("3"));
        }
        std::weak_ptr<TimelineItemModel> weak = tl;
        auto apply = [weak](const QMap<int, QString> &values) {
            auto model = weak.lock();
            if (!model) {
                return false;
            }
            for (auto it = values.cbegin(); it != values.cend(); ++it) {
                if (model->isTrack(it.key())) {
                    model->setTrackProperty(it.key(), QStringLiteral("hide"), it.value());
                }
            }
            return true;
        };
        Fun redo = [apply, after]() { return apply(after); };
        Fun undo = [apply, before]() { return apply(before); };
        redo();
        pCore->pushUndo(undo, redo, solo ? QStringLiteral("ソロ") : QStringLiteral("ソロの解除"));
    }
    QJsonObject data = timelineTrackJson(*tl, trackId);
    return ToolResult::ok(data, QStringLiteral("トラックの設定を変えました"));
}

} // namespace

void registerExtraTimelineTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_ripple_trim");
        d.description = QStringLiteral(
            "リップルトリム。クリップの頭か尻を、新しい長さまで縮める・伸ばす。通常のトリム（timeline_trim）と違い、後ろのクリップが一緒に詰まる・ずれる");
        d.inputSchema = Schema::object(
            merge({{QStringLiteral("clip_id"), clipIdProp()},
                   {QStringLiteral("edge"), Schema::enumStr({QStringLiteral("start"), QStringLiteral("end")}, QStringLiteral("start: 頭、end: 尻"))},
                   {QStringLiteral("move_guides"), Schema::boolean(QStringLiteral("後ろのガイドも一緒にずらす。省略は false"))}},
                  timeProps(QStringLiteral("duration"), QStringLiteral("トリム後のクリップの長さ"))),
            {QStringLiteral("clip_id"), QStringLiteral("edge")});
        d.edits = true;
        d.undoTitle = QStringLiteral("リップルトリム");
        d.sync = timelineRippleTrim;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_slip");
        d.description = QStringLiteral("スリップ。クリップの位置と長さは変えず、素材の中身（使う区間）を前後にずらす。素材に余裕がないとずらせない");
        d.inputSchema = Schema::object({{QStringLiteral("clip_id"), clipIdProp()},
                                        {QStringLiteral("offset"), Schema::num(QStringLiteral("ずらす量（秒。負なら素材の前の方を使う）"))},
                                        {QStringLiteral("offset_frame"), Schema::integer(QStringLiteral("ずらす量（フレーム。秒の代わりに指定）"))}},
                                       {QStringLiteral("clip_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("スリップ");
        d.sync = timelineSlip;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_roll");
        d.description = QStringLiteral("ロール。隣り合う 2 つのクリップの境目を動かす（左の尻と右の頭が同時に動き、全体の長さは変わらない）");
        d.inputSchema = Schema::object(merge({{QStringLiteral("clip_id"), clipIdProp(QStringLiteral("境目の左側のクリップ"))}},
                                             timeProps(QStringLiteral("at"), QStringLiteral("境目の新しい位置（タイムライン上）"))),
                                       {QStringLiteral("clip_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("ロール");
        d.sync = timelineRoll;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_time_remap");
        d.description = QStringLiteral(
            "タイムリマップ（再生速度を途中で変える）。keyframes は「クリップの先頭から at の時点で、素材の source の位置を映す」の並び（2 点以上）。"
            "例: 最初は等速でゆっくりにしたい時は at と source の差を広げる。最後のキーフレームの位置にクリップの長さが合う。"
            "keyframes を省くと有効にするだけ。enabled=false で外す");
        QJsonObject kf = merge(timeProps(QStringLiteral("at"), QStringLiteral("クリップの先頭からの位置（再生の側）")),
                               timeProps(QStringLiteral("source"), QStringLiteral("素材の先頭からの位置（映す元の側）")));
        d.inputSchema = Schema::object({{QStringLiteral("clip_id"), clipIdProp()},
                                        {QStringLiteral("enabled"), Schema::boolean(QStringLiteral("省略は true。false でタイムリマップを外す"))},
                                        {QStringLiteral("keyframes"), Schema::array(Schema::object(kf), QStringLiteral("キーフレームの並び"))}},
                                       {QStringLiteral("clip_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("タイムリマップ");
        d.sync = timelineTimeRemap;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_insert_zone");
        d.description = QStringLiteral(
            "3 点編集。素材の in〜out の区間を、タイムラインの position へ入れる。overwrite=false は割り込ませる（後ろがずれる）、true は上書き。"
            "track_ids の先頭が入れる先のトラックで、映像と音声を同時に入れる時は両方のトラックを渡す");
        d.inputSchema =
            Schema::object(merge(merge(merge({{QStringLiteral("bin_id"), Schema::str(QStringLiteral("素材の bin_id"))},
                                              {QStringLiteral("track_ids"),
                                               Schema::array(Schema::integer(QStringLiteral("track_id")), QStringLiteral("対象のトラック（先頭が入れる先）"))},
                                              {QStringLiteral("overwrite"), Schema::boolean(QStringLiteral("true で上書き。省略は false（割り込み）"))}},
                                             timeProps(QStringLiteral("position"), QStringLiteral("入れる位置（タイムライン上）"))),
                                       timeProps(QStringLiteral("in"), QStringLiteral("素材の使い始め"))),
                                 timeProps(QStringLiteral("out"), QStringLiteral("素材の使い終わり（その位置は含まない）"))),
                           {QStringLiteral("bin_id"), QStringLiteral("track_ids")});
        d.edits = true;
        d.undoTitle = QStringLiteral("区間を挿入");
        d.sync = timelineInsertZone;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_extract_zone");
        d.description = QStringLiteral(
            "区間の取り除き。in〜out の区間を、指定したトラックから消す。lift_only=false は消した跡を詰める（抜き取り）、true は空白のまま残す（持ち上げ）");
        d.inputSchema = Schema::object(
            merge(merge({{QStringLiteral("track_ids"), Schema::array(Schema::integer(QStringLiteral("track_id")), QStringLiteral("対象のトラック"))},
                         {QStringLiteral("lift_only"), Schema::boolean(QStringLiteral("true で跡を詰めない。省略は false"))}},
                        timeProps(QStringLiteral("in"), QStringLiteral("区間の始まり（タイムライン上）"))),
                  timeProps(QStringLiteral("out"), QStringLiteral("区間の終わり（その位置は含まない）"))),
            {QStringLiteral("track_ids")});
        d.edits = true;
        d.undoTitle = QStringLiteral("区間を取り除く");
        d.sync = timelineExtractZone;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_space");
        d.description = QStringLiteral(
            "空白の操作。action=insert は position に duration の空白を入れて後ろをずらす（track_ids を省くと全トラック）、remove "
            "は空白を削って詰める（track_ids 必須）、"
            "close_gap は track_id の position にある 1 つの隙間を詰める（all_tracks で全トラック）、close_gaps_from は position より後の隙間をすべて詰める");
        d.inputSchema = Schema::object(
            merge(merge({{QStringLiteral("action"),
                          Schema::enumStr({QStringLiteral("insert"), QStringLiteral("remove"), QStringLiteral("close_gap"), QStringLiteral("close_gaps_from")},
                                          QStringLiteral("操作の種類"))},
                         {QStringLiteral("track_id"), Schema::integer(QStringLiteral("close_gap・close_gaps_from の対象のトラック"))},
                         {QStringLiteral("track_ids"),
                          Schema::array(Schema::integer(QStringLiteral("track_id")), QStringLiteral("insert・remove の対象のトラック"))},
                         {QStringLiteral("all_tracks"), Schema::boolean(QStringLiteral("close_gap で、同じ隙間を全トラックから詰める"))}},
                        timeProps(QStringLiteral("position"), QStringLiteral("操作の位置（タイムライン上）"))),
                  timeProps(QStringLiteral("duration"), QStringLiteral("insert・remove の空白の長さ"))),
            {QStringLiteral("action")});
        d.edits = true;
        d.undoTitle = QStringLiteral("空白を操作");
        d.sync = timelineSpace;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_split_av");
        d.description = QStringLiteral(
            "映像と音声の分けかた。mode=extract_audio は音声を別のクリップとして取り出し、元は映像だけにする（audio_track_ids に置き先）。extract_video は逆。"
            "video_only・audio_only はクリップを映像だけ・音声だけの状態にする");
        d.inputSchema = Schema::object(
            {{QStringLiteral("clip_id"), clipIdProp()},
             {QStringLiteral("mode"),
              Schema::enumStr({QStringLiteral("extract_audio"), QStringLiteral("extract_video"), QStringLiteral("video_only"), QStringLiteral("audio_only")},
                              QStringLiteral("分けかた"))},
             {QStringLiteral("audio_track_ids"),
              Schema::array(Schema::integer(QStringLiteral("track_id")), QStringLiteral("extract_audio の音声の置き先。省略は対になる音声トラック"))},
             {QStringLiteral("video_track_id"), Schema::integer(QStringLiteral("extract_video の映像の置き先"))}},
            {QStringLiteral("clip_id"), QStringLiteral("mode")});
        d.edits = true;
        d.undoTitle = QStringLiteral("映像と音声を分ける");
        d.sync = timelineSplitAv;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_enable");
        d.description = QStringLiteral("クリップを有効・無効にする（無効にすると、タイムラインに残したまま映像も音声も出ない。消さずに試す時に使う）");
        d.inputSchema =
            Schema::object({{QStringLiteral("clip_ids"), Schema::array(Schema::integer(QStringLiteral("clip_id")), QStringLiteral("対象のクリップ"))},
                            {QStringLiteral("clip_id"), clipIdProp(QStringLiteral("1 件だけの時は配列の代わりにこちら"))},
                            {QStringLiteral("enabled"), Schema::boolean(QStringLiteral("true で有効、false で無効"))}},
                           {QStringLiteral("enabled")});
        d.edits = true;
        d.undoTitle = QStringLiteral("クリップの有効・無効");
        d.sync = timelineEnable;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_group");
        d.description =
            QStringLiteral("クリップをグループにする（action=group。2 つ以上）か、グループを解除する（action=ungroup）。グループは移動・削除が一緒に効く");
        d.inputSchema =
            Schema::object({{QStringLiteral("action"), Schema::enumStr({QStringLiteral("group"), QStringLiteral("ungroup")}, QStringLiteral("操作"))},
                            {QStringLiteral("clip_ids"), Schema::array(Schema::integer(QStringLiteral("clip_id")), QStringLiteral("対象のクリップ"))},
                            {QStringLiteral("clip_id"), clipIdProp(QStringLiteral("ungroup で 1 件だけの時"))}},
                           {QStringLiteral("action")});
        d.edits = true;
        d.undoTitle = QStringLiteral("グループ");
        d.sync = timelineGroup;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_copy");
        d.description =
            QStringLiteral("クリップをコピーして copy_id を返す（タイムラインは変わらない）。グループの相方も一緒にコピーする。貼るのは timeline_paste");
        d.inputSchema =
            Schema::object({{QStringLiteral("clip_ids"), Schema::array(Schema::integer(QStringLiteral("clip_id")), QStringLiteral("コピーするクリップ"))},
                            {QStringLiteral("clip_id"), clipIdProp(QStringLiteral("1 件だけの時は配列の代わりにこちら"))}});
        d.sync = timelineCopy;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("timeline_paste");
        d.description = QStringLiteral("timeline_copy でコピーしたクリップを、トラックの position へ貼る。copy_id を省くと直近のコピー");
        d.inputSchema = Schema::object(merge({{QStringLiteral("copy_id"), Schema::str(QStringLiteral("timeline_copy が返した copy_id（省略は直近）"))},
                                              {QStringLiteral("track_id"), Schema::integer(QStringLiteral("貼る先のトラック"))}},
                                             timeProps(QStringLiteral("position"), QStringLiteral("貼る位置（タイムライン上）"))),
                                       {QStringLiteral("track_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("クリップを貼り付け");
        d.sync = timelinePaste;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("track_delete");
        d.description = QStringLiteral("トラックを削除する。クリップが載っている時は force: true が要る（クリップも一緒に消える。undo で戻せる）");
        d.inputSchema = Schema::object({{QStringLiteral("track_id"), Schema::integer(QStringLiteral("track_list の track_id"))},
                                        {QStringLiteral("force"), Schema::boolean(QStringLiteral("クリップが載っていても消す"))}},
                                       {QStringLiteral("track_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("トラックを削除");
        d.sync = trackDelete;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("track_move");
        d.description = QStringLiteral("トラックを、同じ種類のトラックの中で 1 つ上か下へ動かす（上のトラックの映像が手前に重なる）");
        d.inputSchema =
            Schema::object({{QStringLiteral("track_id"), Schema::integer(QStringLiteral("track_list の track_id"))},
                            {QStringLiteral("direction"), Schema::enumStr({QStringLiteral("up"), QStringLiteral("down")}, QStringLiteral("動かす向き"))}},
                           {QStringLiteral("track_id"), QStringLiteral("direction")});
        d.edits = true;
        d.undoTitle = QStringLiteral("トラックを動かす");
        d.sync = trackMove;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("track_set");
        d.description = QStringLiteral("トラックの設定。locked（ロック）・name（名前）・effects_"
                                       "enabled（トラックのエフェクトをまとめて有効・無効）・solo（音声トラックだけを鳴らす。false で解除）。"
                                       "映像を隠す・音声をミュートは track_mute");
        d.inputSchema =
            Schema::object({{QStringLiteral("track_id"), Schema::integer(QStringLiteral("track_list の track_id"))},
                            {QStringLiteral("locked"), Schema::boolean(QStringLiteral("ロックする・外す"))},
                            {QStringLiteral("name"), Schema::str(QStringLiteral("トラックの名前"))},
                            {QStringLiteral("effects_enabled"), Schema::boolean(QStringLiteral("トラックのエフェクトを有効にする・まとめて無効にする"))},
                            {QStringLiteral("solo"), Schema::boolean(QStringLiteral("音声トラックのソロ"))}},
                           {QStringLiteral("track_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("トラックの設定");
        d.sync = trackSet;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
