/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * プロジェクトビン（素材）のツール: media_import / media_add_color / media_list / media_info
 */

#include "toolcore.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/kdenlivedoc.h"
#include "project/projectmanager.h"

#include <QColor>
#include <QDir>
#include <QFileInfo>
#include <QTimer>
#include <algorithm>
#include <memory>

namespace AiControl {

namespace {

QString typeName(ClipType::ProducerType type)
{
    switch (type) {
    case ClipType::Audio:
        return QStringLiteral("audio");
    case ClipType::Video:
        return QStringLiteral("video");
    case ClipType::AV:
        return QStringLiteral("av");
    case ClipType::Color:
        return QStringLiteral("color");
    case ClipType::Image:
        return QStringLiteral("image");
    case ClipType::Text:
    case ClipType::TextTemplate:
    case ClipType::QText:
        return QStringLiteral("title");
    case ClipType::SlideShow:
        return QStringLiteral("slideshow");
    case ClipType::Playlist:
        return QStringLiteral("playlist");
    case ClipType::Timeline:
        return QStringLiteral("sequence");
    default:
        return QStringLiteral("other");
    }
}

QString statusName(FileStatus::ClipStatus status)
{
    switch (status) {
    case FileStatus::StatusReady:
        return QStringLiteral("ready");
    case FileStatus::StatusProxy:
    case FileStatus::StatusProxyOnly:
        return QStringLiteral("proxy");
    case FileStatus::StatusMissing:
        return QStringLiteral("missing");
    case FileStatus::StatusWaiting:
        return QStringLiteral("waiting");
    case FileStatus::StatusDeleting:
        return QStringLiteral("deleting");
    }
    return QStringLiteral("unknown");
}

QJsonObject clipJson(const std::shared_ptr<ProjectClip> &clip)
{
    QJsonObject o;
    o.insert(QStringLiteral("bin_id"), clip->clipId());
    o.insert(QStringLiteral("name"), clip->name());
    const ClipType::ProducerType type = clip->clipType();
    o.insert(QStringLiteral("type"), typeName(type));
    o.insert(QStringLiteral("status"), statusName(clip->clipStatus()));
    o.insert(QStringLiteral("ready"), clip->statusReady());
    o.insert(QStringLiteral("path"), clip->url());
    putTime(o, QStringLiteral("duration"), int(clip->frameDuration()));
    o.insert(QStringLiteral("has_video"), type == ClipType::Video || type == ClipType::AV || type == ClipType::Color || type == ClipType::Image ||
                                              type == ClipType::Playlist || type == ClipType::Timeline);
    o.insert(QStringLiteral("has_audio"),
             type == ClipType::Audio || type == ClipType::AV || ((type == ClipType::Playlist || type == ClipType::Timeline) && clip->hasAudioAndVideo()));
    return o;
}

std::shared_ptr<ProjectClip> findClip(const QString &binId)
{
    auto model = pCore->projectItemModel();
    if (!model || binId.isEmpty() || !model->hasClip(binId)) {
        return nullptr;
    }
    return model->getClipByBinID(binId);
}

/** "#rrggbb" "#aarrggbb" 色名 "0xrrggbbaa" を、Kdenlive の色クリップの "0xrrggbbaa" にする */
QString colorString(const QString &text, bool &ok)
{
    ok = true;
    const QString t = text.trimmed();
    if (t.startsWith(QLatin1String("0x"), Qt::CaseInsensitive) && (t.size() == 10 || t.size() == 8)) {
        QString hex = t.mid(2);
        if (hex.size() == 6) {
            hex += QStringLiteral("ff");
        }
        return QStringLiteral("0x") + hex.toLower();
    }
    QColor color(t);
    if (!color.isValid()) {
        ok = false;
        return QString();
    }
    return QStringLiteral("0x%1%2%3%4")
        .arg(color.red(), 2, 16, QLatin1Char('0'))
        .arg(color.green(), 2, 16, QLatin1Char('0'))
        .arg(color.blue(), 2, 16, QLatin1Char('0'))
        .arg(color.alpha(), 2, 16, QLatin1Char('0'));
}

QString rootFolderId()
{
    auto root = pCore->projectItemModel()->getRootFolder();
    return root ? root->clipId() : QStringLiteral("-1");
}

/** media_import の途中経過。コールバックが返るたびに数え、全部そろったら1回だけ応答する */
struct ImportState
{
    QStringList binIds;
    QStringList failedPaths;
    int ready{0};
    bool replied{false};
    ToolReply reply;
};

void finishImport(const std::shared_ptr<ImportState> &state, bool timedOut)
{
    if (state->replied) {
        return;
    }
    state->replied = true;
    QJsonArray clips;
    QJsonArray pending;
    for (const QString &id : std::as_const(state->binIds)) {
        auto clip = findClip(id);
        if (!clip) {
            continue;
        }
        if (clip->statusReady()) {
            clips.append(clipJson(clip));
        } else {
            pending.append(id);
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("clips"), clips);
    if (!state->failedPaths.isEmpty()) {
        data.insert(QStringLiteral("failed_paths"), QJsonArray::fromStringList(state->failedPaths));
    }
    if (!pending.isEmpty()) {
        data.insert(QStringLiteral("pending_bin_ids"), pending);
        if (timedOut) {
            QJsonObject extra = data;
            state->reply(ToolResult::fail(
                Code::NotReady,
                QStringLiteral("素材の読み込みが時間内に終わりませんでした。読み込み中の素材は pending_bin_ids です。media_list で状態を確かめてください"),
                extra));
            return;
        }
    }
    if (clips.isEmpty() && !state->failedPaths.isEmpty()) {
        state->reply(ToolResult::fail(Code::Failed, QStringLiteral("素材を1つも読み込めませんでした"), data));
        return;
    }
    state->reply(ToolResult::ok(data, QStringLiteral("%1 件の素材を読み込みました").arg(clips.size())));
}

ToolResult mediaAddColor(const QJsonObject &args)
{
    bool ok = true;
    const QString color =
        colorString(argString(args, QStringLiteral("color")).isEmpty() ? QStringLiteral("#000000") : argString(args, QStringLiteral("color")), ok);
    if (!ok) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("color を読めません。\"#rrggbb\" か色名（red など）で指定してください"));
    }
    TimeArg duration = readTime(args, QStringLiteral("duration"));
    if (!duration.valid()) {
        return ToolResult::fail(Code::BadArgument, duration.error);
    }
    int frames = duration.present ? duration.frames : int(std::lround(pCore->getCurrentFps() * 5.0));
    if (frames < 1) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("duration は 1 フレーム以上にしてください"));
    }
    QString name = argString(args, QStringLiteral("name"));
    if (name.isEmpty()) {
        name = QStringLiteral("色 %1").arg(args.value(QStringLiteral("color")).toString(QStringLiteral("#000000")));
    }
    const QString id = ClipCreator::createColorClip(color, frames, name, rootFolderId(), pCore->projectItemModel());
    if (id.isEmpty() || id == QLatin1String("-1")) {
        return ToolResult::fail(Code::Failed, QStringLiteral("色クリップを作れませんでした"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("bin_id"), id);
    data.insert(QStringLiteral("name"), name);
    data.insert(QStringLiteral("color"), color);
    putTime(data, QStringLiteral("duration"), frames);
    return ToolResult::ok(data, QStringLiteral("色クリップを追加しました（bin_id=%1）").arg(id));
}

ToolResult mediaList(const QJsonObject &args)
{
    const QString kind = argString(args, QStringLiteral("type"));
    auto model = pCore->projectItemModel();
    std::vector<QString> ids = model->getAllClipIds();
    std::sort(ids.begin(), ids.end(), [](const QString &a, const QString &b) { return a.toInt() < b.toInt(); });
    QJsonArray clips;
    for (const QString &id : ids) {
        auto clip = model->getClipByBinID(id);
        if (!clip) {
            continue;
        }
        QJsonObject o = clipJson(clip);
        if (!kind.isEmpty() && o.value(QStringLiteral("type")).toString() != kind) {
            continue;
        }
        clips.append(o);
    }
    QJsonObject data;
    data.insert(QStringLiteral("clips"), clips);
    data.insert(QStringLiteral("count"), clips.size());
    return ToolResult::ok(data);
}

ToolResult mediaInfo(const QJsonObject &args)
{
    const QString id = argString(args, QStringLiteral("bin_id"));
    auto clip = findClip(id);
    if (!clip) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("bin_id=%1 の素材がありません。media_list で確かめてください").arg(id));
    }
    QJsonObject o = clipJson(clip);
    const QSize size = clip->frameSize();
    if (size.isValid()) {
        o.insert(QStringLiteral("width"), size.width());
        o.insert(QStringLiteral("height"), size.height());
    }
    const double fps = clip->getOriginalFps();
    if (fps > 0) {
        o.insert(QStringLiteral("fps"), std::round(fps * 1000.0) / 1000.0);
    }
    if (clip->statusReady()) {
        o.insert(QStringLiteral("audio_channels"), clip->audioChannels());
    }
    return ToolResult::ok(o);
}

