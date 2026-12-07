/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * タイトルのツール: title_add（タイトルクリップを作ってタイムラインへ置く）
 */

#include "toolcore.h"

#include "timelinejson.h"
#include "titlexml.h"

#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QElapsedTimer>
#include <QEventLoop>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <memory>

namespace AiControl {

namespace {

bool hasKey(const QJsonObject &args, const QString &key)
{
    return args.contains(key) && !args.value(key).isNull();
}

/** 色の引数。"#rrggbb" か "#aarrggbb"（Qt の書式）か色名 */
bool readColor(const QJsonObject &args, const QString &key, QColor &out, ToolResult &fail)
{
    if (!hasKey(args, key)) {
        return true;
    }
    const QString text = args.value(key).toString();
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
    spec.text = argString(args, QStringLiteral("text"));
    if (spec.text.trimmed().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("text（表示する文字）を指定してください"));
    }
    spec.subtext = argString(args, QStringLiteral("subtext"));
    spec.style = argString(args, QStringLiteral("style"));
    if (spec.style.isEmpty()) {
        spec.style = QStringLiteral("lower_third");
    }
    const QSize frame = pCore->getCurrentFrameSize();
    spec.width = frame.width();
    spec.height = frame.height();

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

    // 見た目の指定
    spec.font = argString(args, QStringLiteral("font"));
    if (hasKey(args, QStringLiteral("weight"))) {
        spec.weight = std::clamp(argInt(args, QStringLiteral("weight"), 700), 1, 1000);
    } else if (hasKey(args, QStringLiteral("bold"))) {
        spec.weight = argBool(args, QStringLiteral("bold"), true) ? 700 : 400;
    }
    if (hasKey(args, QStringLiteral("font_size"))) {
        spec.fontSize = argInt(args, QStringLiteral("font_size"), -1);
        if (spec.fontSize < 4 || spec.fontSize > 2000) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("font_size は 4 から 2000（ピクセル）にしてください"));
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
    ToolResult fail;
    if (!readColor(args, QStringLiteral("color"), spec.color, fail) || !readColor(args, QStringLiteral("outline_color"), spec.outlineColor, fail) ||
        !readColor(args, QStringLiteral("shadow_color"), spec.shadowColor, fail) || !readColor(args, QStringLiteral("band_color"), spec.bandColor, fail)) {
        return fail;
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
    spec.align = argString(args, QStringLiteral("align"));
    if (hasKey(args, QStringLiteral("x"))) {
        spec.x = argInt(args, QStringLiteral("x"), 0);
    }
    if (hasKey(args, QStringLiteral("y"))) {
        spec.y = argInt(args, QStringLiteral("y"), 0);
    }

    QString error;
    QString usedFont;
    const QString xml = buildTitleXml(spec, frames, &usedFont, &error);
    if (xml.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, error);
    }

