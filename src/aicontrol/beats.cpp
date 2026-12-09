/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "beats.h"

#include "toolhelpers.h"

#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"

#ifdef HAVE_AUBIO
#include <aubio/aubio.h>
#endif

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <map>

namespace AiControl {

namespace {
double round3(double v)
{
    return std::round(v * 1000.0) / 1000.0;
}
} // namespace

bool BeatDetector::available()
{
#ifdef HAVE_AUBIO
    return true;
#else
    return false;
#endif
}

BeatDetector::BeatDetector()
{
#ifdef HAVE_AUBIO
    auto *tempo = new_aubio_tempo("default", 1024, HopSize, SampleRate);
    if (tempo) {
        m_tempo = tempo;
        m_in = new_fvec(HopSize);
        m_out = new_fvec(2);
    }
#endif
}

BeatDetector::~BeatDetector()
{
#ifdef HAVE_AUBIO
    if (m_tempo) {
        del_aubio_tempo(static_cast<aubio_tempo_t *>(m_tempo));
    }
    if (m_in) {
        del_fvec(static_cast<fvec_t *>(m_in));
    }
    if (m_out) {
        del_fvec(static_cast<fvec_t *>(m_out));
    }
#endif
}

void BeatDetector::feed(const float *samples, int count)
{
#ifdef HAVE_AUBIO
    if (!m_tempo) {
        return;
    }
    m_pending.reserve(m_pending.size() + count);
    for (int i = 0; i < count; ++i) {
        m_pending.append(samples[i]);
    }
    auto *tempo = static_cast<aubio_tempo_t *>(m_tempo);
    auto *in = static_cast<fvec_t *>(m_in);
    auto *out = static_cast<fvec_t *>(m_out);
    int used = 0;
    while (m_pending.size() - used >= HopSize) {
        double sum = 0;
        for (int i = 0; i < HopSize; ++i) {
            const float v = m_pending.at(used + i);
            in->data[i] = v;
            sum += double(v) * double(v);
        }
        used += HopSize;
        aubio_tempo_do(tempo, in, out);
        m_energy.append(float(std::sqrt(sum / HopSize)));
        if (out->data[0] != 0.0f) {
            const double t = double(aubio_tempo_get_last_s(tempo));
            if (t >= 0 && (m_beats.isEmpty() || t > m_beats.last())) {
                m_beats.append(t);
            }
        }
        ++m_hops;
    }
    m_pending.remove(0, used);
#else
    Q_UNUSED(samples)
    Q_UNUSED(count)
#endif
}

void BeatDetector::finish()
{
#ifdef HAVE_AUBIO
    if (m_tempo) {
        m_bpm = double(aubio_tempo_get_bpm(static_cast<aubio_tempo_t *>(m_tempo)));
    }
#endif
    // aubio は小節の頭を出さない。4 拍子と仮定し、拍ごとの音の強さの平均が最も大きくなる並び（0〜3 拍目）を小節の頭にする
    m_downbeats.clear();
    if (m_beats.size() < 4) {
        return;
    }
    double best = -1;
    int bestPhase = 0;
    for (int phase = 0; phase < 4; ++phase) {
        double sum = 0;
        int n = 0;
        for (int i = phase; i < m_beats.size(); i += 4) {
            const int hop = int(m_beats.at(i) * SampleRate / HopSize);
            double peak = 0;
            for (int h = std::max(0, hop - 1); h <= hop + 2 && h < m_energy.size(); ++h) {
                peak = std::max(peak, double(m_energy.at(h)));
            }
            sum += peak;
            ++n;
        }
        const double mean = n > 0 ? sum / n : 0;
        if (mean > best) {
            best = mean;
            bestPhase = phase;
        }
    }
    for (int i = bestPhase; i < m_beats.size(); i += 4) {
        m_downbeats.append(m_beats.at(i));
    }
}

bool addBeatTimelineAlignment(QJsonObject &data, const QString &path, const QString &binId, QString &error)
{
    using namespace H;
    const auto tl = timeline();
    if (!tl || !pCore || !pCore->projectItemModel()) {
        error = QStringLiteral("プロジェクトが開かれていません（timeline: true はタイムラインのクリップの切れ目を使います）");
        return false;
    }
    // 音楽の素材（ビンのクリップ）を決める
    QSet<QString> musicBins;
    if (!binId.isEmpty()) {
        musicBins.insert(binId);
    } else {
        const QString want = QDir::fromNativeSeparators(QFileInfo(path).absoluteFilePath()).toLower();
        for (const QString &id : pCore->projectItemModel()->getAllClipIds()) {
            auto clip = pCore->projectItemModel()->getClipByBinID(id);
            if (clip && QDir::fromNativeSeparators(QFileInfo(clip->url()).absoluteFilePath()).toLower() == want) {
                musicBins.insert(id);
            }
        }
    }
    if (musicBins.isEmpty()) {
        error = QStringLiteral("この素材がプロジェクトのビンにありません（timeline: true には、ビンに入れた素材を bin_id か path で指定してください）: %1")
                    .arg(path);
        return false;
    }
    const double fps = pCore->getCurrentFps() > 0 ? pCore->getCurrentFps() : 25.0;
    struct MusicClip
    {
        int id;
        int position;
        int in;
        int out; // 含む
        double speed;
    };
    std::vector<MusicClip> music;
    std::vector<int> others;
    const int trackCount = tl->getTracksCount();
    for (int pos = 0; pos < trackCount; ++pos) {
        const int trackId = tl->getTrackIndexFromPosition(pos);
        for (int id : tl->getItemsInRange(trackId, 0, -1, true)) {
            if (!tl->isClip(id)) {
                continue;
            }
            if (musicBins.contains(tl->getClipBinId(id))) {
                const auto inOut = tl->getClipInOut(id);
                music.push_back({id, tl->getClipPosition(id), inOut.first, inOut.second, tl->getClipSpeed(id) > 0 ? tl->getClipSpeed(id) : 1.0});
            } else {
                others.push_back(id);
            }
        }
    }
    if (music.empty()) {
        error = QStringLiteral("この素材（bin_id=%1）を使ったクリップがタイムラインにありません。timeline_state で確かめてください").arg(*musicBins.begin());
        return false;
    }
    // 拍（素材の秒）をタイムラインの秒へ写す
    std::vector<double> beatsTl;
    for (const QJsonValue &v : data.value(QStringLiteral("beats")).toArray()) {
        const double frame = v.toDouble() * fps;
        for (const MusicClip &m : music) {
            if (frame >= m.in && frame <= m.out + 1) {
                beatsTl.push_back((m.position + (frame - m.in) / m.speed) / fps);
            }
        }
    }
    std::sort(beatsTl.begin(), beatsTl.end());
    if (beatsTl.empty()) {
        error = QStringLiteral("タイムラインに出ている範囲に拍がありません（拍の検出の区間 start / end と、クリップが使っている範囲が重なっていません）");
        return false;
    }
    // 切れ目: 音楽以外の全クリップの先頭と末尾（フレームで重複を除く）
    std::map<int, int> cuts; // frame -> 切れ目を作ったクリップ
    for (int id : others) {
        const int start = tl->getClipPosition(id);
        cuts.emplace(start, id);
        cuts.emplace(start + tl->getClipPlaytime(id), id);
    }
    QJsonArray list;
    double sumAbs = 0;
    for (const auto &c : cuts) {
        const double sec = c.first / fps;
        auto it = std::lower_bound(beatsTl.begin(), beatsTl.end(), sec);
        double nearest = *it;
        if (it == beatsTl.end()) {
            nearest = beatsTl.back();
        } else if (it != beatsTl.begin() && sec - *(it - 1) <= *it - sec) {
            nearest = *(it - 1);
        }
        QJsonObject o;
        o.insert(QStringLiteral("frame"), c.first);
        o.insert(QStringLiteral("time"), round3(sec));
        o.insert(QStringLiteral("clip_id"), c.second);
        o.insert(QStringLiteral("nearest_beat"), round3(nearest));
        o.insert(QStringLiteral("offset_seconds"), round3(sec - nearest)); // 正なら切れ目が拍より後
        sumAbs += std::abs(sec - nearest);
        list.append(o);
    }
    QJsonObject t;
    QJsonArray musicIds;
    for (const MusicClip &m : music) {
        musicIds.append(m.id);
    }
    t.insert(QStringLiteral("music_clip_ids"), musicIds);
    t.insert(QStringLiteral("cuts"), list);
    t.insert(QStringLiteral("cut_count"), int(list.size()));
    t.insert(QStringLiteral("mean_abs_offset_seconds"), list.isEmpty() ? 0.0 : round3(sumAbs / double(list.size())));
    t.insert(QStringLiteral("time_base"), QStringLiteral("タイムラインの先頭からの秒。offset_seconds は 切れ目 − 最近傍の拍（正なら拍より後）"));
    data.insert(QStringLiteral("timeline"), t);
    return true;
}

} // namespace AiControl
