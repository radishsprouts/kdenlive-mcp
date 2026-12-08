/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * ビン系のツール:
 * bin_folder_add / bin_rename / media_delete / media_set_property / media_proxy / media_transcode /
 * media_cut_to_file / media_stabilize / media_job_wait
 * （スライドショー・ジェネレーター・音声合わせ・物体の切り抜きは tools_extra_media.cpp）
 */

#include "toolhelpers.h"

#include "bin/bin.h"
#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "jobs/cuttask.h"
#include "jobs/stabilizetask.h"
#include "jobs/taskmanager.h"
#include "jobs/transcodetask.h"
#include "kdenlivesettings.h"
#include "project/transcodeseek.h"

#include <KConfigGroup>
#include <KSharedConfig>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>

namespace AiControl {

namespace {

using namespace H;

ObjectId binOwner(const QString &id)
{
    return ObjectId(KdenliveObjectType::BinClip, id.toInt(), QUuid());
}

QString rootFolder()
{
    return pCore->projectItemModel()->getRootFolder()->clipId();
}

std::shared_ptr<ProjectClip> findBinClip(const QString &id)
{
    auto model = pCore->projectItemModel();
    if (id.isEmpty() || !model->hasClip(id)) {
        return nullptr;
    }
    return model->getClipByBinID(id);
}

ToolResult binNotFound(const QString &id)
{
    return ToolResult::fail(Code::NotFound, QStringLiteral("bin_id=%1 の素材がビンにありません。media_list で bin_id を確かめてください").arg(id));
}

/** bin_ids（配列）か bin_id（1件）から読む。重複は除く */
QStringList readBinIds(const QJsonObject &args)
{
    QStringList ids;
    if (args.value(QStringLiteral("bin_ids")).isArray()) {
        for (const QJsonValue &v : args.value(QStringLiteral("bin_ids")).toArray()) {
            const QString id = v.isString() ? v.toString() : QString::number(v.toInt(-1));
            if (!ids.contains(id)) {
                ids << id;
            }
        }
    }
    const QString single = argString(args, QStringLiteral("bin_id"));
    if (!single.isEmpty() && !ids.contains(single)) {
        ids << single;
    }
    return ids;
}

bool isNullArg(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && args.value(key).isNull();
}

QJsonObject itemJson(const std::shared_ptr<AbstractProjectItem> &item)
{
    QJsonObject o;
    o.insert(QStringLiteral("bin_id"), item->clipId());
    o.insert(QStringLiteral("name"), item->name());
    o.insert(QStringLiteral("kind"), item->itemType() == AbstractProjectItem::FolderItem ? QStringLiteral("folder") : QStringLiteral("clip"));
    return o;
}

// ---- bin_folder_add / bin_rename ----

ToolResult binFolderAdd(const QJsonObject &args)
{
    const QString name = argString(args, QStringLiteral("name")).trimmed();
    if (name.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("name（フォルダの名前）を指定してください"));
    }
    auto model = pCore->projectItemModel();
    QString parent = argString(args, QStringLiteral("parent_id"));
    if (parent.isEmpty()) {
        parent = rootFolder();
    } else if (!model->getFolderByBinId(parent)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("parent_id=%1 のフォルダがありません").arg(parent));
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QString id;
    if (!model->requestAddFolder(id, name, parent, undo, redo)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("フォルダを作れませんでした"));
    }
    pCore->pushUndo(undo, redo, QStringLiteral("フォルダを作る"));
    QJsonObject data;
    data.insert(QStringLiteral("bin_id"), id);
    data.insert(QStringLiteral("name"), name);
    data.insert(QStringLiteral("parent_id"), parent);
    return ToolResult::ok(data, QStringLiteral("フォルダ「%1」を作りました（bin_id=%2）").arg(name, id));
}

ToolResult binRename(const QJsonObject &args)
{
    const QString id = argString(args, QStringLiteral("bin_id"));
    const QString name = argString(args, QStringLiteral("name")).trimmed();
    if (name.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("name（新しい名前）を指定してください"));
    }
    auto model = pCore->projectItemModel();
    auto item = id.isEmpty() ? nullptr : model->getItemByBinId(id);
    if (!item) {
        return binNotFound(id);
    }
    if (id == rootFolder()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("一番上のフォルダの名前は変えられません"));
    }
    bool ok = false;
    if (item->itemType() == AbstractProjectItem::FolderItem) {
        ok = model->requestRenameFolder(item, name);
    } else {
        ok = item->rename(name, 0);
    }
    if (!ok) {
        return ToolResult::fail(Code::Failed, QStringLiteral("名前を変えられませんでした（同じ名前のシーケンスがある等）"));
    }
    return ToolResult::ok(itemJson(item), QStringLiteral("名前を「%1」に変えました").arg(name));
}

// ---- media_delete ----

bool containsSequence(const std::shared_ptr<AbstractProjectItem> &item)
{
    return item->accumulate(false, [](bool acc, std::shared_ptr<TreeItem> t) {
        auto i = std::static_pointer_cast<AbstractProjectItem>(t);
        if (i->itemType() == AbstractProjectItem::ClipItem) {
            return acc || std::static_pointer_cast<ProjectClip>(i)->clipType() == ClipType::Timeline;
        }
        return acc;
    });
}

bool usedInTimeline(const std::shared_ptr<AbstractProjectItem> &item)
{
    return item->accumulate(
        false, [](bool acc, std::shared_ptr<TreeItem> t) { return acc || std::static_pointer_cast<AbstractProjectItem>(t)->isIncludedInTimeline(); });
}

