/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "timelinejson.h"

#include "toolcore.h"

#include "bin/model/markerlistmodel.hpp"
#include "bin/model/subtitlemodel.hpp"
#include "core.h"
#include "definitions.h"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QJsonArray>
#include <algorithm>
#include <cmath>
#include <vector>

namespace AiControl {

namespace {

double round3(double v)
{
    return std::round(v * 1000.0) / 1000.0;
}

QJsonArray effectsJson(const std::shared_ptr<EffectStackModel> &stack)
{
    QJsonArray effects;
    if (!stack) {
        return effects;
    }
    const int count = stack->rowCount();
    for (int i = 0; i < count; ++i) {
        auto item = stack->getEffectStackRow(i);
        auto effect = std::dynamic_pointer_cast<EffectItemModel>(item);
        if (!effect) {
            continue;
        }
        QJsonObject e;
        e.insert(QStringLiteral("index"), i);
        e.insert(QStringLiteral("effect_id"), effect->getAssetId());
        e.insert(QStringLiteral("active"), effect->isActive());
        effects.append(e);
    }
    return effects;
}

} // namespace

QJsonObject timelineClipJson(TimelineItemModel &timeline, int clipId)
{
    QJsonObject c;
    c.insert(QStringLiteral("clip_id"), clipId);
    c.insert(QStringLiteral("bin_id"), timeline.getClipBinId(clipId));
    c.insert(QStringLiteral("name"), timeline.getClipName(clipId));
    c.insert(QStringLiteral("track_id"), timeline.getClipTrackId(clipId));
    const int position = timeline.getClipPosition(clipId);
    const int length = timeline.getClipPlaytime(clipId);
    putTime(c, QStringLiteral("position"), position);
    putTime(c, QStringLiteral("duration"), length);
    putTime(c, QStringLiteral("end"), position + length);
    const auto inOut = timeline.getClipInOut(clipId);
    putTime(c, QStringLiteral("source_in"), inOut.first);
    putTime(c, QStringLiteral("source_out"), inOut.second + 1);
    c.insert(QStringLiteral("speed"), round3(timeline.getClipSpeed(clipId)));
    QString state = QStringLiteral("both");
    switch (timeline.getClipState(clipId).first) {
    case PlaylistState::VideoOnly:
        state = QStringLiteral("video");
        break;
    case PlaylistState::AudioOnly:
        state = QStringLiteral("audio");
        break;
    default:
        break;
    }
    c.insert(QStringLiteral("state"), state);
    const std::unordered_set<int> group = timeline.getGroupElements(clipId);
    if (group.size() > 1) {
        QJsonArray others;
        std::vector<int> sorted(group.begin(), group.end());
        std::sort(sorted.begin(), sorted.end());
        for (int id : sorted) {
            if (id != clipId) {
                others.append(id);
            }
        }
        c.insert(QStringLiteral("grouped_with"), others);
    }
    const int mix = timeline.getMixDuration(clipId);
    if (mix > 0) {
        putTime(c, QStringLiteral("mix_duration"), mix);
    }
    const QJsonArray effects = effectsJson(timeline.getClipEffectStackModel(clipId));
    if (!effects.isEmpty()) {
        c.insert(QStringLiteral("effects"), effects);
    }
    return c;
}

QJsonObject timelineTrackJson(TimelineItemModel &timeline, int trackId)
{
    QJsonObject t;
    t.insert(QStringLiteral("track_id"), trackId);
    const bool subtitle = timeline.isSubtitleTrack(trackId);
    const bool audio = timeline.isAudioTrack(trackId);
    t.insert(QStringLiteral("type"), subtitle ? QStringLiteral("subtitle") : (audio ? QStringLiteral("audio") : QStringLiteral("video")));
    t.insert(QStringLiteral("name"), timeline.getTrackProperty(trackId, QStringLiteral("kdenlive:track_name")).toString());
    t.insert(QStringLiteral("locked"), timeline.getTrackProperty(trackId, QStringLiteral("kdenlive:locked_track")).toInt() != 0);
    // 映像・音声ともに止めた状態（hide=3）を、AI からは「無効」として見せる
    t.insert(QStringLiteral("disabled"), timeline.getTrackProperty(trackId, QStringLiteral("hide")).toInt() == 3);
    t.insert(QStringLiteral("position"), timeline.getTrackPosition(trackId));
    return t;
}

QJsonObject timelineStateJson(TimelineItemModel &timeline)
{
    const double fps = pCore->getCurrentFps();
    QJsonObject state;
    state.insert(QStringLiteral("fps"), round3(fps));
    putTime(state, QStringLiteral("duration"), timeline.duration());

    // 上のトラックから順に並べる（画面の見た目と同じ）
    std::vector<int> trackIds;
    const int trackCount = timeline.getTracksCount();
    for (int pos = 0; pos < trackCount; ++pos) {
        trackIds.push_back(timeline.getTrackIndexFromPosition(pos));
    }
    std::reverse(trackIds.begin(), trackIds.end());

    QJsonArray tracks;
    for (int trackId : trackIds) {
        QJsonObject t = timelineTrackJson(timeline, trackId);
        if (t.value(QStringLiteral("type")).toString() == QLatin1String("subtitle")) {
            continue;
        }
        std::vector<int> clipIds;
        std::vector<int> compositionIds;
        for (int id : timeline.getItemsInRange(trackId, 0, -1, true)) {
            if (timeline.isClip(id)) {
                clipIds.push_back(id);
            } else if (timeline.isComposition(id)) {
                compositionIds.push_back(id);
            }
        }
        std::sort(clipIds.begin(), clipIds.end(), [&](int a, int b) { return timeline.getClipPosition(a) < timeline.getClipPosition(b); });
        QJsonArray clips;
        for (int id : clipIds) {
            clips.append(timelineClipJson(timeline, id));
        }
        t.insert(QStringLiteral("clips"), clips);
        if (!compositionIds.empty()) {
            std::sort(compositionIds.begin(), compositionIds.end(),
                      [&](int a, int b) { return timeline.getCompositionPosition(a) < timeline.getCompositionPosition(b); });
            QJsonArray compositions;
            for (int id : compositionIds) {
                QJsonObject c;
                c.insert(QStringLiteral("composition_id"), id);
                if (auto model = timeline.getCompositionParameterModel(id)) {
                    c.insert(QStringLiteral("type"), model->getAssetId());
                }
                const int position = timeline.getCompositionPosition(id);
                const int length = timeline.getCompositionPlaytime(id);
                putTime(c, QStringLiteral("position"), position);
                putTime(c, QStringLiteral("duration"), length);
                compositions.append(c);
            }
            t.insert(QStringLiteral("compositions"), compositions);
        }
        tracks.append(t);
    }
    state.insert(QStringLiteral("tracks"), tracks);

    QJsonArray guides;
    if (auto model = timeline.getGuideModel()) {
        const QList<CommentedTime> markers = model->getAllMarkers();
        for (const CommentedTime &m : markers) {
            QJsonObject g;
            putTime(g, QStringLiteral("position"), m.time().frames(fps));
            g.insert(QStringLiteral("comment"), m.comment());
            g.insert(QStringLiteral("category"), m.markerType());
            if (m.hasRange()) {
                putTime(g, QStringLiteral("duration"), m.duration().frames(fps));
            }
            guides.append(g);
        }
    }
    state.insert(QStringLiteral("guides"), guides);

    QJsonArray subtitles;
    if (auto model = timeline.getSubtitleModel()) {
        const auto all = model->getAllSubtitles();
        for (const auto &entry : all) {
            QJsonObject s;
            putTime(s, QStringLiteral("position"), entry.first.second.frames(fps));
            putTime(s, QStringLiteral("end"), entry.second.endTime().frames(fps));
            s.insert(QStringLiteral("layer"), entry.first.first);
            s.insert(QStringLiteral("text"), entry.second.text());
            subtitles.append(s);
        }
    }
    state.insert(QStringLiteral("subtitles"), subtitles);
    return state;
}

} // namespace AiControl
