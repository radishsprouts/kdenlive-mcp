/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 素材を作るツール:
 * media_add_slideshow / media_add_generator / audio_align / mask_object
 */

#include "titlexml.h"
#include "toolhelpers.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "doc/kdenlivedoc.h"
#include "jobs/masktask.h"
#include "jobs/taskmanager.h"
#include "kdenlivesettings.h"
#include "lib/audio/audioCorrelation.h"
#include "lib/audio/audioEnvelope.h"
#include "pythoninterfaces/saminterface.h"
#include "xml/xml.hpp"

#include <mlt++/Mlt.h>

#include <KConfig>
#include <KConfigGroup>

#include <QDir>
#include <QDomDocument>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QReadWriteLock>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QTimer>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <memory>

namespace AiControl {

namespace {

using namespace H;

QString rootFolderId()
{
    auto root = pCore->projectItemModel()->getRootFolder();
    return root ? root->clipId() : QStringLiteral("-1");
}

QString resolveParent(const QJsonObject &args, ToolResult &fail, bool &ok)
{
    ok = true;
    const QString parent = argString(args, QStringLiteral("parent_id"));
    if (parent.isEmpty()) {
        return rootFolderId();
    }
    if (!pCore->projectItemModel()->getFolderByBinId(parent)) {
        fail = ToolResult::fail(Code::NotFound, QStringLiteral("parent_id=%1 のフォルダがありません").arg(parent));
        ok = false;
    }
    return parent;
}

/** 素材ができあがる（コールバックが返る）のを待って応答する状態 */
struct ReadyState
{
    QString binId;
    QJsonObject data;
    QString summary;
    bool fired{false};
    bool replied{false};
    ToolReply reply;
};

void finishReady(const std::shared_ptr<ReadyState> &s, bool timedOut)
{
    if (s->replied) {
        return;
    }
    s->replied = true;
    auto clip = pCore->projectItemModel()->getClipByBinID(s->binId);
    QJsonObject data = s->data;
    data.insert(QStringLiteral("bin_id"), s->binId);
    if (clip) {
        data.insert(QStringLiteral("name"), clip->name());
        data.insert(QStringLiteral("ready"), clip->statusReady());
        putTime(data, QStringLiteral("duration"), int(clip->frameDuration()));
    }
    if (timedOut && (!clip || !clip->statusReady())) {
        s->reply(ToolResult::fail(Code::NotReady, QStringLiteral("素材の読み込みが時間内に終わりませんでした。media_list で状態を確かめてください"), data));
        return;
    }
    s->reply(ToolResult::ok(data, s->summary));
}

/** createXxx が返した id を受けて、完了の通知を待つ */
void waitReady(const std::shared_ptr<ReadyState> &s)
{
    if (s->fired) {
        QTimer::singleShot(0, [s]() { finishReady(s, false); });
        return;
    }
    QTimer::singleShot(60000, [s]() { finishReady(s, true); });
}

std::function<void(const QString &)> readyCallback(const std::shared_ptr<ReadyState> &s)
{
    return [s](const QString &) {
        s->fired = true;
        QTimer::singleShot(0, [s]() {
            if (!s->binId.isEmpty()) {
                finishReady(s, false);
            }
        });
    };
}

// ---- media_add_slideshow ----

void mediaAddSlideshow(const QJsonObject &args, ToolReply reply)
{
    const QString folder = argString(args, QStringLiteral("folder"));
    const QFileInfo info(folder);
    if (folder.isEmpty() || !info.isAbsolute() || !info.isDir()) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("folder（画像が入ったフォルダの絶対パス）を指定してください")));
        return;
    }
    QDir dir(folder);
    QString extension = argString(args, QStringLiteral("extension")).remove(QLatin1Char('.')).toLower();
    if (extension.isEmpty()) {
        // 一番多い画像の拡張子を使う
        int best = 0;
        for (const QString &ext : {QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"), QStringLiteral("webp"), QStringLiteral("bmp"),
                                   QStringLiteral("tif"), QStringLiteral("tiff"), QStringLiteral("gif")}) {
            const int n = int(dir.entryList({QStringLiteral("*.") + ext}, QDir::Files).size());
            if (n > best) {
                best = n;
                extension = ext;
            }
        }
        if (extension.isEmpty()) {
            reply(ToolResult::fail(Code::NotFound, QStringLiteral("フォルダに画像（jpg・png など）がありません: %1").arg(folder)));
            return;
        }
    }
    const int count = int(dir.entryList({QStringLiteral("*.") + extension}, QDir::Files).size());
    if (count < 1) {
        reply(ToolResult::fail(Code::NotFound, QStringLiteral("フォルダに .%1 の画像がありません").arg(extension)));
        return;
    }
    const double fps = pCore->getCurrentFps();
    const double perImage = args.value(QStringLiteral("duration_per_image")).toDouble(5.0);
    if (perImage <= 0) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("duration_per_image（1 枚の秒数）は 0 より大きくしてください")));
        return;
    }
    const int ttl = std::max(1, int(std::lround(perImage * fps)));
    const bool fade = argBool(args, QStringLiteral("fade"), false);
    const double lumaSeconds = args.value(QStringLiteral("luma_duration")).toDouble(1.0);
    std::unordered_map<QString, QString> properties;
    properties[QStringLiteral("ttl")] = QString::number(ttl);
    properties[QStringLiteral("loop")] = argBool(args, QStringLiteral("loop"), false) ? QStringLiteral("1") : QStringLiteral("0");
    properties[QStringLiteral("crop")] = argBool(args, QStringLiteral("crop"), false) ? QStringLiteral("1") : QStringLiteral("0");
    properties[QStringLiteral("fade")] = fade ? QStringLiteral("1") : QStringLiteral("0");
    properties[QStringLiteral("luma_duration")] = QString::number(std::max(0, int(std::lround(lumaSeconds * fps))));
    properties[QStringLiteral("luma_file")] = argString(args, QStringLiteral("luma_file"));
    properties[QStringLiteral("softness")] = QString::number(std::clamp(argInt(args, QStringLiteral("softness"), 0), 0, 100));
    properties[QStringLiteral("animation")] = argString(args, QStringLiteral("animation"));
    properties[QStringLiteral("low-pass")] = QString::number(std::clamp(argInt(args, QStringLiteral("low_pass"), 0), 0, 100));
    ToolResult fail;
    bool ok = true;
    const QString parent = resolveParent(args, fail, ok);
    if (!ok) {
        reply(fail);
        return;
    }
    QString name = argString(args, QStringLiteral("name"));
    if (name.isEmpty()) {
        name = QStringLiteral("スライドショー %1").arg(dir.dirName());
    }
    QString path = dir.absolutePath();
    if (!path.endsWith(QLatin1Char('/'))) {
        path.append(QLatin1Char('/'));
    }
    path += QStringLiteral(".all.") + extension;

    auto state = std::make_shared<ReadyState>();
    state->reply = reply;
    state->data.insert(QStringLiteral("images"), count);
    state->data.insert(QStringLiteral("extension"), extension);
    state->summary = QStringLiteral("%1 枚のスライドショーを作りました").arg(count);
    UndoMacro macro(QStringLiteral("スライドショーを作る"));
    const QString id = ClipCreator::createSlideshowClip(path, ttl * count, name, parent, properties, pCore->projectItemModel(), readyCallback(state));
    if (id.isEmpty() || id == QLatin1String("-1")) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("スライドショーを作れませんでした")));
        return;
    }
    macro.commit();
    state->binId = id;
    waitReady(state);
}