ToolResult mediaDelete(const QJsonObject &args)
{
    const QStringList ids = readBinIds(args);
    if (ids.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("bin_ids（消す素材・フォルダの bin_id の配列）を指定してください"));
    }
    const bool fromTimeline = argBool(args, QStringLiteral("delete_from_timeline"), false);
    const bool contents = argBool(args, QStringLiteral("delete_folder_contents"), false);
    auto model = pCore->projectItemModel();
    std::vector<std::shared_ptr<AbstractProjectItem>> items;
    for (const QString &id : ids) {
        auto item = model->getItemByBinId(id);
        if (!item) {
            return binNotFound(id);
        }
        if (id == rootFolder()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("一番上のフォルダは消せません"));
        }
        if (containsSequence(item)) {
            return ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("bin_id=%1 はシーケンスを含みます。シーケンスを消すと元に戻す履歴が全部消えるので、この窓口では消せません").arg(id));
        }
        if (item->itemType() == AbstractProjectItem::FolderItem && item->childCount() > 0 && !contents) {
            return ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("フォルダ bin_id=%1 は中身があります。中身ごと消すなら delete_folder_contents=true を付けてください").arg(id));
        }
        if (usedInTimeline(item) && !fromTimeline) {
            return ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("bin_id=%1 はタイムラインで使われています。使っているクリップごと消すなら delete_from_timeline=true を付けてください").arg(id));
        }
        items.push_back(item);
    }
    // 親が一緒に消える項目は、先に消さない（親を消した後で子を消そうとして失敗する）
    QStringList names;
    std::vector<std::shared_ptr<AbstractProjectItem>> targets;
    for (const auto &item : items) {
        bool underOther = false;
        for (auto p = item->parent(); p; p = p->parent()) {
            if (ids.contains(p->clipId())) {
                underOther = true;
                break;
            }
        }
        if (!underOther) {
            targets.push_back(item);
        }
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QJsonArray deleted;
    for (const auto &item : targets) {
        const QJsonObject info = itemJson(item);
        if (!model->requestBinClipDeletion(item, undo, redo)) {
            undo();
            return ToolResult::fail(
                Code::Failed,
                QStringLiteral("「%1」を消せませんでした。ロックされたトラックにクリップがあるかもしれません（何も消していません）").arg(item->name()));
        }
        deleted.append(info);
    }
    pCore->pushUndo(undo, redo, QStringLiteral("素材を消す"));
    QJsonObject data;
    data.insert(QStringLiteral("deleted"), deleted);
    return ToolResult::ok(data, QStringLiteral("%1 件を消しました").arg(deleted.size()));
}

// ---- media_set_property ----

/** 素材のプロパティを変えた直後は、素材が読み込み直しになる。終わるまで（最大 ms）イベントを処理しながら待つ */
bool waitClipReady(const std::shared_ptr<ProjectClip> &clip, int ms)
{
    if (clip->statusReady()) {
        return true;
    }
    QEventLoop loop;
    QElapsedTimer elapsed;
    elapsed.start();
    QTimer poll;
    poll.setInterval(50);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (clip->statusReady() || elapsed.elapsed() > ms) {
            loop.quit();
        }
    });
    poll.start();
    loop.exec(QEventLoop::ExcludeUserInputEvents);
    return clip->statusReady();
}