void mediaImport(const QJsonObject &args, ToolReply reply)
{
    if (auto problem = checkProject()) {
        reply(*problem);
        return;
    }
    QStringList paths;
    const QJsonValue pathsValue = args.value(QStringLiteral("paths"));
    if (pathsValue.isArray()) {
        for (const QJsonValue &v : pathsValue.toArray()) {
            paths << v.toString();
        }
    } else if (!argString(args, QStringLiteral("path")).isEmpty()) {
        paths << argString(args, QStringLiteral("path"));
    }
    paths.removeAll(QString());
    if (paths.isEmpty()) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("paths（ファイルのパスの配列）を指定してください")));
        return;
    }
    auto state = std::make_shared<ImportState>();
    state->reply = reply;
    auto model = pCore->projectItemModel();
    const QString folder = rootFolderId();

    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QStringList toLoad;
    for (const QString &path : std::as_const(paths)) {
        const QFileInfo info(path);
        if (!info.isAbsolute() || !info.isFile()) {
            state->failedPaths << path;
            continue;
        }
        toLoad << info.absoluteFilePath();
    }
    // 読み込み完了のコールバックは、素材ごとに1回ずつ届く
    const int expected = int(toLoad.size());
    for (const QString &path : std::as_const(toLoad)) {
        const QString id = ClipCreator::createClipFromFile(path, folder, model, undo, redo, [state, expected](const QString &) {
            state->ready++;
            if (state->ready >= expected) {
                // 読み込みが終わったコールバックの中ではなく、次のイベントで応答する
                QTimer::singleShot(0, [state]() { finishImport(state, false); });
            }
        });
        if (id.isEmpty() || id == QLatin1String("-1")) {
            state->failedPaths << path;
            state->ready++; // コールバックが来ないので数えておく
        } else {
            state->binIds << id;
        }
    }
    if (!state->binIds.isEmpty()) {
        // 履歴の題名の頭に時刻が付くので、「AI: 」で始まる題名はマクロで担保する
        UndoMacro macro(QStringLiteral("素材を読み込む"));
        pCore->pushUndo(undo, redo, QStringLiteral("素材を読み込む"));
        macro.commit();
    }
    if (state->binIds.isEmpty() || state->ready >= expected) {
        QTimer::singleShot(0, [state]() { finishImport(state, false); });
        return;
    }
    // コールバックが来ない素材があっても応答が止まらないよう、上限を置く
    QTimer::singleShot(120000, [state]() { finishImport(state, true); });
}

} // namespace

void registerBinTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("media_import");
        d.description =
            QStringLiteral("動画・音声・画像のファイルをプロジェクトビンへ読み込む。全部の読み込み（解析）が終わってから、素材の一覧を返す。undo は 1 回");
        d.inputSchema = Schema::object(
            {{QStringLiteral("paths"), Schema::array(Schema::str(QStringLiteral("ファイルの絶対パス")), QStringLiteral("読み込むファイルの絶対パスの配列"))}},
            {QStringLiteral("paths")});
        d.async = mediaImport;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_add_color");
        d.description = QStringLiteral("色クリップ（単色の映像）をビンへ追加する。黒味・背景・字幕の下地に使う");
        d.inputSchema = Schema::object(
            {{QStringLiteral("color"), Schema::str(QStringLiteral("色。\"#rrggbb\"・色名・\"0xrrggbbaa\"。省略は黒"))},
             {QStringLiteral("duration"), Schema::num(QStringLiteral("長さ（秒。\"00:00:05\" の文字列も可）。duration_frame でフレーム指定。省略は 5 秒"))},
             {QStringLiteral("duration_frame"), Schema::integer(QStringLiteral("長さ（フレーム）"))},
             {QStringLiteral("name"), Schema::str(QStringLiteral("ビンでの名前"))}});
        d.edits = true;
        d.undoTitle = QStringLiteral("色クリップを追加");
        d.sync = mediaAddColor;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_list");
        d.description = QStringLiteral("ビンの素材の一覧（bin_id・名前・種類・長さ・状態）");
        d.inputSchema = Schema::object(
            {{QStringLiteral("type"), Schema::enumStr({QStringLiteral("video"), QStringLiteral("audio"), QStringLiteral("av"), QStringLiteral("image"),
                                                       QStringLiteral("color"), QStringLiteral("title"), QStringLiteral("sequence")},
                                                      QStringLiteral("この種類だけに絞る（省略は全部）"))}});
        d.readOnly = true;
        d.sync = mediaList;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_info");
        d.description = QStringLiteral("素材 1 つの詳細（長さ・解像度・fps・音声チャンネル数・読み込みの状態）");
        d.inputSchema =
            Schema::object({{QStringLiteral("bin_id"), Schema::str(QStringLiteral("素材の bin_id（media_list で分かる）"))}}, {QStringLiteral("bin_id")});
        d.readOnly = true;
        d.sync = mediaInfo;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
