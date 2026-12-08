/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * マーカー（ガイド・素材のマーカー）のツール:
 * marker_list / marker_add / marker_edit / marker_remove / marker_import / marker_export
 */

#include "toolhelpers.h"

#include "bin/model/markerlistmodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "definitions.h"
#include "kdenlivesettings.h"
#include "timeline2/model/timelinefunctions.hpp"
#include "undohelper.hpp"
#include "utils/gentime.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <algorithm>
#include <cmath>
#include <memory>

namespace AiControl {

namespace {

using namespace H;

struct MarkerTarget
{
    std::shared_ptr<MarkerListModel> model;
    QString kind; // guide / clip
    QString binId;
};

bool resolveModel(const QJsonObject &args, MarkerTarget &t, ToolResult &fail)
{
    const QString binId = argString(args, QStringLiteral("bin_id"));
    if (binId.isEmpty()) {
        t.kind = QStringLiteral("guide");
        t.model = timeline()->getGuideModel();
        if (!t.model) {
            fail = ToolResult::fail(Code::NotReady, QStringLiteral("ガイドを扱える状態ではありません"));
            return false;
        }
        return true;
    }
    auto clip = pCore->projectItemModel()->getClipByBinID(binId);
    if (!clip) {
        fail = ToolResult::fail(Code::NotFound, QStringLiteral("bin_id=%1 の素材がありません。media_list で bin_id を確かめてください").arg(binId));
        return false;
    }
    t.kind = QStringLiteral("clip");
    t.binId = binId;
    t.model = clip->markerModel();
    if (!t.model) {
        fail = ToolResult::fail(Code::NotReady, QStringLiteral("この素材はマーカーを持てません"));
        return false;
    }
    return true;
}

QJsonObject targetProps()
{
    QJsonObject props;
    props.insert(QStringLiteral("bin_id"), Schema::str(QStringLiteral("素材のマーカーを扱う時の bin_id（素材の先頭が 0）。省略はタイムラインのガイド")));
    return props;
}

QJsonObject markerJson(const CommentedTime &m)
{
    const double fps = pCore->getCurrentFps();
    QJsonObject o;
    putTime(o, QStringLiteral("position"), m.time().frames(fps));
    if (m.hasRange()) {
        putTime(o, QStringLiteral("duration"), m.duration().frames(fps));
    }
    o.insert(QStringLiteral("comment"), m.comment());
    o.insert(QStringLiteral("category"), m.markerType());
    if (pCore->markerTypes.contains(m.markerType())) {
        o.insert(QStringLiteral("category_name"), pCore->markerTypes.value(m.markerType()).displayName);
        o.insert(QStringLiteral("color"), pCore->markerTypes.value(m.markerType()).color.name());
    }
    return o;
}

QJsonArray markersJson(const MarkerTarget &t, int category = -1)
{
    QList<CommentedTime> list = t.model->getAllMarkers(category);
    std::sort(list.begin(), list.end(), [](const CommentedTime &a, const CommentedTime &b) { return a.time() < b.time(); });
    QJsonArray array;
    for (const CommentedTime &m : list) {
        array.append(markerJson(m));
    }
    return array;
}

bool readCategory(const QJsonObject &args, const QString &key, int &category, ToolResult &fail)
{
    category = -1;
    if (!hasInt(args, key)) {
        return true;
    }
    category = argInt(args, key, -1);
    if (!pCore->markerTypes.contains(category)) {
        QStringList names;
        for (auto it = pCore->markerTypes.begin(); it != pCore->markerTypes.end(); ++it) {
            names << QStringLiteral("%1=%2").arg(it.key()).arg(it.value().displayName);
        }
        fail = ToolResult::fail(Code::BadArgument,
                                QStringLiteral("%1=%2 という種類はありません。使えるのは: %3").arg(key).arg(category).arg(names.join(QStringLiteral("、"))));
        return false;
    }
    return true;
}

// ---- marker_list ----

ToolResult markerList(const QJsonObject &args)
{
    MarkerTarget t;
    ToolResult fail;
    if (!resolveModel(args, t, fail)) {
        return fail;
    }
    int category = -1;
    if (!readCategory(args, QStringLiteral("category"), category, fail)) {
        return fail;
    }
    QJsonObject data;
    data.insert(QStringLiteral("target"), t.kind);
    if (!t.binId.isEmpty()) {
        data.insert(QStringLiteral("bin_id"), t.binId);
    }
    const QJsonArray markers = markersJson(t, category);
    data.insert(QStringLiteral("markers"), markers);
    data.insert(QStringLiteral("count"), markers.size());
    QJsonArray categories;
    for (auto it = pCore->markerTypes.begin(); it != pCore->markerTypes.end(); ++it) {
        QJsonObject c;
        c.insert(QStringLiteral("category"), it.key());
        c.insert(QStringLiteral("name"), it.value().displayName);
        c.insert(QStringLiteral("color"), it.value().color.name());
        categories.append(c);
    }
    data.insert(QStringLiteral("categories"), categories);
    return ToolResult::ok(data);
}

// ---- marker_add ----

/** 1 つ分の指定（position・comment・category・duration）から追加する */
bool addOne(const MarkerTarget &t, const QJsonObject &spec, int defaultCategory, Fun &undo, Fun &redo, ToolResult &fail)
{
    int position = 0;
    if (!needTime(spec, QStringLiteral("position"), position, fail)) {
        return false;
    }
    TimeArg duration;
    if (!optTime(spec, QStringLiteral("duration"), duration, fail)) {
        return false;
    }
    int category = defaultCategory;
    if (!readCategory(spec, QStringLiteral("category"), category, fail)) {
        return false;
    }
    if (category < 0) {
        category = KdenliveSettings::default_marker_type();
    }
    const double fps = pCore->getCurrentFps();
    const QString comment = argString(spec, QStringLiteral("comment"));
    if (t.model->hasMarker(position)) {
        fail = ToolResult::fail(Code::BadArgument,
                                QStringLiteral("position=%1 フレームには、すでにマーカーがあります。marker_edit で変えてください").arg(position));
        return false;
    }
    bool ok = false;
    if (duration.present && duration.frames > 0) {
        ok = AiControlAccess::addRangeMarker(t.model, GenTime(position, fps), GenTime(duration.frames, fps), comment, category, undo, redo);
    } else {
        ok = AiControlAccess::addMarker(t.model, GenTime(position, fps), comment, category, undo, redo);
    }
    if (!ok) {
        fail = ToolResult::fail(Code::Failed, QStringLiteral("position=%1 フレームにマーカーを追加できませんでした").arg(position));
        return false;
    }
    return true;
}

ToolResult markerAdd(const QJsonObject &args)
{
    MarkerTarget t;
    ToolResult fail;
    if (!resolveModel(args, t, fail)) {
        return fail;
    }
    if (argBool(args, QStringLiteral("at_gaps"), false)) {
        if (t.kind != QLatin1String("guide")) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("at_gaps（クリップの隙間にガイドを置く）はタイムラインのガイドだけに使えます"));
        }
        auto tl = timeline();
        const int before = t.model->getAllMarkers().size();
        bool placed = false;
        if (hasInt(args, QStringLiteral("track_id"))) {
            const int trackId = argInt(args, QStringLiteral("track_id"), -1);
            if (!trackExists(tl, trackId)) {
                return trackNotFound(trackId);
            }
            if (tl->isAudioTrack(trackId) || tl->isSubtitleTrack(trackId)) {
                return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id は映像トラックにしてください"));
            }
            placed = TimelineFunctions::addMarkersAtGapsOnTrack(tl, trackId);
        } else {
            placed = TimelineFunctions::addMarkersAtGaps(tl);
        }
        QJsonObject data;
        data.insert(QStringLiteral("added"), t.model->getAllMarkers().size() - before);
        data.insert(QStringLiteral("markers"), markersJson(t));
        return ToolResult::ok(data, placed ? QStringLiteral("隙間の始まりにガイドを置きました（範囲つきのガイド）") : QStringLiteral("隙間がありませんでした"));
    }
    int defaultCategory = -1;
    if (!readCategory(args, QStringLiteral("category"), defaultCategory, fail)) {
        return fail;
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    int added = 0;
    if (args.value(QStringLiteral("markers")).isArray()) {
        for (const QJsonValue &v : args.value(QStringLiteral("markers")).toArray()) {
            if (!addOne(t, v.toObject(), defaultCategory, undo, redo, fail)) {
                undo();
                return fail;
            }
            ++added;
        }
        if (added == 0) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("markers が空です"));
        }
    } else {
        if (!addOne(t, args, defaultCategory, undo, redo, fail)) {
            undo();
            return fail;
        }
        added = 1;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("マーカーを追加"));
    QJsonObject data;
    data.insert(QStringLiteral("added"), added);
    data.insert(QStringLiteral("markers"), markersJson(t));
    return ToolResult::ok(data, QStringLiteral("マーカーを %1 個追加しました").arg(added));
}

