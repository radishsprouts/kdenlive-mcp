/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * タイトルのツール: title_add（タイトルクリップを作ってタイムラインへ置く）と title_edit（既存のタイトルを直す）
 */

#include "toolcore.h"

#include "timelinejson.h"
#include "titlexml.h"

#include "bin/bin.h"
#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "doc/kthumb.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <mlt++/Mlt.h>

#include <QCoreApplication>
#include <QDir>
#include <QDomDocument>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QRect>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>

namespace AiControl {

namespace {

bool hasKey(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && !args.value(key).isNull();
}

/** 色の値。"#rrggbb" か "#aarrggbb"（Qt の書式）か色名 */
bool parseColor(const QJsonValue &value, const QString &key, QColor &out, ToolResult &fail)
{
    const QString text = value.toString();
    if (text == QLatin1String("default")) {
        // スタイルの既定の色へ戻す
        out = QColor();
        return true;
    }
    QColor c(text);
    if (!c.isValid()) {
        fail = ToolResult::fail(
            Code::BadArgument,
            QStringLiteral("%1 を色として読めません。\"#rrggbb\"・\"#aarrggbb\"（先頭 2 桁が不透明度）・色名（white など）で指定してください").arg(key));
        return false;
    }
    out = c;
    return true;
}

bool readColor(const QJsonObject &args, const QString &key, QColor &out, ToolResult &fail)
{
    if (!hasKey(args, key)) {
        return true;
    }
    return parseColor(args.value(key), key, out, fail);
}

/** グラデーションの引数（{from, to, from_pos, to_pos, angle}）を、タイトルの書式の文字列にする */
bool readGradient(const QJsonValue &value, const QString &key, QString &out, ToolResult &fail)
{
    if (value.isNull() || value.isUndefined()) {
        return true;
    }
    if (value.isBool() && !value.toBool()) {
        // false でグラデーションを外す
        out.clear();
        return true;
    }
    if (!value.isObject()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("%1 は {from, to, from_pos, to_pos, angle} のオブジェクトで指定してください").arg(key));
        return false;
    }
    const QJsonObject o = value.toObject();
    QColor from(255, 255, 255, 255);
    QColor to(0, 0, 0, 255);
    if (!readColor(o, QStringLiteral("from"), from, fail) || !readColor(o, QStringLiteral("to"), to, fail)) {
        return false;
    }
    const double fromPos = std::clamp(o.value(QStringLiteral("from_pos")).toDouble(0.0), 0.0, 100.0);
    const double toPos = std::clamp(o.value(QStringLiteral("to_pos")).toDouble(100.0), 0.0, 100.0);
    const double angle = o.value(QStringLiteral("angle")).toDouble(90.0);
    out = QStringLiteral("%1;%2;%3;%4;%5").arg(from.name(QColor::HexArgb), to.name(QColor::HexArgb)).arg(fromPos).arg(toPos).arg(angle);
    return true;
}

/** 動きの引数。プリセットの名前か {start:{x,y,w,h}, end:{x,y,w,h}} */
bool readAnimation(const QJsonValue &value, TitleSpec &spec, ToolResult &fail)
{
    if (value.isNull() || value.isUndefined()) {
        return true;
    }
    // 渡した動きで置き換える（none も含む）
    spec.viewStart.clear();
    spec.viewEnd.clear();
    const double W = spec.width;
    const double H = spec.height;
    auto rectText = [](double x, double y, double w, double h) { return QStringLiteral("%1,%2,%3,%4").arg(x).arg(y).arg(w).arg(h); };
    if (value.isString()) {
        const QString name = value.toString();
        const QString full = rectText(0, 0, W, H);
        if (name == QLatin1String("zoom_in")) {
            // 表示範囲を狭める = 文字が大きくなって近づく
            spec.viewStart = full;
            spec.viewEnd = rectText(W * 0.1, H * 0.1, W * 0.8, H * 0.8);
        } else if (name == QLatin1String("zoom_out")) {
            spec.viewStart = rectText(W * 0.1, H * 0.1, W * 0.8, H * 0.8);
            spec.viewEnd = full;
        } else if (name == QLatin1String("pan_left")) {
            // 文字が左へ流れる = 表示範囲が右へ動く
            spec.viewStart = full;
            spec.viewEnd = rectText(W * 0.2, 0, W, H);
        } else if (name == QLatin1String("pan_right")) {
            spec.viewStart = rectText(W * 0.2, 0, W, H);
            spec.viewEnd = full;
        } else if (name == QLatin1String("pan_up")) {
            spec.viewStart = full;
            spec.viewEnd = rectText(0, H * 0.2, W, H);
        } else if (name == QLatin1String("pan_down")) {
            spec.viewStart = rectText(0, H * 0.2, W, H);
            spec.viewEnd = full;
        } else if (name != QLatin1String("none")) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("animation は none / zoom_in / zoom_out / pan_left / pan_right / pan_up / pan_down か、"
                                                                      "{start:{x,y,w,h}, end:{x,y,w,h}} にしてください"));
            return false;
        }
        return true;
    }
    if (!value.isObject()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("animation は文字列か {start, end} のオブジェクトにしてください"));
        return false;
    }
    const QJsonObject o = value.toObject();
    auto readRect = [&](const QString &key, QString &out) {
        if (!o.value(key).isObject()) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("animation.%1 は {x, y, w, h}（画面のピクセル）で指定してください").arg(key));
            return false;
        }
        const QJsonObject r = o.value(key).toObject();
        out = rectText(r.value(QStringLiteral("x")).toDouble(0), r.value(QStringLiteral("y")).toDouble(0), r.value(QStringLiteral("w")).toDouble(W),
                       r.value(QStringLiteral("h")).toDouble(H));
        return true;
    };
    return readRect(QStringLiteral("start"), spec.viewStart) && readRect(QStringLiteral("end"), spec.viewEnd);
}