// ---- media_add_generator ----

bool wantAudio(const QString &kind, const QString &sound)
{
    if (kind == QLatin1String("noise")) {
        return true;
    }
    return kind == QLatin1String("countdown") && sound != QLatin1String("silent");
}

void mediaAddGenerator(const QJsonObject &args, ToolReply reply)
{
    const QString kind = argString(args, QStringLiteral("kind"));
    static const QStringList kinds = {QStringLiteral("countdown"), QStringLiteral("noise"), QStringLiteral("color_bars"), QStringLiteral("text")};
    if (!kinds.contains(kind)) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("kind は countdown / noise / color_bars / text のどれかにしてください")));
        return;
    }
    const TimeArg duration = readTime(args, QStringLiteral("duration"));
    if (!duration.valid()) {
        reply(ToolResult::fail(Code::BadArgument, duration.error));
        return;
    }
    const int frames = duration.present ? duration.frames : int(std::lround(pCore->getCurrentFps() * 5.0));
    if (frames < 1) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("duration は 1 フレーム以上にしてください")));
        return;
    }
    ToolResult fail;
    bool ok = true;
    const QString parent = resolveParent(args, fail, ok);
    if (!ok) {
        reply(fail);
        return;
    }
    auto state = std::make_shared<ReadyState>();
    state->reply = reply;

    if (kind == QLatin1String("text")) {
        // MLT の qtext の素材（画面のメニューの「テキストクリップ」と同じ）
        const QString text = argString(args, QStringLiteral("text"));
        if (text.trimmed().isEmpty()) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("kind=text には text（表示する文字）が要ります")));
            return;
        }
        QColor fg(255, 255, 255, 255);
        QColor bg(0, 0, 0, 0);
        QColor outline(0, 0, 0, 255);
        for (const auto &entry : {std::make_pair(QStringLiteral("color"), &fg), std::make_pair(QStringLiteral("background_color"), &bg),
                                  std::make_pair(QStringLiteral("outline_color"), &outline)}) {
            if (hasKey(args, entry.first)) {
                const QColor c(args.value(entry.first).toString());
                if (!c.isValid()) {
                    reply(ToolResult::fail(Code::BadArgument, QStringLiteral("%1 を色として読めません").arg(entry.first)));
                    return;
                }
                *entry.second = c;
            }
        }
        QString name = argString(args, QStringLiteral("name"));
        if (name.isEmpty()) {
            name = text.simplified().left(12);
        }
        QMap<QString, QString> properties;
        properties.insert(QStringLiteral("kdenlive:clipname"), name);
        properties.insert(QStringLiteral("kdenlive:folderid"), parent);
        properties.insert(QStringLiteral("mlt_service"), QStringLiteral("qtext"));
        properties.insert(QStringLiteral("text"), text);
        properties.insert(QStringLiteral("fgcolour"), fg.name(QColor::HexArgb));
        properties.insert(QStringLiteral("bgcolour"), bg.name(QColor::HexArgb));
        properties.insert(QStringLiteral("olcolour"), outline.name(QColor::HexArgb));
        properties.insert(QStringLiteral("outline"), QString::number(argInt(args, QStringLiteral("outline_width"), 0)));
        properties.insert(QStringLiteral("pad"), QString::number(argInt(args, QStringLiteral("pad"), 0)));
        properties.insert(QStringLiteral("family"), resolveTitleFont(argString(args, QStringLiteral("font"))));
        properties.insert(QStringLiteral("size"), QString::number(argInt(args, QStringLiteral("font_size"), 64)));
        properties.insert(QStringLiteral("style"), argBool(args, QStringLiteral("italic"), false) ? QStringLiteral("italic") : QStringLiteral("normal"));
        properties.insert(QStringLiteral("weight"), QString::number(argInt(args, QStringLiteral("weight"), 700)));
        QDomDocument xml;
        QDomElement prod = xml.createElement(QStringLiteral("producer"));
        xml.appendChild(prod);
        prod.setAttribute(QStringLiteral("type"), int(ClipType::QText));
        const int idNum = pCore->projectItemModel()->getFreeClipId();
        prod.setAttribute(QStringLiteral("id"), QString::number(idNum));
        prod.setAttribute(QStringLiteral("in"), QStringLiteral("0"));
        prod.setAttribute(QStringLiteral("out"), frames - 1);
        prod.setAttribute(QStringLiteral("length"), frames);
        Xml::addXmlProperties(prod, properties);
        QString clipId = QString::number(idNum);
        UndoMacro macro(QStringLiteral("テキストクリップを作る"));
        if (!pCore->projectItemModel()->requestAddBinClip(clipId, xml.documentElement(), parent, QStringLiteral("テキストクリップを作る"),
                                                          readyCallback(state))) {
            reply(ToolResult::fail(Code::Failed, QStringLiteral("テキストクリップを作れませんでした")));
            return;
        }
        macro.commit();
        state->binId = clipId;
        state->summary = QStringLiteral("テキストクリップを作りました");
        waitReady(state);
        return;
    }

    // カウントダウン・ノイズ・カラーバーは、MLT の producer を .mlt に書き出して素材として読み込む（画面のジェネレーターと同じ手順）
    QString tag;
    QString defaultName;
    if (kind == QLatin1String("countdown")) {
        tag = QStringLiteral("count");
        defaultName = QStringLiteral("カウントダウン");
    } else if (kind == QLatin1String("noise")) {
        tag = QStringLiteral("noise");
        defaultName = QStringLiteral("ノイズ");
    } else {
        tag = QStringLiteral("frei0r.test_pat_B");
        defaultName = QStringLiteral("カラーバー");
    }
    Mlt::Producer producer(pCore->getProjectProfile(), tag.toUtf8().constData());
    if (!producer.is_valid()) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("この環境では %1（MLT の producer）が使えません").arg(tag)));
        return;
    }
    QString sound = QStringLiteral("silent");
    if (kind == QLatin1String("countdown")) {
        const QString direction =
            argString(args, QStringLiteral("direction")).isEmpty() ? QStringLiteral("down") : argString(args, QStringLiteral("direction"));
        const QString style = argString(args, QStringLiteral("style")).isEmpty() ? QStringLiteral("seconds+1") : argString(args, QStringLiteral("style"));
        sound = argString(args, QStringLiteral("sound")).isEmpty() ? QStringLiteral("silent") : argString(args, QStringLiteral("sound"));
        const QString background = argBool(args, QStringLiteral("background"), true) ? QStringLiteral("clock") : QStringLiteral("none");
        if (direction != QLatin1String("down") && direction != QLatin1String("up")) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("direction は down / up のどちらかにしてください")));
            return;
        }
        if (!QStringList(
                 {QStringLiteral("seconds"), QStringLiteral("seconds+1"), QStringLiteral("frames"), QStringLiteral("timecode"), QStringLiteral("clock")})
                 .contains(style)) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("style は seconds / seconds+1 / frames / timecode / clock のどれかにしてください")));
            return;
        }
        if (!QStringList({QStringLiteral("silent"), QStringLiteral("2pop"), QStringLiteral("frame0")}).contains(sound)) {
            reply(ToolResult::fail(Code::BadArgument,
                                   QStringLiteral("sound は silent / 2pop（終わりの前に 1kHz の音）/ frame0（毎秒 1kHz の音）のどれかにしてください")));
            return;
        }
        producer.set("direction", direction.toUtf8().constData());
        producer.set("style", style.toUtf8().constData());
        producer.set("sound", sound.toUtf8().constData());
        producer.set("background", background.toUtf8().constData());
        producer.set("drop", argBool(args, QStringLiteral("drop_frame"), false) ? 1 : 0);
    } else if (kind == QLatin1String("color_bars")) {
        const int barType = std::clamp(argInt(args, QStringLiteral("bar_type"), 0), 0, 7);
        producer.set("0", QString::number(barType).toUtf8().constData());
    }
    producer.set("length", frames);
    producer.set_in_and_out(0, frames - 1);

    auto doc = pCore->currentDoc();
    QDir folder(doc->projectDataFolder() + QStringLiteral("/generators"));
    folder.mkpath(QStringLiteral("."));
    QString name = argString(args, QStringLiteral("name"));
    if (name.isEmpty()) {
        name = defaultName;
    }
    QString base = name;
    base.replace(QRegularExpression(QStringLiteral("[\\\\/:*?\"<>|\\s]+")), QStringLiteral("_"));
    QString file = folder.absoluteFilePath(base + QStringLiteral(".mlt"));
    for (int i = 2; QFile::exists(file); ++i) {
        file = folder.absoluteFilePath(QStringLiteral("%1_%2.mlt").arg(base).arg(i));
    }
    {
        Mlt::Tractor tractor(pCore->getProjectProfile());
        Mlt::Playlist playlist(pCore->getProjectProfile());
        playlist.append(producer);
        tractor.set_track(playlist, 0);
        if (!wantAudio(kind, sound)) {
            Mlt::Producer trackProducer(tractor.track(0));
            trackProducer.set("hide", 2);
        }
        QReadLocker lock(&pCore->xmlMutex);
        Mlt::Consumer consumer(pCore->getProjectProfile(), "xml", file.toUtf8().constData());
        consumer.connect(tractor);
        consumer.run();
    }
    if (!QFile::exists(file)) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("ジェネレーターのファイルを書けませんでした: %1").arg(file)));
        return;
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    UndoMacro macro(QStringLiteral("ジェネレーターを作る"));
    const QString id = ClipCreator::createClipFromFile(file, parent, pCore->projectItemModel(), undo, redo, readyCallback(state));
    if (id.isEmpty() || id == QLatin1String("-1")) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("ジェネレーターの素材を読み込めませんでした")));
        return;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("ジェネレーターを作る"));
    macro.commit();
    state->binId = id;
    state->data.insert(QStringLiteral("file"), file);
    state->data.insert(QStringLiteral("kind"), kind);
    state->summary = QStringLiteral("%1 を作りました（%2 に保存。プロジェクトを保存すると一緒に残ります）").arg(defaultName, file);
    waitReady(state);
}

