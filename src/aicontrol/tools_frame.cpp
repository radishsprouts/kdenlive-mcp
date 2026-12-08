/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 画像で見るためのツール: frame_preview / contact_sheet / window_screenshot / monitor_seek / monitor_play
 *
 * フレームは、プロジェクトのシーンから作った別の producer（Core::getMasterProducerInstance）で描く。
 * 画面のモニターの位置も、再生中の状態も動かさない。1枚ずつ描くたびにイベントループへ戻るので、GUI は止まらない。
 */

#include "toolcore.h"

#include "core.h"
#include "doc/kthumb.h"
#include "mainwindow.h"
#include "monitor/monitor.h"
#include "monitor/monitormanager.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <mlt++/Mlt.h>

#include <QApplication>
#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QPainter>
#include <QPixmap>
#include <QTimer>
#include <QWidget>
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <unordered_set>

namespace AiControl {

namespace {

constexpr int MaxEdge = 960;
constexpr int MaxFramesPerCall = 8;
constexpr int MaxSheetFrames = 48;

bool hasKey(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && !args.value(key).isNull();
}

int clampEdge(const QJsonObject &args)
{
    return std::clamp(argInt(args, QStringLiteral("max_size"), MaxEdge), 64, MaxEdge);
}

/** 長辺が maxEdge を超えていたら、縦横比を保って縮める */
QImage fitLongEdge(const QImage &image, int maxEdge)
{
    if (image.isNull() || std::max(image.width(), image.height()) <= maxEdge) {
        return image;
    }
    return image.scaled(maxEdge, maxEdge, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}

/** MCP の image の内容（base64）。format は "png" か "jpeg" */
QJsonObject imageContent(const QImage &image, const QString &format, int quality)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    const bool jpeg = format == QLatin1String("jpeg");
    image.save(&buffer, jpeg ? "JPEG" : "PNG", jpeg ? quality : -1);
    QJsonObject o;
    o.insert(QStringLiteral("type"), QStringLiteral("image"));
    o.insert(QStringLiteral("data"), QString::fromLatin1(bytes.toBase64()));
    o.insert(QStringLiteral("mimeType"), jpeg ? QStringLiteral("image/jpeg") : QStringLiteral("image/png"));
    return o;
}

/** 一時フォルダへ保存して、そのパスを返す（失敗は空） */
QString saveTemp(const QImage &image, const QString &prefix, int index, const QString &format, int quality)
{
    const bool jpeg = format == QLatin1String("jpeg");
    const QString path = QDir(aiTempDir())
                             .absoluteFilePath(QStringLiteral("%1-%2-%3.%4")
                                                   .arg(prefix)
                                                   .arg(QDateTime::currentMSecsSinceEpoch())
                                                   .arg(index)
                                                   .arg(jpeg ? QStringLiteral("jpg") : QStringLiteral("png")));
    return image.save(path, jpeg ? "JPEG" : "PNG", jpeg ? quality : -1) ? path : QString();
}

struct ImageFormat
{
    QString format{QStringLiteral("png")};
    int quality{85};
};

bool readFormat(const QJsonObject &args, ImageFormat &out, ToolResult &fail)
{
    if (hasKey(args, QStringLiteral("format"))) {
        out.format = argString(args, QStringLiteral("format"));
        if (out.format != QLatin1String("png") && out.format != QLatin1String("jpeg")) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("format は png か jpeg にしてください"));
            return false;
        }
    }
    out.quality = std::clamp(argInt(args, QStringLiteral("quality"), 85), 10, 100);
    return true;
}

/** 秒（数値か "00:01:02.5"）の値 1 つをフレームへ */
bool framesOfValue(const QJsonValue &value, int &frames, ToolResult &fail)
{
    QJsonObject o;
    o.insert(QStringLiteral("t"), value);
    const TimeArg t = readTime(o, QStringLiteral("t"));
    if (!t.valid() || !t.present) {
        fail = ToolResult::fail(Code::BadArgument, t.valid() ? QStringLiteral("時刻を読めません") : t.error);
        return false;
    }
    frames = t.frames;
    return true;
}