/** 図形・画像の配列 */
bool readItems(const QJsonValue &value, TitleSpec &spec, ToolResult &fail)
{
    if (value.isNull() || value.isUndefined()) {
        return true;
    }
    if (!value.isArray()) {
        fail = ToolResult::fail(Code::BadArgument, QStringLiteral("items は配列で指定してください"));
        return false;
    }
    // 渡した配列で置き換える（空配列で全部外す）
    spec.items.clear();
    for (const QJsonValue &v : value.toArray()) {
        const QJsonObject o = v.toObject();
        TitleItem it;
        it.type = o.value(QStringLiteral("type")).toString(QStringLiteral("rect"));
        it.x = o.value(QStringLiteral("x")).toDouble(0);
        it.y = o.value(QStringLiteral("y")).toDouble(0);
        it.w = o.value(QStringLiteral("w")).toDouble(100);
        it.h = o.value(QStringLiteral("h")).toDouble(100);
        it.radius = o.value(QStringLiteral("radius")).toDouble(0);
        it.rotation = o.value(QStringLiteral("rotation")).toDouble(0);
        it.penWidth = o.value(QStringLiteral("outline_width")).toDouble(0);
        it.url = o.value(QStringLiteral("url")).toString();
        if (it.w <= 0 || it.h <= 0) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("items の w と h は 0 より大きくしてください"));
            return false;
        }
        if (!readColor(o, QStringLiteral("color"), it.color, fail) || !readColor(o, QStringLiteral("outline_color"), it.penColor, fail) ||
            !readGradient(o.value(QStringLiteral("gradient")), QStringLiteral("items.gradient"), it.gradient, fail)) {
            return false;
        }
        spec.items.append(it);
    }
    return true;
}

/** タイトルの見た目の引数を読む（title_add と title_edit が共通で使う）。text が無いのはテンプレートの時だけ許す */
bool readSpec(const QJsonObject &args, TitleSpec &spec, ToolResult &fail)
{
    // spec は今の値（title_add は既定、title_edit は今のタイトルの値）から始まる。渡された項目だけを上書きし、渡されなかった項目には触れない
    if (hasKey(args, QStringLiteral("text"))) {
        spec.text = argString(args, QStringLiteral("text"));
    }
    if (hasKey(args, QStringLiteral("subtext"))) {
        spec.subtext = argString(args, QStringLiteral("subtext"));
    }
    if (hasKey(args, QStringLiteral("style"))) {
        spec.style = argString(args, QStringLiteral("style"));
    }
    if (spec.style.isEmpty()) {
        spec.style = QStringLiteral("lower_third");
    }
    const QSize frame = pCore->getCurrentFrameSize();
    spec.width = frame.width();
    spec.height = frame.height();

    if (hasKey(args, QStringLiteral("font"))) {
        spec.font = argString(args, QStringLiteral("font"));
    }
    if (hasKey(args, QStringLiteral("weight"))) {
        spec.weight = std::clamp(argInt(args, QStringLiteral("weight"), 700), 1, 1000);
    } else if (hasKey(args, QStringLiteral("bold"))) {
        spec.weight = argBool(args, QStringLiteral("bold"), true) ? 700 : 400;
    }
    if (hasKey(args, QStringLiteral("font_size"))) {
        spec.fontSize = argInt(args, QStringLiteral("font_size"), -1);
        if (spec.fontSize < 4 || spec.fontSize > 2000) {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("font_size は 4 から 2000（ピクセル）にしてください"));
            return false;
        }
    }
    if (hasKey(args, QStringLiteral("italic"))) {
        spec.italic = argBool(args, QStringLiteral("italic"), false) ? 1 : 0;
    }
    if (hasKey(args, QStringLiteral("underline"))) {
        spec.underline = argBool(args, QStringLiteral("underline"), false) ? 1 : 0;
    }
    if (hasKey(args, QStringLiteral("letter_spacing"))) {
        spec.letterSpacing = argInt(args, QStringLiteral("letter_spacing"), 0);
    }
    if (!readColor(args, QStringLiteral("color"), spec.color, fail) || !readColor(args, QStringLiteral("outline_color"), spec.outlineColor, fail) ||
        !readColor(args, QStringLiteral("shadow_color"), spec.shadowColor, fail) || !readColor(args, QStringLiteral("band_color"), spec.bandColor, fail)) {
        return false;
    }
    if (hasKey(args, QStringLiteral("outline_width"))) {
        spec.outlineWidth = std::max(0.0, args.value(QStringLiteral("outline_width")).toDouble(0.0));
    }
    if (hasKey(args, QStringLiteral("shadow"))) {
        spec.shadow = argBool(args, QStringLiteral("shadow"), true) ? 1 : 0;
    }
    if (hasKey(args, QStringLiteral("shadow_blur"))) {
        spec.shadowBlur = std::max(0, argInt(args, QStringLiteral("shadow_blur"), 0));
    }
    if (hasKey(args, QStringLiteral("shadow_x"))) {
        spec.shadowX = argInt(args, QStringLiteral("shadow_x"), 0);
    }
    if (hasKey(args, QStringLiteral("shadow_y"))) {
        spec.shadowY = argInt(args, QStringLiteral("shadow_y"), 0);
    }
    if (hasKey(args, QStringLiteral("band"))) {
        spec.band = argBool(args, QStringLiteral("band"), true) ? 1 : 0;
    }
    if (hasKey(args, QStringLiteral("align"))) {
        spec.align = argString(args, QStringLiteral("align"));
    }
    // x / y は数値（左上の座標）か "center"（文字の外接矩形の中心を画面の中心に置く）
    const struct
    {
        const char *key;
        int *value;
        bool *center;
    } axes[] = {{"x", &spec.x, &spec.centerX}, {"y", &spec.y, &spec.centerY}};
    for (const auto &axis : axes) {
        const QString key = QString::fromLatin1(axis.key);
        if (!hasKey(args, key)) {
            continue;
        }
        const QJsonValue v = args.value(key);
        if (v.isString() && v.toString() == QLatin1String("center")) {
            *axis.center = true;
        } else if (v.isDouble()) {
            *axis.value = int(std::lround(v.toDouble()));
            *axis.center = false;
        } else {
            fail = ToolResult::fail(Code::BadArgument, QStringLiteral("%1 は数値（ピクセル）か \"center\" にしてください").arg(key));
            return false;
        }
    }
    if (hasKey(args, QStringLiteral("rotation"))) {
        spec.rotation = args.value(QStringLiteral("rotation")).toDouble(0.0);
    }
    if (!readGradient(args.value(QStringLiteral("gradient")), QStringLiteral("gradient"), spec.gradient, fail)) {
        return false;
    }
    if (hasKey(args, QStringLiteral("typewriter"))) {
        const QJsonValue tw = args.value(QStringLiteral("typewriter"));
        if (tw.isBool() && !tw.toBool()) {
            spec.typewriter.clear();
        } else {
            const QJsonObject o = tw.isObject() ? tw.toObject() : QJsonObject();
            const QString mode = o.value(QStringLiteral("mode")).toString(QStringLiteral("char"));
            int modeValue = 1;
            if (mode == QLatin1String("word")) {
                modeValue = 2;
            } else if (mode == QLatin1String("line")) {
                modeValue = 3;
            } else if (mode != QLatin1String("char")) {
                fail = ToolResult::fail(Code::BadArgument, QStringLiteral("typewriter.mode は char / word / line のどれかにしてください"));
                return false;
            }
            const int step = std::max(1, o.value(QStringLiteral("step")).toInt(2));
            spec.typewriter = QStringLiteral("%1;%2;%3;%4")
                                  .arg(step)
                                  .arg(modeValue)
                                  .arg(std::max(0, o.value(QStringLiteral("sigma")).toInt(0)))
                                  .arg(o.value(QStringLiteral("seed")).toInt(0));
        }
    }
    if (!readItems(args.value(QStringLiteral("items")), spec, fail) || !readAnimation(args.value(QStringLiteral("animation")), spec, fail)) {
        return false;
    }
    if (hasKey(args, QStringLiteral("texts")) && args.value(QStringLiteral("texts")).isArray()) {
        spec.texts.clear();
        for (const QJsonValue &v : args.value(QStringLiteral("texts")).toArray()) {
            spec.texts << v.toString();
        }
    }
    return true;
}