// ---- marker_edit ----

ToolResult markerEdit(const QJsonObject &args)
{
    MarkerTarget t;
    ToolResult fail;
    if (!resolveModel(args, t, fail)) {
        return fail;
    }
    int oldFrame = 0;
    if (!needTime(args, QStringLiteral("position"), oldFrame, fail)) {
        return fail;
    }
    const double fps = pCore->getCurrentFps();
    bool ok = false;
    const CommentedTime current = t.model->getMarker(oldFrame, &ok);
    if (!ok) {
        return ToolResult::fail(Code::NotFound,
                                QStringLiteral("position=%1 フレームにマーカーがありません。marker_list で位置を確かめてください").arg(oldFrame));
    }
    TimeArg newPos;
    if (!optTime(args, QStringLiteral("new_position"), newPos, fail)) {
        return fail;
    }
    TimeArg duration;
    if (!optTime(args, QStringLiteral("duration"), duration, fail)) {
        return fail;
    }
    int category = current.markerType();
    if (!readCategory(args, QStringLiteral("category"), category, fail)) {
        return fail;
    }
    if (category < 0) {
        category = current.markerType();
    }
    const QString comment = hasKey(args, QStringLiteral("comment")) ? argString(args, QStringLiteral("comment")) : current.comment();
    const int targetFrame = newPos.present ? newPos.frames : oldFrame;
    if (targetFrame != oldFrame && t.model->hasMarker(targetFrame)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("new_position=%1 フレームには、すでに別のマーカーがあります").arg(targetFrame));
    }
    const GenTime newDuration = duration.present ? GenTime(duration.frames, fps) : current.duration();
    if (!t.model->editMarker(current.time(), GenTime(targetFrame, fps), comment, category, newDuration)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("マーカーを変えられませんでした"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("markers"), markersJson(t));
    return ToolResult::ok(data, QStringLiteral("マーカーを変えました"));
}