bool checkFrameRange(int frame, ToolResult &fail)
{
    const int duration = pCore->projectDuration();
    if (frame < 0 || frame >= duration) {
        fail = ToolResult::fail(Code::BadArgument,
                                QStringLiteral("フレーム %1 はプロジェクトの範囲外です（0 から %2 まで。長さ %3）。timeline_state で長さを確かめてください")
                                    .arg(frame)
                                    .arg(duration - 1)
                                    .arg(timecode(duration)));
        return false;
    }
    return true;
}

/** フレームを描く作業。1枚描くたびにイベントループへ戻る */
struct FrameJob
{
    std::unique_ptr<Mlt::Producer> producer;
    QList<int> frames;
    QList<QImage> images; // 描いた原寸の画像
    std::function<void(FrameJob &)> done;
    std::function<void(const ToolResult &)> fail;
};

void stepFrames(const std::shared_ptr<FrameJob> &job)
{
    if (job->images.size() >= job->frames.size()) {
        job->done(*job);
        return;
    }
    const int frame = job->frames.at(job->images.size());
    const QSize size = pCore->getCurrentFrameSize();
    QImage image = KThumb::getFrame(*job->producer, frame, size.width(), size.height(), 0);
    if (image.isNull()) {
        job->fail(ToolResult::fail(Code::Failed, QStringLiteral("フレーム %1 を描けませんでした").arg(frame)));
        return;
    }
    // 画素の縦横比が 1 でないプロファイルは、表示の縦横比に直す
    const double sar = pCore->getCurrentSar();
    if (sar > 0 && std::abs(sar - 1.0) > 0.01) {
        image = image.scaled(int(std::lround(image.width() * sar)), image.height(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    job->images.append(image);
    QTimer::singleShot(0, qApp, [job]() { stepFrames(job); });
}

/** 描く producer を作って作業を始める。作れなければ即座に失敗を返す */
bool startFrameJob(const QList<int> &frames, std::function<void(FrameJob &)> done, const ToolReply &reply)
{
    auto job = std::make_shared<FrameJob>();
    job->producer = pCore->getMasterProducerInstance();
    if (!job->producer || !job->producer->is_valid()) {
        reply(ToolResult::fail(Code::Failed, QStringLiteral("フレームを描くための producer を作れませんでした")));
        return false;
    }
    job->frames = frames;
    job->done = std::move(done);
    job->fail = [reply](const ToolResult &r) { reply(r); };
    stepFrames(job);
    return true;
}

// ---- frame_preview ----

void toolFramePreview(const QJsonObject &args, ToolReply reply)
{
    ToolResult fail;
    ImageFormat fmt;
    if (!readFormat(args, fmt, fail)) {
        reply(fail);
        return;
    }
    const int maxEdge = clampEdge(args);

    QList<int> frames;
    const TimeArg single = readTime(args, QStringLiteral("position"));
    if (!single.valid()) {
        reply(ToolResult::fail(Code::BadArgument, single.error));
        return;
    }
    if (single.present) {
        frames.append(single.frames);
    }
    if (args.value(QStringLiteral("positions")).isArray()) {
        for (const QJsonValue &v : args.value(QStringLiteral("positions")).toArray()) {
            int f = 0;
            if (!framesOfValue(v, f, fail)) {
                reply(fail);
                return;
            }
            frames.append(f);
        }
    }
    if (args.value(QStringLiteral("frames")).isArray()) {
        for (const QJsonValue &v : args.value(QStringLiteral("frames")).toArray()) {
            if (!v.isDouble()) {
                reply(ToolResult::fail(Code::BadArgument, QStringLiteral("frames は整数（フレーム数）の配列にしてください")));
                return;
            }
            frames.append(int(std::llround(v.toDouble())));
        }
    }
    if (frames.isEmpty()) {
        reply(ToolResult::fail(Code::BadArgument,
                               QStringLiteral("position（秒）・position_frame・positions（秒の配列）・frames（フレームの配列）のどれかを指定してください")));
        return;
    }
    if (frames.size() > MaxFramesPerCall) {
        reply(
            ToolResult::fail(Code::BadArgument, QStringLiteral("1 回に描けるのは %1 枚までです（%2 枚指定されました）。多い時は contact_sheet を使ってください")
                                                    .arg(MaxFramesPerCall)
                                                    .arg(frames.size())));
        return;
    }
    for (int f : frames) {
        if (!checkFrameRange(f, fail)) {
            reply(fail);
            return;
        }
    }

    startFrameJob(
        frames,
        [fmt, maxEdge, reply](FrameJob &job) {
            ToolResult result;
            QJsonArray list;
            for (int i = 0; i < job.images.size(); ++i) {
                const QImage shown = fitLongEdge(job.images.at(i), maxEdge);
                QJsonObject item;
                item.insert(QStringLiteral("index"), i);
                putTime(item, QStringLiteral("time"), job.frames.at(i));
                item.insert(QStringLiteral("timecode"), timecode(job.frames.at(i)));
                item.insert(QStringLiteral("width"), shown.width());
                item.insert(QStringLiteral("height"), shown.height());
                item.insert(QStringLiteral("path"), saveTemp(shown, QStringLiteral("frame"), i, fmt.format, fmt.quality));
                list.append(item);
                result.extraContent.append(imageContent(shown, fmt.format, fmt.quality));
            }
            QJsonObject data;
            data.insert(QStringLiteral("count"), list.size());
            data.insert(QStringLiteral("frames"), list);
            result.data = data;
            result.summary = QStringLiteral("%1 枚のフレームを描きました（画像は content の image。path は一時ファイル）").arg(list.size());
            reply(result);
        },
        reply);
}

// ---- contact_sheet ----

void toolContactSheet(const QJsonObject &args, ToolReply reply)
{
    ToolResult fail;
    ImageFormat fmt;
    if (!readFormat(args, fmt, fail)) {
        reply(fail);
        return;
    }
    const int duration = pCore->projectDuration();
    const TimeArg start = readTime(args, QStringLiteral("start"));
    const TimeArg end = readTime(args, QStringLiteral("end"));
    if (!start.valid() || !end.valid()) {
        reply(ToolResult::fail(Code::BadArgument, start.valid() ? end.error : start.error));
        return;
    }
    const int first = start.present ? start.frames : 0;
    const int last = end.present ? end.frames : duration; // 終わりは含まない
    if (first < 0 || last > duration || last <= first) {
        reply(ToolResult::fail(Code::BadArgument,
                               QStringLiteral("区間が不正です（start=%1, end=%2, プロジェクトの長さ %3 フレーム）。start < end で、長さの内側にしてください")
                                   .arg(first)
                                   .arg(last)
                                   .arg(duration)));
        return;
    }
    const int count = std::clamp(argInt(args, QStringLiteral("count"), 12), 1, MaxSheetFrames);
    int columns = argInt(args, QStringLiteral("columns"), 4);
    columns = std::clamp(columns, 1, 12);
    columns = std::min(columns, count);
    const int rows = (count + columns - 1) / columns;
    const bool labels = argBool(args, QStringLiteral("labels"), true);

    QList<int> frames;
    for (int i = 0; i < count; ++i) {
        double pos = 0;
        if (count == 1) {
            pos = (first + last - 1) / 2.0;
        } else {
            pos = first + double(last - 1 - first) * i / (count - 1);
        }
        frames.append(std::clamp(int(std::lround(pos)), first, last - 1));
    }

    startFrameJob(
        frames,
        [fmt, columns, rows, labels, reply](FrameJob &job) {
            const QSize frameSize = job.images.first().size();
            const double aspect = double(frameSize.width()) / std::max(1, frameSize.height());
            // 全体の長辺が 960 を超えないよう、セルの大きさを決める
            int cellW = MaxEdge / columns;
            int cellH = int(std::lround(cellW / aspect));
            if (cellH * rows > MaxEdge) {
                cellH = MaxEdge / rows;
                cellW = int(std::lround(cellH * aspect));
            }
            cellW = std::max(cellW, 16);
            cellH = std::max(cellH, 16);
            QImage sheet(cellW * columns, cellH * rows, QImage::Format_RGB32);
            sheet.fill(QColor(24, 24, 24));
            QPainter painter(&sheet);
            painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            QFont font = painter.font();
            font.setPixelSize(std::clamp(cellH / 8, 9, 22));
            painter.setFont(font);
            QJsonArray list;
            for (int i = 0; i < job.images.size(); ++i) {
                const int col = i % columns;
                const int row = i / columns;
                const QRect cell(col * cellW, row * cellH, cellW, cellH);
                const QImage scaled = job.images.at(i).scaled(cell.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                painter.drawImage(cell.topLeft(), scaled);
                if (labels) {
                    const QString text = timecode(job.frames.at(i));
                    const QRect band(cell.left(), cell.bottom() - font.pixelSize() - 5, cell.width(), font.pixelSize() + 6);
                    painter.fillRect(band, QColor(0, 0, 0, 170));
                    painter.setPen(Qt::white);
                    painter.drawText(band.adjusted(4, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, text);
                }
                QJsonObject item;
                item.insert(QStringLiteral("index"), i);
                item.insert(QStringLiteral("row"), row);
                item.insert(QStringLiteral("column"), col);
                putTime(item, QStringLiteral("time"), job.frames.at(i));
                item.insert(QStringLiteral("timecode"), timecode(job.frames.at(i)));
                list.append(item);
            }
            painter.end();

            ToolResult result;
            QJsonObject data;
            data.insert(QStringLiteral("count"), list.size());
            data.insert(QStringLiteral("columns"), columns);
            data.insert(QStringLiteral("rows"), rows);
            data.insert(QStringLiteral("width"), sheet.width());
            data.insert(QStringLiteral("height"), sheet.height());
            data.insert(QStringLiteral("cells"), list);
            data.insert(QStringLiteral("path"), saveTemp(sheet, QStringLiteral("sheet"), 0, fmt.format, fmt.quality));
            result.data = data;
            result.extraContent.append(imageContent(sheet, fmt.format, fmt.quality));
            result.summary = QStringLiteral("コンタクトシート（%1 枚・%2 列 × %3 行・%4×%5）を描きました。左上から右へ、上から下の順です")
                                 .arg(list.size())
                                 .arg(columns)
                                 .arg(rows)
                                 .arg(sheet.width())
                                 .arg(sheet.height());
            reply(result);
        },
        reply);
}

// ---- window_screenshot ----

ToolResult toolWindowScreenshot(const QJsonObject &args)
{
    ToolResult fail;
    ImageFormat fmt;
    if (!readFormat(args, fmt, fail)) {
        return fail;
    }
    const int maxEdge = clampEdge(args);
    if (!pCore || !pCore->window()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("Kdenlive の画面がありません"));
    }
    ToolResult result;
    QJsonArray shots;
    auto add = [&](QWidget *widget, const QString &kind, const QString &title) {
        const QImage image = fitLongEdge(widget->grab().toImage(), maxEdge);
        if (image.isNull()) {
            return;
        }
        QJsonObject item;
        item.insert(QStringLiteral("kind"), kind);
        item.insert(QStringLiteral("title"), title);
        item.insert(QStringLiteral("width"), image.width());
        item.insert(QStringLiteral("height"), image.height());
        item.insert(QStringLiteral("path"), saveTemp(image, QStringLiteral("window"), int(shots.size()), fmt.format, fmt.quality));
        shots.append(item);
        result.extraContent.append(imageContent(image, fmt.format, fmt.quality));
    };
    add(pCore->window(), QStringLiteral("main_window"), pCore->window()->windowTitle());
    if (QWidget *modal = QApplication::activeModalWidget()) {
        add(modal, QStringLiteral("dialog"), modal->windowTitle());
    }
    if (shots.isEmpty()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("画面を撮れませんでした"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("screenshots"), shots);
    data.insert(QStringLiteral("dialog"), dialogInfo());
    result.data = data;
    result.summary = QStringLiteral("Kdenlive の画面を撮りました（ダイアログが開いていれば、その画像も続けて入っています）");
    return result;
}

// ---- monitor_seek / monitor_play ----

ToolResult monitorState(int requested)
{
    Monitor *monitor = pCore->monitorManager() ? pCore->monitorManager()->projectMonitor() : nullptr;
    QJsonObject data;
    if (requested >= 0) {
        putTime(data, QStringLiteral("requested"), requested);
    }
    const int position = pCore->getMonitorPosition(Kdenlive::ProjectMonitor);
    putTime(data, QStringLiteral("position"), position);
    data.insert(QStringLiteral("timecode"), timecode(position));
    data.insert(QStringLiteral("playing"), monitor ? monitor->isPlaying() : false);
    return ToolResult::ok(data);
}

ToolResult toolMonitorSeek(const QJsonObject &args)
{
    const TimeArg position = readTime(args, QStringLiteral("position"));
    if (!position.valid()) {
        return ToolResult::fail(Code::BadArgument, position.error);
    }
    if (!position.present) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("position（秒）か position_frame（フレーム）を指定してください"));
    }
    ToolResult fail;
    if (!checkFrameRange(position.frames, fail)) {
        return fail;
    }
    pCore->seekMonitor(Kdenlive::ProjectMonitor, position.frames);
    return monitorState(position.frames);
}

ToolResult toolMonitorPlay(const QJsonObject &args)
{
    Monitor *monitor = pCore->monitorManager() ? pCore->monitorManager()->projectMonitor() : nullptr;
    if (!monitor) {
        return ToolResult::fail(Code::Failed, QStringLiteral("プロジェクトモニターがありません"));
    }
    int requested = -1;
    const TimeArg position = readTime(args, QStringLiteral("position"));
    if (!position.valid()) {
        return ToolResult::fail(Code::BadArgument, position.error);
    }
    QString mode = argString(args, QStringLiteral("mode"));
    if (mode.isEmpty()) {
        mode = QStringLiteral("normal");
    }
    if (mode != QLatin1String("normal") && mode != QLatin1String("zone") && mode != QLatin1String("zone_from_cursor") && mode != QLatin1String("loop_zone")) {
        return ToolResult::fail(
            Code::BadArgument, QStringLiteral("mode は normal・zone（ゾーンの始めから 1 "
                                              "回）・zone_from_cursor（今の位置からゾーンの終わりまで）・loop_zone（ゾーンを繰り返す）のどれかにしてください"));
    }
    const bool hasSpeed = hasKey(args, QStringLiteral("speed"));
    const double speed = hasSpeed ? args.value(QStringLiteral("speed")).toDouble() : 1.0;
    if (hasSpeed && (!args.value(QStringLiteral("speed")).isDouble() || std::abs(speed) < 0.01 || std::abs(speed) > 32)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("speed は 0.01〜32 の倍率にしてください（負の値で逆再生。1 が等倍）"));
    }
    if (position.present) {
        ToolResult fail;
        if (!checkFrameRange(position.frames, fail)) {
            return fail;
        }
        pCore->seekMonitor(Kdenlive::ProjectMonitor, position.frames);
        requested = position.frames;
    }
    const bool play = argBool(args, QStringLiteral("play"), true);
    if (play) {
        pCore->monitorManager()->activateMonitor(Kdenlive::ProjectMonitor, false);
        if (monitor->isPlaying()) {
            monitor->pause();
        }
        if (mode == QLatin1String("zone")) {
            monitor->slotPlayZone(true);
        } else if (mode == QLatin1String("zone_from_cursor")) {
            monitor->slotPlayZone(false);
        } else if (mode == QLatin1String("loop_zone")) {
            monitor->slotLoopZone();
        } else if (hasSpeed && std::abs(speed - 1.0) > 0.001) {
            if (speed > 0) {
                monitor->slotForward(speed);
            } else {
                monitor->slotRewind(speed);
            }
        } else {
            monitor->slotPlay();
        }
    } else if (monitor->isPlaying()) {
        monitor->pause();
    }
    return monitorState(requested);
}

// ---- monitor_zone ----

ToolResult zoneState()
{
    Monitor *monitor = pCore->monitorManager() ? pCore->monitorManager()->projectMonitor() : nullptr;
    if (!monitor) {
        return ToolResult::fail(Code::Failed, QStringLiteral("プロジェクトモニターがありません"));
    }
    const QPoint zone = monitor->getZoneInfo();
    QJsonObject data;
    putTime(data, QStringLiteral("zone_in"), zone.x());
    putTime(data, QStringLiteral("zone_out"), zone.y());
    putTime(data, QStringLiteral("zone_duration"), zone.y() - zone.x());
    return ToolResult::ok(data);
}

ToolResult toolMonitorZone(const QJsonObject &args)
{
    Monitor *monitor = pCore->monitorManager() ? pCore->monitorManager()->projectMonitor() : nullptr;
    if (!monitor) {
        return ToolResult::fail(Code::Failed, QStringLiteral("プロジェクトモニターがありません"));
    }
    const TimeArg in = readTime(args, QStringLiteral("in"));
    const TimeArg out = readTime(args, QStringLiteral("out"));
    if (!in.valid() || !out.valid()) {
        return ToolResult::fail(Code::BadArgument, in.valid() ? out.error : in.error);
    }
    const QString from = argString(args, QStringLiteral("from"));
    if (!in.present && !out.present && from.isEmpty()) {
        return zoneState();
    }
    const QPoint current = monitor->getZoneInfo();
    int newIn = current.x();
    int newOut = current.y();
    const int duration = pCore->projectDuration();
    if (!from.isEmpty()) {
        if (from != QLatin1String("selection") && from != QLatin1String("project") && from != QLatin1String("cursor_to_end")) {
            return ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("from は selection（選択中のクリップの範囲）・project（全体）・cursor_to_end（今の位置から終わりまで）のどれかにしてください"));
        }
        if (from == QLatin1String("project")) {
            newIn = 0;
            newOut = duration;
        } else if (from == QLatin1String("cursor_to_end")) {
            newIn = pCore->getMonitorPosition(Kdenlive::ProjectMonitor);
            newOut = duration;
        } else {
            auto tl = pCore->projectManager()->getTimeline();
            const std::unordered_set<int> items = tl ? tl->getCurrentSelection() : std::unordered_set<int>();
            int first = INT_MAX;
            int last = -1;
            for (int id : items) {
                if (!tl->isClip(id) && !tl->isComposition(id)) {
                    continue;
                }
                const int p = tl->getItemPosition(id);
                first = std::min(first, p);
                last = std::max(last, p + tl->getItemPlaytime(id));
            }
            if (last < 0) {
                return ToolResult::fail(Code::NotFound, QStringLiteral("選択中のクリップがありません。timeline_select で選んでください"));
            }
            newIn = first;
            newOut = last;
        }
    }
    if (in.present) {
        newIn = in.frames;
    }
    if (out.present) {
        newOut = out.frames;
    }
    if (newIn < 0 || newOut <= newIn || newOut > duration) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("ゾーンが不正です（in=%1, out=%2, プロジェクトの長さ %3 フレーム）。in < out で、長さの内側にしてください")
                                    .arg(newIn)
                                    .arg(newOut)
                                    .arg(duration));
    }
    monitor->slotSetZone(QPoint(newIn, newOut));
    return zoneState();
}