/** テンプレートの置き場所（プロジェクトの titles フォルダと、アプリのデータの titles フォルダ） */
QStringList templateFolders()
{
    QStringList folders;
    if (auto *doc = pCore->currentDoc()) {
        folders << doc->projectDataFolder() + QStringLiteral("/titles");
    }
    folders << QStandardPaths::locateAll(QStandardPaths::AppLocalDataLocation, QStringLiteral("titles/"), QStandardPaths::LocateDirectory);
    return folders;
}

/** テンプレートの名前か絶対パスから、ファイルのパスを探す。見つからなければ空 */
QString resolveTemplate(const QString &nameOrPath)
{
    if (QFileInfo(nameOrPath).isAbsolute() && QFileInfo::exists(nameOrPath)) {
        return nameOrPath;
    }
    for (const QString &folder : templateFolders()) {
        const QStringList candidates = {nameOrPath, nameOrPath + QStringLiteral(".kdenlivetitle")};
        for (const QString &candidate : candidates) {
            const QString path = QDir(folder).absoluteFilePath(candidate);
            if (QFileInfo(path).isFile()) {
                return path;
            }
        }
    }
    return QString();
}

QJsonArray templateList()
{
    QJsonArray list;
    for (const QString &folder : templateFolders()) {
        const QFileInfoList files = QDir(folder).entryInfoList({QStringLiteral("*.kdenlivetitle")}, QDir::Files, QDir::Name);
        for (const QFileInfo &f : files) {
            QJsonObject o;
            o.insert(QStringLiteral("name"), f.completeBaseName());
            o.insert(QStringLiteral("path"), f.absoluteFilePath());
            list.append(o);
        }
    }
    return list;
}

/** テンプレートを読み込んで spec へ入れる。template が空なら何もしない */
bool loadTemplate(const QJsonObject &args, TitleSpec &spec, ToolResult &fail)
{
    const QString name = argString(args, QStringLiteral("template"));
    if (name.isEmpty()) {
        return true;
    }
    const QString path = resolveTemplate(name);
    if (path.isEmpty()) {
        fail = ToolResult::fail(Code::NotFound,
                                QStringLiteral("テンプレート \"%1\" が見つかりません。title_edit の list_templates=true で一覧を確かめてください").arg(name));
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        fail = ToolResult::fail(Code::Failed, QStringLiteral("テンプレートを開けません: %1").arg(path));
        return false;
    }
    spec.templateXml = QString::fromUtf8(file.readAll());
    return true;
}

/**
 * タイトルの xml の文字（縁取り・影を含む）が実際に描かれる外接矩形（画面のピクセル）。レイアウトの計算ではなく、kdenlivetitle で描いた画素の
 * alpha から求める。文字以外の図形・画像・帯は除き、動き（表示範囲）は止め、最後のフレームで描く（タイプライターの文字が全部出る）。
 * 何も描かれなければ空の矩形
 */
QRect measureTextBounds(const QString &xml, int width, int height)
{
    QDomDocument doc;
    if (!doc.setContent(xml)) {
        return QRect();
    }
    QDomElement root = doc.documentElement();
    QList<QDomElement> others;
    const QDomNodeList items = root.elementsByTagName(QStringLiteral("item"));
    for (int i = 0; i < items.count(); ++i) {
        const QDomElement item = items.at(i).toElement();
        if (item.attribute(QStringLiteral("type")) != QLatin1String("QGraphicsTextItem")) {
            others << item;
        }
    }
    for (QDomElement &item : others) {
        item.parentNode().removeChild(item);
    }
    const QString full = QStringLiteral("0,0,%1,%2").arg(width).arg(height);
    for (const QString &tag : {QStringLiteral("startviewport"), QStringLiteral("endviewport")}) {
        QDomElement viewport = root.firstChildElement(tag);
        if (!viewport.isNull()) {
            viewport.setAttribute(QStringLiteral("rect"), full);
        }
    }
    const int duration = std::max(1, root.attribute(QStringLiteral("duration")).toInt());
    const QByteArray data = doc.toString().toUtf8();

    Mlt::Producer producer(pCore->getProjectProfile(), "kdenlivetitle:");
    if (!producer.is_valid()) {
        return QRect();
    }
    producer.set("xmldata", data.constData());
    producer.set("length", duration);
    producer.set("out", duration - 1);
    const QImage image = KThumb::getFrame(producer, duration - 1, width, height, 0);
    if (image.isNull() || image.format() != QImage::Format_ARGB32) {
        return QRect();
    }
    int minX = image.width();
    int minY = image.height();
    int maxX = -1;
    int maxY = -1;
    for (int y = 0; y < image.height(); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            if (qAlpha(line[x]) > 0) {
                minX = std::min(minX, x);
                maxX = std::max(maxX, x);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
            }
        }
    }
    if (maxX < 0) {
        return QRect();
    }
    return QRect(minX, minY, maxX - minX + 1, maxY - minY + 1);
}

