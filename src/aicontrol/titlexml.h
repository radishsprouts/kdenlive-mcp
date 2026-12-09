/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QColor>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

/** @file
 * タイトルクリップの xml（kdenlivetitle）を、文字とスタイルから組み立てる。title_add が使う。
 * 書式はタイトラー（src/titler/titledocument.cpp の xmlItem）が書き出すものと同じ。
 */

namespace AiControl {

/** 文字のほかに置く図形・画像 */
struct TitleItem
{
    /** rect / ellipse / image / svg */
    QString type{QStringLiteral("rect")};
    double x{0};
    double y{0};
    double w{100};
    double h{100};
    QColor color{255, 255, 255, 255}; // 塗り
    QColor penColor;                  // 枠線の色（無効でなし）
    double penWidth{0};
    /** グラデーション "#aarrggbb;#aarrggbb;位置%;位置%;角度"（塗りの代わり） */
    QString gradient;
    double radius{0}; // 角丸（rect）
    QString url;      // image / svg のファイル
    double rotation{0};
};

/** タイトルの組み立ての入力。値が「未指定」の項目はスタイルの既定値で埋める */
struct TitleSpec
{
    /** 文字の後ろ・前に置く図形や画像。文字より下に並べる */
    QList<TitleItem> items;
    /** 文字のグラデーション "#aarrggbb;#aarrggbb;位置%;位置%;角度"。空でなし */
    QString gradient;
    /** タイプライター "step;mode;sigma;seed"（mode 1=文字 2=単語 3=行）。空でなし */
    QString typewriter;
    /** 文字の中心回りの回転（度） */
    double rotation{0};
    /** 動き。"x,y,w,h" の開始と終了の表示範囲（画面ピクセル）。空は動かさない */
    QString viewStart;
    QString viewEnd;
    /** テンプレート（kdenlivetitle の xml 本文）。空でなければ %s を texts で順に置き換えて返す */
    QString templateXml;
    QStringList texts;

    QString text;
    /** 2 行目の小さな文字（lower_third だけ使う。空なら出さない） */
    QString subtext;
    /** lower_third / center_big / caption_band */
    QString style{QStringLiteral("lower_third")};
    int width{1920};
    int height{1080};

    QString font;      // 空なら Noto Sans JP（無ければ代わりの日本語フォント）
    int weight{-1};    // QFont の太さ（400 標準、700 太字）。-1 でスタイルの既定（太字）
    int fontSize{-1};  // ピクセル。-1 でスタイルの既定（高さに比例）
    int italic{-1};    // -1 で既定（なし）
    int underline{-1}; // -1 で既定（なし）
    int letterSpacing{-1000};
    QColor color;        // 無効ならスタイルの既定
    QColor outlineColor; // 無効ならスタイルの既定
    double outlineWidth{-1.0};
    int shadow{-1}; // -1 でスタイルの既定、0 でなし、1 であり
    QColor shadowColor;
    int shadowBlur{-1};
    int shadowX{-1000};
    int shadowY{-1000};
    int band{-1}; // 文字の後ろの帯。-1 でスタイルの既定、0 でなし、1 であり
    QColor bandColor;
    QString align;  // left / center / right。空でスタイルの既定
    int x{-100000}; // 文字の左上の座標（画面の左上が 0,0）。未指定は自動
    int y{-100000};
    /** true なら、文字の外接矩形の中心が画面の中心に来るように x / y を決める（組み立ての後に tools_title が測って補正する） */
    bool centerX{false};
    bool centerY{false};
};

/** 日本語の既定フォントを選ぶ。Noto Sans JP があればそれ、無ければ Yu Gothic UI / Meiryo / MS Gothic の順。指定があればそれを返す（無くてもそのまま） */
QString resolveTitleFont(const QString &requested);

/**
 * タイトルの xml を組み立てる。失敗したら空文字を返して error に理由を入れる。
 * usedFont には実際に使うフォントの名前を入れる（任意）。
 */
QString buildTitleXml(const TitleSpec &spec, int durationFrames, QString *usedFont, QString *error);

/**
 * title_edit が「渡した項目だけ変える」ために、組み立てに使った入力（TitleSpec）を xml の根の属性へ埋め込む・取り出す。
 * テンプレートから作ったタイトル（templateXml を使うもの）は埋め込まない。Kdenlive のタイトラーで直したタイトルは属性が消えるので取り出せない
 */
QString embedTitleSpec(const QString &xml, const TitleSpec &spec);
bool extractTitleSpec(const QString &xml, TitleSpec &spec);
/** 埋め込んだ入力の text / subtext だけを書き換える（texts による文字の置き換えの後に呼ぶ）。埋め込みが無ければ何もしない */
QString updateEmbeddedTexts(const QString &xml, const QString &text, const QString &subtext, bool setText, bool setSubtext);

} // namespace AiControl