// ---- audio_align ----

struct AlignState
{
    QJsonArray results;
    int remaining{0};
    int refClip{-1};
    bool replied{false};
    ToolReply reply;
    QObject *context{nullptr};
    AudioCorrelation *correlator{nullptr};
};

void finishAlign(const std::shared_ptr<AlignState> &s, bool timedOut)
{
    if (s->replied) {
        return;
    }
    s->replied = true;
    QJsonObject data;
    data.insert(QStringLiteral("results"), s->results);
    data.insert(QStringLiteral("timed_out"), timedOut);
    if (s->correlator) {
        s->correlator->deleteLater();
    }
    if (s->context) {
        s->context->deleteLater();
    }
    s->reply(ToolResult::ok(data, timedOut ? QStringLiteral("音声の解析が時間内に終わらないクリップがありました") : QStringLiteral("音声を合わせました")));
}

void audioAlign(const QJsonObject &args, ToolReply reply)
{
    auto tl = timeline();
    if (!hasInt(args, QStringLiteral("reference_clip_id"))) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("reference_clip_id（基準にするタイムラインのクリップ）を指定してください")));
        return;
    }
    const int ref = argInt(args, QStringLiteral("reference_clip_id"), -1);
    if (!isPlacedClip(tl, ref)) {
        reply(clipNotFound(ref));
        return;
    }
    QList<int> ids;
    for (const QJsonValue &v : args.value(QStringLiteral("clip_ids")).toArray()) {
        ids << v.toInt(-1);
    }
    if (ids.isEmpty()) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("clip_ids（基準に合わせて動かすクリップの配列）を指定してください")));
        return;
    }
    auto refModel = AiControlAccess::clip(tl, ref);
    if (!refModel) {
        reply(clipNotFound(ref));
        return;
    }
    auto refBin = pCore->projectItemModel()->getClipByBinID(refModel->binId());
    if (!refBin || !refBin->hasAudio()) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("基準のクリップに音声がありません")));
        return;
    }
    auto state = std::make_shared<AlignState>();
    state->reply = reply;
    state->refClip = ref;
    state->context = new QObject;
    const std::pair<int, int> refStream = {refModel->getIntProperty(QStringLiteral("audio_index")), refModel->getIntProperty(QStringLiteral("astream"))};
    auto record = [state](int clipId, bool moved, int position, const QString &message) {
        QJsonObject o;
        o.insert(QStringLiteral("clip_id"), clipId);
        o.insert(QStringLiteral("moved"), moved);
        if (moved) {
            o.insert(QStringLiteral("position_frame"), position);
        } else {
            o.insert(QStringLiteral("message"), message);
        }
        state->results.append(o);
        if (--state->remaining <= 0) {
            QTimer::singleShot(0, [state]() { finishAlign(state, false); });
        }
    };
    auto moveClip = [tl, ref, record](int cid, int shift) {
        if (!tl->isClip(cid) || !tl->isClip(ref)) {
            record(cid, false, 0, QStringLiteral("クリップが消えました"));
            return;
        }
        const int pos = tl->getClipPosition(ref) + shift - tl->getClipIn(ref);
        UndoMacro macro(QStringLiteral("音声を合わせる"));
        if (pos < 0 || !tl->requestClipMove(cid, tl->getClipTrackId(cid), pos, true, true, true)) {
            macro.rollback();
            record(cid, false, pos, QStringLiteral("フレーム %1 へ動かせませんでした（他のクリップと重なる・ロック中など）").arg(pos));
            return;
        }
        macro.commit();
        record(cid, true, pos, QString());
    };

    state->correlator = new AudioCorrelation(std::make_unique<AudioEnvelope>(refModel->binId(), ref, refStream));
    QObject::connect(state->correlator, &AudioCorrelation::gotAudioAlignData, state->context, moveClip);

    int started = 0;
    for (int cid : std::as_const(ids)) {
        if (cid == ref) {
            continue;
        }
        if (!isPlacedClip(tl, cid)) {
            QJsonObject o;
            o.insert(QStringLiteral("clip_id"), cid);
            o.insert(QStringLiteral("moved"), false);
            o.insert(QStringLiteral("message"), QStringLiteral("タイムラインにこのクリップがありません"));
            state->results.append(o);
            continue;
        }
        auto other = AiControlAccess::clip(tl, cid);
        auto otherBin = other ? pCore->projectItemModel()->getClipByBinID(other->binId()) : nullptr;
        if (!otherBin || !otherBin->hasAudio()) {
            QJsonObject o;
            o.insert(QStringLiteral("clip_id"), cid);
            o.insert(QStringLiteral("moved"), false);
            o.insert(QStringLiteral("message"), QStringLiteral("音声がないクリップは合わせられません"));
            state->results.append(o);
            continue;
        }
        ++state->remaining;
        ++started;
        if (other->binId() == refModel->binId()) {
            // 同じ素材なら、素材の中の位置から直接決まる
            const int pos = tl->getClipPosition(ref) - tl->getClipIn(ref) + tl->getClipIn(cid);
            const int shift = pos - tl->getClipPosition(ref) + tl->getClipIn(ref);
            QTimer::singleShot(0, state->context, [moveClip, cid, shift]() { moveClip(cid, shift); });
            continue;
        }
        const std::pair<int, int> stream = {other->getIntProperty(QStringLiteral("audio_index")), other->getIntProperty(QStringLiteral("astream"))};
        auto *envelope =
            new AudioEnvelope(other->binId(), cid, stream, size_t(tl->getClipIn(cid)), size_t(tl->getClipPlaytime(cid)), size_t(tl->getClipPosition(cid)));
        state->correlator->addChild(envelope);
    }
    if (started == 0) {
        QTimer::singleShot(0, [state]() { finishAlign(state, false); });
        return;
    }
    QTimer::singleShot(10 * 60 * 1000, state->context, [state]() { finishAlign(state, true); });
}