    QString name = argString(args, QStringLiteral("name"));
    if (name.isEmpty()) {
        const QString one = spec.text.simplified();
        name = one.size() > 12 ? one.left(12) + QStringLiteral("...") : one;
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
    auto bin = model->getClipByBinID(binId);
    if (!state->done || !bin || !bin->statusReady()) {
        return ToolResult::fail(Code::NotReady, QStringLiteral("タイトルのクリップの読み込みが 10 秒で終わりませんでした。もう一度呼んでください"));
    }

    int clipId = -1;
    if (!tl->requestClipInsertion(binId, trackId, position.frames, clipId, true, true, false) || clipId < 0) {
        return ToolResult::fail(
            Code::Failed, QStringLiteral("タイトルを置けませんでした。位置が他のクリップと重なっている、またはトラックがロックされている可能性があります"));
    }

    QJsonObject data;
    data.insert(QStringLiteral("bin_id"), binId);
    data.insert(QStringLiteral("clip_id"), clipId);
    data.insert(QStringLiteral("style"), spec.style);
    data.insert(QStringLiteral("font"), usedFont);
    data.insert(QStringLiteral("clip"), timelineClipJson(*tl, clipId));
    return ToolResult::ok(data, QStringLiteral("タイトルを置きました（clip_id=%1）").arg(clipId));
}

} // namespace

void registerTitleTools(ToolRegistry &registry)
{
    ToolDef d;
    d.name = QStringLiteral("title_add");
    d.description = QStringLiteral(
        "文字（タイトル・字幕風の文字・テロップ）を作ってタイムラインへ置く。style は lower_third（左下の名前・見出し。subtext で 2 行目）・"
        "center_big（画面中央の大きな文字）・caption_band（下の帯に中央揃え）。日本語の既定フォントは Noto Sans JP の太字（無ければ Yu Gothic UI）。"
        "色・大きさ・フォント・縁取り・影・位置は個別に上書きできる");
    d.inputSchema = Schema::object(
        {{QStringLiteral("text"), Schema::str(QStringLiteral("表示する文字。改行は \\n"))},
         {QStringLiteral("subtext"), Schema::str(QStringLiteral("2 行目の小さな文字（lower_third だけ）"))},
         {QStringLiteral("style"), Schema::enumStr({QStringLiteral("lower_third"), QStringLiteral("center_big"), QStringLiteral("caption_band")},
                                                   QStringLiteral("見た目の型。省略は lower_third"))},
         {QStringLiteral("track_id"), Schema::integer(QStringLiteral("置く映像トラックの track_id"))},
         {QStringLiteral("position"), Schema::num(QStringLiteral("置く位置（秒）。position_frame でフレーム指定も可"))},
         {QStringLiteral("duration"), Schema::num(QStringLiteral("表示する長さ（秒）。省略は 5 秒。duration_frame も可"))},
         {QStringLiteral("name"), Schema::str(QStringLiteral("ビンでの名前（省略は文字の先頭）"))},
         {QStringLiteral("font"), Schema::str(QStringLiteral("フォント名（省略は Noto Sans JP）"))},
         {QStringLiteral("bold"), Schema::boolean(QStringLiteral("太字。省略は true"))},
         {QStringLiteral("weight"), Schema::integer(QStringLiteral("太さ 1〜1000（400 標準・700 太字）。bold より優先"))},
         {QStringLiteral("font_size"), Schema::integer(QStringLiteral("文字の大きさ（ピクセル）。省略はスタイルの既定（画面の高さに比例）"))},
         {QStringLiteral("italic"), Schema::boolean(QStringLiteral("斜体"))},
         {QStringLiteral("underline"), Schema::boolean(QStringLiteral("下線"))},
         {QStringLiteral("letter_spacing"), Schema::integer(QStringLiteral("字間（ピクセル）"))},
         {QStringLiteral("color"), Schema::str(QStringLiteral("文字の色。\"#rrggbb\"・\"#aarrggbb\"・色名"))},
         {QStringLiteral("outline_color"), Schema::str(QStringLiteral("縁取りの色"))},
         {QStringLiteral("outline_width"), Schema::num(QStringLiteral("縁取りの太さ（0 でなし）"))},
         {QStringLiteral("shadow"), Schema::boolean(QStringLiteral("影をつける"))},
         {QStringLiteral("shadow_color"), Schema::str(QStringLiteral("影の色（不透明度つき \"#aarrggbb\" 可）"))},
         {QStringLiteral("shadow_blur"), Schema::integer(QStringLiteral("影のぼかし"))},
         {QStringLiteral("shadow_x"), Schema::integer(QStringLiteral("影の横のずれ"))},
         {QStringLiteral("shadow_y"), Schema::integer(QStringLiteral("影の縦のずれ"))},
         {QStringLiteral("band"), Schema::boolean(QStringLiteral("文字の後ろの帯をつける"))},
         {QStringLiteral("band_color"), Schema::str(QStringLiteral("帯の色（不透明度つき \"#aarrggbb\" 可）"))},
         {QStringLiteral("align"), Schema::enumStr({QStringLiteral("left"), QStringLiteral("center"), QStringLiteral("right")}, QStringLiteral("揃え"))},
         {QStringLiteral("x"), Schema::integer(QStringLiteral("文字の左上の x 座標（ピクセル。画面の左上が 0,0）。省略はスタイルの既定"))},
         {QStringLiteral("y"), Schema::integer(QStringLiteral("文字の左上の y 座標（ピクセル）"))}},
        {QStringLiteral("text"), QStringLiteral("track_id"), QStringLiteral("position")});
    d.edits = true;
    d.undoTitle = QStringLiteral("タイトルを追加");
    d.sync = titleAdd;
    registry.add(std::move(d));
}

} // namespace AiControl