ToolResult mediaSetProperty(const QJsonObject &args)
{
    const QString id = argString(args, QStringLiteral("bin_id"));
    auto clip = findBinClip(id);
    if (!clip) {
        return binNotFound(id);
    }
    if (!waitClipReady(clip, 5000)) {
        return ToolResult::fail(
            Code::NotReady,
            QStringLiteral(
                "素材の読み込み（または直前の変更の再読み込み）が 5 秒待っても終わりませんでした。重い素材か、読み込みに失敗している可能性があります。"
                "しばらくしてからやり直してください"));
    }
    QMap<QString, QString> newProps;
    QMap<QString, QString> oldProps;
    auto put = [&](const QString &key, const QString &value) {
        newProps.insert(key, value);
        oldProps.insert(key, clip->getProducerProperty(key));
    };
    auto bad = [](const QString &message) { return ToolResult::fail(Code::BadArgument, message); };

    if (hasKey(args, QStringLiteral("fps"))) {
        const double v = args.value(QStringLiteral("fps")).toDouble();
        if (!args.value(QStringLiteral("fps")).isDouble() || v <= 0) {
            return bad(QStringLiteral("fps は 0 より大きい数値にしてください（元に戻すなら null）"));
        }
        put(QStringLiteral("force_fps"), QString::number(v, 'f'));
    } else if (isNullArg(args, QStringLiteral("fps"))) {
        put(QStringLiteral("force_fps"), QString());
    }
    if (args.value(QStringLiteral("aspect_ratio")).isObject()) {
        const QJsonObject r = args.value(QStringLiteral("aspect_ratio")).toObject();
        const double num = r.value(QStringLiteral("num")).toDouble();
        const double den = r.value(QStringLiteral("den")).toDouble();
        if (num <= 0 || den <= 0) {
            return bad(QStringLiteral("aspect_ratio は {num, den}（どちらも 0 より大きい整数）にしてください"));
        }
        put(QStringLiteral("force_aspect_ratio"), QString::number(num / den, 'f'));
    } else if (isNullArg(args, QStringLiteral("aspect_ratio"))) {
        put(QStringLiteral("force_aspect_ratio"), QString());
    }
    if (hasKey(args, QStringLiteral("scanning"))) {
        const QString v = argString(args, QStringLiteral("scanning"));
        if (v != QLatin1String("interlaced") && v != QLatin1String("progressive") && v != QLatin1String("default")) {
            return bad(QStringLiteral("scanning は interlaced / progressive / default のどれかにしてください"));
        }
        put(QStringLiteral("force_progressive"),
            v == QLatin1String("default") ? QString() : (v == QLatin1String("progressive") ? QStringLiteral("1") : QStringLiteral("0")));
    }
    if (hasKey(args, QStringLiteral("field_order"))) {
        const QString v = argString(args, QStringLiteral("field_order"));
        if (v != QLatin1String("bottom_first") && v != QLatin1String("top_first") && v != QLatin1String("default")) {
            return bad(QStringLiteral("field_order は bottom_first / top_first / default のどれかにしてください"));
        }
        put(QStringLiteral("force_tff"),
            v == QLatin1String("default") ? QString() : (v == QLatin1String("top_first") ? QStringLiteral("1") : QStringLiteral("0")));
    }
    if (hasKey(args, QStringLiteral("rotate"))) {
        const int v = argInt(args, QStringLiteral("rotate"), -1);
        if (v != 0 && v != 90 && v != 180 && v != 270) {
            return bad(QStringLiteral("rotate は 0 / 90 / 180 / 270 のどれかにしてください（元に戻すなら null）"));
        }
        put(QStringLiteral("rotate"), QString::number(v));
    } else if (isNullArg(args, QStringLiteral("rotate"))) {
        put(QStringLiteral("rotate"), QString());
    }
    if (hasKey(args, QStringLiteral("color_space"))) {
        const int v = argInt(args, QStringLiteral("color_space"), -1);
        static const QList<int> allowed = {170, 240, 601, 709, 470, 2020};
        if (!allowed.contains(v)) {
            return bad(QStringLiteral("color_space は 170 / 240 / 601 / 709 / 470 / 2020 のどれかにしてください（元に戻すなら null）"));
        }
        put(QStringLiteral("force_colorspace"), QString::number(v));
    } else if (isNullArg(args, QStringLiteral("color_space"))) {
        put(QStringLiteral("force_colorspace"), QString());
    }
    if (hasKey(args, QStringLiteral("color_range"))) {
        const QString v = argString(args, QStringLiteral("color_range"));
        if (v != QLatin1String("limited") && v != QLatin1String("full") && v != QLatin1String("default")) {
            return bad(QStringLiteral("color_range は limited / full / default のどれかにしてください"));
        }
        put(QStringLiteral("color_range"),
            v == QLatin1String("default") ? QString() : (v == QLatin1String("full") ? QStringLiteral("2") : QStringLiteral("1")));
    }
    if (hasKey(args, QStringLiteral("autorotate"))) {
        put(QStringLiteral("autorotate"), argBool(args, QStringLiteral("autorotate"), true) ? QString() : QStringLiteral("0"));
    }
    if (hasKey(args, QStringLiteral("threads"))) {
        const int v = argInt(args, QStringLiteral("threads"), 0);
        if (v < 1 || v > 64) {
            return bad(QStringLiteral("threads は 1〜64 にしてください（元に戻すなら null）"));
        }
        put(QStringLiteral("threads"), QString::number(v));
    } else if (isNullArg(args, QStringLiteral("threads"))) {
        put(QStringLiteral("threads"), QString());
    }
    if (hasKey(args, QStringLiteral("transparency"))) {
        put(QStringLiteral("kdenlive:transparency"), argBool(args, QStringLiteral("transparency"), false) ? QStringLiteral("1") : QString());
    }
    {
        const TimeArg d = readTime(args, QStringLiteral("default_duration"));
        if (!d.valid()) {
            return bad(d.error);
        }
        if (d.present) {
            if (d.frames < 1) {
                return bad(QStringLiteral("default_duration は 1 フレーム以上にしてください"));
            }
            const int current = clip->getProducerIntProperty(QStringLiteral("length"));
            put(QStringLiteral("kdenlive:duration"), QString::number(d.frames));
            if (d.frames > current) {
                put(QStringLiteral("length"), QString::number(d.frames));
                put(QStringLiteral("out"), QString::number(d.frames - 1));
            }
        }
    }
    // 映像の流れ
    if (hasKey(args, QStringLiteral("video_enabled")) || hasKey(args, QStringLiteral("video_stream"))) {
        const bool enabled = argBool(args, QStringLiteral("video_enabled"), true);
        if (!enabled) {
            put(QStringLiteral("video_index"), QStringLiteral("-1"));
            put(QStringLiteral("vstream"), QStringLiteral("-1"));
            put(QStringLiteral("set.test_image"), QStringLiteral("1"));
        } else if (hasInt(args, QStringLiteral("video_stream"))) {
            put(QStringLiteral("video_index"), QString::number(argInt(args, QStringLiteral("video_stream"), 0)));
            put(QStringLiteral("vstream"), QString());
            put(QStringLiteral("set.test_image"), QStringLiteral("0"));
        } else {
            return bad(QStringLiteral("video_enabled=true にするには、使う映像の流れの番号 video_stream（ffmpeg の stream index）も指定してください"));
        }
    }
    // 音声の流れ
    if (hasKey(args, QStringLiteral("audio_enabled")) || args.value(QStringLiteral("audio_streams")).isArray()) {
        const QMap<int, QString> streams = clip->audioStreams();
        if (streams.isEmpty()) {
            return bad(QStringLiteral("この素材には音声の流れがありません"));
        }
        const bool enabled = argBool(args, QStringLiteral("audio_enabled"), true);
        if (!enabled) {
            put(QStringLiteral("kdenlive:active_streams"), QStringLiteral("-1"));
            put(QStringLiteral("audio_index"), QStringLiteral("-1"));
            put(QStringLiteral("set.test_audio"), QStringLiteral("1"));
        } else if (args.value(QStringLiteral("audio_streams")).isArray()) {
            QStringList active;
            for (const QJsonValue &v : args.value(QStringLiteral("audio_streams")).toArray()) {
                if (v.isString() && v.toString() == QLatin1String("merge")) {
                    active << QString::number(INT_MAX);
                } else if (v.isDouble() && streams.contains(v.toInt())) {
                    active << QString::number(v.toInt());
                } else {
                    return bad(QStringLiteral("audio_streams には、素材の音声の流れの番号か \"merge\"（全部を1つにまとめる）を入れてください"));
                }
            }
            if (active.contains(QString::number(INT_MAX)) && active.size() > 1) {
                return bad(QStringLiteral("\"merge\" は他の流れと一緒に指定できません"));
            }
            if (active.isEmpty()) {
                active << QStringLiteral("-1");
            }
            active.sort();
            put(QStringLiteral("kdenlive:active_streams"), active.join(QLatin1Char(';')));
            const int first = active.first().toInt();
            if (first >= 0 && first != INT_MAX) {
                put(QStringLiteral("audio_index"), QString::number(first));
                put(QStringLiteral("astream"), QString::number(std::distance(streams.begin(), streams.constFind(first))));
            }
            put(QStringLiteral("set.test_audio"), QStringLiteral("0"));
        } else {
            // 全部の流れを有効にして戻す（画面の「音声を有効にする」と同じ）
            put(QStringLiteral("kdenlive:active_streams"), QString());
            put(QStringLiteral("audio_index"), QString::number(streams.firstKey()));
            put(QStringLiteral("astream"), QStringLiteral("0"));
            put(QStringLiteral("set.test_audio"), QStringLiteral("0"));
        }
    }
    if (!newProps.isEmpty()) {
        pCore->bin()->slotEditClipCommand(id, oldProps, newProps);
    }
    QJsonObject current;
    static const QStringList keys = {
        QStringLiteral("force_fps"),   QStringLiteral("force_aspect_ratio"),     QStringLiteral("force_progressive"), QStringLiteral("force_tff"),
        QStringLiteral("rotate"),      QStringLiteral("force_colorspace"),       QStringLiteral("color_range"),       QStringLiteral("autorotate"),
        QStringLiteral("threads"),     QStringLiteral("kdenlive:transparency"),  QStringLiteral("kdenlive:duration"), QStringLiteral("video_index"),
        QStringLiteral("audio_index"), QStringLiteral("kdenlive:active_streams")};
    for (const QString &key : keys) {
        current.insert(key, clip->getProducerProperty(key));
    }
    QJsonObject applied;
    for (auto it = newProps.constBegin(); it != newProps.constEnd(); ++it) {
        applied.insert(it.key(), it.value());
    }
    QJsonObject data;
    data.insert(QStringLiteral("bin_id"), id);
    data.insert(QStringLiteral("applied"), applied);
    data.insert(QStringLiteral("current"), current);
    return ToolResult::ok(data, newProps.isEmpty() ? QStringLiteral("素材の今のプロパティです（変更なし）") : QStringLiteral("素材のプロパティを変えました"));
}