// ---- mask_object ----

/** 使う SAM2 のモデル（.pt）。画面の設定（samModelFile）が有効ならそれを使い（設定の値は書き換えない）、
 *  空か実在しない時は、画面の設定と同じ置き場（SamInterface::getInstalledModels = AppDataLocation/sam2models の *.pt）から選ぶ。
 *  大きいモデル（large）を優先し、無ければ名前順で最初の .pt を使う */
static QString samModelToUse(SamInterface &sam)
{
    const QString configured = KdenliveSettings::samModelFile();
    if (!configured.isEmpty() && QFile::exists(configured)) {
        return configured;
    }
    QStringList models = sam.getInstalledModels();
    models.sort();
    for (const QString &m : std::as_const(models)) {
        if (QFileInfo(m).completeBaseName().contains(QLatin1String("large"), Qt::CaseInsensitive)) {
            return m;
        }
    }
    return models.isEmpty() ? QString() : models.first();
}

/** モデルのファイルに対応する SAM2 の設定名（SamInterface::configForModel と同じ引き方。そちらは samModelFile 固定なので、ファイルを渡せる形にしたもの） */
static QString samConfigFor(const QString &modelFile)
{
    KConfig conf(QStringLiteral("sammodelsinfo.rc"), KConfig::CascadeConfig, QStandardPaths::AppDataLocation);
    KConfigGroup group(&conf, QStringLiteral("models"));
    const QMap<QString, QString> values = group.entryMap();
    for (auto i = values.constBegin(); i != values.constEnd(); ++i) {
        if (QFileInfo(i.value()).completeBaseName() == QFileInfo(modelFile).completeBaseName()) {
            return i.key();
        }
    }
    return QString();
}

/** 物体の切り抜き（SAM2）の 1 回分の仕事。画面を使わず、画面と同じ手順で動かす */
class MaskJob : public QObject
{
public:
    MaskJob(ToolReply r)
        : reply(std::move(r))
    {
    }

    ToolReply reply;
    QString binId;
    QString maskName;
    QString outFile;
    QPoint zone;
    QDir srcFolder;
    QDir outFramesFolder;
    QDir previewFolder;
    QString includePoints;
    QString excludePoints;
    QString boxes;
    /** 1 フレームごとの preview 命令（先頭の「preview=」の後ろ） */
    QStringList previewCommands;
    int previewDone{0};
    int frameCount{0};
    QString melt;
    QString tempXml;
    QProcess meltProcess;
    QProcess samProcess;
    QString samLog;
    QString samOut;
    bool gpuConfirmed{false};
    bool finished{false};
    QString stage{QStringLiteral("frames")};

    void finish(const ToolResult &result)
    {
        if (finished) {
            return;
        }
        finished = true;
        if (meltProcess.state() != QProcess::NotRunning) {
            meltProcess.kill();
        }
        if (samProcess.state() != QProcess::NotRunning) {
            samProcess.kill();
            samProcess.waitForFinished(3000);
        }
        if (!tempXml.isEmpty()) {
            QFile::remove(tempXml);
        }
        reply(result);
        deleteLater();
    }

    void fail(const QString &message)
    {
        QJsonObject extra;
        extra.insert(QStringLiteral("stage"), stage);
        if (!samLog.isEmpty()) {
            extra.insert(QStringLiteral("log_tail"), samLog.right(1500));
        }
        finish(ToolResult::fail(Code::Failed, message, extra));
    }

