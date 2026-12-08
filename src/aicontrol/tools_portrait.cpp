/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 立ち絵のツール: portrait_register と、tts_script の portraits: true が使う並べ方（buildPortraits）。
 *
 * 立ち絵は、キャラクターごとに映像トラックを 2 本使う。
 * - 下のトラック: 口を閉じた絵（closed）を、台本の全長に 1 つのクリップで置く
 * - 上のトラック: 口を開ける間だけ、母音ごとの絵（a i u e o。無ければ open）のクリップを重ねる。目パチ（blink）も同じトラック
 * 口・目の絵は、差分の PNG を切り替えるだけ（コードで絵を描かない）。
 * 位置・大きさ・跳ねる動きは、クリップの Transform（qtblend）の rect のキーフレームで付ける。
 */

#include "ttscommon.h"

#include "assets/model/assetcommand.hpp"
#include "assets/model/assetparametermodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace AiControl {

namespace {

const QString PortraitProperty = QStringLiteral("aicontrol:portraits");

const QStringList &partNames()
{
    static const QStringList names = {QStringLiteral("closed"), QStringLiteral("open"), QStringLiteral("a"), QStringLiteral("i"),
                                      QStringLiteral("u"),      QStringLiteral("e"),    QStringLiteral("o"), QStringLiteral("blink")};
    return names;
}

QJsonObject specToJson(const PortraitSpec &s)
{
    QJsonObject parts;
    for (auto it = s.parts.constBegin(); it != s.parts.constEnd(); ++it) {
        parts.insert(it.key(), it.value());
    }
    QJsonObject o;
    o.insert(QStringLiteral("name"), s.name);
    o.insert(QStringLiteral("position"), s.side);
    o.insert(QStringLiteral("height_ratio"), s.heightRatio);
    o.insert(QStringLiteral("width"), s.width);
    o.insert(QStringLiteral("height"), s.height);
    o.insert(QStringLiteral("parts"), parts);
    return o;
}

PortraitSpec specFromJson(const QString &name, const QJsonObject &o)
{
    PortraitSpec s;
    s.name = name;
    s.side = o.value(QStringLiteral("position")).toString(QStringLiteral("left"));
    s.heightRatio = o.value(QStringLiteral("height_ratio")).toDouble(0.4);
    s.width = o.value(QStringLiteral("width")).toInt();
    s.height = o.value(QStringLiteral("height")).toInt();
    const QJsonObject parts = o.value(QStringLiteral("parts")).toObject();
    for (auto it = parts.begin(); it != parts.end(); ++it) {
        s.parts.insert(it.key(), it.value().toString());
    }
    return s;
}

QJsonObject loadRaw()
{
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc) {
        return QJsonObject();
    }
    return QJsonDocument::fromJson(doc->getDocumentProperty(PortraitProperty).toUtf8()).object();
}

// ---- portrait_register ----