// ---- marker_remove ----

ToolResult markerRemove(const QJsonObject &args)
{
    MarkerTarget t;
    ToolResult fail;
    if (!resolveModel(args, t, fail)) {
        return fail;
    }
    const double fps = pCore->getCurrentFps();
    QList<CommentedTime> targets;
    if (argBool(args, QStringLiteral("all"), false)) {
        targets = t.model->getAllMarkers();
    } else if (hasInt(args, QStringLiteral("category")) && !hasKey(args, QStringLiteral("position")) && !hasKey(args, QStringLiteral("position_frame")) &&
               !args.value(QStringLiteral("positions")).isArray()) {
        int category = -1;
        if (!readCategory(args, QStringLiteral("category"), category, fail)) {
            return fail;
        }
        targets = t.model->getAllMarkers(category);
    } else {
        std::vector<int> frames = readIntArray(args, QStringLiteral("positions"));
        if (frames.empty()) {
            int position = 0;
            if (!needTime(args, QStringLiteral("position"), position, fail)) {
                return ToolResult::fail(Code::BadArgument, QStringLiteral("消すマーカーを指定してください。position（秒）・position_"
                                                                          "frame・positions（フレームの配列）・category（種類ごと）・all=true のどれか"));
            }
            frames.push_back(position);
        }
        for (int frame : frames) {
            bool ok = false;
            const CommentedTime m = t.model->getMarker(frame, &ok);
            if (!ok) {
                return ToolResult::fail(Code::NotFound,
                                        QStringLiteral("position=%1 フレームにマーカーがありません。marker_list で位置を確かめてください").arg(frame));
            }
            targets.append(m);
        }
    }
    if (targets.isEmpty()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("消すマーカーがありません"));
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    for (const CommentedTime &m : std::as_const(targets)) {
        if (!t.model->removeMarker(m.time(), undo, redo)) {
            undo();
            return ToolResult::fail(Code::Failed, QStringLiteral("position=%1 フレームのマーカーを消せませんでした").arg(m.time().frames(fps)));
        }
    }
    pCore->pushUndo(undo, redo, QStringLiteral("マーカーを削除"));
    QJsonObject data;
    data.insert(QStringLiteral("removed"), int(targets.size()));
    data.insert(QStringLiteral("markers"), markersJson(t));
    return ToolResult::ok(data, QStringLiteral("マーカーを %1 個消しました").arg(targets.size()));
}