    void startFrames(const QStringList &meltArgs)
    {
        connect(&meltProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            if (finished) {
                return;
            }
            const int exported = int(srcFolder.entryList({QStringLiteral("*.jpg")}, QDir::Files).size());
            if (status != QProcess::NormalExit || code != 0 || exported < 1) {
                fail(QStringLiteral("切り抜きの元になるフレームを書き出せませんでした（melt の終了コード %1、%2 枚）").arg(code).arg(exported));
                return;
            }
            frameCount = exported;
            startSam();
        });
        stage = QStringLiteral("frames");
        meltProcess.start(melt, meltArgs);
    }

    void startSam()
    {
        stage = QStringLiteral("sam_start");
        SamInterface sam;
        const QString python = sam.venvPythonExecs().python;
        const QString script = sam.getScript(QStringLiteral("automask/sam-objectmask.py"));
        const QString model = samModelToUse(sam);
        // GPU 専用。デバイスは必ず cuda:0 を渡す。CPU では動かさない
        QStringList args = {script,
                            QStringLiteral("-I"),
                            srcFolder.absolutePath(),
                            QStringLiteral("-F"),
                            QStringLiteral("0"),
                            QStringLiteral("-O"),
                            previewFolder.absolutePath(),
                            QStringLiteral("-M"),
                            model,
                            QStringLiteral("-C"),
                            samConfigFor(model),
                            QStringLiteral("-D"),
                            QStringLiteral("cuda:0"),
                            QStringLiteral("--border"),
                            QStringLiteral("0"),
                            QStringLiteral("--color"),
                            QStringLiteral("255,100,100,180")};
        if (KdenliveSettings::sam_offload_video()) {
            args << QStringLiteral("--offload");
        }
        connect(&samProcess, &QProcess::readyReadStandardOutput, this, [this]() { onSamOutput(); });
        connect(&samProcess, &QProcess::readyReadStandardError, this, [this]() {
            samLog.append(QString::fromUtf8(samProcess.readAllStandardError()));
            if (samLog.size() > 20000) {
                samLog = samLog.right(10000);
            }
        });
        connect(&samProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            if (finished || stage == QLatin1String("convert")) {
                return;
            }
            if (stage == QLatin1String("render") && samOut.contains(QLatin1String("mask ok"))) {
                return; // 正常終了。onSamOutput が次へ進める
            }
            fail(QStringLiteral(
                     "SAM2 のスクリプトが途中で終わりました（終了コード %1）。GPU（cuda:0）で動かせなかった可能性があります。log_tail を確かめてください")
                     .arg(code));
            Q_UNUSED(status)
        });
        QDir venvDir = QFileInfo(python).dir();
        venvDir.cdUp();
        samProcess.setProcessChannelMode(QProcess::SeparateChannels);
        samProcess.setProgram(python);
        samProcess.setWorkingDirectory(venvDir.absolutePath());
        samProcess.setArguments(args);
        samProcess.start(QIODevice::ReadWrite | QIODevice::Text);
        if (!samProcess.waitForStarted(15000)) {
            fail(QStringLiteral("SAM2 の Python を起動できませんでした: %1").arg(python));
            return;
        }
        stage = QStringLiteral("preview");
        sendNextPreview();
    }

    void sendNextPreview()
    {
        if (previewDone >= previewCommands.size()) {
            stage = QStringLiteral("render");
            samProcess.write(QStringLiteral("render=%1\n").arg(outFramesFolder.absolutePath()).toUtf8());
            return;
        }
        samProcess.write((QStringLiteral("preview=") + previewCommands.at(previewDone) + QLatin1Char('\n')).toUtf8());
    }

    void onSamOutput()
    {
        samOut.append(QString::fromUtf8(samProcess.readAllStandardOutput()));
        if (!gpuConfirmed && samOut.contains(QLatin1String("GPU MEMINFO"))) {
            gpuConfirmed = true;
        }
        if (stage == QLatin1String("preview")) {
            // 「preview ok N」が previewDone + 1 個そろうごとに次へ進む
            const int oks = int(samOut.count(QLatin1String("preview ok")));
            if (oks > previewDone) {
                if (!gpuConfirmed) {
                    // GPU で動いた印（GPU MEMINFO）が無い。CPU の可能性があるので止める
                    fail(QStringLiteral("GPU で動いた印が出ていないので止めました（CPU では動かしません）"));
                    return;
                }
                previewDone = oks;
                sendNextPreview();
            }
        } else if (stage == QLatin1String("render") && samOut.contains(QLatin1String("mask ok"))) {
            stage = QStringLiteral("convert");
            startConvert();
        }
    }

    void startConvert()
    {
        auto clip = pCore->projectItemModel()->getClipByBinID(binId);
        if (!clip) {
            fail(QStringLiteral("素材が消えました"));
            return;
        }
        QMap<int, QString> props;
        props.insert(MaskTask::INPUTFOLDER, srcFolder.absolutePath());
        props.insert(MaskTask::OUTPUTFOLDER, outFramesFolder.absolutePath());
        props.insert(MaskTask::NAME, maskName);
        props.insert(MaskTask::OUTPUTFILE, outFile);
        props.insert(MaskTask::ZONEIN, QString::number(zone.x()));
        props.insert(MaskTask::ZONEOUT, QString::number(zone.y()));
        if (!includePoints.isEmpty()) {
            props.insert(MaskTask::INCLUDEPOINTS, includePoints);
        }
        if (!excludePoints.isEmpty()) {
            props.insert(MaskTask::EXCLUDEPOINTS, excludePoints);
        }
        if (!boxes.isEmpty()) {
            props.insert(MaskTask::BOXES, boxes);
        }
        const ObjectId owner(KdenliveObjectType::BinClip, binId.toInt(), QUuid());
        MaskTask::start(owner, ObjectId(KdenliveObjectType::NoItem, -1, QUuid()), props, clip.get(), false);
        auto check = [this, owner]() {
            if (finished || pCore->taskManager.hasPendingJob(owner)) {
                return;
            }
            QTimer::singleShot(300, this, [this]() {
                if (finished) {
                    return;
                }
                QJsonObject data;
                data.insert(QStringLiteral("bin_id"), binId);
                data.insert(QStringLiteral("mask_name"), maskName);
                data.insert(QStringLiteral("mask_file"), outFile);
                data.insert(QStringLiteral("in_frame"), zone.x());
                data.insert(QStringLiteral("out_frame"), zone.y());
                data.insert(QStringLiteral("frames"), frameCount);
                data.insert(QStringLiteral("device"), QStringLiteral("cuda:0"));
                if (!QFile::exists(outFile)) {
                    fail(QStringLiteral("マスクの動画を作れませんでした（ffmpeg の変換に失敗）"));
                    return;
                }
                finish(ToolResult::ok(data, QStringLiteral("物体のマスクを作りました（%1）。素材のマスクとして登録されています").arg(maskName)));
            });
        };
        // jobCount は TaskManager が書き込みロックを持ったまま送るので、ここで hasPendingJob（読みロック）を呼ぶと自分で自分を待って固まる。次のイベントへ回す
        connect(&pCore->taskManager, &TaskManager::jobCount, this, [this, check](int) { QTimer::singleShot(0, this, check); });
        QTimer::singleShot(500, this, check);
    }
};