ToolResult portraitRegister(const QJsonObject &args)
{
    const QString name = argString(args, QStringLiteral("name")).trimmed();
    if (name.isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("name（キャラクター名。話者のキャラクター名と同じ。例: ずんだもん）を指定してください"));
    }
    PortraitSpec spec;
    spec.name = name;
    spec.side = argString(args, QStringLiteral("position"));
    if (spec.side.isEmpty()) {
        spec.side = QStringLiteral("left");
    }
    if (spec.side != QLatin1String("left") && spec.side != QLatin1String("right")) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("position は \"left\"（左下）か \"right\"（右下）にしてください"));
    }
    spec.heightRatio = args.value(QStringLiteral("height_ratio")).isDouble() ? args.value(QStringLiteral("height_ratio")).toDouble() : 0.4;
    if (spec.heightRatio <= 0.05 || spec.heightRatio > 1.0) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("height_ratio（画面の高さに対する割合）は 0.05 より大きく 1 以下にしてください。例: 0.4"));
    }
    // dir（差分の PNG が入ったフォルダ。closed.png・open.png・a.png … blink.png）と、差分ごとのパスの両方を受ける
    const QString dir = argString(args, QStringLiteral("dir"));
    if (!dir.isEmpty() && !QFileInfo(dir).isDir()) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("dir のフォルダがありません: %1").arg(dir));
    }
    for (const QString &part : partNames()) {
        QString path = argString(args, part);
        if (path.isEmpty() && !dir.isEmpty()) {
            const QString candidate = QFileInfo(dir).absoluteFilePath() + QLatin1Char('/') + part + QStringLiteral(".png");
            if (QFileInfo::exists(candidate)) {
                path = candidate;
            }
        }
        if (path.isEmpty()) {
            continue;
        }
        const QFileInfo info(path);
        if (!info.isAbsolute() || !info.isFile()) {
            return ToolResult::fail(Code::NotFound, QStringLiteral("%1 の画像がありません（絶対パスで指定してください）: %2").arg(part, path));
        }
        QImageReader reader(info.absoluteFilePath());
        const QSize size = reader.size();
        if (!size.isValid()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("%1 の画像を読めません（PNG などの画像にしてください）: %2").arg(part, path));
        }
        if (spec.width == 0) {
            spec.width = size.width();
            spec.height = size.height();
        } else if (size.width() != spec.width || size.height() != spec.height) {
            return ToolResult::fail(
                Code::BadArgument,
                QStringLiteral("差分の画像の大きさがそろっていません（%1 は %2x%3、ほかは %4x%5）。全差分を同じ大きさ・同じ位置合わせにしてください")
                    .arg(part)
                    .arg(size.width())
                    .arg(size.height())
                    .arg(spec.width)
                    .arg(spec.height));
        }
        spec.parts.insert(part, info.absoluteFilePath());
    }
    if (!spec.parts.contains(QStringLiteral("closed")) || !spec.parts.contains(QStringLiteral("open"))) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("closed（口を閉じた絵）と open（口を開けた絵）は必須です。dir に closed.png と open.png を置くか、"
                                               "closed・open にパスを指定してください。a i u e o（母音ごとの口）と blink（目パチ）は任意です"));
    }
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc) {
        return ToolResult::fail(Code::NoProject, QStringLiteral("プロジェクトが開かれていません"));
    }
    const QString before = doc->getDocumentProperty(PortraitProperty);
    QJsonObject all = QJsonDocument::fromJson(before.toUtf8()).object();
    const bool replaced = all.contains(name);
    all.insert(name, specToJson(spec));
    const QString after = QString::fromUtf8(QJsonDocument(all).toJson(QJsonDocument::Compact));
    Fun redo = [after]() {
        if (KdenliveDoc *d = pCore->currentDoc()) {
            d->setDocumentProperty(PortraitProperty, after);
        }
        return true;
    };
    Fun undo = [before]() {
        if (KdenliveDoc *d = pCore->currentDoc()) {
            d->setDocumentProperty(PortraitProperty, before);
        }
        return true;
    };
    redo();
    pCore->pushUndo(undo, redo, QStringLiteral("立ち絵を登録"));

    QJsonObject data = specToJson(spec);
    data.insert(QStringLiteral("replaced"), replaced);
    data.insert(QStringLiteral("has_vowel_mouths"), spec.parts.contains(QStringLiteral("a")) && spec.parts.contains(QStringLiteral("i")) &&
                                                        spec.parts.contains(QStringLiteral("u")) && spec.parts.contains(QStringLiteral("e")) &&
                                                        spec.parts.contains(QStringLiteral("o")));
    data.insert(QStringLiteral("has_blink"), spec.parts.contains(QStringLiteral("blink")));
    return ToolResult::ok(data, QStringLiteral("立ち絵「%1」を登録しました").arg(name));
}

// ---- 並べる部品 ----

struct Interval
{
    int start{0};
    int end{0}; // 含まない
    QString part;
};

/** 跳ねる動き。話し始めの s フレームで 0 → 上へ height → 0（長さ length フレーム、上がるのは up フレーム） */
struct Bounce
{
    std::vector<int> starts;
    int length{6};
    int up{2};
    int height{1};

