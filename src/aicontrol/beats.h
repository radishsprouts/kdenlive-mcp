/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * 拍の検出（aubio）と、タイムラインのクリップの切れ目との照合。analyze_beats が使う
 */

#pragma once

#include <QJsonObject>
#include <QString>
#include <QVector>

namespace AiControl {

/** aubio の拍検出。モノラル・44100Hz の float を、細切れのまま順に feed() に渡す */
class BeatDetector
{
public:
    static constexpr int SampleRate = 44100;
    static constexpr int HopSize = 512;

    BeatDetector();
    ~BeatDetector();
    BeatDetector(const BeatDetector &) = delete;
    BeatDetector &operator=(const BeatDetector &) = delete;

    /** aubio がビルドに入っているか（無ければ analyze_beats は NOT_READY を返す） */
    static bool available();
    bool valid() const { return m_tempo != nullptr; }

    void feed(const float *samples, int count);
    /** 全部渡した後に呼ぶ。拍・小節の頭・bpm を確定する */
    void finish();

    double bpm() const { return m_bpm; }
    /** 渡した音の先頭からの秒 */
    const QVector<double> &beats() const { return m_beats; }
    const QVector<double> &downbeats() const { return m_downbeats; }
    double processedSeconds() const { return double(m_hops) * HopSize / SampleRate; }

private:
    void *m_tempo{nullptr};
    void *m_in{nullptr};
    void *m_out{nullptr};
    QVector<float> m_pending;
    QVector<float> m_energy; // hop ごとの音の強さ（小節の頭の位相を決めるのに使う）
    QVector<double> m_beats;
    QVector<double> m_downbeats;
    double m_bpm{0};
    qint64 m_hops{0};
};

/**
 * 拍の結果（data の beats は素材の秒）に、タイムラインのクリップの切れ目ごとの最近傍の拍とのずれを timeline として足す。
 * path の素材（binId があれば優先）を使っているクリップを音楽として、その位置・速度で拍をタイムラインの時刻へ写す。
 * 切れ目は、音楽のクリップ以外の全クリップの先頭と末尾。失敗したら false で error に理由
 */
bool addBeatTimelineAlignment(QJsonObject &data, const QString &path, const QString &binId, QString &error);

} // namespace AiControl