QJsonObject boundsJson(const QRect &r)
{
    QJsonObject o;
    o.insert(QStringLiteral("x"), r.x());
    o.insert(QStringLiteral("y"), r.y());
    o.insert(QStringLiteral("w"), r.width());
    o.insert(QStringLiteral("h"), r.height());
    return o;
}

/**
 * spec からタイトルの xml を組み立て、文字の外接矩形を測る。x / y が "center" の時は、外接矩形の中心が画面の中心に来るまで
 * x / y を補正して組み立て直す（spec.x / spec.y に確定した値を入れる）。xml には組み立てに使った入力を埋め込む
 */
bool buildPlacedTitle(TitleSpec &spec, int frames, QString &xml, QString *usedFont, QRect &bounds, QString *error)
{
    const bool centering = spec.templateXml.isEmpty() && (spec.centerX || spec.centerY);
    if (centering) {
        // 平行移動で動かすので、基準の位置を決めて測る
        if (spec.centerX) {
            spec.x = 0;
        }
        if (spec.centerY) {
            spec.y = 0;
        }
    }
    for (int pass = 0; pass < 4; ++pass) {
        xml = buildTitleXml(spec, frames, usedFont, error);
        if (xml.isEmpty()) {
            return false;
        }
        bounds = measureTextBounds(xml, spec.width, spec.height);
        if (!centering) {
            break;
        }
        if (bounds.isEmpty()) {
            if (error) {
                *error = QStringLiteral("文字が描かれなかったため、中央に置くための位置を測れませんでした（文字の色が透明の可能性があります）");
            }
            return false;
        }
        const int dx = spec.centerX ? int(std::lround(spec.width / 2.0 - (bounds.x() + bounds.width() / 2.0))) : 0;
        const int dy = spec.centerY ? int(std::lround(spec.height / 2.0 - (bounds.y() + bounds.height() / 2.0))) : 0;
        if ((dx == 0 && dy == 0) || pass == 3) {
            break;
        }
        spec.x += dx;
        spec.y += dy;
    }
    xml = embedTitleSpec(xml, spec);
    return true;
}

/** タイトルのクリップの読み込み完了を、ローカルのイベントループで待つ状態 */
struct WaitState
{
    bool done{false};
    QEventLoop *loop{nullptr};
};

ToolResult titleAdd(const QJsonObject &args)
{
    auto tl = pCore->projectManager()->getTimeline();
    TitleSpec spec;
    ToolResult fail;
    if (!readSpec(args, spec, fail) || !loadTemplate(args, spec, fail)) {
        return fail;
    }
    if (spec.templateXml.isEmpty() && spec.text.trimmed().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("text（表示する文字）か template を指定してください"));
    }

    // 置く場所
    if (!hasKey(args, QStringLiteral("track_id"))) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("track_id（映像トラック）を指定してください。track_list で分かります"));
    }
    const int trackId = argInt(args, QStringLiteral("track_id"), -1);
    const auto tracks = tl->getAllTracksIds();
    if (tracks.find(trackId) == tracks.end()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("track_id=%1 のトラックがありません。track_list で track_id を確かめてください").arg(trackId));
    }
    if (tl->isAudioTrack(trackId)) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("タイトルは映像トラックにだけ置けます。track_list の type=video の track_id を指定してください"));
    }
    const TimeArg position = readTime(args, QStringLiteral("position"));
    if (!position.valid()) {
        return ToolResult::fail(Code::BadArgument, position.error);
    }
    if (!position.present) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("position（秒）か position_frame（フレーム）を指定してください"));
    }
    if (position.frames < 0) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("position は 0 以上にしてください"));
    }
    const TimeArg duration = readTime(args, QStringLiteral("duration"));
    if (!duration.valid()) {
        return ToolResult::fail(Code::BadArgument, duration.error);
    }
    const int frames = duration.present ? duration.frames : int(std::lround(pCore->getCurrentFps() * 5.0));
    if (frames < 1) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("duration は 1 フレーム以上にしてください"));
    }

    // 置く先が空いているかを、ビンへクリップを作る前に確かめる。作ってから置けないと分かると、取り消しでビンのクリップが消え、
    // 後から届く画面の更新（ビンの選択・エフェクトの表示・ガイド一覧）が、もう無いクリップを参照して Kdenlive が落ちる
    if (!tl->getItemsInRange(trackId, position.frames, position.frames + frames - 1, false).empty()) {
        return ToolResult::fail(
            Code::Failed,
            QStringLiteral(
                "タイトルを置けませんでした。track_id=%1 の %2 フレームから %3 フレームの間に他のクリップがあります。位置か track_id を変えてください")
                .arg(trackId)
                .arg(position.frames)
                .arg(frames));
    }

    QString error;
    QString usedFont;
    QString xml;
    QRect bounds;
    if (!buildPlacedTitle(spec, frames, xml, &usedFont, bounds, &error)) {
        return ToolResult::fail(Code::BadArgument, error);
    }

    QString name = argString(args, QStringLiteral("name"));
    if (name.isEmpty()) {
        const QString first = spec.text.isEmpty() && !spec.texts.isEmpty() ? spec.texts.first() : spec.text;
        const QString one = first.simplified();
        name = one.isEmpty() ? QStringLiteral("タイトル") : (one.size() > 12 ? one.left(12) + QStringLiteral("...") : one);
    }

    // タイトルのクリップをビンへ作る。読み込みは非同期なので、ローカルのイベントループで待つ
    // （ソケットとユーザー入力は処理しない。窓口の次の要求や画面の操作が割り込まないように）
    auto model = pCore->projectItemModel();
    auto root = model->getRootFolder();
    const QString parent = root ? root->clipId() : QStringLiteral("-1");
    auto state = std::make_shared<WaitState>();
    std::unordered_map<QString, QString> properties;
    properties[QStringLiteral("xmldata")] = xml;
    const QString binId = ClipCreator::createTitleClip(properties, frames, name, parent, model, [state](const QString &) {
        state->done = true;
        if (state->loop) {
            state->loop->quit();
        }
    });
    if (binId.isEmpty() || binId == QLatin1String("-1")) {
        return ToolResult::fail(Code::Failed, QStringLiteral("タイトルのクリップを作れませんでした"));
    }
    if (!state->done) {
        QEventLoop loop;
        state->loop = &loop;
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        loop.exec(QEventLoop::ExcludeUserInputEvents | QEventLoop::ExcludeSocketNotifiers);
        state->loop = nullptr;
    }
    // 失敗して取り消す時に備え、キューに積まれた画面の更新（ビンの選択に続くエフェクト・モニター・ガイド一覧の更新）を、クリップが残っている間に済ませる
    auto settleUi = []() {
        for (int i = 0; i < 3; ++i) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents | QEventLoop::ExcludeSocketNotifiers);
        }
    };
    auto bin = model->getClipByBinID(binId);
    if (!state->done || !bin || !bin->statusReady()) {
        settleUi();
        return ToolResult::fail(Code::NotReady, QStringLiteral("タイトルのクリップの読み込みが 10 秒で終わりませんでした。もう一度呼んでください"));
    }

    int clipId = -1;
    if (!tl->requestClipInsertion(binId, trackId, position.frames, clipId, true, true, false) || clipId < 0) {
        settleUi();
        return ToolResult::fail(
            Code::Failed, QStringLiteral("タイトルを置けませんでした。位置が他のクリップと重なっている、またはトラックがロックされている可能性があります"));
    }

    QJsonObject data;
    data.insert(QStringLiteral("bin_id"), binId);
    data.insert(QStringLiteral("clip_id"), clipId);
    data.insert(QStringLiteral("style"), spec.style);
    data.insert(QStringLiteral("font"), usedFont);
    if (!bounds.isEmpty()) {
        // 文字の外接矩形（縁取り・影を含む。画面のピクセル）
        data.insert(QStringLiteral("bounds"), boundsJson(bounds));
    }
    data.insert(QStringLiteral("clip"), timelineClipJson(*tl, clipId));
    return ToolResult::ok(data, QStringLiteral("タイトルを置きました（clip_id=%1）").arg(clipId));
}