    int offset(int t) const
    {
        for (int s : starts) {
            if (t < s || t >= s + length) {
                continue;
            }
            const int d = t - s;
            if (d <= up) {
                return -int(std::lround(double(height) * d / up));
            }
            return -int(std::lround(double(height) * (1.0 - double(d - up) / double(length - up))));
        }
        return 0;
    }
    /** [from, to) の中にある折れ曲がりのフレーム */
    std::vector<int> breakpoints(int from, int to) const
    {
        std::vector<int> out;
        for (int s : starts) {
            for (int p : {s, s + up, s + length}) {
                if (p > from && p < to) {
                    out.push_back(p);
                }
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }
};

struct Geometry
{
    int x{0};
    int y{0};
    int w{0};
    int h{0};
};

QString rectText(const Geometry &g, int yOffset)
{
    return QStringLiteral("%1 %2 %3 %4 1").arg(g.x).arg(g.y + yOffset).arg(g.w).arg(g.h);
}

/** クリップ（タイムライン上の [pos, pos+length)）の rect のキーフレームの文字列 */
QString rectKeyframes(const Geometry &g, const Bounce &bounce, int pos, int length, int sourceIn)
{
    QMap<int, int> points;
    points.insert(pos, bounce.offset(pos));
    for (int p : bounce.breakpoints(pos, pos + length)) {
        points.insert(p, bounce.offset(p));
    }
    if (length > 1) {
        points.insert(pos + length - 1, bounce.offset(pos + length - 1));
    }
    QStringList parts;
    for (auto it = points.constBegin(); it != points.constEnd(); ++it) {
        parts << QStringLiteral("%1=%2").arg(sourceIn + it.key() - pos).arg(rectText(g, it.value()));
    }
    return parts.join(QLatin1Char(';'));
}

std::shared_ptr<EffectItemModel> appendEffect(const std::shared_ptr<EffectStackModel> &stack, const QString &effectId)
{
    if (!stack) {
        return nullptr;
    }
    QSet<int> before;
    const int count = stack->rowCount();
    for (int i = 0; i < count; ++i) {
        if (auto item = stack->getEffectStackRow(i)) {
            before.insert(item->getId());
        }
    }
    if (!stack->appendEffect(effectId, false)) {
        return nullptr;
    }
    std::shared_ptr<EffectItemModel> added;
    const int after = stack->rowCount();
    for (int i = 0; i < after; ++i) {
        auto item = stack->getEffectStackRow(i);
        if (item && !before.contains(item->getId())) {
            added = std::dynamic_pointer_cast<EffectItemModel>(item);
        }
    }
    return added;
}

bool setParam(const std::shared_ptr<AssetParameterModel> &model, const QString &name, const QString &value)
{
    const QModelIndex ix = model->getParamIndexFromName(name);
    if (!ix.isValid()) {
        return false;
    }
    pCore->pushUndo(new AssetCommand(model, ix, value));
    return true;
}

/** 画像のクリップを置く。ビンの画像は 1 フレームで置いてから、右の端を伸ばして length にする（画像は長さに上限が無い） */
bool placeImage(const std::shared_ptr<TimelineItemModel> &tl, const QString &binId, int trackId, int pos, int length, int &clipId, QString &error)
{
    int id = -1;
    if (!tl->requestClipInsertion(QStringLiteral("%1/0/0").arg(binId), trackId, pos, id, true, true, false) || id < 0) {
        error =
            QStringLiteral(
                "立ち絵のクリップを置けませんでした（track_id=%1・位置 %2 フレーム）。トラックがロックされている、他のクリップと重なっている可能性があります")
                .arg(trackId)
                .arg(pos);
        return false;
    }
    if (length > 1 && tl->requestItemResize(id, length, true, true, -1, false) < 0) {
        error = QStringLiteral("立ち絵のクリップを %1 フレームに伸ばせませんでした（track_id=%2・位置 %3 フレーム）").arg(length).arg(trackId).arg(pos);
        return false;
    }
    clipId = id;
    return true;
}

bool setTransform(const std::shared_ptr<TimelineItemModel> &tl, int clipId, const QString &rect, QString &error)
{
    auto effect = appendEffect(tl->getClipEffectStackModel(clipId), QStringLiteral("qtblend"));
    if (!effect || !setParam(effect, QStringLiteral("rect"), rect)) {
        error = QStringLiteral("立ち絵に Transform（qtblend）のエフェクトを付けられませんでした（clip_id=%1）").arg(clipId);
        return false;
    }
    return true;
}

bool setBrightness(const std::shared_ptr<TimelineItemModel> &tl, int clipId, const QString &level, QString &error)
{
    auto effect = appendEffect(tl->getClipEffectStackModel(clipId), QStringLiteral("brightness"));
    if (!effect || !setParam(effect, QStringLiteral("level"), level)) {
        error = QStringLiteral("立ち絵に明るさ（brightness）のエフェクトを付けられませんでした（clip_id=%1）").arg(clipId);
        return false;
    }
    return true;
}

QString partForVowel(const PortraitSpec &spec, const QString &vowel)
{
    const QString v = vowel.toLower();
    if (spec.parts.contains(v) && v.size() == 1) {
        return v;
    }
    return QStringLiteral("open");
}

/** 1 行ぶんのモーラから、口を開ける区間（タイムラインのフレーム）を作る */
void mouthIntervals(const PlacedLine &line, const PortraitSpec &spec, double fps, std::vector<Interval> &out)
{
    std::vector<Interval> local;
    for (const Voicevox::Mora &m : line.timeline.moras) {
        if (m.closed) {
            continue;
        }
        Interval iv;
        iv.start = std::max(line.startFrame, line.startFrame + int(std::lround(m.start * fps)));
        iv.end = std::min(line.endFrame, line.startFrame + int(std::lround(m.end * fps)));
        iv.part = partForVowel(spec, m.vowel);
        if (iv.end > iv.start) {
            local.push_back(iv);
        }
    }
    std::sort(local.begin(), local.end(), [](const Interval &a, const Interval &b) { return a.start < b.start; });
    std::vector<Interval> merged;
    for (Interval iv : local) {
        if (!merged.empty()) {
            Interval &prev = merged.back();
            if (iv.start < prev.end) {
                iv.start = prev.end;
            }
            if (iv.end <= iv.start) {
                continue;
            }
            // 1 フレームだけの閉じは、口を開けたままにする（ちらつかせない）
            if (iv.start - prev.end < 2) {
                if (prev.part == iv.part) {
                    prev.end = iv.end;
                    continue;
                }
                prev.end = iv.start;
            }
        }
        merged.push_back(iv);
    }
    for (const Interval &iv : merged) {
        if (iv.end > iv.start) {
            out.push_back(iv);
        }
    }
}

struct CharacterPlan
{
    QString name;
    PortraitSpec spec;
    std::vector<const PlacedLine *> lines;
    Geometry geometry;
    int baseTrack{-1};
    int mouthTrack{-1};
};

} // namespace

QMap<QString, PortraitSpec> loadPortraits()
{
    QMap<QString, PortraitSpec> out;
    const QJsonObject raw = loadRaw();
    for (auto it = raw.begin(); it != raw.end(); ++it) {
        out.insert(it.key(), specFromJson(it.key(), it.value().toObject()));
    }
    return out;
}

QStringList portraitFiles(const PortraitSpec &spec)
{
    QStringList files;
    for (auto it = spec.parts.constBegin(); it != spec.parts.constEnd(); ++it) {
        files << it.value();
    }
    return files;
}

ToolResult buildPortraits(const QList<PlacedLine> &lines, const QMap<QString, QString> &binIds, const PortraitOptions &options, QJsonObject &info)
{
    auto tl = pCore->projectManager()->getTimeline();
    const double fps = pCore->getCurrentFps() > 0 ? pCore->getCurrentFps() : 25.0;
    const QSize frame = pCore->getCurrentFrameSize();
    if (lines.isEmpty() || !frame.isValid()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵を並べる行がありません"));
    }
    const QMap<QString, PortraitSpec> registered = loadPortraits();

    // キャラクターごとの行（登場の順）
    QList<CharacterPlan> plans;
    int start = lines.first().startFrame;
    int end = lines.first().endFrame;
    for (const PlacedLine &line : lines) {
        start = std::min(start, line.startFrame);
        end = std::max(end, line.endFrame);
        int index = -1;
        for (int i = 0; i < plans.size(); ++i) {
            if (plans[i].name == line.character) {
                index = i;
            }
        }
        if (index < 0) {
            if (!registered.contains(line.character)) {
                return ToolResult::fail(
                    Code::NotFound, QStringLiteral("キャラクター「%1」の立ち絵が登録されていません。portrait_register で登録してください").arg(line.character));
            }
            CharacterPlan plan;
            plan.name = line.character;
            plan.spec = registered.value(line.character);
            plans.append(plan);
            index = int(plans.size()) - 1;
        }
        plans[index].lines.push_back(&line);
    }
    const int total = end - start;
    if (total < 1) {
        return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵を置く範囲の長さが 0 です"));
    }

    const int bounceFrames = std::max(2, int(std::lround(options.bounceSeconds * fps)));
    Bounce bounceTemplate;
    bounceTemplate.length = bounceFrames;
    bounceTemplate.up = std::max(1, bounceFrames / 3);
    bounceTemplate.height = std::max(1, int(std::lround(options.bounceHeight * frame.height())));

    QJsonArray summary;
    for (CharacterPlan &plan : plans) {
        const PortraitSpec &spec = plan.spec;
        // 画像のパスから bin_id を引けること
        for (const QString &path : portraitFiles(spec)) {
            if (!binIds.contains(path)) {
                return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵の画像がビンにありません: %1").arg(path));
            }
        }
        // 位置と大きさ。画面の下端に、左右どちらかへ寄せる
        const int h = std::max(1, int(std::lround(spec.heightRatio * frame.height())));
        const int w = std::max(1, int(std::lround(double(spec.width) * h / std::max(1, spec.height))));
        const int margin = int(std::lround(frame.width() * 0.02));
        plan.geometry.w = w;
        plan.geometry.h = h;
        plan.geometry.y = frame.height() - h;
        plan.geometry.x = spec.side == QLatin1String("right") ? frame.width() - w - margin : margin;

        // トラック
        const QJsonObject given = options.trackMap.value(plan.name).toObject();
        if (given.value(QStringLiteral("base")).isDouble() && given.value(QStringLiteral("mouth")).isDouble()) {
            plan.baseTrack = given.value(QStringLiteral("base")).toInt(-1);
            plan.mouthTrack = given.value(QStringLiteral("mouth")).toInt(-1);
            for (int id : {plan.baseTrack, plan.mouthTrack}) {
                const auto all = tl->getAllTracksIds();
                if (all.find(id) == all.end() || tl->isAudioTrack(id)) {
                    return ToolResult::fail(Code::NotFound,
                                            QStringLiteral("portrait_tracks の track_id=%1 が映像トラックにありません。track_list で確かめてください").arg(id));
                }
            }
        } else {
            if (!tl->requestTrackInsertion(-1, plan.baseTrack, QStringLiteral("立ち絵 %1").arg(plan.name), false) || plan.baseTrack < 0 ||
                !tl->requestTrackInsertion(-1, plan.mouthTrack, QStringLiteral("口パク %1").arg(plan.name), false) || plan.mouthTrack < 0) {
                return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵のトラックを追加できませんでした"));
            }
        }

        Bounce bounce = bounceTemplate;
        for (const PlacedLine *line : plan.lines) {
            bounce.starts.push_back(line->startFrame);
        }
        std::sort(bounce.starts.begin(), bounce.starts.end());

        QString error;
        // 口を閉じた絵（全長）
        int baseClip = -1;
        if (!placeImage(tl, binIds.value(spec.parts.value(QStringLiteral("closed"))), plan.baseTrack, start, total, baseClip, error)) {
            return ToolResult::fail(Code::Failed, error);
        }
        const int baseIn = tl->getClipIn(baseClip);
        if (!setTransform(tl, baseClip, rectKeyframes(plan.geometry, bounce, start, total, baseIn), error)) {
            return ToolResult::fail(Code::Failed, error);
        }
        // 話していない間は暗くする（任意）。話している区間（行の音声の区間）の外が暗い
        std::vector<std::pair<int, int>> speaking;
        for (const PlacedLine *line : plan.lines) {
            speaking.push_back({line->startFrame, line->endFrame});
        }
        std::sort(speaking.begin(), speaking.end());
        auto isSpeaking = [&](int a, int b) {
            for (const auto &s : speaking) {
                if (a >= s.first && b <= s.second) {
                    return 1; // 話している間に収まる
                }
                if (a < s.second && b > s.first) {
                    return -1; // 境目をまたぐ
                }
            }
            return 0; // 話していない
        };
        const QString dimText = QString::number(options.dimLevel, 'g', 4);
        if (options.dimInactive) {
            QMap<int, QString> levels;
            levels.insert(start, dimText);
            for (const auto &s : speaking) {
                levels.insert(s.first, QStringLiteral("1"));
                if (s.second < start + total) {
                    levels.insert(s.second, dimText);
                }
            }
            // 全部のキーを離散（「|=」。次のキーまで値を保つ）にする。最初のキーだけ線形（「=」）だと、
            // 最初のキー（暗い）から最初の話し始め（明るい）までが線形に補間されて、話していない間にだんだん明るくなる
            QStringList parts;
            for (auto it = levels.constBegin(); it != levels.constEnd(); ++it) {
                parts << QStringLiteral("%1|=%2").arg(baseIn + it.key() - start).arg(it.value());
            }
            auto effect = appendEffect(tl->getClipEffectStackModel(baseClip), QStringLiteral("brightness"));
            if (!effect || !setParam(effect, QStringLiteral("level"), parts.join(QLatin1Char(';')))) {
                return ToolResult::fail(Code::Failed, QStringLiteral("立ち絵に明るさ（brightness）のエフェクトを付けられませんでした"));
            }
        }

        // 口パク（口を開ける間だけ重ねる）
        std::vector<Interval> mouths;
        for (const PlacedLine *line : plan.lines) {
            mouthIntervals(*line, spec, fps, mouths);
        }
        std::sort(mouths.begin(), mouths.end(), [](const Interval &a, const Interval &b) { return a.start < b.start; });
        int mouthClips = 0;
        for (const Interval &iv : mouths) {
            int clip = -1;
            if (!placeImage(tl, binIds.value(spec.parts.value(iv.part)), plan.mouthTrack, iv.start, iv.end - iv.start, clip, error)) {
                return ToolResult::fail(Code::Failed, error);
            }
            if (!setTransform(tl, clip, rectKeyframes(plan.geometry, bounce, iv.start, iv.end - iv.start, tl->getClipIn(clip)), error)) {
                return ToolResult::fail(Code::Failed, error);
            }
            ++mouthClips;
        }

        // 目パチ（口を閉じた絵で目を閉じた差分）。口パクのクリップと重ならない所に置く
        int blinkClips = 0;
        if (spec.parts.contains(QStringLiteral("blink")) && options.blinkInterval > 0.0 && options.blinkFrames > 0) {
            const QString blinkBin = binIds.value(spec.parts.value(QStringLiteral("blink")));
            double cursor = double(start) / fps + options.blinkInterval * 0.5;
            int index = 0;
            while (true) {
                int a = int(std::lround(cursor * fps));
                if (a + options.blinkFrames > start + total) {
                    break;
                }
                // 口パクのクリップと重なる時は、その後ろへ動かす（最大 3 回）
                for (int attempt = 0; attempt < 3; ++attempt) {
                    bool moved = false;
                    for (const Interval &iv : mouths) {
                        if (a < iv.end && a + options.blinkFrames > iv.start) {
                            a = iv.end;
                            moved = true;
                        }
                    }
                    if (!moved) {
                        break;
                    }
                }
                bool overlap = false;
                for (const Interval &iv : mouths) {
                    if (a < iv.end && a + options.blinkFrames > iv.start) {
                        overlap = true;
                    }
                }
                const int b = a + options.blinkFrames;
                const int speakingState = isSpeaking(a, b);
                if (!overlap && b <= start + total && (!options.dimInactive || speakingState >= 0)) {
                    int clip = -1;
                    if (!placeImage(tl, blinkBin, plan.mouthTrack, a, options.blinkFrames, clip, error)) {
                        return ToolResult::fail(Code::Failed, error);
                    }
                    if (!setTransform(tl, clip, rectKeyframes(plan.geometry, bounce, a, options.blinkFrames, tl->getClipIn(clip)), error)) {
                        return ToolResult::fail(Code::Failed, error);
                    }
                    if (options.dimInactive && speakingState == 0 && !setBrightness(tl, clip, dimText, error)) {
                        return ToolResult::fail(Code::Failed, error);
                    }
                    ++blinkClips;
                }
                // 間隔に少しばらつきを付ける（決まった並びで、毎回同じ結果になる）
                const double jitter = 0.75 + 0.5 * double((index * 7 + 3) % 11) / 10.0;
                cursor = double(std::max(a, int(std::lround(cursor * fps)))) / fps + options.blinkInterval * jitter;
                ++index;
            }
        }

        QJsonObject s;
        s.insert(QStringLiteral("character"), plan.name);
        s.insert(QStringLiteral("position"), spec.side);
        s.insert(QStringLiteral("base_track_id"), plan.baseTrack);
        s.insert(QStringLiteral("mouth_track_id"), plan.mouthTrack);
        s.insert(QStringLiteral("base_clip_id"), baseClip);
        s.insert(QStringLiteral("mouth_clips"), mouthClips);
        s.insert(QStringLiteral("blink_clips"), blinkClips);
        s.insert(QStringLiteral("bounces"), int(bounce.starts.size()));
        s.insert(QStringLiteral("rect"), QStringLiteral("%1,%2 %3x%4").arg(plan.geometry.x).arg(plan.geometry.y).arg(plan.geometry.w).arg(plan.geometry.h));
        summary.append(s);
    }
    info.insert(QStringLiteral("portraits"), summary);
    info.insert(QStringLiteral("bounce_frames"), bounceTemplate.length);
    info.insert(QStringLiteral("bounce_height_px"), bounceTemplate.height);
    return ToolResult::ok(info);
}

void registerPortraitTools(ToolRegistry &registry)
{
    using namespace Schema;
    ToolDef d;
    d.name = QStringLiteral("portrait_register");
    d.description = QStringLiteral(
        "解説動画の立ち絵（キャラクターの差分の画像）をプロジェクトに登録する。登録しておくと、tts_script の portraits: true で、話者ごとに立ち絵を画面の"
        "下の左右へ置き、話している間は口パク・話し始めに跳ねさせ、目パチを付ける。差分は、closed（口を閉じた絵）と open（口を開けた絵）が必須で、"
        "a i u e o（母音ごとの口）と blink（口を閉じて目を閉じた絵）は任意。全差分は同じ大きさ・同じ位置合わせの透過 PNG にする。素材は "
        "video-assets/characters/ に"
        "ある。dir にフォルダを渡すと、closed.png・open.png・a.png … blink.png を拾う");
    d.inputSchema = object(
        {{QStringLiteral("name"), str(QStringLiteral("キャラクター名（話者のキャラクター名と同じ。例: ずんだもん・四国めたん）"))},
         {QStringLiteral("dir"), str(QStringLiteral("差分の PNG が入ったフォルダ（絶対パス）。個別のパスを渡した差分はそちらが優先"))},
         {QStringLiteral("closed"), str(QStringLiteral("口を閉じた絵（絶対パス）"))},
         {QStringLiteral("open"), str(QStringLiteral("口を開けた絵（母音ごとの絵が無い時に使う）"))},
         {QStringLiteral("a"), str(QStringLiteral("「あ」の口"))},
         {QStringLiteral("i"), str(QStringLiteral("「い」の口"))},
         {QStringLiteral("u"), str(QStringLiteral("「う」の口"))},
         {QStringLiteral("e"), str(QStringLiteral("「え」の口"))},
         {QStringLiteral("o"), str(QStringLiteral("「お」の口"))},
         {QStringLiteral("blink"), str(QStringLiteral("口を閉じたまま目を閉じた絵（目パチ）"))},
         {QStringLiteral("position"), enumStr({QStringLiteral("left"), QStringLiteral("right")}, QStringLiteral("画面の下のどちらへ置くか。省略は left"))},
         {QStringLiteral("height_ratio"),
          num(QStringLiteral("立ち絵の高さ（画面の高さに対する割合）。省略は 0.4（仮の値。frame_export で字幕・図に被らないか確かめて決める）"))}},
        {QStringLiteral("name")});
    d.edits = true;
    d.undoTitle = QStringLiteral("立ち絵を登録");
    d.sync = portraitRegister;
    registry.add(std::move(d));
}

} // namespace AiControl