// ---- frame_export ----

ToolResult toolFrameExport(const QJsonObject &args)
{
    const QString output = argString(args, QStringLiteral("output"));
    if (output.trimmed().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("output（書き出す画像のフルパス。拡張子は png か jpg）を指定してください"));
    }
    if (QFileInfo(output).isRelative()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("output は絶対パスで指定してください"));
    }
    const QString suffix = QFileInfo(output).suffix().toLower();
    if (suffix != QLatin1String("png") && suffix != QLatin1String("jpg") && suffix != QLatin1String("jpeg")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("output の拡張子は .png か .jpg にしてください"));
    }
    if (QFileInfo::exists(output) && !argBool(args, QStringLiteral("overwrite"), false)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("書き出し先が既にあります: %1。上書きするなら overwrite: true にしてください").arg(output));
    }
    TimeArg position = readTime(args, QStringLiteral("position"));
    if (!position.valid()) {
        return ToolResult::fail(Code::BadArgument, position.error);
    }
    const int frame = position.present ? position.frames : pCore->getMonitorPosition(Kdenlive::ProjectMonitor);
    ToolResult fail;
    if (!checkFrameRange(frame, fail)) {
        return fail;
    }
    std::unique_ptr<Mlt::Producer> producer = pCore->getMasterProducerInstance();
    if (!producer || !producer->is_valid()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("フレームを描くための producer を作れませんでした"));
    }
    const QSize size = pCore->getCurrentFrameSize();
    QImage image = KThumb::getFrame(*producer, frame, size.width(), size.height(), 0);
    if (image.isNull()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("フレーム %1 を描けませんでした").arg(frame));
    }
    const double sar = pCore->getCurrentSar();
    if (sar > 0 && std::abs(sar - 1.0) > 0.01) {
        image = image.scaled(int(std::lround(image.width() * sar)), image.height(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    QDir().mkpath(QFileInfo(output).absolutePath());
    const bool jpeg = suffix != QLatin1String("png");
    if (!image.save(output, jpeg ? "JPEG" : "PNG", jpeg ? std::clamp(argInt(args, QStringLiteral("quality"), 95), 10, 100) : -1)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("画像を書けませんでした: %1").arg(output));
    }
    QJsonObject data;
    data.insert(QStringLiteral("file"), output);
    putTime(data, QStringLiteral("position"), frame);
    data.insert(QStringLiteral("width"), image.width());
    data.insert(QStringLiteral("height"), image.height());
    data.insert(QStringLiteral("size_bytes"), double(QFileInfo(output).size()));
    return ToolResult::ok(data, QStringLiteral("プロジェクトの完成した映像の 1 コマを、プロジェクトの解像度のまま書き出しました"));
}

} // namespace