/** タイトルの xml に入っている文字（QGraphicsTextItem）の一覧 */
QStringList titleTexts(const QString &xml)
{
    QStringList out;
    QDomDocument doc;
    if (!doc.setContent(xml)) {
        return out;
    }
    const QDomNodeList items = doc.documentElement().elementsByTagName(QStringLiteral("item"));
    for (int i = 0; i < items.count(); ++i) {
        const QDomElement item = items.at(i).toElement();
        if (item.attribute(QStringLiteral("type")) == QLatin1String("QGraphicsTextItem")) {
            out << item.firstChildElement(QStringLiteral("content")).text();
        }
    }
    return out;
}

/** xml の文字を順に置き換える。null（空文字）の所は変えない */
QString patchTexts(const QString &xml, const QJsonArray &texts, int *changed)
{
    QDomDocument doc;
    if (!doc.setContent(xml)) {
        return QString();
    }
    const QDomNodeList items = doc.documentElement().elementsByTagName(QStringLiteral("item"));
    int index = 0;
    int count = 0;
    for (int i = 0; i < items.count(); ++i) {
        QDomElement item = items.at(i).toElement();
        if (item.attribute(QStringLiteral("type")) != QLatin1String("QGraphicsTextItem")) {
            continue;
        }
        if (index < texts.size() && !texts.at(index).isNull()) {
            QDomElement content = item.firstChildElement(QStringLiteral("content"));
            while (content.hasChildNodes()) {
                content.removeChild(content.firstChild());
            }
            content.appendChild(doc.createTextNode(texts.at(index).toString()));
            ++count;
        }
        ++index;
    }
    if (changed) {
        *changed = count;
    }
    // 埋め込んだ入力の文字（1 つ目が text、2 つ目が subtext）も合わせる。合わせないと、次の見た目の変更で古い文字に戻る
    const bool setText = texts.size() > 0 && !texts.at(0).isNull();
    const bool setSubtext = texts.size() > 1 && !texts.at(1).isNull();
    return updateEmbeddedTexts(doc.toString(), setText ? texts.at(0).toString() : QString(), setSubtext ? texts.at(1).toString() : QString(), setText,
                               setSubtext);
}