// ---- media_proxy ----

ToolResult mediaProxy(const QJsonObject &args)
{
    const QStringList ids = readBinIds(args);
    if (ids.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("bin_ids（プロキシにする素材）を指定してください"));
    }
    const bool enable = argBool(args, QStringLiteral("enable"), true);
    const bool force = argBool(args, QStringLiteral("force"), false);
    QList<std::shared_ptr<ProjectClip>> list;
    QJsonArray skipped;
    for (const QString &id : ids) {
        auto clip = findBinClip(id);
        if (!clip) {
            return binNotFound(id);
        }
        QString reason;
        if (!clip->statusReady()) {
            reason = QStringLiteral("読み込みが終わっていません");
        } else if (!clip->supportsProxy()) {
            reason = QStringLiteral("この種類の素材はプロキシにできません");
        } else if (enable && clip->hasProxy() && !force) {
            reason = QStringLiteral("すでにプロキシがあります（作り直すなら force=true）");
        } else if (!enable && !clip->hasProxy()) {
            reason = QStringLiteral("プロキシがありません");
        }
        if (reason.isEmpty()) {
            list << clip;
        } else {
            QJsonObject s;
            s.insert(QStringLiteral("bin_id"), id);
            s.insert(QStringLiteral("reason"), reason);
            skipped.append(s);
        }
    }
    if (list.isEmpty()) {
        QJsonObject extra;
        extra.insert(QStringLiteral("skipped"), skipped);
        return ToolResult::fail(Code::BadArgument, QStringLiteral("プロキシを作れる（外せる）素材がありません"), extra);
    }
    pCore->currentDoc()->slotProxyCurrentItem(enable, list, force);
    QJsonArray started;
    for (const auto &clip : std::as_const(list)) {
        started.append(clip->binId());
    }
    QJsonObject data;
    data.insert(QStringLiteral("started"), started);
    data.insert(QStringLiteral("skipped"), skipped);
    return ToolResult::ok(data, enable ? QStringLiteral("%1 件のプロキシ作りを始めました。終わるまで media_job_wait で待てます").arg(list.size())
                                       : QStringLiteral("%1 件のプロキシを外しました").arg(list.size()));
}

// ---- media_transcode ----

QMap<QString, QStringList> transcodeProfiles()
{
    QMap<QString, QStringList> result;
    KSharedConfigPtr config = KSharedConfig::openConfig(QStringLiteral("kdenlivetranscodingrc"), KConfig::CascadeConfig, QStandardPaths::AppDataLocation);
    KConfigGroup group(config, "Transcoding");
    const QMap<QString, QString> entries = group.entryMap();
    for (auto it = entries.constBegin(); it != entries.constEnd(); ++it) {
        result.insert(it.key(), it.value().split(QLatin1Char(';')));
    }
    return result;
}

ToolResult mediaTranscode(const QJsonObject &args)
{
    // suffix は「元のファイル名 + suffix + 拡張子」の一部になる。区切り文字や .. があると、別のフォルダへ出てしまう
    const QString transcodeSuffix = argString(args, QStringLiteral("suffix"));
    if (isUnsafeNamePart(transcodeSuffix)) {
        return ToolResult::fail(
            Code::BadArgument,
            QStringLiteral("suffix「%1」に、ファイル名に使えない文字（/ \\ : * ? \" < > | や ..）が入っています。英数字・日本語・- _ . だけにしてください")
                .arg(transcodeSuffix));
    }
    const QMap<QString, QStringList> profiles = transcodeProfiles();
    const QString profile = argString(args, QStringLiteral("profile"));
    if (profile.isEmpty() || !profiles.contains(profile)) {
        QJsonArray list;
        for (auto it = profiles.constBegin(); it != profiles.constEnd(); ++it) {
            QJsonObject o;
            o.insert(QStringLiteral("profile"), it.key());
            o.insert(QStringLiteral("description"), it.value().size() > 1 ? it.value().at(1) : QString());
            o.insert(QStringLiteral("audio_only"), it.value().size() > 2 && it.value().at(2) == QLatin1String("audio"));
            list.append(o);
        }
        QJsonObject data;
        data.insert(QStringLiteral("profiles"), list);
        if (profile.isEmpty()) {
            return ToolResult::ok(data, QStringLiteral("変換の設定（profile）の一覧です。bin_id と profile を指定して実行します"));
        }
        return ToolResult::fail(Code::BadArgument, QStringLiteral("profile「%1」はありません。一覧は profile を省略して呼ぶと返ります").arg(profile), data);
    }
    const QString id = argString(args, QStringLiteral("bin_id"));
    auto clip = findBinClip(id);
    if (!clip) {
        return binNotFound(id);
    }
    if (!clip->statusReady()) {
        return ToolResult::fail(Code::NotReady, QStringLiteral("素材の読み込みが終わっていません"));
    }
    ToolResult fail;
    TimeArg in;
    TimeArg out;
    if (!optTime(args, QStringLiteral("in"), in, fail) || !optTime(args, QStringLiteral("out"), out, fail)) {
        return fail;
    }
    TranscodeSeek::TranscodeInfo info;
    info.url = clip->clipUrl();
    info.type = clip->clipType();
    info.vCodec = clip->videoCodecProperty(QStringLiteral("pix_fmt"));
    info.fps_info = clip->fpsInfo();
    const QString params = profiles.value(profile).first();
    TranscodeTask::start(binOwner(id), transcodeSuffix, QString(), params, info, in.present ? in.frames : -1, out.present ? out.frames : -1, false, clip.get());
    QJsonObject data;
    data.insert(QStringLiteral("bin_id"), id);
    data.insert(QStringLiteral("profile"), profile);
    return ToolResult::ok(
        data, QStringLiteral("変換を始めました。終わるまで media_job_wait で待てます（変換後の素材は元のファイルの隣に作られ、ビンに追加されます）"));
}

