/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>

class TimelineItemModel;

namespace AiControl {

/**
 * 開いているタイムラインの状態を JSON にする（timeline_state の中身）。
 * トラック（上から順）・クリップ・合成・ミックス・エフェクト・字幕・ガイド・長さ・fps を含む。読むだけで、何も変えない。
 */
QJsonObject timelineStateJson(TimelineItemModel &timeline);

/** クリップ 1 つの JSON（timeline_state の clips の要素と同じ形） */
QJsonObject timelineClipJson(TimelineItemModel &timeline, int clipId);

/** トラック 1 つの概要（clips は含まない） */
QJsonObject timelineTrackJson(TimelineItemModel &timeline, int trackId);

} // namespace AiControl