ToolResult titleEdit(const QJsonObject &args)
{
    if (args.value(QStringLiteral("list_templates")).toBool(false)) {
        QJsonObject data;
        data.insert(QStringLiteral("templates"), templateList());
        return ToolResult::ok(data, QStringLiteral("テンプレートの一覧です（title_add の template に name か path を渡せます）"));
    }
    auto tl = pCore->projectManager()->getTimeline();
    QString binId = argString(args, QStringLiteral("bin_id"));
    if (binId.isEmpty() && hasKey(args, QStringLiteral("clip_id"))) {
        const int clipId = argInt(args, QStringLiteral("clip_id"), -1);
        if (!tl->isClip(clipId)) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("clip_id=%1 のクリップがありません。timeline_get で確かめてください").arg(clipId));
        }
        binId = tl->getClipBinId(clipId);
    }
    if (binId.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("bin_id か clip_id（タイトルのクリップ）を指定してください"));
    }
    auto model = pCore->projectItemModel();
    auto clip = model->getClipByBinID(binId);
    if (!clip) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("bin_id=%1 の素材がありません。bin_list で確かめてください").arg(binId));
    }
    const QString oldXml = clip->getProducerProperty(QStringLiteral("xmldata"));
    if (oldXml.isEmpty()) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("bin_id=%1 はタイトルのクリップではありません（title_add で作ったものを指定してください）").arg(binId));
    }
    const double fps = pCore->getCurrentFps();
    const int oldFrames = clip->duration().frames(fps);

    const TimeArg duration = readTime(args, QStringLiteral("duration"));
    if (!duration.valid()) {
        return ToolResult::fail(Code::BadArgument, duration.error);
    }
    const int frames = duration.present ? duration.frames : oldFrames;
    if (frames < 1) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("duration は 1 フレーム以上にしてください"));
    }

    // 作り直すか、文字だけ置き換えるか。見た目の引数のどれかがあれば作り直す
    static const QStringList styleKeys = {QStringLiteral("text"),
                                          QStringLiteral("subtext"),
                                          QStringLiteral("style"),
                                          QStringLiteral("font"),
                                          QStringLiteral("bold"),
                                          QStringLiteral("weight"),
                                          QStringLiteral("font_size"),
                                          QStringLiteral("italic"),
                                          QStringLiteral("underline"),
                                          QStringLiteral("letter_spacing"),
                                          QStringLiteral("color"),
                                          QStringLiteral("outline_color"),
                                          QStringLiteral("outline_width"),
                                          QStringLiteral("shadow"),
                                          QStringLiteral("shadow_color"),
                                          QStringLiteral("shadow_blur"),
                                          QStringLiteral("shadow_x"),
                                          QStringLiteral("shadow_y"),
                                          QStringLiteral("band"),
                                          QStringLiteral("band_color"),
                                          QStringLiteral("align"),
                                          QStringLiteral("x"),
                                          QStringLiteral("y"),
                                          QStringLiteral("rotation"),
                                          QStringLiteral("gradient"),
                                          QStringLiteral("typewriter"),
                                          QStringLiteral("items"),
                                          QStringLiteral("animation"),
                                          QStringLiteral("template")};
    bool rebuild = false;
    for (const QString &key : styleKeys) {
        if (hasKey(args, key)) {
            rebuild = true;
            break;
        }
    }
    QString newXml = oldXml;
    int changedTexts = 0;
    QRect bounds;
    bool boundsKnown = false;
    if (rebuild) {
        // 今のタイトルを作った時の入力から始め、渡された項目だけを上書きする（渡さなかった style・band・色・影などは今のまま）
        TitleSpec spec;
        const bool restored = extractTitleSpec(oldXml, spec);
        ToolResult fail;
        if (!readSpec(args, spec, fail) || !loadTemplate(args, spec, fail)) {
            return fail;
        }
        if (!restored && spec.templateXml.isEmpty() && spec.text.trimmed().isEmpty()) {
            // 入力が残っていない（Kdenlive のタイトラーで直した・テンプレートから作った）タイトルは、見た目を既定から作り直し、文字だけ今のものを引き継ぐ
            const QStringList current = titleTexts(oldXml);
            if (!current.isEmpty()) {
                spec.text = current.at(0);
                if (spec.subtext.isEmpty() && current.size() > 1) {
                    spec.subtext = current.at(1);
                }
            }
        }
        QString error;
        QString usedFont;
        if (!buildPlacedTitle(spec, frames, newXml, &usedFont, bounds, &error)) {
            return ToolResult::fail(Code::BadArgument, error);
        }
        boundsKnown = true;
    } else if (hasKey(args, QStringLiteral("texts")) && args.value(QStringLiteral("texts")).isArray()) {
        newXml = patchTexts(oldXml, args.value(QStringLiteral("texts")).toArray(), &changedTexts);
        if (newXml.isEmpty()) {
            return ToolResult::fail(Code::Failed, QStringLiteral("タイトルの xml を読めませんでした"));
        }
    } else if (!duration.present && !hasKey(args, QStringLiteral("name"))) {
        // 変更の指定が無い: 今の内容を返す
        QJsonObject data;
        data.insert(QStringLiteral("bin_id"), binId);
        data.insert(QStringLiteral("texts"), QJsonArray::fromStringList(titleTexts(oldXml)));
        data.insert(QStringLiteral("duration_frames"), oldFrames);
        data.insert(QStringLiteral("name"), clip->clipName());
        return ToolResult::ok(data, QStringLiteral("今のタイトルの内容です。直すには text・texts・色などを指定してください"));
    }

    // 長さを xml へも反映する
    if (frames != oldFrames) {
        QDomDocument doc;
        if (doc.setContent(newXml)) {
            doc.documentElement().setAttribute(QStringLiteral("duration"), frames);
            doc.documentElement().setAttribute(QStringLiteral("out"), frames - 1);
            newXml = doc.toString();
        }
    }

    auto frameTime = [&](int n) {
        // MLT の frames_to_time が返す文字列は Properties 側の持ち物。free すると別のヒープを壊して落ちる（本体の bin.cpp も free しない）
        const char *raw = clip->framesToTime(n);
        return raw ? QString::fromUtf8(raw) : QString();
    };
    QMap<QString, QString> newProps;
    newProps.insert(QStringLiteral("xmldata"), newXml);
    if (frames != oldFrames) {
        newProps.insert(QStringLiteral("out"), frameTime(frames - 1));
        if (clip->getProducerDuration() != frames) {
            newProps.insert(QStringLiteral("kdenlive:duration"), frameTime(frames));
        }
    }
    const QString name = argString(args, QStringLiteral("name"));
    if (!name.isEmpty()) {
        newProps.insert(QStringLiteral("kdenlive:clipname"), name);
    }
    QMap<QString, QString> oldProps = clip->currentProperties(newProps);
    newProps.insert(QStringLiteral("force_reload"), QStringLiteral("1"));
    oldProps.insert(QStringLiteral("force_reload"), QStringLiteral("1"));
    pCore->bin()->slotEditClipCommand(binId, oldProps, newProps);
    pCore->refreshProjectMonitorOnce();

    QJsonObject data;
    data.insert(QStringLiteral("bin_id"), binId);
    data.insert(QStringLiteral("mode"),
                rebuild ? QStringLiteral("rebuild") : (changedTexts > 0 ? QStringLiteral("texts") : QStringLiteral("duration_or_name")));
    data.insert(QStringLiteral("texts"), QJsonArray::fromStringList(titleTexts(newXml)));
    data.insert(QStringLiteral("duration_frames"), frames);
    if (!boundsKnown) {
        const QSize size = pCore->getCurrentFrameSize();
        bounds = measureTextBounds(newXml, size.width(), size.height());
    }
    if (!bounds.isEmpty()) {
        // 文字の外接矩形（縁取り・影を含む。画面のピクセル）
        data.insert(QStringLiteral("bounds"), boundsJson(bounds));
    }
    return ToolResult::ok(data, QStringLiteral("タイトルを直しました（bin_id=%1。タイムラインに置いた分も変わります）").arg(binId));
}