// ---- media_cut_to_file ----

ToolResult mediaCutToFile(const QJsonObject &args)
{
    const QString id = argString(args, QStringLiteral("bin_id"));
    auto clip = findBinClip(id);
    if (!clip) {
        return binNotFound(id);
    }
    const ClipType::ProducerType type = clip->clipType();
    if (!clip->statusReady() || (type != ClipType::AV && type != ClipType::Audio && type != ClipType::Video)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("動画・音声の素材（読み込み済み）だけ、区間をファイルに切り出せます"));
    }
    ToolResult fail;
    TimeArg in;
    TimeArg out;
    if (!optTime(args, QStringLiteral("in"), in, fail) || !optTime(args, QStringLiteral("out"), out, fail)) {
        return fail;
    }
    const int total = int(clip->frameDuration());
    const int inFrame = in.present ? in.frames : 0;
    const int outFrame = out.present ? out.frames : total;
    if (inFrame < 0 || outFrame <= inFrame || outFrame > total) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("in と out は 0 ≦ in ＜ out ≦ 素材の長さ（%1 フレーム）にしてください").arg(total));
    }
    const QString video = argString(args, QStringLiteral("video")).isEmpty() ? QStringLiteral("copy") : argString(args, QStringLiteral("video"));
    const QString audio = argString(args, QStringLiteral("audio")).isEmpty() ? QStringLiteral("copy") : argString(args, QStringLiteral("audio"));
    static const QMap<QString, QString> vCodecs = {{QStringLiteral("copy"), QStringLiteral("copy")}, {QStringLiteral("x264"), QStringLiteral("libx264")}};
    static const QMap<QString, QString> aCodecs = {
        {QStringLiteral("copy"), QStringLiteral("copy")}, {QStringLiteral("pcm"), QStringLiteral("pcm_s24le")}, {QStringLiteral("aac"), QStringLiteral("aac")}};
    const bool noVideo = video == QLatin1String("none");
    const bool noAudio = audio == QLatin1String("none");
    if ((!noVideo && !vCodecs.contains(video)) || (!noAudio && !aCodecs.contains(audio))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("video は copy / x264 / none、audio は copy / pcm / aac / none から選んでください"));
    }
    if (noVideo && noAudio) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("video と audio の両方を none にはできません"));
    }
    QString params;
    if (noVideo) {
        params = QStringLiteral("-vn -c:a %1").arg(aCodecs.value(audio));
    } else if (noAudio) {
        params = QStringLiteral("-an -c:v %1").arg(vCodecs.value(video));
    } else {
        params = QStringLiteral("-c:a %1 -c:v %2").arg(aCodecs.value(audio), vCodecs.value(video));
    }
    const QFileInfo source(clip->url());
    QString path = argString(args, QStringLiteral("path"));
    if (path.isEmpty()) {
        const double fps = pCore->getCurrentFps() > 0 ? pCore->getCurrentFps() : 25.0;
        const QString suffix = QStringLiteral("-%1-%2").arg(int(inFrame / fps)).arg(int(outFrame / fps));
        const bool plain = (noVideo || video == QLatin1String("copy")) && (noAudio || audio == QLatin1String("copy")) && !noVideo;
        const QString ext = plain ? QStringLiteral(".") + source.suffix() : QStringLiteral(".mov");
        path = source.absoluteDir().absoluteFilePath(source.completeBaseName() + suffix + ext);
    } else if (!QFileInfo(path).isAbsolute()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("path は絶対パスにしてください"));
    }
    if (QFileInfo(path).absoluteFilePath() == source.absoluteFilePath()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("元の素材は上書きできません"));
    }
    // 既存のファイルは上書きしない（画面のダイアログの「別名にする」と同じ）
    if (QFile::exists(path)) {
        const QFileInfo f(path);
        int n = 1;
        QString candidate;
        do {
            candidate = f.absoluteDir().absoluteFilePath(QStringLiteral("%1-%2.%3").arg(f.completeBaseName()).arg(n++).arg(f.suffix()));
        } while (QFile::exists(candidate));
        path = candidate;
    }
    const bool addToProject = argBool(args, QStringLiteral("add_to_project"), true);
    const ObjectId owner = binOwner(id);
    auto *task = new CutTask(owner, path, params.split(QLatin1Char(' '), Qt::SkipEmptyParts), inFrame, outFrame, addToProject, clip.get());
    pCore->taskManager.startTask(owner.itemId, task);
    QJsonObject data;
    data.insert(QStringLiteral("bin_id"), id);
    data.insert(QStringLiteral("output_path"), path);
    data.insert(QStringLiteral("ffmpeg_params"), params);
    putTime(data, QStringLiteral("in"), inFrame);
    putTime(data, QStringLiteral("out"), outFrame);
    return ToolResult::ok(data, QStringLiteral("区間の切り出しを始めました。終わるまで media_job_wait で待てます"));
}

