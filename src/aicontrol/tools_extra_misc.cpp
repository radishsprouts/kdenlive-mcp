/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * その他のツール: render_preset_save
 */

#include "toolhelpers.h"

#include "renderpresets/renderpresetmodel.hpp"
#include "renderpresets/renderpresetrepository.hpp"

#include <memory>

namespace AiControl {

namespace {

using namespace H;

/** 書き出しプリセットを保存する（画面の「プリセットの編集」と同じ保存先・同じ形式） */
ToolResult renderPresetSave(const QJsonObject &args)
{
    const QString name = argString(args, QStringLiteral("name")).simplified();
    const QString params = argString(args, QStringLiteral("params")).simplified();
    QString extension = argString(args, QStringLiteral("extension")).simplified();
    if (name.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("name（プリセット名）を指定してください"));
    }
    auto repo = RenderPresetRepository::get().get();
    QString baseParams = params;
    QString groupId = argString(args, QStringLiteral("group"));
    QString vBitrate = argString(args, QStringLiteral("default_video_bitrate"));
    QString vQuality = argString(args, QStringLiteral("default_video_quality"));
    QString aBitrate = argString(args, QStringLiteral("default_audio_bitrate"));
    QString aQuality = argString(args, QStringLiteral("default_audio_quality"));
    QString speeds = argString(args, QStringLiteral("speeds"));
    QString qualities;
    const QString basePreset = argString(args, QStringLiteral("base_preset"));
    if (!basePreset.isEmpty()) {
        if (!repo->presetExists(basePreset)) {
            return ToolResult::fail(Code::NotFound,
                                    QStringLiteral("base_preset=%1 のプリセットがありません。render_presets で名前を確かめてください").arg(basePreset));
        }
        auto &base = repo->getPreset(basePreset);
        if (baseParams.isEmpty()) {
            QStringList list;
            const RenderPresetParams p = base->params();
            for (auto it = p.cbegin(); it != p.cend(); ++it) {
                list << (it.value().isEmpty() ? it.key() : it.key() + QLatin1Char('=') + it.value());
            }
            baseParams = list.join(QLatin1Char(' '));
        }
        if (extension.isEmpty()) {
            extension = base->extension();
        }
        if (vBitrate.isEmpty()) {
            vBitrate = base->defaultVBitrate();
        }
        if (vQuality.isEmpty()) {
            vQuality = base->defaultVQuality();
        }
        if (aBitrate.isEmpty()) {
            aBitrate = base->defaultABitrate();
        }
        if (aQuality.isEmpty()) {
            aQuality = base->defaultAQuality();
        }
        if (speeds.isEmpty()) {
            speeds = base->speeds().join(QLatin1Char(';'));
        }
        qualities = base->videoQualities().join(QLatin1Char(','));
    }
    if (baseParams.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("params（例: \"f=mp4 vcodec=libx264 acodec=aac crf=23\"）か base_preset を指定してください"));
    }
    if (extension.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("extension（出力の拡張子。例: mp4）を指定してください"));
    }
    if (groupId.isEmpty()) {
        groupId = QStringLiteral("custom");
    }
    const bool exists = repo->presetExists(name);
    const bool overwrite = argBool(args, QStringLiteral("overwrite"), false);
    if (exists && !overwrite) {
        return ToolResult::fail(Code::Failed, QStringLiteral("プリセット「%1」は既にあります。上書きするなら overwrite=true を付けてください").arg(name));
    }
    if (exists && !repo->getPreset(name)->editable()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("プリセット「%1」は組み込みで、上書きできません。別の名前で保存してください").arg(name));
    }
    auto preset = std::make_unique<RenderPresetModel>(
        name, groupId, baseParams, extension, vBitrate.isEmpty() ? QStringLiteral("0") : vBitrate, vQuality.isEmpty() ? QStringLiteral("0") : vQuality,
        qualities, aBitrate.isEmpty() ? QStringLiteral("0") : aBitrate, aQuality.isEmpty() ? QStringLiteral("0") : aQuality, speeds, false);
    if (!preset->isValid()) {
        QJsonObject extra;
        extra.insert(QStringLiteral("error"), preset->error());
        return ToolResult::fail(Code::BadArgument, QStringLiteral("プリセットとして使えない値が含まれています: %1").arg(preset->error()), extra);
    }
    const QString saved = repo->savePreset(preset.get(), exists);
    if (saved.isEmpty()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("プリセットを保存できませんでした"));
    }
    QJsonObject data;
    data.insert(QStringLiteral("name"), saved);
    data.insert(QStringLiteral("group"), groupId);
    data.insert(QStringLiteral("extension"), extension);
    data.insert(QStringLiteral("params"), baseParams);
    data.insert(QStringLiteral("overwritten"), exists);
    return ToolResult::ok(data, QStringLiteral("プリセット「%1」を保存しました。render の preset に指定できます").arg(saved));
}

} // namespace

void registerExtraMiscTools(ToolRegistry &registry)
{
    ToolDef d;
    d.name = QStringLiteral("render_preset_save");
    d.description = QStringLiteral("書き出しのプリセットを自分用に保存する（保存先は画面の「プリセットの編集」と同じ）。params に ffmpeg 風の指定（f=mp4 "
                                   "vcodec=libx264 acodec=aac crf=23 など）を"
                                   "渡すか、base_preset の設定を引き継ぐ。既にある名前は overwrite=true "
                                   "の時だけ上書きし、組み込みのプリセットは上書きできない。保存後は render の preset に名前で指定できる");
    d.inputSchema =
        Schema::object({{QStringLiteral("name"), Schema::str(QStringLiteral("プリセット名"))},
                        {QStringLiteral("params"), Schema::str(QStringLiteral("書き出しの指定（空白区切りの key=value）。base_preset を使うなら省略可"))},
                        {QStringLiteral("extension"), Schema::str(QStringLiteral("出力の拡張子（mp4・mkv・mov など）。base_preset を使うなら省略可"))},
                        {QStringLiteral("base_preset"), Schema::str(QStringLiteral("設定を引き継ぐ既存のプリセット名（render_presets の name）"))},
                        {QStringLiteral("group"), Schema::str(QStringLiteral("分類（既定は custom）"))},
                        {QStringLiteral("default_video_bitrate"), Schema::str(QStringLiteral("映像ビットレートの初期値（kbps）"))},
                        {QStringLiteral("default_video_quality"), Schema::str(QStringLiteral("映像品質の初期値"))},
                        {QStringLiteral("default_audio_bitrate"), Schema::str(QStringLiteral("音声ビットレートの初期値（kbps）"))},
                        {QStringLiteral("default_audio_quality"), Schema::str(QStringLiteral("音声品質の初期値"))},
                        {QStringLiteral("speeds"), Schema::str(QStringLiteral("速度の候補（; 区切り。例: preset=fast;preset=medium）"))},
                        {QStringLiteral("overwrite"), Schema::boolean(QStringLiteral("同じ名前を上書きする。省略は false"))}},
                       {QStringLiteral("name")});
    d.sync = renderPresetSave;
    registry.add(std::move(d));
}

} // namespace AiControl