void registerFrameTools(ToolRegistry &registry)
{
    using namespace Schema;
    const QJsonObject formatProps = QJsonObject{
        {QStringLiteral("format"), enumStr({QStringLiteral("png"), QStringLiteral("jpeg")}, QStringLiteral("画像の形式。省略は png（文字の確認には png）"))},
        {QStringLiteral("quality"), integer(QStringLiteral("jpeg の品質 10〜100。省略は 85"))},
        {QStringLiteral("max_size"), integer(QStringLiteral("長辺の上限（ピクセル）。省略も上限も 960"))}};
    auto withFormat = [&](QJsonObject props) {
        for (auto it = formatProps.begin(); it != formatProps.end(); ++it) {
            props.insert(it.key(), it.value());
        }
        return props;
    };

    {
        ToolDef d;
        d.name = QStringLiteral("frame_preview");
        d.description = QStringLiteral(
            "プロジェクトの完成した映像（全トラックの合成・タイトル・字幕・エフェクト込み）の、指定した時刻のフレームを画像で返す。長辺 960px まで。"
            "時刻は position（秒）・position_frame・positions（秒の配列）・frames（フレームの配列）で、1 回に 8 枚まで。"
            "画面のモニターの位置も再生も動かさない。編集の結果や、タイトルの見た目を確かめるのに使う。画像は一時ファイル（path）にも保存される。"
            "タイムラインの終わり（最後のクリップの終端）より後ろは、字幕があっても描かれず黒になる");
        d.inputSchema = object(withFormat({{QStringLiteral("position"), num(QStringLiteral("時刻（秒）。position_frame でフレーム指定も可"))},
                                           {QStringLiteral("positions"), array(num(QString()), QStringLiteral("時刻（秒）の配列"))},
                                           {QStringLiteral("frames"), array(integer(QString()), QStringLiteral("フレーム番号の配列"))}}));
        d.readOnly = true;
        d.blockedByDialog = true;
        d.async = toolFramePreview;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("contact_sheet");
        d.description =
            QStringLiteral("区間を等間隔に区切ってフレームを描き、縮小して 1 枚の一覧にして返す（左上から右へ、上から下の順。各コマに時刻を入れる）。"
                           "全体の長辺は 960px まで。編集全体の流れを 1 枚で見渡すのに使う。区間を省略するとプロジェクト全体");
        d.inputSchema =
            object(withFormat({{QStringLiteral("start"), num(QStringLiteral("区間の始まり（秒）。start_frame も可。省略は 0"))},
                               {QStringLiteral("end"), num(QStringLiteral("区間の終わり（秒。含まない）。end_frame も可。省略はプロジェクトの終わり"))},
                               {QStringLiteral("count"), integer(QStringLiteral("コマの数 1〜48。省略は 12"))},
                               {QStringLiteral("columns"), integer(QStringLiteral("列の数 1〜12。省略は 4"))},
                               {QStringLiteral("labels"), boolean(QStringLiteral("各コマに時刻を入れる。省略は true"))}}));
        d.readOnly = true;
        d.blockedByDialog = true;
        d.async = toolContactSheet;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("window_screenshot");
        d.description = QStringLiteral(
            "Kdenlive のメインウィンドウの画面を画像で返す。ダイアログが開いていれば、その画像も続けて返す（利用者に伝える前に何が出ているか確かめる用）。"
            "ダイアログが開いていても答える。プロジェクトが無くても使える");
        d.inputSchema = object(withFormat({}));
        d.readOnly = true;
        d.needsProject = false;
        d.sync = toolWindowScreenshot;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("monitor_seek");
        d.description = QStringLiteral(
            "プロジェクトモニター（利用者が見ている画面）の再生位置を合わせる。編集の結果を利用者に見せたい位置へ動かす用。画像で見たい時は frame_preview を使う");
        d.inputSchema =
            object({{QStringLiteral("position"), num(QStringLiteral("位置（秒）。position_frame でフレーム指定も可"))}}, {QStringLiteral("position")});
        d.sync = toolMonitorSeek;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("monitor_play");
        d.description = QStringLiteral(
            "プロジェクトモニターの再生を始める・止める。position を付けると、その位置へ合わせてから切り替える。"
            "mode でゾーン（monitor_zone）の再生（zone・zone_from_cursor・loop_zone）、speed で倍速・逆再生もできる。結果に今の位置と再生中かを返す");
        d.inputSchema = object({{QStringLiteral("play"), boolean(QStringLiteral("true で再生、false で停止。省略は true"))},
                                {QStringLiteral("position"), num(QStringLiteral("先に合わせる位置（秒）。position_frame も可"))},
                                {QStringLiteral("mode"),
                                 enumStr({QStringLiteral("normal"), QStringLiteral("zone"), QStringLiteral("zone_from_cursor"), QStringLiteral("loop_zone")},
                                         QStringLiteral("normal は今の位置から。zone はゾーンの始めから 1 回、zone_from_cursor "
                                                        "は今の位置からゾーンの終わりまで、loop_zone はゾーンを繰り返す。省略は normal"))},
                                {QStringLiteral("speed"), num(QStringLiteral("再生の倍率 0.01〜32。負の値で逆再生。省略は等倍（mode が normal の時だけ）"))}});
        d.sync = toolMonitorPlay;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("monitor_zone");
        d.description = QStringLiteral("プロジェクトモニターのゾーン（再生・書き出し・挿入などの対象にする範囲）を読む・決める。引数なしで今のゾーンを返す。"
                                       "in / out（out は含まない）で直接決めるか、from で選択中のクリップ・全体・今の位置から終わりまでに合わせる");
        d.inputSchema = object(
            {{QStringLiteral("in"), num(QStringLiteral("ゾーンの始まり（秒）。in_frame も可"))},
             {QStringLiteral("out"), num(QStringLiteral("ゾーンの終わり（秒。含まない）。out_frame も可"))},
             {QStringLiteral("from"),
              enumStr({QStringLiteral("selection"), QStringLiteral("project"), QStringLiteral("cursor_to_end")},
                      QStringLiteral(
                          "selection は選択中のクリップの範囲、project は全体、cursor_to_end は今の位置から終わりまで。in / out があればそちらが優先"))}});
        d.sync = toolMonitorZone;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("frame_export");
        d.description = QStringLiteral(
            "プロジェクトの完成した映像（全トラックの合成・タイトル・字幕・エフェクト込み）の 1 コマを、プロジェクトの解像度のまま画像ファイル（png / "
            "jpg）へ書き出す。"
            "position を省略するとモニターの今の位置。確認用に見るだけなら frame_preview を使う。既にあるファイルは overwrite: true が無ければ上書きしない");
        d.inputSchema = object({{QStringLiteral("output"), str(QStringLiteral("書き出し先のフルパス（.png か .jpg）"))},
                                {QStringLiteral("position"), num(QStringLiteral("位置（秒）。position_frame も可。省略はモニターの今の位置"))},
                                {QStringLiteral("quality"), integer(QStringLiteral("jpg の品質 10〜100。省略は 95"))},
                                {QStringLiteral("overwrite"), boolean(QStringLiteral("既にあるファイルを上書きする。省略は false"))}},
                               {QStringLiteral("output")});
        d.sync = toolFrameExport;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