/** title_add と title_edit が共通で持つ見た目の引数 */
QMap<QString, QJsonObject> styleProps()
{
    QMap<QString, QJsonObject> m;
    m.insert(QStringLiteral("subtext"), Schema::str(QStringLiteral("2 行目の小さな文字（lower_third だけ）")));
    m.insert(QStringLiteral("style"), Schema::enumStr({QStringLiteral("lower_third"), QStringLiteral("center_big"), QStringLiteral("caption_band")},
                                                      QStringLiteral("見た目の型。省略は lower_third")));
    m.insert(QStringLiteral("font"), Schema::str(QStringLiteral("フォント名（省略は Noto Sans JP）")));
    m.insert(QStringLiteral("bold"), Schema::boolean(QStringLiteral("太字。省略は true")));
    m.insert(QStringLiteral("weight"), Schema::integer(QStringLiteral("太さ 1〜1000（400 標準・700 太字）。bold より優先")));
    m.insert(QStringLiteral("font_size"), Schema::integer(QStringLiteral("文字の大きさ（ピクセル）。省略はスタイルの既定（画面の高さに比例）")));
    m.insert(QStringLiteral("italic"), Schema::boolean(QStringLiteral("斜体")));
    m.insert(QStringLiteral("underline"), Schema::boolean(QStringLiteral("下線")));
    m.insert(QStringLiteral("letter_spacing"), Schema::integer(QStringLiteral("字間（ピクセル）")));
    m.insert(QStringLiteral("color"),
             Schema::str(QStringLiteral(
                 "文字の色。\"#rrggbb\"・\"#aarrggbb\"・色名。\"default\" でスタイルの既定の色へ戻す（outline_color・shadow_color・band_color も同じ）")));
    m.insert(QStringLiteral("outline_color"), Schema::str(QStringLiteral("縁取りの色")));
    m.insert(QStringLiteral("outline_width"), Schema::num(QStringLiteral("縁取りの太さ（0 でなし）")));
    m.insert(QStringLiteral("shadow"), Schema::boolean(QStringLiteral("影をつける")));
    m.insert(QStringLiteral("shadow_color"), Schema::str(QStringLiteral("影の色（不透明度つき \"#aarrggbb\" 可）")));
    m.insert(QStringLiteral("shadow_blur"), Schema::integer(QStringLiteral("影のぼかし")));
    m.insert(QStringLiteral("shadow_x"), Schema::integer(QStringLiteral("影の横のずれ")));
    m.insert(QStringLiteral("shadow_y"), Schema::integer(QStringLiteral("影の縦のずれ")));
    m.insert(QStringLiteral("band"), Schema::boolean(QStringLiteral("文字の後ろの帯をつける")));
    m.insert(QStringLiteral("band_color"), Schema::str(QStringLiteral("帯の色（不透明度つき \"#aarrggbb\" 可）")));
    m.insert(QStringLiteral("align"), Schema::enumStr({QStringLiteral("left"), QStringLiteral("center"), QStringLiteral("right")}, QStringLiteral("揃え")));
    m.insert(QStringLiteral("x"), Schema::any(QStringLiteral("文字の左上の x 座標（ピクセル。画面の左上が 0,0）か、\"center\"。\"center\" "
                                                             "は、縁取り・影を含む文字の外接矩形の中心が画面の中心に来るように置く。省略はスタイルの既定")));
    m.insert(QStringLiteral("y"),
             Schema::any(QStringLiteral("文字の左上の y 座標（ピクセル）か、\"center\"（x の \"center\" と同じく、外接矩形の中心を画面の中心に置く）")));
    m.insert(QStringLiteral("rotation"), Schema::num(QStringLiteral("文字の回転（度。文字の中心回り。時計回りが正）")));
    m.insert(QStringLiteral("gradient"),
             Schema::object({{QStringLiteral("from"), Schema::str(QStringLiteral("開始の色"))},
                             {QStringLiteral("to"), Schema::str(QStringLiteral("終了の色"))},
                             {QStringLiteral("from_pos"), Schema::num(QStringLiteral("開始の位置（%）。省略は 0"))},
                             {QStringLiteral("to_pos"), Schema::num(QStringLiteral("終了の位置（%）。省略は 100"))},
                             {QStringLiteral("angle"), Schema::num(QStringLiteral("向き（度）。0 で左から右、90 で上から下。省略は 90"))}},
                            {}, QStringLiteral("文字の色をグラデーションにする（color より優先）。false で外す")));
    m.insert(QStringLiteral("typewriter"),
             Schema::object({{QStringLiteral("step"), Schema::integer(QStringLiteral("1 文字（単語・行）を出す間隔のフレーム数。省略は 2"))},
                             {QStringLiteral("mode"), Schema::enumStr({QStringLiteral("char"), QStringLiteral("word"), QStringLiteral("line")},
                                                                      QStringLiteral("出す単位。省略は char"))},
                             {QStringLiteral("sigma"), Schema::integer(QStringLiteral("出す間隔のばらつき。省略は 0"))},
                             {QStringLiteral("seed"), Schema::integer(QStringLiteral("ばらつきの乱数の種。省略は 0"))}},
                            {}, QStringLiteral("タイプライター（文字が 1 つずつ現れる）。false で外す")));
    m.insert(QStringLiteral("items"),
             Schema::array(Schema::object({{QStringLiteral("type"),
                                            Schema::enumStr({QStringLiteral("rect"), QStringLiteral("ellipse"), QStringLiteral("image"), QStringLiteral("svg")},
                                                            QStringLiteral("rect=四角（radius で角丸）・ellipse=楕円・image=画像・svg=SVG"))},
                                           {QStringLiteral("x"), Schema::num(QStringLiteral("左上の x（ピクセル）"))},
                                           {QStringLiteral("y"), Schema::num(QStringLiteral("左上の y（ピクセル）"))},
                                           {QStringLiteral("w"), Schema::num(QStringLiteral("幅（ピクセル）。image・svg は画像をこの大きさに合わせる"))},
                                           {QStringLiteral("h"), Schema::num(QStringLiteral("高さ（ピクセル）"))},
                                           {QStringLiteral("color"), Schema::str(QStringLiteral("塗りの色"))},
                                           {QStringLiteral("outline_color"), Schema::str(QStringLiteral("枠線の色。省略は枠線なし"))},
                                           {QStringLiteral("outline_width"), Schema::num(QStringLiteral("枠線の太さ"))},
                                           {QStringLiteral("radius"), Schema::num(QStringLiteral("角丸の半径（rect）"))},
                                           {QStringLiteral("rotation"), Schema::num(QStringLiteral("回転（度。中心回り）"))},
                                           {QStringLiteral("url"), Schema::str(QStringLiteral("image・svg のファイルの絶対パス"))},
                                           {QStringLiteral("gradient"), Schema::any(QStringLiteral("塗りのグラデーション。文字の gradient と同じ形"))}}),
                           QStringLiteral("文字のほかに置く図形・画像。文字より下に、並べた順に重なる")));
    m.insert(QStringLiteral("animation"),
             Schema::any(QStringLiteral("表示中の動き。none / zoom_in / zoom_out / pan_left / pan_right / pan_up / pan_down、または "
                                        "{start:{x,y,w,h}, end:{x,y,w,h}}（画面のピクセルで、見せる範囲の最初と最後。範囲を変えるとその間を動く）")));
    m.insert(
        QStringLiteral("template"),
        Schema::str(QStringLiteral("テンプレートの名前か絶対パス（kdenlivetitle）。文字の %s を texts で順に置き換える。一覧は title_edit の list_templates")));
    m.insert(QStringLiteral("texts"),
             Schema::array(Schema::str(QStringLiteral("文字")),
                           QStringLiteral("template の %s に順に入れる文字。title_edit では今の文字を順に置き換える（null は変えない）")));
    return m;
}

} // namespace

void registerTitleTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("title_add");
        d.description = QStringLiteral(
            "文字（タイトル・字幕風の文字・テロップ）を作ってタイムラインへ置く。style は lower_third（左下の名前・見出し。subtext で 2 行目）・"
            "center_big（画面中央の大きな文字）・caption_band（下の帯に中央揃え）。日本語の既定フォントは Noto Sans JP の太字（無ければ Yu Gothic UI）。"
            "色・大きさ・フォント・縁取り・影・位置・回転・グラデーション・タイプライターは個別に指定できる。items で図形や画像を重ね、animation で動かし、"
            "template でテンプレートから作れる");
        QJsonObject props{{QStringLiteral("text"), Schema::str(QStringLiteral("表示する文字。改行は \\n。template を使う時は省略可"))},
                          {QStringLiteral("track_id"), Schema::integer(QStringLiteral("置く映像トラックの track_id"))},
                          {QStringLiteral("position"), Schema::num(QStringLiteral("置く位置（秒）。position_frame でフレーム指定も可"))},
                          {QStringLiteral("duration"), Schema::num(QStringLiteral("表示する長さ（秒）。省略は 5 秒。duration_frame も可"))},
                          {QStringLiteral("name"), Schema::str(QStringLiteral("ビンでの名前（省略は文字の先頭）"))}};
        const auto extra = styleProps();
        for (auto it = extra.constBegin(); it != extra.constEnd(); ++it) {
            props.insert(it.key(), it.value());
        }
        d.inputSchema = Schema::object(props, {QStringLiteral("track_id"), QStringLiteral("position")});
        d.edits = true;
        d.needsProject = true; // プロジェクトが無い・読み込み中は、タイムラインを触る前に NO_PROJECT / BUSY で返す
        d.undoTitle = QStringLiteral("タイトルを追加");
        d.sync = titleAdd;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("title_edit");
        d.description =
            QStringLiteral("置いたタイトルを直す。bin_id か clip_id で指す（同じタイトルを使うクリップがすべて変わる）。text・色などの見た目を指定すると、"
                           "title_add と同じ引数で作り直す。指定した項目だけが変わり、指定しなかった項目（style・帯・色・影・位置など）は今の値のまま。"
                           "既定へ戻すには、色は \"default\"、グラデーションは false、動きは \"none\"、図形は空の配列を渡す。"
                           "title_add で作った後に Kdenlive のタイトラーで直したタイトルと、template から作ったタイトルは、作った時の値が残っていないので、"
                           "見た目は既定から作り直す（文字は引き継ぐ）。texts "
                           "だけを渡すと、見た目を変えずに文字を順に置き換える。title_add・title_edit は、文字の外接矩形 bounds "
                           "{x,y,w,h}（縁取り・影を含む。画面のピクセル）を返す。"
                           "何も指定しないと今の文字と長さを返す。list_templates=true でテンプレートの一覧を返す");
        QJsonObject props{{QStringLiteral("bin_id"), Schema::str(QStringLiteral("タイトルの bin_id"))},
                          {QStringLiteral("clip_id"), Schema::integer(QStringLiteral("タイムラインのタイトルのクリップ。bin_id の代わり"))},
                          {QStringLiteral("text"), Schema::str(QStringLiteral("新しい文字（見た目の引数のどれかを指定すると作り直す。省略は今の文字のまま）"))},
                          {QStringLiteral("duration"), Schema::num(QStringLiteral("新しい長さ（秒）。duration_frame も可"))},
                          {QStringLiteral("name"), Schema::str(QStringLiteral("ビンでの名前"))},
                          {QStringLiteral("list_templates"), Schema::boolean(QStringLiteral("true でテンプレートの一覧を返す（ほかの引数は要らない）"))}};
        const auto extra = styleProps();
        for (auto it = extra.constBegin(); it != extra.constEnd(); ++it) {
            props.insert(it.key(), it.value());
        }
        d.inputSchema = Schema::object(props);
        d.edits = true;
        d.needsProject = true;
        d.undoTitle = QStringLiteral("タイトルを直す");
        d.sync = titleEdit;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