void maskObject(const QJsonObject &args, ToolReply reply)
{
    const QString binId = argString(args, QStringLiteral("bin_id"));
    auto model = pCore->projectItemModel();
    auto clip = binId.isEmpty() || !model->hasClip(binId) ? nullptr : model->getClipByBinID(binId);
    if (!clip) {
        reply(ToolResult::fail(Code::NotFound, QStringLiteral("bin_id=%1 の素材がありません。media_list で確かめてください").arg(binId)));
        return;
    }
    const ClipType::ProducerType type = clip->clipType();
    if (!clip->statusReady() || (type != ClipType::AV && type != ClipType::Video && type != ClipType::Image)) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("映像の素材（読み込み済み）を指定してください")));
        return;
    }
    const int total = int(clip->frameDuration());
    int inFrame = 0;
    int outFrame = total - 1;
    {
        const TimeArg in = readTime(args, QStringLiteral("in"));
        const TimeArg out = readTime(args, QStringLiteral("out"));
        if (!in.valid() || !out.valid()) {
            reply(ToolResult::fail(Code::BadArgument, in.valid() ? out.error : in.error));
            return;
        }
        if (in.present) {
            inFrame = in.frames;
        }
        if (out.present) {
            outFrame = out.frames;
        }
    }
    if (inFrame < 0 || outFrame >= total || outFrame <= inFrame) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("in と out は素材の中（0〜%1 フレーム）で、in < out にしてください").arg(total - 1)));
        return;
    }
    const QSize size = pCore->getCurrentFrameSize();
    QStringList pointArgs;
    QMap<int, QStringList> includeByFrame;
    QMap<int, QStringList> labelsByFrame;
    QMap<int, QStringList> boxByFrame;
    QStringList fullInclude;
    QStringList fullExclude;
    QMap<int, QStringList> excludeByFrame;
    const int length = outFrame - inFrame + 1;
    for (const QJsonValue &v : args.value(QStringLiteral("points")).toArray()) {
        const QJsonObject o = v.toObject();
        const int frame = o.value(QStringLiteral("frame")).toInt(0);
        const int x = o.value(QStringLiteral("x")).toInt(-1);
        const int y = o.value(QStringLiteral("y")).toInt(-1);
        if (frame < 0 || frame >= length || x < 0 || y < 0 || x >= size.width() || y >= size.height()) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("points の frame は 0〜%1（in からの相対）、x は 0〜%2、y は 0〜%3 にしてください")
                                                          .arg(length - 1)
                                                          .arg(size.width() - 1)
                                                          .arg(size.height() - 1)));
            return;
        }
        const bool include = o.value(QStringLiteral("include")).toBool(true);
        includeByFrame[frame] << QString::number(x) << QString::number(y);
        labelsByFrame[frame] << (include ? QStringLiteral("1") : QStringLiteral("0"));
        if (include) {
            fullInclude << QStringLiteral("%1=%2,%3").arg(frame).arg(x).arg(y);
        } else {
            excludeByFrame[frame] << QString::number(x) << QString::number(y);
        }
    }
    for (const QJsonValue &v : args.value(QStringLiteral("boxes")).toArray()) {
        const QJsonObject o = v.toObject();
        const int frame = o.value(QStringLiteral("frame")).toInt(0);
        const int x1 = o.value(QStringLiteral("x1")).toInt(-1);
        const int y1 = o.value(QStringLiteral("y1")).toInt(-1);
        const int x2 = o.value(QStringLiteral("x2")).toInt(-1);
        const int y2 = o.value(QStringLiteral("y2")).toInt(-1);
        if (frame < 0 || frame >= length || x1 < 0 || y1 < 0 || x2 <= x1 || y2 <= y1 || x2 >= size.width() || y2 >= size.height()) {
            reply(ToolResult::fail(Code::BadArgument, QStringLiteral("boxes は frame（0〜%1）と、画面の中の x1<x2・y1<y2 で指定してください").arg(length - 1)));
            return;
        }
        boxByFrame[frame] << QString::number(x1) << QString::number(y1) << QString::number(x2) << QString::number(y2);
    }
    if (!includeByFrame.contains(0) && !boxByFrame.contains(0)) {
        reply(ToolResult::fail(Code::BadArgument,
                               QStringLiteral("最初のフレーム（frame=0）に、切り抜く物体の points（include=true）か boxes を 1 つ以上指定してください")));
        return;
    }
    // 環境の確認（SAM2 の Python とモデル）。引数の誤りを先に返したいので、引数の検査の後に置く
    SamInterface sam;
    if (sam.venvPythonExecs().python.isEmpty() || samModelToUse(sam).isEmpty()) {
        reply(ToolResult::fail(Code::NotReady,
                               QStringLiteral("物体の切り抜き（SAM2）の環境がありません。設定の「プラグイン」で SAM2 の Python 環境とモデルを入れてください。"
                                              "この機械の GPU で動く PyTorch が入っていることも要ります（CPU では動かしません）")));
        return;
    }
    bool ok = false;
    auto doc = pCore->currentDoc();
    QDir srcFolder = doc->getCacheDir(CacheMaskSource, &ok);
    if (!ok) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("プロジェクトのキャッシュのフォルダを使えません")));
        return;
    }
    if (!srcFolder.isEmpty() && srcFolder.dirName() == QLatin1String("source-frames")) {
        srcFolder.removeRecursively();
        srcFolder.mkpath(QStringLiteral("."));
    }
    QDir maskFolder = doc->getCacheDir(CacheMask, &ok);
    if (!ok) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("マスクのキャッシュのフォルダを使えません")));
        return;
    }
    QDir previewFolder(maskFolder.absoluteFilePath(QStringLiteral("source-frames")));
    previewFolder.mkpath(QStringLiteral("."));
    QDir outFolder(srcFolder.absoluteFilePath(QStringLiteral("output-frames")));
    if (outFolder.exists()) {
        outFolder.removeRecursively();
    }
    srcFolder.mkpath(QStringLiteral("output-frames"));

    auto *job = new MaskJob(reply);
    job->binId = binId;
    job->zone = QPoint(inFrame, outFrame);
    job->srcFolder = srcFolder;
    job->outFramesFolder = QDir(srcFolder.absoluteFilePath(QStringLiteral("output-frames")));
    job->previewFolder = previewFolder;
    job->maskName = argString(args, QStringLiteral("name"));
    if (job->maskName.isEmpty()) {
        job->maskName = QStringLiteral("mask %1").arg(1 + int(clip->masks().size()));
    }
    // 出力の動画（画面と同じ名前の付け方）
    {
        QString cleanName = job->maskName;
        cleanName.replace(QRegularExpression(QStringLiteral("[\\\\/:*?\"<>|\\s]+")), QStringLiteral("_"));
        const QString baseName = QStringLiteral("%1-%2-%3").arg(cleanName).arg(inFrame).arg(outFrame);
        QString file = maskFolder.absoluteFilePath(baseName + QStringLiteral(".mkv"));
        for (int i = 1; QFile::exists(file); ++i) {
            file = maskFolder.absoluteFilePath(QStringLiteral("%1-%2.mkv").arg(baseName).arg(i, 4, 10, QLatin1Char('0')));
        }
        job->outFile = file;
    }
    // フレームごとの命令。画面の preview 命令と同じ書式
    QList<int> frames = includeByFrame.keys();
    for (int f : boxByFrame.keys()) {
        if (!frames.contains(f)) {
            frames << f;
        }
    }
    std::sort(frames.begin(), frames.end());
    for (int f : std::as_const(frames)) {
        QStringList cmd = {QStringLiteral("-F"), QString::number(f)};
        if (includeByFrame.contains(f)) {
            cmd << QStringLiteral("-P") << QStringLiteral("%1=%2").arg(f).arg(includeByFrame.value(f).join(QLatin1Char(','))) << QStringLiteral("-L")
                << QStringLiteral("%1=%2").arg(f).arg(labelsByFrame.value(f).join(QLatin1Char(',')));
        }
        if (boxByFrame.contains(f)) {
            cmd << QStringLiteral("-B") << QStringLiteral("%1=%2").arg(f).arg(boxByFrame.value(f).join(QLatin1Char(',')));
        }
        cmd << QStringLiteral("--border") << QStringLiteral("0") << QStringLiteral("--color") << QStringLiteral("255,100,100,180");
        job->previewCommands << cmd.join(QLatin1Char(' '));
    }
    // 素材に残す情報（画面の保存と同じ書式）
    QStringList includeParts;
    for (auto it = includeByFrame.cbegin(); it != includeByFrame.cend(); ++it) {
        // 除外の点は label=0 のものを別に集める
        QStringList inc;
        const QStringList coords = it.value();
        const QStringList labels = labelsByFrame.value(it.key());
        for (int i = 0; i < labels.size(); ++i) {
            if (labels.at(i) == QLatin1String("1")) {
                inc << coords.at(2 * i) << coords.at(2 * i + 1);
            }
        }
        if (!inc.isEmpty()) {
            includeParts << QStringLiteral("%1=%2").arg(it.key()).arg(inc.join(QLatin1Char(',')));
        }
    }
    QStringList excludeParts;
    for (auto it = excludeByFrame.cbegin(); it != excludeByFrame.cend(); ++it) {
        excludeParts << QStringLiteral("%1=%2").arg(it.key()).arg(it.value().join(QLatin1Char(',')));
    }
    QStringList boxParts;
    for (auto it = boxByFrame.cbegin(); it != boxByFrame.cend(); ++it) {
        boxParts << QStringLiteral("%1=%2").arg(it.key()).arg(it.value().join(QLatin1Char(',')));
    }
    job->includePoints = includeParts.join(QLatin1Char(';'));
    job->excludePoints = excludeParts.join(QLatin1Char(';'));
    job->boxes = boxParts.join(QLatin1Char(';'));

    // 元のフレームを melt で書き出す（画面の「フレームの書き出し」と同じ）
    QTemporaryFile src(QDir::temp().absoluteFilePath(QStringLiteral("XXXXXX.mlt")));
    src.setAutoRemove(false);
    if (!src.open()) {
        job->deleteLater();
        reply(ToolResult::fail(Code::Failed, QStringLiteral("一時ファイルを作れません")));
        return;
    }
    src.close();
    job->tempXml = src.fileName();
    {
        Mlt::Consumer c(pCore->getProjectProfile(), "xml", src.fileName().toUtf8().constData());
        Mlt::Playlist playlist(pCore->getProjectProfile());
        Mlt::Producer prod(clip->originalProducer()->parent());
        playlist.append(prod, inFrame, outFrame);
        c.connect(playlist);
        c.run();
    }
    job->melt = KdenliveSettings::meltpath();
    QStringList meltArgs = {QStringLiteral("xml:%1").arg(src.fileName()),
                            QStringLiteral("-consumer"),
                            QStringLiteral("avformat:%1").arg(srcFolder.absoluteFilePath(QStringLiteral("%05d.jpg"))),
                            QStringLiteral("start_number=0"),
                            QStringLiteral("progress=1"),
                            QStringLiteral("-preset"),
                            QStringLiteral("stills/JPEG")};
    job->startFrames(meltArgs);
    QTimer::singleShot(60 * 60 * 1000, job, [job]() { job->fail(QStringLiteral("1 時間かかっても終わらないので止めました")); });
}

} // namespace

void registerExtraMediaTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("media_add_slideshow");
        d.description = QStringLiteral("フォルダの画像（jpg・png など）を順に見せるスライドショーの素材をビンへ作る。画像は名前順。1 "
                                       "枚の長さ・ループ・切り抜き（crop=画面いっぱいに拡大）・"
                                       "クロスフェード（fade）を指定できる。読み込みが終わってから応答する。undo は 1 回");
        d.inputSchema = Schema::object(
            {{QStringLiteral("folder"), Schema::str(QStringLiteral("画像が入ったフォルダの絶対パス"))},
             {QStringLiteral("extension"), Schema::str(QStringLiteral("画像の拡張子（jpg・png など）。省略はフォルダの中で一番多いもの"))},
             {QStringLiteral("duration_per_image"), Schema::num(QStringLiteral("1 枚を見せる秒数。省略は 5"))},
             {QStringLiteral("loop"), Schema::boolean(QStringLiteral("最後の次に最初へ戻る"))},
             {QStringLiteral("crop"), Schema::boolean(QStringLiteral("画像を画面いっぱいに拡大して余白を切る（省略は余白を残す）"))},
             {QStringLiteral("fade"), Schema::boolean(QStringLiteral("画像の切り替えをクロスフェードにする"))},
             {QStringLiteral("luma_duration"), Schema::num(QStringLiteral("切り替えの長さ（秒）。fade=true の時。省略は 1"))},
             {QStringLiteral("luma_file"), Schema::str(QStringLiteral("切り替えのワイプの画像（luma）のパス。省略は単純なフェード"))},
             {QStringLiteral("softness"), Schema::integer(QStringLiteral("ワイプの境目のぼかし 0〜100"))},
             {QStringLiteral("animation"),
              Schema::str(QStringLiteral("画像の動き（パン・ズーム）の名前。画面のスライドショーの「アニメーション」の項目と同じ名前。省略は動かさない"))},
             {QStringLiteral("low_pass"), Schema::integer(QStringLiteral("動かす時のぼかし 0〜100"))},
             {QStringLiteral("name"), Schema::str(QStringLiteral("ビンでの名前"))},
             {QStringLiteral("parent_id"), Schema::str(QStringLiteral("入れるフォルダの bin_id（省略は一番上）"))}},
            {QStringLiteral("folder")});
        d.async = mediaAddSlideshow;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("media_add_generator");
        d.description = QStringLiteral(
            "素材をその場で作る。kind=countdown（カウントダウン。direction・style・sound・background・drop_frame）・noise（ホワイトノイズ）・"
            "color_bars（テストカード。bar_type 0〜7）・text（文字だけの素材。text・font・font_size・color など）。色の単色は media_add_color。"
            "countdown・noise・color_bars はプロジェクトのフォルダの generators に .mlt を保存して読み込む。読み込みが終わってから応答する。undo は 1 回");
        d.inputSchema = Schema::object(
            {{QStringLiteral("kind"),
              Schema::enumStr({QStringLiteral("countdown"), QStringLiteral("noise"), QStringLiteral("color_bars"), QStringLiteral("text")},
                              QStringLiteral("作るもの"))},
             {QStringLiteral("duration"), Schema::num(QStringLiteral("長さ（秒）。duration_frame も可。省略は 5 秒"))},
             {QStringLiteral("name"), Schema::str(QStringLiteral("ビンでの名前"))},
             {QStringLiteral("parent_id"), Schema::str(QStringLiteral("入れるフォルダの bin_id"))},
             {QStringLiteral("direction"),
              Schema::enumStr({QStringLiteral("down"), QStringLiteral("up")}, QStringLiteral("countdown: 数える向き。省略は down"))},
             {QStringLiteral("style"), Schema::enumStr({QStringLiteral("seconds"), QStringLiteral("seconds+1"), QStringLiteral("frames"),
                                                        QStringLiteral("timecode"), QStringLiteral("clock")},
                                                       QStringLiteral("countdown: 表示の形。省略は seconds+1"))},
             {QStringLiteral("sound"), Schema::enumStr({QStringLiteral("silent"), QStringLiteral("2pop"), QStringLiteral("frame0")},
                                                       QStringLiteral("countdown: 音。2pop=終わりの前に 1kHz の音、frame0=毎秒 1kHz の音。省略は silent"))},
             {QStringLiteral("background"), Schema::boolean(QStringLiteral("countdown: 時計の背景を出す。省略は true"))},
             {QStringLiteral("drop_frame"), Schema::boolean(QStringLiteral("countdown: ドロップフレームのタイムコード"))},
             {QStringLiteral("bar_type"),
              Schema::integer(QStringLiteral("color_bars: 0=PAL, 1=PAL+赤, 2=95% BBC, 3=75% EBU, 4=SMPTE, 5=Philips PM5544, 6=FuBK, 7=簡易 FuBK"))},
             {QStringLiteral("text"), Schema::str(QStringLiteral("text: 表示する文字"))},
             {QStringLiteral("font"), Schema::str(QStringLiteral("text: フォント名（省略は Noto Sans JP）"))},
             {QStringLiteral("font_size"), Schema::integer(QStringLiteral("text: 文字の大きさ。省略は 64"))},
             {QStringLiteral("weight"), Schema::integer(QStringLiteral("text: 太さ。省略は 700"))},
             {QStringLiteral("italic"), Schema::boolean(QStringLiteral("text: 斜体"))},
             {QStringLiteral("color"), Schema::str(QStringLiteral("text: 文字の色。省略は白"))},
             {QStringLiteral("background_color"), Schema::str(QStringLiteral("text: 背景の色。省略は透明"))},
             {QStringLiteral("outline_color"), Schema::str(QStringLiteral("text: 縁取りの色"))},
             {QStringLiteral("outline_width"), Schema::integer(QStringLiteral("text: 縁取りの太さ"))},
             {QStringLiteral("pad"), Schema::integer(QStringLiteral("text: 余白"))}},
            {QStringLiteral("kind")});
        d.async = mediaAddGenerator;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("audio_align");
        d.description =
            QStringLiteral("音声の波形を照らし合わせて、タイムラインのクリップを基準のクリップに音で同期させる（別のカメラで撮った同じ場面の同期など）。"
                           "reference_clip_id は動かさず、clip_ids のクリップを動かす。同じトラックの上で位置だけ変わる。クリップごとの結果を返す。undo "
                           "はクリップごとに 1 回");
        d.inputSchema =
            Schema::object({{QStringLiteral("reference_clip_id"), Schema::integer(QStringLiteral("基準にするタイムラインのクリップ（動かさない）"))},
                            {QStringLiteral("clip_ids"),
                             Schema::array(Schema::integer(QStringLiteral("クリップ")), QStringLiteral("基準に合わせて動かすクリップの clip_id の配列"))}},
                           {QStringLiteral("reference_clip_id"), QStringLiteral("clip_ids")});
        d.async = audioAlign;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("mask_object");
        d.description = QStringLiteral(
            "物体の切り抜き（SAM2）。素材の指定した範囲で、最初のフレームに指した物体を全フレーム分追いかけるマスク動画を作り、素材のマスクとして登録する。"
            "GPU（cuda:0）でだけ動かす。CPU では動かさず、GPU で動かせない時は理由を返す。points / boxes の座標はプロジェクトの画面のピクセル。"
            "SAM2 の環境とモデルが入っていない時は NOT_READY で理由を返す。長い範囲は時間とメモリがかかる");
        d.inputSchema = Schema::object(
            {{QStringLiteral("bin_id"), Schema::str(QStringLiteral("素材の bin_id（動画）"))},
             {QStringLiteral("in"), Schema::num(QStringLiteral("範囲の開始（素材の中の秒。in_frame も可）。省略は先頭"))},
             {QStringLiteral("out"), Schema::num(QStringLiteral("範囲の終了（秒。out_frame も可）。省略は最後"))},
             {QStringLiteral("points"),
              Schema::array(Schema::object({{QStringLiteral("frame"), Schema::integer(QStringLiteral("範囲の先頭からのフレーム。省略は 0"))},
                                            {QStringLiteral("x"), Schema::integer(QStringLiteral("横の位置（ピクセル）"))},
                                            {QStringLiteral("y"), Schema::integer(QStringLiteral("縦の位置（ピクセル）"))},
                                            {QStringLiteral("include"), Schema::boolean(QStringLiteral("true=物体の上の点（既定）、false=物体ではない点"))}},
                                           {QStringLiteral("x"), QStringLiteral("y")}),
                            QStringLiteral("物体を指す点。frame=0 に include=true の点か boxes が 1 つ要る"))},
             {QStringLiteral("boxes"),
              Schema::array(Schema::object({{QStringLiteral("frame"), Schema::integer(QStringLiteral("範囲の先頭からのフレーム。省略は 0"))},
                                            {QStringLiteral("x1"), Schema::integer(QStringLiteral("左"))},
                                            {QStringLiteral("y1"), Schema::integer(QStringLiteral("上"))},
                                            {QStringLiteral("x2"), Schema::integer(QStringLiteral("右"))},
                                            {QStringLiteral("y2"), Schema::integer(QStringLiteral("下"))}},
                                           {QStringLiteral("x1"), QStringLiteral("y1"), QStringLiteral("x2"), QStringLiteral("y2")}),
                            QStringLiteral("物体を囲む箱"))},
             {QStringLiteral("name"), Schema::str(QStringLiteral("マスクの名前。省略は mask N"))}},
            {QStringLiteral("bin_id")});
        d.async = maskObject;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