// ---- marker_import / marker_export ----

QString chapterTime(double seconds)
{
    const int total = int(std::floor(seconds + 0.0001));
    const int h = total / 3600;
    const int m = (total % 3600) / 60;
    const int s = total % 60;
    return h > 0 ? QStringLiteral("%1:%2:%3").arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'))
                 : QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
}

ToolResult markerImport(const QJsonObject &args)
{
    MarkerTarget t;
    ToolResult fail;
    if (!resolveModel(args, t, fail)) {
        return fail;
    }
    const QString path = argString(args, QStringLiteral("file"));
    QString text = argString(args, QStringLiteral("text"));
    if (path.isEmpty() && text.isEmpty()) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("file（読み込むファイルのパス）か text（JSON または \"m:ss コメント\" の行）を指定してください"));
    }
    if (!path.isEmpty()) {
        QFile file(path);
        if (!file.exists()) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("ファイルがありません: %1").arg(path));
        }
        if (!file.open(QIODevice::ReadOnly)) {
            return ToolResult::fail(Code::Failed, QStringLiteral("ファイルを開けませんでした: %1").arg(path));
        }
        text = QString::fromUtf8(file.readAll());
    }
    const int before = t.model->getAllMarkers().size();
    // JSON（[{"pos":秒,"comment":…,"type":…}]）でも、"m:ss コメント" の行でも読める
    if (!t.model->importFromFile(text, argBool(args, QStringLiteral("ignore_conflicts"), true))) {
        return ToolResult::fail(Code::Failed, QStringLiteral("マーカーを読み込めませんでした。JSON は [{\"pos\":秒,\"comment\":\"…\",\"type\":0}] の配列、"
                                                             "行は \"m:ss コメント\"（秒でも h:mm:ss でも可）の形にしてください"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("added"), t.model->getAllMarkers().size() - before);
    data.insert(QStringLiteral("markers"), markersJson(t));
    return ToolResult::ok(data, QStringLiteral("マーカーを読み込みました"));
}

ToolResult markerExport(const QJsonObject &args)
{
    MarkerTarget t;
    ToolResult fail;
    if (!resolveModel(args, t, fail)) {
        return fail;
    }
    QString format = argString(args, QStringLiteral("format"));
    if (format.isEmpty()) {
        format = QStringLiteral("json");
    }
    if (format != QLatin1String("json") && format != QLatin1String("chapters")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("format は json か chapters（YouTube の章立ての \"m:ss コメント\" の行）にしてください"));
    }
    int category = -1;
    if (!readCategory(args, QStringLiteral("category"), category, fail)) {
        return fail;
    }
    QString body;
    if (format == QLatin1String("json")) {
        body = t.model->toJson(category < 0 ? QList<int>() : QList<int>{category});
    } else {
        QList<CommentedTime> list = t.model->getAllMarkers(category);
        std::sort(list.begin(), list.end(), [](const CommentedTime &a, const CommentedTime &b) { return a.time() < b.time(); });
        QStringList lines;
        for (const CommentedTime &m : std::as_const(list)) {
            lines << QStringLiteral("%1 %2").arg(chapterTime(m.time().seconds()), m.comment());
        }
        body = lines.join(QLatin1Char('\n')) + (lines.isEmpty() ? QString() : QStringLiteral("\n"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("format"), format);
    const QString path = argString(args, QStringLiteral("file"));
    if (path.isEmpty()) {
        data.insert(QStringLiteral("text"), body);
        return ToolResult::ok(data, QStringLiteral("マーカーを書き出しました（text）"));
    }
    if (QFileInfo::exists(path) && !argBool(args, QStringLiteral("overwrite"), false)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("ファイルがすでにあります: %1。上書きするなら overwrite=true にしてください").arg(path));
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("ファイルへ書けませんでした: %1").arg(path));
    }
    file.write(body.toUtf8());
    if (!file.commit()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("ファイルへ書けませんでした: %1").arg(path));
    }
    data.insert(QStringLiteral("file"), path);
    data.insert(QStringLiteral("text"), body);
    return ToolResult::ok(data, QStringLiteral("マーカーをファイルへ書き出しました"));
}

} // namespace

void registerExtraMarkerTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("marker_list");
        d.description = QStringLiteral("ガイド（タイムラインのマーカー）か、素材（bin_"
                                       "id）のマーカーの一覧。位置・長さ（範囲のマーカーだけ）・コメント・種類を返す。種類（category）の一覧も添える");
        d.inputSchema = Schema::object(merge(targetProps(), {{QStringLiteral("category"), Schema::integer(QStringLiteral("この種類だけに絞る"))}}), {});
        d.readOnly = true;
        d.sync = markerList;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("marker_add");
        d.description = QStringLiteral("マーカーを追加する。ガイドは bin_id を省略、素材のマーカーは bin_id を指定。duration を付けると範囲のマーカー。"
                                       "markers に配列を渡すと一度にまとめて追加できる（章立てなど。1 回の undo）。at_gaps=true "
                                       "はクリップの隙間の始まりに範囲つきのガイドを置く（ガイドだけ。track_id で映像トラックを 1 本に絞れる）");
        d.inputSchema = Schema::object(
            merge(merge(targetProps(), timeProps(QStringLiteral("position"), QStringLiteral("マーカーの位置"))),
                  merge(timeProps(QStringLiteral("duration"), QStringLiteral("範囲のマーカーの長さ。省略は点のマーカー")),
                        {{QStringLiteral("comment"), Schema::str(QStringLiteral("コメント（章の名前など）"))},
                         {QStringLiteral("category"), Schema::integer(QStringLiteral("種類（marker_list の categories）。省略は設定の既定"))},
                         {QStringLiteral("markers"),
                          Schema::array(Schema::any(QStringLiteral("position（_frame も可）・comment・category・duration を持つオブジェクト")),
                                        QStringLiteral("まとめて追加する時の配列。この時は上の position などは使わない"))},
                         {QStringLiteral("at_gaps"), Schema::boolean(QStringLiteral("true で、クリップの隙間の始まりに範囲つきのガイドを置く"))},
                         {QStringLiteral("track_id"), Schema::integer(QStringLiteral("at_gaps の対象にする映像トラック。省略は全トラックを合わせた隙間"))}})),
            {});
        d.edits = true;
        d.undoTitle = QStringLiteral("マーカーを追加");
        d.sync = markerAdd;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("marker_edit");
        d.description = QStringLiteral("マーカーのコメント・種類・位置・長さを変える。position は今の位置。省略した項目は今の値のまま");
        d.inputSchema = Schema::object(merge(merge(targetProps(), timeProps(QStringLiteral("position"), QStringLiteral("変えるマーカーの今の位置"))),
                                             merge(timeProps(QStringLiteral("new_position"), QStringLiteral("動かし先の位置")),
                                                   merge(timeProps(QStringLiteral("duration"), QStringLiteral("新しい長さ（0 で点のマーカーに戻す）")),
                                                         {{QStringLiteral("comment"), Schema::str(QStringLiteral("新しいコメント"))},
                                                          {QStringLiteral("category"), Schema::integer(QStringLiteral("新しい種類"))}}))),
                                       {});
        d.edits = true;
        d.undoTitle = QStringLiteral("マーカーを変更");
        d.sync = markerEdit;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("marker_remove");
        d.description =
            QStringLiteral("マーカーを消す。position（1 つ）・positions（フレームの配列）・category（その種類を全部）・all=true（全部）のどれかで指す");
        d.inputSchema = Schema::object(merge(merge(targetProps(), timeProps(QStringLiteral("position"), QStringLiteral("消すマーカーの位置"))),
                                             {{QStringLiteral("positions"), Schema::array(Schema::integer(QStringLiteral("フレーム")),
                                                                                          QStringLiteral("消すマーカーの位置（フレーム）の配列"))},
                                              {QStringLiteral("category"), Schema::integer(QStringLiteral("この種類のマーカーを全部消す"))},
                                              {QStringLiteral("all"), Schema::boolean(QStringLiteral("true で全部消す"))}}),
                                       {});
        d.edits = true;
        d.undoTitle = QStringLiteral("マーカーを削除");
        d.sync = markerRemove;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("marker_import");
        d.description = QStringLiteral("マーカーをファイルか文字列から読み込む。JSON（[{\"pos\":秒,\"comment\":\"…\",\"type\":0}]）でも、YouTube "
                                       "の章立てのような \"m:ss コメント\" の行でも読める");
        d.inputSchema = Schema::object(
            merge(targetProps(), {{QStringLiteral("file"), Schema::str(QStringLiteral("読み込むファイルのパス"))},
                                  {QStringLiteral("text"), Schema::str(QStringLiteral("ファイルの代わりに渡す本文"))},
                                  {QStringLiteral("ignore_conflicts"), Schema::boolean(QStringLiteral("同じ位置の別のマーカーを上書きする。省略は true"))}}),
            {});
        d.edits = true;
        d.undoTitle = QStringLiteral("マーカーを読み込む");
        d.sync = markerImport;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("marker_export");
        d.description = QStringLiteral(
            "マーカーを書き出す。format=json は Kdenlive の形式、chapters は YouTube の概要欄に貼れる \"m:ss コメント\" の行。file を省略すると本文だけ返す");
        d.inputSchema = Schema::object(
            merge(targetProps(),
                  {{QStringLiteral("format"), Schema::enumStr({QStringLiteral("json"), QStringLiteral("chapters")}, QStringLiteral("省略は json"))},
                   {QStringLiteral("file"), Schema::str(QStringLiteral("書き出すファイルのパス。省略は本文だけ返す"))},
                   {QStringLiteral("category"), Schema::integer(QStringLiteral("この種類だけを書き出す"))},
                   {QStringLiteral("overwrite"), Schema::boolean(QStringLiteral("すでにあるファイルを上書きする"))}}),
            {});
        d.readOnly = true;
        d.sideEffects = true;
        d.sync = markerExport;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