// ---- media_stabilize ----

ToolResult mediaStabilize(const QJsonObject &args)
{
    const QStringList ids = readBinIds(args);
    if (ids.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("bin_ids（手ぶれ補正する動画の素材）を指定してください"));
    }
    // 画面のダイアログ（vidstab の設定）の既定値と同じ
    std::unordered_map<QString, QVariant> params = {
        {QStringLiteral("accuracy"), 8},   {QStringLiteral("shakiness"), 4}, {QStringLiteral("stepsize"), 6},     {QStringLiteral("mincontrast"), 0.3},
        {QStringLiteral("smoothing"), 10}, {QStringLiteral("maxshift"), -1}, {QStringLiteral("maxangle"), -1},    {QStringLiteral("crop"), 0},
        {QStringLiteral("zoom"), 0},       {QStringLiteral("optzoom"), 1},   {QStringLiteral("zoomspeed"), 0.25}, {QStringLiteral("sharpen"), 0.8},
        {QStringLiteral("show"), 0},       {QStringLiteral("tripod"), 0},    {QStringLiteral("reload"), 1},       {QStringLiteral("analyse"), 0}};
    static const QStringList numeric = {QStringLiteral("accuracy"),  QStringLiteral("shakiness"), QStringLiteral("stepsize"), QStringLiteral("mincontrast"),
                                        QStringLiteral("smoothing"), QStringLiteral("maxshift"),  QStringLiteral("maxangle"), QStringLiteral("zoom"),
                                        QStringLiteral("optzoom"),   QStringLiteral("zoomspeed"), QStringLiteral("sharpen"),  QStringLiteral("tripod")};
    for (const QString &key : numeric) {
        if (hasKey(args, key)) {
            if (!args.value(key).isDouble()) {
                return ToolResult::fail(Code::BadArgument, QStringLiteral("%1 は数値で指定してください").arg(key));
            }
            params[key] = args.value(key).toDouble();
        }
    }
    if (hasKey(args, QStringLiteral("crop"))) {
        params[QStringLiteral("crop")] = argBool(args, QStringLiteral("crop"), false) ? 1 : 0;
    }
    std::vector<std::shared_ptr<ProjectClip>> clips;
    for (const QString &id : ids) {
        auto clip = findBinClip(id);
        if (!clip) {
            return binNotFound(id);
        }
        const ClipType::ProducerType type = clip->clipType();
        if (!clip->statusReady() || (type != ClipType::AV && type != ClipType::Video) || clip->url().isEmpty()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("bin_id=%1 は手ぶれ補正できません（読み込み済みの動画だけ対象です）").arg(id));
        }
        clips.push_back(clip);
    }
    QJsonArray started;
    for (const auto &clip : clips) {
        const QString id = clip->binId();
        const ObjectId owner = binOwner(id);
        auto *task = new StabilizeTask(owner, id, clip->url() + QStringLiteral(".mlt"), -1, -1, params, clip.get());
        pCore->taskManager.startTask(owner.itemId, task);
        started.append(id);
    }
    QJsonObject data;
    data.insert(QStringLiteral("started"), started);
    return ToolResult::ok(
        data, QStringLiteral("%1 件の手ぶれ補正を始めました。終わるまで media_job_wait で待てます（補正後の素材はビンに追加されます）").arg(started.size()));
}

// ---- media_job_wait ----

void mediaJobWait(const QJsonObject &args, ToolReply reply)
{
    const QStringList ids = readBinIds(args);
    const int timeoutMs = qBound(1, argInt(args, QStringLiteral("timeout_seconds"), 600), 3600) * 1000;
    auto pendingNow = [ids]() {
        QJsonArray pending;
        auto model = pCore->projectItemModel();
        std::vector<QString> all;
        if (ids.isEmpty()) {
            all = model->getAllClipIds();
        } else {
            for (const QString &id : ids) {
                all.push_back(id);
            }
        }
        for (const QString &id : all) {
            if (pCore->taskManager.hasPendingJob(binOwner(id))) {
                pending.append(id);
            }
        }
        return pending;
    };
    if (pendingNow().isEmpty()) {
        QJsonObject data;
        data.insert(QStringLiteral("pending"), QJsonArray());
        data.insert(QStringLiteral("timed_out"), false);
        reply(ToolResult::ok(data, QStringLiteral("実行中のジョブはありません")));
        return;
    }
    auto done = std::make_shared<bool>(false);
    auto *context = new QObject;
    auto finish = [done, context, reply, pendingNow](bool timedOut) {
        if (*done) {
            return;
        }
        *done = true;
        QJsonObject data;
        data.insert(QStringLiteral("pending"), pendingNow());
        data.insert(QStringLiteral("timed_out"), timedOut);
        context->deleteLater();
        // ジョブの後始末（ビンへの追加など）が次のイベントで走るので、応答は1回遅らせる
        QTimer::singleShot(0, [reply, data, timedOut]() {
            reply(
                ToolResult::ok(data, timedOut ? QStringLiteral("待つ上限の時間になりました。ジョブはまだ実行中です") : QStringLiteral("ジョブが終わりました")));
        });
    };
    // jobCount は TaskManager が書き込みロックを持ったまま送るので、ここで hasPendingJob（読みロック）を呼ぶと自分で自分を待って固まる。次のイベントへ回す
    QObject::connect(&pCore->taskManager, &TaskManager::jobCount, context, [pendingNow, finish, context](int) {
        QTimer::singleShot(0, context, [pendingNow, finish]() {
            if (pendingNow().isEmpty()) {
                finish(false);
            }
        });
    });
    QTimer::singleShot(timeoutMs, context, [finish]() { finish(true); });
}

QJsonObject binIdsProps(const QString &description)
{
    QJsonObject props;
    props.insert(QStringLiteral("bin_ids"), Schema::array(Schema::str(QStringLiteral("bin_id")), description));
    props.insert(QStringLiteral("bin_id"), Schema::str(QStringLiteral("1件だけの時の bin_id（bin_ids の代わり）")));
    return props;
}

} // namespace

void registerExtraBinTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("bin_folder_add");
        d.description = QStringLiteral("ビンにフォルダを作る。parent_id を省略すると一番上に作る");
        d.inputSchema = Schema::object({{QStringLiteral("name"), Schema::str(QStringLiteral("フォルダの名前"))},
                                        {QStringLiteral("parent_id"), Schema::str(QStringLiteral("親フォルダの bin_id（省略は一番上）"))}},
                                       {QStringLiteral("name")});
        d.edits = true;
        d.undoTitle = QStringLiteral("フォルダを作る");
        d.sync = binFolderAdd;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("bin_rename");
        d.description = QStringLiteral("ビンの素材・フォルダ・シーケンスの名前を変える（一番上のフォルダは不可）");
        d.inputSchema = Schema::object({{QStringLiteral("bin_id"), Schema::str(QStringLiteral("名前を変える項目の bin_id"))},
                                        {QStringLiteral("name"), Schema::str(QStringLiteral("新しい名前"))}},
                                       {QStringLiteral("bin_id"), QStringLiteral("name")});
        d.edits = true;
        d.undoTitle = QStringLiteral("名前を変える");
        d.sync = binRename;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_delete");
        d.description =
            QStringLiteral("ビンの素材・フォルダを消す。タイムラインで使われている素材は、使っているクリップごと消すので delete_from_timeline=true が要る。"
                           "中身のあるフォルダは delete_folder_contents=true が要る。シーケンスは（元に戻す履歴が消えるので）消せない。undo は 1 回");
        d.inputSchema = Schema::object(
            merge(binIdsProps(QStringLiteral("消す素材・フォルダの bin_id の配列")),
                  {{QStringLiteral("delete_from_timeline"), Schema::boolean(QStringLiteral("タイムラインで使われていても、使っているクリップごと消す"))},
                   {QStringLiteral("delete_folder_contents"), Schema::boolean(QStringLiteral("中身のあるフォルダも、中身ごと消す"))}}));
        d.edits = true;
        d.undoTitle = QStringLiteral("素材を消す");
        d.sync = mediaDelete;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_set_property");
        d.description =
            QStringLiteral("素材のプロパティ（素材の見え方の上書き）を読む・変える。何も指定しなければ今の値を返す。null を渡すと上書きを外して元に戻す。"
                           "fps・縦横比・走査（interlaced/"
                           "progressive）・フィールド順・回転・色空間・色の範囲・自動回転・スレッド数・透明・静止画の既定の長さ・映像と音声の流れの選択");
        d.inputSchema = Schema::object(
            {{QStringLiteral("bin_id"), Schema::str(QStringLiteral("素材の bin_id"))},
             {QStringLiteral("fps"), Schema::num(QStringLiteral("フレームレートを上書き（null で元に戻す）"))},
             {QStringLiteral("aspect_ratio"),
              Schema::object({{QStringLiteral("num"), Schema::integer(QStringLiteral("横"))}, {QStringLiteral("den"), Schema::integer(QStringLiteral("縦"))}},
                             {QStringLiteral("num"), QStringLiteral("den")}, QStringLiteral("縦横比（表示の比）を上書き。null で元に戻す"))},
             {QStringLiteral("scanning"),
              Schema::enumStr({QStringLiteral("interlaced"), QStringLiteral("progressive"), QStringLiteral("default")}, QStringLiteral("走査の方式"))},
             {QStringLiteral("field_order"),
              Schema::enumStr({QStringLiteral("bottom_first"), QStringLiteral("top_first"), QStringLiteral("default")}, QStringLiteral("フィールド順"))},
             {QStringLiteral("rotate"), Schema::integer(QStringLiteral("回転の角度（0・90・180・270。null で元に戻す）"))},
             {QStringLiteral("color_space"), Schema::integer(QStringLiteral("色空間（170・240・601・709・470・2020。null で元に戻す）"))},
             {QStringLiteral("color_range"), Schema::enumStr({QStringLiteral("limited"), QStringLiteral("full"), QStringLiteral("default")},
                                                             QStringLiteral("色の範囲（limited=放送向け MPEG、full=JPEG）"))},
             {QStringLiteral("autorotate"), Schema::boolean(QStringLiteral("スマホ動画の回転情報を自動で反映する（既定は true）"))},
             {QStringLiteral("threads"), Schema::integer(QStringLiteral("デコードのスレッド数（null で元に戻す）"))},
             {QStringLiteral("transparency"), Schema::boolean(QStringLiteral("画像の透明を使う"))},
             {QStringLiteral("default_duration"), Schema::num(QStringLiteral("静止画・色・タイトルの既定の長さ（秒。default_duration_frame もある）"))},
             {QStringLiteral("default_duration_frame"), Schema::integer(QStringLiteral("同上（フレーム）"))},
             {QStringLiteral("video_enabled"), Schema::boolean(QStringLiteral("false で映像を無効にする。true にする時は video_stream も指定"))},
             {QStringLiteral("video_stream"), Schema::integer(QStringLiteral("使う映像の流れの番号（ffmpeg の stream index）"))},
             {QStringLiteral("audio_enabled"), Schema::boolean(QStringLiteral("false で音声を無効にする。true で全部の流れを有効に戻す"))},
             {QStringLiteral("audio_streams"), Schema::array(Schema::any(QStringLiteral("流れの番号、または \"merge\"（全部を1つにまとめる）")),
                                                             QStringLiteral("有効にする音声の流れ（音声の流れの番号の配列）"))}},
            {QStringLiteral("bin_id")});
        d.edits = true;
        d.undoTitle = QStringLiteral("素材のプロパティを変える");
        d.sync = mediaSetProperty;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_proxy");
        d.description = QStringLiteral(
            "素材のプロキシ（軽い代わりの素材）を作る・外す。作りは別のジョブで進むので、終わりは media_job_wait で待つ。設定は project_set_proxy。"
            "動画・画像など、プロキシにできる素材だけ対象になり、対象外は skipped に理由が出る");
        d.inputSchema = Schema::object(merge(binIdsProps(QStringLiteral("プロキシにする素材の bin_id の配列")),
                                             {{QStringLiteral("enable"), Schema::boolean(QStringLiteral("true で作る（既定）、false で外す"))},
                                              {QStringLiteral("force"), Schema::boolean(QStringLiteral("すでにプロキシがあっても作り直す"))}}));
        d.edits = true;
        d.undoTitle = QStringLiteral("プロキシ");
        d.sync = mediaProxy;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_transcode");
        d.description =
            QStringLiteral("素材を別の形式のファイルに変換する（Kdenlive の「変換」の設定を使う）。profile を省略すると使える変換の設定の一覧を返す。"
                           "元のファイルの隣に新しいファイルを作り、ビンに追加する。終わりは media_job_wait で待つ");
        QJsonObject props = {{QStringLiteral("bin_id"), Schema::str(QStringLiteral("変換する素材の bin_id"))},
                             {QStringLiteral("profile"), Schema::str(QStringLiteral("変換の設定の名前（省略で一覧）"))},
                             {QStringLiteral("suffix"), Schema::str(QStringLiteral("出力ファイル名の末尾に足す文字（省略は連番）"))}};
        props = merge(props, timeProps(QStringLiteral("in"), QStringLiteral("変換する範囲の始まり（省略は素材の先頭）")));
        props = merge(props, timeProps(QStringLiteral("out"), QStringLiteral("変換する範囲の終わり（省略は素材の終わり）")));
        d.inputSchema = Schema::object(props);
        d.sync = mediaTranscode;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_cut_to_file");
        d.description = QStringLiteral("素材の区間（in〜out）を、新しいファイルに切り出す（ffmpeg）。video は copy（再エンコードしない）/ x264 / none、"
                                       "audio は copy / pcm / aac / none。既存のファイルは上書きせず連番にする。終わりは media_job_wait で待つ");
        QJsonObject props = {
            {QStringLiteral("bin_id"), Schema::str(QStringLiteral("切り出す素材の bin_id"))},
            {QStringLiteral("path"), Schema::str(QStringLiteral("出力先の絶対パス（省略は元のファイルの隣に「-秒-秒」を付けた名前）"))},
            {QStringLiteral("video"),
             Schema::enumStr({QStringLiteral("copy"), QStringLiteral("x264"), QStringLiteral("none")}, QStringLiteral("映像（既定は copy）"))},
            {QStringLiteral("audio"), Schema::enumStr({QStringLiteral("copy"), QStringLiteral("pcm"), QStringLiteral("aac"), QStringLiteral("none")},
                                                      QStringLiteral("音声（既定は copy）"))},
            {QStringLiteral("add_to_project"), Schema::boolean(QStringLiteral("できたファイルをビンに追加する（既定 true）"))}};
        props = merge(props, timeProps(QStringLiteral("in"), QStringLiteral("切り出しの始まり（省略は先頭）")));
        props = merge(props, timeProps(QStringLiteral("out"), QStringLiteral("切り出しの終わり（省略は素材の終わり）")));
        d.inputSchema = Schema::object(props, {QStringLiteral("bin_id")});
        d.sync = mediaCutToFile;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_stabilize");
        d.description = QStringLiteral(
            "動画の素材を手ぶれ補正する（vidstab。解析のあと、補正した素材をビンに追加する）。パラメータを省略すると画面のダイアログの既定値になる。"
            "終わりは media_job_wait で待つ");
        d.inputSchema = Schema::object(merge(binIdsProps(QStringLiteral("手ぶれ補正する動画の bin_id の配列")),
                                             {{QStringLiteral("shakiness"), Schema::integer(QStringLiteral("揺れの大きさの見積もり 1〜10（既定 4）"))},
                                              {QStringLiteral("accuracy"), Schema::integer(QStringLiteral("解析の正確さ 1〜10（既定 8）"))},
                                              {QStringLiteral("stepsize"), Schema::integer(QStringLiteral("探索の刻み幅（既定 6）"))},
                                              {QStringLiteral("mincontrast"), Schema::num(QStringLiteral("見るコントラストの下限 0〜1（既定 0.3）"))},
                                              {QStringLiteral("smoothing"), Schema::integer(QStringLiteral("なめらかにするフレーム数（既定 10）"))},
                                              {QStringLiteral("maxshift"), Schema::integer(QStringLiteral("動かす最大の画素数（-1 で制限なし）"))},
                                              {QStringLiteral("maxangle"), Schema::num(QStringLiteral("回す最大の角度（ラジアン。-1 で制限なし）"))},
                                              {QStringLiteral("crop"), Schema::boolean(QStringLiteral("はみ出した所を黒で埋めず切り取る"))},
                                              {QStringLiteral("zoom"), Schema::integer(QStringLiteral("拡大率（%。負で縮小）"))},
                                              {QStringLiteral("optzoom"), Schema::integer(QStringLiteral("0 なし・1 最適な拡大を自動で・2 適応的"))},
                                              {QStringLiteral("zoomspeed"), Schema::num(QStringLiteral("自動の拡大の変わる速さ 0〜1"))},
                                              {QStringLiteral("sharpen"), Schema::num(QStringLiteral("輪郭をはっきりさせる強さ 0〜1"))},
                                              {QStringLiteral("tripod"), Schema::integer(QStringLiteral("三脚モード（0 で無効。基準にするフレーム）"))}}));
        d.sync = mediaStabilize;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_job_wait");
        d.description = QStringLiteral(
            "素材のジョブ（プロキシ・変換・切り出し・手ぶれ補正・音声の波形など）が終わるまで待つ。bin_ids を省略するとプロジェクトの全部のジョブを待つ。"
            "timeout_seconds（既定 600、最大 3600）を過ぎたら、まだ実行中の bin_id を返して戻る");
        d.inputSchema = Schema::object(merge(binIdsProps(QStringLiteral("待つ素材の bin_id の配列（省略で全部）")),
                                             {{QStringLiteral("timeout_seconds"), Schema::integer(QStringLiteral("待つ上限の秒数（既定 600）"))}}));
        d.readOnly = true;
        d.async = mediaJobWait;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
