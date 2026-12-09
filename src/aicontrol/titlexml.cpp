/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "titlexml.h"

#include <QDir>
#include <QDomDocument>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSvgRenderer>
#include <QTextDocument>
#include <QTextOption>
#include <QTransform>
#include <QtMath>
#include <algorithm>
#include <cmath>

namespace AiControl {

namespace {

/** タイトルの色の書式 "r,g,b,a" */
QString colorText(const QColor &c)
{
    return QStringLiteral("%1,%2,%3,%4").arg(c.red()).arg(c.green()).arg(c.blue()).arg(c.alpha());
}

/** スタイルごとの既定値を埋めた、実際に描く内容 */
struct Resolved
{
    QString font;
    int weight{700};
    int fontSize{64};
    bool italic{false};
    bool underline{false};
    int letterSpacing{0};
    QColor color{255, 255, 255, 255};
    QColor outlineColor{0, 0, 0, 255};
    double outlineWidth{0.0};
    bool shadow{true};
    QColor shadowColor{0, 0, 0, 170};
    int shadowBlur{6};
    int shadowX{3};
    int shadowY{3};
    bool band{false};
    QColor bandColor{0, 0, 0, 150};
    QString align{QStringLiteral("left")};
    QString gradient;
    QString typewriter;
    double rotation{0.0};
};

int alignValue(const QString &align)
{
    if (align == QLatin1String("center")) {
        return int(Qt::AlignHCenter);
    }
    if (align == QLatin1String("right")) {
        return int(Qt::AlignRight);
    }
    return int(Qt::AlignLeft);
}

/** (cx,cy) を中心に回転し、scale 倍する変換行列の文字列（"m11,m12,m13,m21,m22,m23,m31,m32,m33"） */
QString transformText(double cx, double cy, double degrees, double scale)
{
    QTransform t;
    t.translate(cx, cy);
    t.rotate(degrees);
    t.scale(scale, scale);
    t.translate(-cx, -cy);
    return QStringLiteral("%1,%2,%3,%4,%5,%6,%7,%8,%9")
        .arg(t.m11())
        .arg(t.m12())
        .arg(t.m13())
        .arg(t.m21())
        .arg(t.m22())
        .arg(t.m23())
        .arg(t.m31())
        .arg(t.m32())
        .arg(t.m33());
}

QSizeF measure(const QString &text, const QFont &font, int alignment)
{
    QTextDocument doc;
    doc.setDocumentMargin(0);
    doc.setDefaultFont(font);
    QTextOption option;
    option.setAlignment(Qt::Alignment(alignment));
    doc.setDefaultTextOption(option);
    doc.setPlainText(text);
    // 折り返さない大きさ（いちばん広い行の幅）
    return QSizeF(doc.idealWidth(), doc.size().height());
}

QDomElement textItem(QDomDocument &doc, const QString &text, const Resolved &r, int fontSize, double boxW, double boxH, double x, double y, int z)
{
    QDomElement item = doc.createElement(QStringLiteral("item"));
    item.setAttribute(QStringLiteral("type"), QStringLiteral("QGraphicsTextItem"));
    item.setAttribute(QStringLiteral("z-index"), z);
    QDomElement pos = doc.createElement(QStringLiteral("position"));
    pos.setAttribute(QStringLiteral("x"), QString::number(x));
    pos.setAttribute(QStringLiteral("y"), QString::number(y));
    QDomElement tr = doc.createElement(QStringLiteral("transform"));
    if (std::abs(r.rotation) > 0.001) {
        tr.setAttribute(QStringLiteral("rotation"), QStringLiteral("0,0,%1").arg(r.rotation));
        tr.appendChild(doc.createTextNode(transformText(boxW / 2.0, boxH / 2.0, r.rotation, 1.0)));
    } else {
        tr.appendChild(doc.createTextNode(QStringLiteral("1,0,0,0,1,0,0,0,1")));
    }
    pos.appendChild(tr);
    item.appendChild(pos);

    QDomElement c = doc.createElement(QStringLiteral("content"));
    c.setAttribute(QStringLiteral("font"), r.font);
    c.setAttribute(QStringLiteral("font-weight"), r.weight);
    c.setAttribute(QStringLiteral("font-pixel-size"), fontSize);
    c.setAttribute(QStringLiteral("font-italic"), r.italic ? 1 : 0);
    c.setAttribute(QStringLiteral("font-underline"), r.underline ? 1 : 0);
    c.setAttribute(QStringLiteral("letter-spacing"), QString::number(r.letterSpacing));
    c.setAttribute(QStringLiteral("box-width"), QString::number(boxW));
    c.setAttribute(QStringLiteral("box-height"), QString::number(boxH));
    c.setAttribute(QStringLiteral("tab-width"), QStringLiteral("80"));
    c.setAttribute(QStringLiteral("font-color"), colorText(r.color));
    if (r.outlineWidth > 0.0) {
        c.setAttribute(QStringLiteral("font-outline"), QString::number(r.outlineWidth));
        c.setAttribute(QStringLiteral("font-outline-color"), colorText(r.outlineColor));
    }
    if (!r.gradient.isEmpty()) {
        c.setAttribute(QStringLiteral("gradient"), r.gradient);
    }
    if (!r.typewriter.isEmpty()) {
        c.setAttribute(QStringLiteral("typewriter"), QStringLiteral("1;") + r.typewriter);
    }
    c.setAttribute(QStringLiteral("alignment"), alignValue(r.align));
    c.setAttribute(
        QStringLiteral("shadow"),
        QStringLiteral("%1;%2;%3;%4;%5").arg(r.shadow ? 1 : 0).arg(r.shadowColor.name(QColor::HexArgb)).arg(r.shadowBlur).arg(r.shadowX).arg(r.shadowY));
    c.appendChild(doc.createTextNode(text));
    item.appendChild(c);
    return item;
}

QDomElement rectItem(QDomDocument &doc, double x, double y, double w, double h, const QColor &brush, int z, double radius = 0.0)
{
    QDomElement item = doc.createElement(QStringLiteral("item"));
    item.setAttribute(QStringLiteral("type"), QStringLiteral("QGraphicsRectItem"));
    item.setAttribute(QStringLiteral("z-index"), z);
    QDomElement pos = doc.createElement(QStringLiteral("position"));
    pos.setAttribute(QStringLiteral("x"), QString::number(x));
    pos.setAttribute(QStringLiteral("y"), QString::number(y));
    QDomElement tr = doc.createElement(QStringLiteral("transform"));
    tr.appendChild(doc.createTextNode(QStringLiteral("1,0,0,0,1,0,0,0,1")));
    pos.appendChild(tr);
    item.appendChild(pos);

    QDomElement c = doc.createElement(QStringLiteral("content"));
    c.setAttribute(QStringLiteral("rect"), QStringLiteral("0,0,%1,%2").arg(w).arg(h));
    c.setAttribute(QStringLiteral("pencolor"), QStringLiteral("0,0,0,0"));
    c.setAttribute(QStringLiteral("penwidth"), 0);
    c.setAttribute(QStringLiteral("brushcolor"), colorText(brush));
    c.setAttribute(QStringLiteral("cornerRadius"), QString::number(radius));
    item.appendChild(c);
    return item;
}

/** 図形・画像の 1 件。失敗したら空の要素を返して error に理由を入れる */
QDomElement genericItem(QDomDocument &doc, const TitleItem &it, int z, QString *error)
{
    QDomElement item = doc.createElement(QStringLiteral("item"));
    item.setAttribute(QStringLiteral("z-index"), z);
    QDomElement pos = doc.createElement(QStringLiteral("position"));
    pos.setAttribute(QStringLiteral("x"), QString::number(it.x));
    pos.setAttribute(QStringLiteral("y"), QString::number(it.y));
    QDomElement tr = doc.createElement(QStringLiteral("transform"));
    QDomElement c = doc.createElement(QStringLiteral("content"));
    double natW = it.w;
    double natH = it.h;
    double sx = 1.0;
    double sy = 1.0;
    if (it.type == QLatin1String("rect") || it.type == QLatin1String("ellipse")) {
        item.setAttribute(QStringLiteral("type"),
                          it.type == QLatin1String("rect") ? QStringLiteral("QGraphicsRectItem") : QStringLiteral("QGraphicsEllipseItem"));
        c.setAttribute(QStringLiteral("rect"), QStringLiteral("0,0,%1,%2").arg(it.w).arg(it.h));
        c.setAttribute(QStringLiteral("pencolor"), it.penColor.isValid() ? colorText(it.penColor) : QStringLiteral("0,0,0,0"));
        c.setAttribute(QStringLiteral("penwidth"), QString::number(it.penColor.isValid() ? it.penWidth : 0.0));
        c.setAttribute(QStringLiteral("brushcolor"), colorText(it.color));
        if (!it.gradient.isEmpty()) {
            c.setAttribute(QStringLiteral("gradient"), it.gradient);
        }
        if (it.type == QLatin1String("rect")) {
            c.setAttribute(QStringLiteral("cornerRadius"), QString::number(it.radius));
        }
    } else if (it.type == QLatin1String("image") || it.type == QLatin1String("svg")) {
        if (!QFileInfo::exists(it.url)) {
            if (error) {
                *error = QStringLiteral("画像ファイルがありません: %1").arg(it.url);
            }
            return QDomElement();
        }
        if (it.type == QLatin1String("image")) {
            item.setAttribute(QStringLiteral("type"), QStringLiteral("QGraphicsPixmapItem"));
            QImageReader reader(it.url);
            const QSize size = reader.size();
            if (!size.isValid() || size.isEmpty()) {
                if (error) {
                    *error = QStringLiteral("画像を読めません: %1").arg(it.url);
                }
                return QDomElement();
            }
            natW = size.width();
            natH = size.height();
        } else {
            item.setAttribute(QStringLiteral("type"), QStringLiteral("QGraphicsSvgItem"));
            QSvgRenderer renderer(it.url);
            if (!renderer.isValid()) {
                if (error) {
                    *error = QStringLiteral("SVG を読めません: %1").arg(it.url);
                }
                return QDomElement();
            }
            natW = renderer.defaultSize().width();
            natH = renderer.defaultSize().height();
        }
        c.setAttribute(QStringLiteral("url"), QDir::toNativeSeparators(QFileInfo(it.url).absoluteFilePath()));
        // 大きさは変換行列の拡大で合わせる。片方だけ指定ならもう片方は縦横比を保つ
        sx = natW > 0 ? it.w / natW : 1.0;
        sy = natH > 0 ? it.h / natH : 1.0;
    } else {
        if (error) {
            *error = QStringLiteral("items の type は rect / ellipse / image / svg のどれかにしてください");
        }
        return QDomElement();
    }
    // 変換: 中心回りの回転と、画像の拡大
    QTransform t;
    const double cx = (it.type == QLatin1String("image") || it.type == QLatin1String("svg")) ? natW * sx / 2.0 : it.w / 2.0;
    const double cy = (it.type == QLatin1String("image") || it.type == QLatin1String("svg")) ? natH * sy / 2.0 : it.h / 2.0;
    t.translate(cx, cy);
    t.rotate(it.rotation);
    t.translate(-cx, -cy);
    t.scale(sx, sy);
    if (std::abs(it.rotation) > 0.001) {
        tr.setAttribute(QStringLiteral("rotation"), QStringLiteral("0,0,%1").arg(it.rotation));
    }
    tr.appendChild(doc.createTextNode(QStringLiteral("%1,%2,%3,%4,%5,%6,%7,%8,%9")
                                          .arg(t.m11())
                                          .arg(t.m12())
                                          .arg(t.m13())
                                          .arg(t.m21())
                                          .arg(t.m22())
                                          .arg(t.m23())
                                          .arg(t.m31())
                                          .arg(t.m32())
                                          .arg(t.m33())));
    pos.appendChild(tr);
    item.appendChild(pos);
    item.appendChild(c);
    return item;
}

/** テンプレートの xml へ、%s を順に文字で置き換えて大きさと長さを合わせて返す */
QString applyTemplate(const TitleSpec &spec, int durationFrames, QString *error)
{
    QDomDocument doc;
    if (!doc.setContent(spec.templateXml)) {
        if (error) {
            *error = QStringLiteral("テンプレートの xml を読めません");
        }
        return QString();
    }
    QDomElement root = doc.documentElement();
    if (root.tagName() != QLatin1String("kdenlivetitle")) {
        if (error) {
            *error = QStringLiteral("テンプレートが kdenlivetitle の xml ではありません");
        }
        return QString();
    }
    QStringList texts = spec.texts;
    if (texts.isEmpty()) {
        texts << spec.text;
        if (!spec.subtext.isEmpty()) {
            texts << spec.subtext;
        }
    }
    int next = 0;
    const QDomNodeList items = root.elementsByTagName(QStringLiteral("item"));
    for (int i = 0; i < items.count(); ++i) {
        QDomElement item = items.at(i).toElement();
        if (item.attribute(QStringLiteral("type")) != QLatin1String("QGraphicsTextItem")) {
            continue;
        }
        QDomElement content = item.firstChildElement(QStringLiteral("content"));
        if (content.isNull()) {
            continue;
        }
        for (QDomNode n = content.firstChild(); !n.isNull(); n = n.nextSibling()) {
            if (n.isText()) {
                QString value = n.nodeValue();
                if (value.contains(QLatin1String("%s"))) {
                    const QString replacement = next < texts.size() ? texts.at(next) : QString();
                    ++next;
                    value.replace(QLatin1String("%s"), replacement);
                    n.setNodeValue(value);
                }
            }
        }
    }
    root.setAttribute(QStringLiteral("duration"), durationFrames);
    root.setAttribute(QStringLiteral("out"), durationFrames - 1);
    return doc.toString();
}

} // namespace

QString resolveTitleFont(const QString &requested)
{
    if (!requested.isEmpty()) {
        return requested;
    }
    const QStringList candidates = {QStringLiteral("Noto Sans JP"), QStringLiteral("Yu Gothic UI"), QStringLiteral("Meiryo"), QStringLiteral("MS Gothic")};
    const QStringList families = QFontDatabase::families();
    for (const QString &name : candidates) {
        if (families.contains(name, Qt::CaseInsensitive)) {
            return name;
        }
    }
    return candidates.first();
}

QString buildTitleXml(const TitleSpec &spec, int durationFrames, QString *usedFont, QString *error)
{
    auto fail = [&](const QString &message) {
        if (error) {
            *error = message;
        }
        return QString();
    };
    if (!spec.templateXml.isEmpty()) {
        QString tmplError;
        const QString out = applyTemplate(spec, durationFrames, &tmplError);
        if (out.isEmpty()) {
            return fail(tmplError);
        }
        if (usedFont) {
            *usedFont = QString();
        }
        return out;
    }
    if (spec.text.trimmed().isEmpty()) {
        return fail(QStringLiteral("text が空です"));
    }
    if (spec.width < 16 || spec.height < 16) {
        return fail(QStringLiteral("プロジェクトの画面の大きさを読めませんでした"));
    }
    const QString style = spec.style.isEmpty() ? QStringLiteral("lower_third") : spec.style;
    const double W = spec.width;
    const double H = spec.height;
    // 既定の大きさは 1080 行の画面を基準に、高さに比例させる
    const double scale = H / 1080.0;

    Resolved r;
    r.font = resolveTitleFont(spec.font);
    if (usedFont) {
        *usedFont = r.font;
    }
    int baseSize = 64;
    if (style == QLatin1String("center_big")) {
        baseSize = 128;
        r.outlineWidth = 4.0;
        r.align = QStringLiteral("center");
        r.shadowBlur = 8;
        r.shadowX = 4;
        r.shadowY = 4;
    } else if (style == QLatin1String("caption_band")) {
        baseSize = 52;
        r.band = true;
        r.bandColor = QColor(0, 0, 0, 170);
        r.align = QStringLiteral("center");
        r.shadow = false;
    } else if (style == QLatin1String("lower_third")) {
        baseSize = 64;
        r.band = true;
        r.bandColor = QColor(0, 0, 0, 150);
        r.align = QStringLiteral("left");
        r.outlineWidth = 2.0;
    } else {
        return fail(QStringLiteral("style は lower_third / center_big / caption_band のどれかにしてください"));
    }
    r.fontSize = int(std::lround(baseSize * scale));

    if (spec.weight >= 0) {
        r.weight = spec.weight;
    }
    if (spec.fontSize > 0) {
        r.fontSize = spec.fontSize;
    }
    if (spec.italic >= 0) {
        r.italic = spec.italic != 0;
    }
    if (spec.underline >= 0) {
        r.underline = spec.underline != 0;
    }
    if (spec.letterSpacing > -1000) {
        r.letterSpacing = spec.letterSpacing;
    }
    if (spec.color.isValid()) {
        r.color = spec.color;
    }
    if (spec.outlineColor.isValid()) {
        r.outlineColor = spec.outlineColor;
    }
    if (spec.outlineWidth >= 0.0) {
        r.outlineWidth = spec.outlineWidth;
    }
    if (spec.shadow >= 0) {
        r.shadow = spec.shadow != 0;
    }
    if (spec.shadowColor.isValid()) {
        r.shadowColor = spec.shadowColor;
    }
    if (spec.shadowBlur >= 0) {
        r.shadowBlur = spec.shadowBlur;
    }
    if (spec.shadowX > -1000) {
        r.shadowX = spec.shadowX;
    }
    if (spec.shadowY > -1000) {
        r.shadowY = spec.shadowY;
    }
    if (spec.band >= 0) {
        r.band = spec.band != 0;
    }
    if (spec.bandColor.isValid()) {
        r.bandColor = spec.bandColor;
    }
    r.gradient = spec.gradient;
    r.typewriter = spec.typewriter;
    r.rotation = spec.rotation;
    if (!spec.align.isEmpty()) {
        if (spec.align != QLatin1String("left") && spec.align != QLatin1String("center") && spec.align != QLatin1String("right")) {
            return fail(QStringLiteral("align は left / center / right のどれかにしてください"));
        }
        r.align = spec.align;
    }

    QFont font(r.font);
    font.setPixelSize(r.fontSize);
    font.setWeight(QFont::Weight(r.weight));
    font.setItalic(r.italic);
    font.setUnderline(r.underline);
    font.setLetterSpacing(QFont::AbsoluteSpacing, r.letterSpacing);
    const QSizeF size = measure(spec.text, font, alignValue(r.align));
    // 描画側の測り方との差で折り返さないよう、箱の幅へ少し余白を足す
    const double boxW = std::ceil(size.width()) + 4.0;
    const double boxH = std::ceil(size.height());

    // 2 行目（lower_third の小さな文字）
    Resolved sub = r;
    double subW = 0.0;
    double subH = 0.0;
    int subSize = 0;
    const bool hasSub = style == QLatin1String("lower_third") && !spec.subtext.trimmed().isEmpty();
    if (hasSub) {
        subSize = std::max(12, int(std::lround(r.fontSize * 0.56)));
        sub.weight = 400;
        sub.outlineWidth = 0.0;
        sub.gradient.clear();
        sub.rotation = 0.0;
        sub.color = QColor(r.color.red(), r.color.green(), r.color.blue(), 220);
        QFont subFont = font;
        subFont.setPixelSize(subSize);
        subFont.setWeight(QFont::Weight(400));
        const QSizeF s = measure(spec.subtext, subFont, alignValue(r.align));
        subW = std::ceil(s.width()) + 4.0;
        subH = std::ceil(s.height());
    }

    const double pad = std::round(r.fontSize * 0.35);
    const double gap = hasSub ? std::round(r.fontSize * 0.08) : 0.0;
    const double blockW = std::max(boxW, subW);
    const double blockH = boxH + (hasSub ? gap + subH : 0.0);

    // 配置（文字ブロックの左上）
    double x = 0.0;
    double y = 0.0;
    if (style == QLatin1String("lower_third")) {
        x = std::round(W * 0.075) + pad + std::round(12 * scale);
        y = std::round(H * 0.78) - blockH;
    } else if (style == QLatin1String("center_big")) {
        x = std::round((W - blockW) / 2.0);
        y = std::round((H - blockH) / 2.0);
    } else {
        x = std::round((W - blockW) / 2.0);
        y = std::round(H * 0.92) - blockH - pad;
    }
    if (spec.x > -100000) {
        x = spec.x;
    }
    if (spec.y > -100000) {
        y = spec.y;
    }

    QDomDocument doc;
    QDomElement root = doc.createElement(QStringLiteral("kdenlivetitle"));
    root.setAttribute(QStringLiteral("width"), spec.width);
    root.setAttribute(QStringLiteral("height"), spec.height);
    root.setAttribute(QStringLiteral("LC_NUMERIC"), QStringLiteral("C"));
    root.setAttribute(QStringLiteral("duration"), durationFrames);
    root.setAttribute(QStringLiteral("out"), durationFrames - 1);
    doc.appendChild(root);

    // 帯・アクセントの線（文字より下）
    if (style == QLatin1String("caption_band") && r.band) {
        // 画面いっぱいの幅の帯
        const double bandH = blockH + pad * 2;
        root.appendChild(rectItem(doc, 0, y - pad, W, bandH, r.bandColor, 0));
    } else if (r.band) {
        const double bandX = x - pad - (style == QLatin1String("lower_third") ? std::round(12 * scale) : 0.0);
        const double bandW = blockW + pad * 2 + (style == QLatin1String("lower_third") ? std::round(12 * scale) : 0.0);
        root.appendChild(rectItem(doc, bandX, y - pad, bandW, blockH + pad * 2, r.bandColor, 0, std::round(6 * scale)));
    }
    if (style == QLatin1String("lower_third")) {
        // 左端のアクセントの縦線
        const double barW = std::max(4.0, std::round(8 * scale));
        root.appendChild(rectItem(doc, x - pad - std::round(12 * scale), y - pad, barW, blockH + pad * 2, QColor(255, 196, 0, 255), 1));
    }

    // 追加の図形・画像（帯の上・文字の下）
    int itemZ = 1;
    for (const TitleItem &ti : spec.items) {
        QString itemError;
        QDomElement el = genericItem(doc, ti, itemZ, &itemError);
        if (el.isNull()) {
            return fail(itemError);
        }
        root.appendChild(el);
    }

    // 文字。揃えが center / right の時、箱の中で揃える（箱の幅は文字ブロックの幅）
    const double textX = x + (r.align == QLatin1String("center") ? (blockW - boxW) / 2.0 : r.align == QLatin1String("right") ? (blockW - boxW) : 0.0);
    root.appendChild(textItem(doc, spec.text, r, r.fontSize, boxW, boxH, textX, y, 2));
    if (hasSub) {
        const double subX = x + (r.align == QLatin1String("center") ? (blockW - subW) / 2.0 : r.align == QLatin1String("right") ? (blockW - subW) : 0.0);
        root.appendChild(textItem(doc, spec.subtext, sub, subSize, subW, subH, subX, y + boxH + gap, 3));
    }

    const QString viewport = QStringLiteral("0,0,%1,%2").arg(spec.width).arg(spec.height);
    QDomElement start = doc.createElement(QStringLiteral("startviewport"));
    start.setAttribute(QStringLiteral("rect"), spec.viewStart.isEmpty() ? viewport : spec.viewStart);
    root.appendChild(start);
    QDomElement end = doc.createElement(QStringLiteral("endviewport"));
    end.setAttribute(QStringLiteral("rect"), spec.viewEnd.isEmpty() ? viewport : spec.viewEnd);
    root.appendChild(end);
    QDomElement bg = doc.createElement(QStringLiteral("background"));
    bg.setAttribute(QStringLiteral("color"), QStringLiteral("0,0,0,0"));
    root.appendChild(bg);
    return doc.toString();
}

namespace {
const QString SpecAttribute = QStringLiteral("aicontrol-spec");

void putColor(QJsonObject &o, const QString &key, const QColor &c)
{
    if (c.isValid()) {
        o.insert(key, c.name(QColor::HexArgb));
    }
}

void getColor(const QJsonObject &o, const QString &key, QColor &c)
{
    if (o.contains(key)) {
        c = QColor(o.value(key).toString());
    }
}

QJsonObject specToJson(const TitleSpec &s)
{
    QJsonObject o;
    o.insert(QStringLiteral("text"), s.text);
    o.insert(QStringLiteral("subtext"), s.subtext);
    o.insert(QStringLiteral("style"), s.style);
    o.insert(QStringLiteral("font"), s.font);
    o.insert(QStringLiteral("weight"), s.weight);
    o.insert(QStringLiteral("fontSize"), s.fontSize);
    o.insert(QStringLiteral("italic"), s.italic);
    o.insert(QStringLiteral("underline"), s.underline);
    o.insert(QStringLiteral("letterSpacing"), s.letterSpacing);
    putColor(o, QStringLiteral("color"), s.color);
    putColor(o, QStringLiteral("outlineColor"), s.outlineColor);
    o.insert(QStringLiteral("outlineWidth"), s.outlineWidth);
    o.insert(QStringLiteral("shadow"), s.shadow);
    putColor(o, QStringLiteral("shadowColor"), s.shadowColor);
    o.insert(QStringLiteral("shadowBlur"), s.shadowBlur);
    o.insert(QStringLiteral("shadowX"), s.shadowX);
    o.insert(QStringLiteral("shadowY"), s.shadowY);
    o.insert(QStringLiteral("band"), s.band);
    putColor(o, QStringLiteral("bandColor"), s.bandColor);
    o.insert(QStringLiteral("align"), s.align);
    o.insert(QStringLiteral("x"), s.x);
    o.insert(QStringLiteral("y"), s.y);
    o.insert(QStringLiteral("centerX"), s.centerX);
    o.insert(QStringLiteral("centerY"), s.centerY);
    o.insert(QStringLiteral("gradient"), s.gradient);
    o.insert(QStringLiteral("typewriter"), s.typewriter);
    o.insert(QStringLiteral("rotation"), s.rotation);
    o.insert(QStringLiteral("viewStart"), s.viewStart);
    o.insert(QStringLiteral("viewEnd"), s.viewEnd);
    QJsonArray items;
    for (const TitleItem &it : s.items) {
        QJsonObject i;
        i.insert(QStringLiteral("type"), it.type);
        i.insert(QStringLiteral("x"), it.x);
        i.insert(QStringLiteral("y"), it.y);
        i.insert(QStringLiteral("w"), it.w);
        i.insert(QStringLiteral("h"), it.h);
        putColor(i, QStringLiteral("color"), it.color);
        putColor(i, QStringLiteral("penColor"), it.penColor);
        i.insert(QStringLiteral("penWidth"), it.penWidth);
        i.insert(QStringLiteral("gradient"), it.gradient);
        i.insert(QStringLiteral("radius"), it.radius);
        i.insert(QStringLiteral("url"), it.url);
        i.insert(QStringLiteral("rotation"), it.rotation);
        items.append(i);
    }
    o.insert(QStringLiteral("items"), items);
    return o;
}

void specFromJson(const QJsonObject &o, TitleSpec &s)
{
    s.text = o.value(QStringLiteral("text")).toString();
    s.subtext = o.value(QStringLiteral("subtext")).toString();
    s.style = o.value(QStringLiteral("style")).toString(QStringLiteral("lower_third"));
    s.font = o.value(QStringLiteral("font")).toString();
    s.weight = o.value(QStringLiteral("weight")).toInt(-1);
    s.fontSize = o.value(QStringLiteral("fontSize")).toInt(-1);
    s.italic = o.value(QStringLiteral("italic")).toInt(-1);
    s.underline = o.value(QStringLiteral("underline")).toInt(-1);
    s.letterSpacing = o.value(QStringLiteral("letterSpacing")).toInt(-1000);
    getColor(o, QStringLiteral("color"), s.color);
    getColor(o, QStringLiteral("outlineColor"), s.outlineColor);
    s.outlineWidth = o.value(QStringLiteral("outlineWidth")).toDouble(-1.0);
    s.shadow = o.value(QStringLiteral("shadow")).toInt(-1);
    getColor(o, QStringLiteral("shadowColor"), s.shadowColor);
    s.shadowBlur = o.value(QStringLiteral("shadowBlur")).toInt(-1);
    s.shadowX = o.value(QStringLiteral("shadowX")).toInt(-1000);
    s.shadowY = o.value(QStringLiteral("shadowY")).toInt(-1000);
    s.band = o.value(QStringLiteral("band")).toInt(-1);
    getColor(o, QStringLiteral("bandColor"), s.bandColor);
    s.align = o.value(QStringLiteral("align")).toString();
    s.x = o.value(QStringLiteral("x")).toInt(-100000);
    s.y = o.value(QStringLiteral("y")).toInt(-100000);
    s.centerX = o.value(QStringLiteral("centerX")).toBool(false);
    s.centerY = o.value(QStringLiteral("centerY")).toBool(false);
    s.gradient = o.value(QStringLiteral("gradient")).toString();
    s.typewriter = o.value(QStringLiteral("typewriter")).toString();
    s.rotation = o.value(QStringLiteral("rotation")).toDouble(0.0);
    s.viewStart = o.value(QStringLiteral("viewStart")).toString();
    s.viewEnd = o.value(QStringLiteral("viewEnd")).toString();
    s.items.clear();
    for (const QJsonValue &v : o.value(QStringLiteral("items")).toArray()) {
        const QJsonObject i = v.toObject();
        TitleItem it;
        it.type = i.value(QStringLiteral("type")).toString(QStringLiteral("rect"));
        it.x = i.value(QStringLiteral("x")).toDouble(0);
        it.y = i.value(QStringLiteral("y")).toDouble(0);
        it.w = i.value(QStringLiteral("w")).toDouble(100);
        it.h = i.value(QStringLiteral("h")).toDouble(100);
        getColor(i, QStringLiteral("color"), it.color);
        getColor(i, QStringLiteral("penColor"), it.penColor);
        it.penWidth = i.value(QStringLiteral("penWidth")).toDouble(0);
        it.gradient = i.value(QStringLiteral("gradient")).toString();
        it.radius = i.value(QStringLiteral("radius")).toDouble(0);
        it.url = i.value(QStringLiteral("url")).toString();
        it.rotation = i.value(QStringLiteral("rotation")).toDouble(0);
        s.items.append(it);
    }
}
} // namespace

QString embedTitleSpec(const QString &xml, const TitleSpec &spec)
{
    if (!spec.templateXml.isEmpty() || xml.isEmpty()) {
        return xml;
    }
    QDomDocument doc;
    if (!doc.setContent(xml)) {
        return xml;
    }
    doc.documentElement().setAttribute(SpecAttribute, QString::fromUtf8(QJsonDocument(specToJson(spec)).toJson(QJsonDocument::Compact)));
    return doc.toString();
}

bool extractTitleSpec(const QString &xml, TitleSpec &spec)
{
    QDomDocument doc;
    if (!doc.setContent(xml) || !doc.documentElement().hasAttribute(SpecAttribute)) {
        return false;
    }
    const QJsonDocument json = QJsonDocument::fromJson(doc.documentElement().attribute(SpecAttribute).toUtf8());
    if (!json.isObject()) {
        return false;
    }
    specFromJson(json.object(), spec);
    return true;
}

QString updateEmbeddedTexts(const QString &xml, const QString &text, const QString &subtext, bool setText, bool setSubtext)
{
    QDomDocument doc;
    if (!doc.setContent(xml) || !doc.documentElement().hasAttribute(SpecAttribute)) {
        return xml;
    }
    QJsonObject o = QJsonDocument::fromJson(doc.documentElement().attribute(SpecAttribute).toUtf8()).object();
    if (setText) {
        o.insert(QStringLiteral("text"), text);
    }
    if (setSubtext) {
        o.insert(QStringLiteral("subtext"), subtext);
    }
    doc.documentElement().setAttribute(SpecAttribute, QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)));
    return doc.toString();
}

} // namespace AiControl
