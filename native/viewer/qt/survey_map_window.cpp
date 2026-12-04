#include "survey_map_window.h"

#include "axis_ticks.h"
#include "header_fields.h"
#include "theme.h"
#ifdef SEGY_HAVE_ZGY
#include "zgy_volume.h"
#endif

#include <QCheckBox>
#include <QComboBox>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QPushButton>
#include <QResizeEvent>
#include <QTransform>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace segyqt {

namespace {

const char* const kMiddleDot = "\xc2\xb7";

struct KeyChoice {
    const char* key;
    const char* label;
};
const KeyChoice kLineKeys[] = {
    {"INLINE", "Inline (189-192)"},        {"XLINE", "Crossline (193-196)"},   {"CDP", "CDP (21-24)"},
    {"FFID", "Field record (9-12)"},       {"CHAN", "Channel (13-16)"},        {"SP", "Shotpoint (17-20)"},
    {"SHOTPOINT", "Shotpoint (197-200)"},
};
const KeyChoice kXyKeys[] = {
    {"CDP", "CDP X/Y (181-188)"},
    {"SOU", "Source X/Y (73-80)"},
    {"REC", "Receiver X/Y (81-88)"},
    {"", "None"},
};

uint64_t splitmix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

QString number(double v, int decimals = 0) { return QString::number(v, 'f', decimals); }

// Fold colours: one hue, darker blue for fold 1 to light blue for the
// most (data colours, not themed).
QRgb foldColour(int32_t fold, int32_t maxFold) {
    const double f = maxFold > 1 ? double(fold - 1) / double(maxFold - 1) : 0.0;
    const QColor lo(46, 96, 150), hi(150, 210, 255);
    return qRgb(int(lo.red() + (hi.red() - lo.red()) * f), int(lo.green() + (hi.green() - lo.green()) * f),
                int(lo.blue() + (hi.blue() - lo.blue()) * f));
}

} // namespace

std::vector<segy::SurveyPoint> surveyPointsOf(const Dataset& ds, const SurveyFields& fields, int64_t sampleCount,
                                              std::atomic<int64_t>* done) {
    const int64_t n = ds.traceCount;
    const bool sampled = sampleCount > 0 && sampleCount < n;
    const int64_t count = sampled ? sampleCount : n;
    std::vector<segy::SurveyPoint> out(size_t(std::max<int64_t>(0, count)));
    auto traceOf = [&](int64_t k) { return sampled ? int64_t(splitmix(uint64_t(k)) % uint64_t(n)) : k; };
#ifdef SEGY_HAVE_ZGY
    if (ds.zgy) {
        const int64_t nj = ds.zgy->info().crosslines;
        for (int64_t k = 0; k < count; ++k) {
            const int64_t t = traceOf(k), i = t / nj, j = t % nj;
            segy::SurveyPoint& p = out[size_t(k)];
            p.inl = ds.zgy->inlineNumber(i);
            p.xl = ds.zgy->crosslineNumber(j);
            ds.zgy->worldXY(i, j, &p.x, &p.y);
            if (done && (k & 4095) == 0) done->store(k, std::memory_order_relaxed);
        }
        if (done) done->store(count);
        return out;
    }
#endif
    const segy::HeaderMapping mapping = segy::standardHeaderMapping();
    auto specOf = [&mapping](const std::string& key) {
        const segy::MappedField* f = mapping.find(key);
        return f ? f->spec : segy::FieldSpec{};
    };
    const segy::FieldSpec ilSpec = specOf(fields.inlineKey), xlSpec = specOf(fields.crosslineKey);
    const segy::FieldSpec scalarSpec = specOf("COORD_SCALAR");
    const bool hasXy = !fields.xyPair.empty();
    const segy::FieldSpec xSpec = specOf(fields.xyPair + "_X"), ySpec = specOf(fields.xyPair + "_Y");
    for (int64_t k = 0; k < count; ++k) {
        const int64_t t = traceOf(k);
        const uint8_t* h = ds.file.data() + segy::kHeaderTotalSize + size_t(t) * ds.traceStrideBytes;
        segy::SurveyPoint& p = out[size_t(k)];
        p.inl = segy::decodeField(h, ilSpec);
        p.xl = segy::decodeField(h, xlSpec);
        if (hasXy) {
            const double s = segy::decodeField(h, scalarSpec);
            const double scale = s < 0.0 ? 1.0 / -s : s > 0.0 ? s : 1.0;
            p.x = segy::decodeField(h, xSpec) * scale;
            p.y = segy::decodeField(h, ySpec) * scale;
        }
        if (done && (k & 4095) == 0) done->store(k, std::memory_order_relaxed);
    }
    if (done) done->store(count);
    return out;
}

// The map: fold cells in X/Y (or crossline/inline without coordinates),
// 1:1 aspect, the app's zoom gestures (ZoomableChart).
class SurveyMapChart : public ZoomableChart {
public:
    explicit SurveyMapChart(QWidget* parent) : ZoomableChart(parent) {
        setMouseTracking(true);
        setMinimumSize(360, 300);
    }

    void setMap(const segy::SurveyMap& map, std::shared_ptr<const std::vector<segy::SurveyPoint>> points) {
        map_ = map;
        points_ = std::move(points);
        // Without coordinates: crossline across, inline up.
        display_ = map_.hasXY ? map_.affine : std::array<double, 6>{0, 0, 1, 0, 1, 0};
        image_ = QImage();
        if (map_.is3D && map_.na > 0 && map_.nb > 0) {
            image_ = QImage(map_.nb, map_.na, QImage::Format_ARGB32);
            image_.fill(Qt::transparent);
            for (int a = 0; a < map_.na; ++a) {
                QRgb* row = reinterpret_cast<QRgb*>(image_.scanLine(a));
                for (int b = 0; b < map_.nb; ++b) {
                    const int32_t f = map_.fold[size_t(a) * size_t(map_.nb) + size_t(b)];
                    if (f > 0) row[b] = foldColour(f, map_.maxFold);
                }
            }
        }
        rebuildViewImage();
        fitAutoRange();
        resetAxes();
    }
    void setViewTraces(int64_t t0, int64_t t1) {
        if (t0 == viewT0_ && t1 == viewT1_) return;
        viewT0_ = t0;
        viewT1_ = t1;
        rebuildViewImage();
        update();
    }
    void setHoverCallback(std::function<void(const QString&)> callback) { onHover_ = std::move(callback); }

protected:
    QRect chartRect() const override { return rect().adjusted(70, 10, -14, -46); }

    void viewChanged() override {
        keepAspect(view_);
        update();
    }

    void resizeEvent(QResizeEvent* event) override {
        ZoomableChart::resizeEvent(event);
        fitAutoRange();
        keepAspect(view_);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.fillRect(rect(), tc(QColor(0x1e, 0x1f, 0x22)));
        const QRect chart = chartRect();
        p.fillRect(chart, tc(QColor(0x16, 0x17, 0x19)));
        QFont font = p.font();
        font.setPixelSize(11);
        p.setFont(font);
        const QFontMetrics fm(font);
        if (!map_.is3D) {
            p.setPen(tc(QColor(0x9a, 0x9c, 0xa3)));
            p.drawText(chart.adjusted(20, 20, -20, -20), Qt::AlignCenter | Qt::TextWordWrap,
                       QString("2D data: ") + QString::fromStdString(map_.reason) +
                           "\nIf this is a 3D survey, choose the fields that hold the inline and crossline "
                           "numbers above.");
            return;
        }
        drawAxes(p, fm, chart);
        p.save();
        p.setClipRect(chart);
        // Fold cells: image pixel (b, a) covers its cell's lines.
        const double di = double(map_.cellInlines * map_.inlineStep), dx = double(map_.cellCrosslines * map_.crosslineStep);
        const double i0 = double(map_.inlineMin) - map_.inlineStep / 2.0;
        const double x0 = double(map_.crosslineMin) - map_.crosslineStep / 2.0;
        const QPointF o = pixelOfLines(i0, x0), u = pixelOfLines(i0, x0 + dx), v = pixelOfLines(i0 + di, x0);
        const QTransform t(u.x() - o.x(), u.y() - o.y(), v.x() - o.x(), v.y() - o.y(), o.x(), o.y());
        p.save();
        p.setTransform(t, true);
        p.drawImage(QRectF(0, 0, image_.width(), image_.height()), image_);
        if (!viewImage_.isNull()) p.drawImage(QRectF(0, 0, viewImage_.width(), viewImage_.height()), viewImage_);
        p.restore();
        // Outline through the corners (to the cell edges).
        const double e0 = double(map_.inlineMin) - map_.inlineStep / 2.0, e1 = double(map_.inlineMax) + map_.inlineStep / 2.0;
        const double c0 = double(map_.crosslineMin) - map_.crosslineStep / 2.0;
        const double c1 = double(map_.crosslineMax) + map_.crosslineStep / 2.0;
        QPolygonF outline;
        outline << pixelOfLines(e0, c0) << pixelOfLines(e1, c0) << pixelOfLines(e1, c1) << pixelOfLines(e0, c1);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(QPen(tc(QColor(0xd4, 0xd4, 0xd8)), 1.2));
        p.setBrush(Qt::NoBrush);
        p.drawPolygon(outline);
        // First inline drawn thicker: shows which way the inlines run.
        p.setPen(QPen(tc(QColor(0xd4, 0xd4, 0xd8)), 3.0));
        p.drawLine(pixelOfLines(map_.inlineMin, map_.crosslineMin), pixelOfLines(map_.inlineMin, map_.crosslineMax));
        p.restore();
        drawCornerLabels(p, fm, chart);
        drawFoldLegend(p, fm, chart);
        paintBox(p);
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::RightButton && map_.is3D) {
            showAxisMenu(eventGlobalPos(event).toPoint(), map_.hasXY ? "X (m)" : "Crossline",
                         map_.hasXY ? "Y (m)" : "Inline", 0, 0);
            return;
        }
        if (map_.is3D) handleBoxPress(event);
    }
    void mouseMoveEvent(QMouseEvent* event) override {
        if (handleBoxMove(event)) return;
        reportHover(eventPos(event));
    }
    void mouseReleaseEvent(QMouseEvent* event) override { handleBoxRelease(event); }
    void leaveEvent(QEvent*) override {
        if (onHover_) onHover_(QString());
    }

private:
    segy::SurveyMap map_;
    std::shared_ptr<const std::vector<segy::SurveyPoint>> points_;
    std::array<double, 6> display_{};
    QImage image_;
    QImage viewImage_; // cells on screen
    int64_t viewT0_ = 0, viewT1_ = 0;
    std::function<void(const QString&)> onHover_;

    QPointF worldOf(double inl, double xl) const {
        return QPointF(display_[0] + display_[1] * inl + display_[2] * xl, display_[3] + display_[4] * inl + display_[5] * xl);
    }
    QPointF pixelOfLines(double inl, double xl) const {
        const QPointF w = worldOf(inl, xl);
        return pixelAt(w.x(), w.y());
    }

    // Grow `r` around its centre so one unit is as wide as it is high.
    void keepAspect(Range& r) const {
        const QRect chart = chartRect();
        if (chart.width() <= 0 || chart.height() <= 0) return;
        const double w = r.x1 - r.x0, h = r.y1 - r.y0;
        if (w <= 0.0 || h <= 0.0) return;
        const double perPixel = std::max(w / chart.width(), h / chart.height());
        const double cx = (r.x0 + r.x1) / 2.0, cy = (r.y0 + r.y1) / 2.0;
        r = Range{cx - perPixel * chart.width() / 2.0, cx + perPixel * chart.width() / 2.0,
                  cy - perPixel * chart.height() / 2.0, cy + perPixel * chart.height() / 2.0};
    }

    void fitAutoRange() {
        if (!map_.is3D) return;
        double xmin = 1e300, xmax = -1e300, ymin = 1e300, ymax = -1e300;
        for (const segy::SurveyCorner& c : map_.corners) {
            const QPointF w = worldOf(c.inl, c.xl);
            xmin = std::min(xmin, w.x());
            xmax = std::max(xmax, w.x());
            ymin = std::min(ymin, w.y());
            ymax = std::max(ymax, w.y());
        }
        const double pad = std::max(xmax - xmin, ymax - ymin) * 0.12 + 1.0;
        Range r{xmin - pad, xmax + pad, ymin - pad, ymax + pad};
        keepAspect(r);
        setAutoRange(r);
    }

    void drawAxes(QPainter& p, const QFontMetrics& fm, const QRect& chart) {
        auto measure = [&fm](const std::string& s) { return fm.horizontalAdvance(QString::fromStdString(s)); };
        auto fmt = [](double v) { return QString::number(v, 'f', 0).toStdString(); };
        const auto xt = segy::computeNiceAxisTicks(view_.x0, view_.x1, chart.width(), 8, measure, fmt);
        const auto yt = segy::computeNiceAxisTicks(view_.y0, view_.y1, chart.height(), 8, measure, fmt);
        p.setPen(QPen(tc(QColor(0x2c, 0x2e, 0x33)), 1));
        for (const auto& t : xt) p.drawLine(chart.left() + t.pixelPos, chart.top(), chart.left() + t.pixelPos, chart.bottom());
        for (const auto& t : yt) p.drawLine(chart.left(), chart.bottom() - t.pixelPos, chart.right(), chart.bottom() - t.pixelPos);
        p.setPen(tc(QColor(0x9a, 0x9c, 0xa3)));
        for (const auto& t : xt) {
            const QString s = QString::fromStdString(t.label);
            p.drawText(QPointF(chart.left() + t.pixelPos - fm.horizontalAdvance(s) / 2.0, chart.bottom() + 15), s);
        }
        for (const auto& t : yt) {
            const QString s = QString::fromStdString(t.label);
            p.drawText(QPointF(chart.left() - 6 - fm.horizontalAdvance(s), chart.bottom() - t.pixelPos + 4), s);
        }
        const QString xName = map_.hasXY ? "X (m)" : "Crossline", yName = map_.hasXY ? "Y (m)" : "Inline";
        p.drawText(QPointF(chart.left(), chart.bottom() + 38), xName);
        p.save();
        p.translate(12, chart.center().y() + fm.horizontalAdvance(yName) / 2.0);
        p.rotate(-90);
        p.drawText(QPointF(0, 0), yName);
        p.restore();
    }

    // The cells holding a trace that is on screen, tinted orange over the
    // fold (same cell grid and transform, so it stays crisp at any zoom).
    void rebuildViewImage() {
        viewImage_ = QImage();
        if (!points_ || !map_.is3D || viewT1_ <= viewT0_ || map_.na <= 0 || map_.nb <= 0) return;
        const int64_t t0 = std::clamp<int64_t>(viewT0_, 0, int64_t(points_->size()));
        const int64_t t1 = std::clamp<int64_t>(viewT1_, 0, int64_t(points_->size()));
        if (t0 == 0 && t1 == int64_t(points_->size())) return; // everything on screen: the tint would say nothing
        viewImage_ = QImage(map_.nb, map_.na, QImage::Format_ARGB32);
        viewImage_.fill(Qt::transparent);
        const QRgb tint = qRgba(0xff, 0x8c, 0x3a, 0xd0);
        for (int64_t t = t0; t < t1; ++t) {
            const segy::SurveyPoint& pt = (*points_)[size_t(t)];
            const double inl = pt.inl, xl = pt.xl;
            const int64_t a = (std::llround(inl) - map_.inlineMin) / map_.inlineStep / map_.cellInlines;
            const int64_t b = (std::llround(xl) - map_.crosslineMin) / map_.crosslineStep / map_.cellCrosslines;
            if (a < 0 || b < 0 || a >= map_.na || b >= map_.nb) continue;
            viewImage_.setPixel(int(b), int(a), tint);
        }
    }

    void drawCornerLabels(QPainter& p, const QFontMetrics& fm, const QRect& chart) {
        QPointF centre(0, 0);
        for (const segy::SurveyCorner& c : map_.corners) centre += pixelOfLines(c.inl, c.xl) / 4.0;
        p.setRenderHint(QPainter::Antialiasing, true);
        for (const segy::SurveyCorner& c : map_.corners) {
            const QPointF at = pixelOfLines(c.inl, c.xl);
            QStringList lines;
            lines << QString("IL %1  XL %2").arg(number(c.inl), number(c.xl));
            if (map_.hasXY) lines << QString("%1, %2").arg(number(c.x), number(c.y));
            int w = 0;
            for (const QString& s : lines) w = std::max(w, fm.horizontalAdvance(s));
            const int h = fm.height() * int(lines.size()) + 6;
            // Outward from the centre, kept inside the chart.
            QPointF dir = at - centre;
            const double len = std::hypot(dir.x(), dir.y());
            if (len > 0) dir /= len;
            QRectF box(at.x() + dir.x() * 10 - (dir.x() < 0 ? w + 10 : 0), at.y() + dir.y() * 10 - (dir.y() < 0 ? h : 0),
                       w + 10, h);
            box.moveLeft(std::clamp(box.left(), double(chart.left() + 2), double(chart.right() - box.width() - 2)));
            box.moveTop(std::clamp(box.top(), double(chart.top() + 2), double(chart.bottom() - box.height() - 2)));
            p.setPen(QPen(tc(QColor(0x3c, 0x3f, 0x41)), 1));
            p.setBrush(tc(QColor(0x25, 0x26, 0x2a, 230)));
            p.drawRoundedRect(box, 3, 3);
            p.setPen(tc(QColor(0xd4, 0xd4, 0xd8)));
            for (int k = 0; k < lines.size(); ++k) {
                p.drawText(QPointF(box.left() + 5, box.top() + 3 + fm.ascent() + k * fm.height()), lines[k]);
            }
            p.setBrush(tc(QColor(0xd4, 0xd4, 0xd8)));
            p.setPen(Qt::NoPen);
            p.drawEllipse(at, 2.5, 2.5);
        }
    }

    void drawFoldLegend(QPainter& p, const QFontMetrics& fm, const QRect& chart) {
        // One row below the plot, right-aligned (never over the survey or
        // its corner labels): [fold ramp] Fold 1 - N   [orange] On screen.
        const int w = 90, h = 8, y = chart.bottom() + 38;
        const QString title = map_.maxFold > 1 ? QString("Fold 1 - %1").arg(map_.maxFold) : QString("Fold 1");
        const QString onScreen = "On screen";
        const int total = w + 6 + fm.horizontalAdvance(title) + 18 + 10 + 6 + fm.horizontalAdvance(onScreen);
        int x = chart.right() - total;
        for (int k = 0; k < w; ++k) {
            const int32_t f = map_.maxFold > 1 ? 1 + int32_t(std::lround(double(k) / (w - 1) * (map_.maxFold - 1))) : 1;
            p.fillRect(QRect(x + k, y - h, 1, h), QColor(foldColour(f, map_.maxFold)));
        }
        x += w + 6;
        p.setPen(tc(QColor(0x9a, 0x9c, 0xa3)));
        p.drawText(QPointF(x, y), title);
        x += fm.horizontalAdvance(title) + 18;
        p.fillRect(QRect(x, y - h, 10, h), QColor(0xff, 0x8c, 0x3a));
        x += 16;
        p.drawText(QPointF(x, y), onScreen);
    }

    void reportHover(const QPointF& pos) {
        if (!onHover_) return;
        if (!map_.is3D || !chartRect().contains(pos.toPoint())) {
            onHover_(QString());
            return;
        }
        const QPointF w = dataAt(pos);
        double inl = 0.0, xl = 0.0;
        if (map_.hasXY) {
            map_.lineAt(w.x(), w.y(), &inl, &xl);
        } else {
            inl = w.y();
            xl = w.x();
        }
        const double ri = std::round((inl - map_.inlineMin) / map_.inlineStep);
        const double rx = std::round((xl - map_.crosslineMin) / map_.crosslineStep);
        const int64_t il = map_.inlineMin + int64_t(ri) * map_.inlineStep;
        const int64_t xli = map_.crosslineMin + int64_t(rx) * map_.crosslineStep;
        QString text = QString("Inline %1 %2 Crossline %3").arg(il).arg(kMiddleDot).arg(xli);
        if (map_.hasXY) text += QString(" %1 X %2 %1 Y %3").arg(kMiddleDot, number(w.x()), number(w.y()));
        if (il >= map_.inlineMin && il <= map_.inlineMax && xli >= map_.crosslineMin && xli <= map_.crosslineMax) {
            const int64_t a = int64_t(ri) / map_.cellInlines, b = int64_t(rx) / map_.cellCrosslines;
            const int32_t fold = map_.fold[size_t(a) * size_t(map_.nb) + size_t(b)];
            text += QString(" %1 fold %2").arg(kMiddleDot).arg(fold);
            if (map_.cellInlines > 1 || map_.cellCrosslines > 1) {
                text += QString(" (cell of %1 x %2 lines)").arg(map_.cellInlines).arg(map_.cellCrosslines);
            }
        } else {
            text += QString(" %1 outside the survey").arg(kMiddleDot);
        }
        onHover_(text);
    }
};

SurveyMapWindow::SurveyMapWindow(QWidget* parent) : QWidget(parent, Qt::Window) {
    setWindowTitle("Survey Map");
    resize(820, 720);
    setAutoFillBackground(true);
    QPalette pal = palette();
    pal.setColor(QPalette::Window, tc(QColor(0x1e, 0x1f, 0x22)));
    setPalette(pal);
    QVBoxLayout* layout = new QVBoxLayout(this);
    auto caption = [](const QString& text) {
        QLabel* label = new QLabel(text);
        label->setStyleSheet(themed("color: #9a9ca3;"));
        return label;
    };
    inlineCombo_ = new QComboBox();
    crosslineCombo_ = new QComboBox();
    for (const KeyChoice& k : kLineKeys) {
        inlineCombo_->addItem(k.label, QString(k.key));
        crosslineCombo_->addItem(k.label, QString(k.key));
    }
    xyCombo_ = new QComboBox();
    for (const KeyChoice& k : kXyKeys) xyCombo_->addItem(k.label, QString(k.key));
    inlineCombo_->setToolTip("Inline: the header field with the inline numbers");
    crosslineCombo_->setToolTip("Crossline: the header field with the crossline numbers");
    xyCombo_->setToolTip("X/Y: the coordinates the map is drawn in (with the coordinate scalar, bytes 71-72)");
    // One row of field choices; a change redraws the map at once. Hidden
    // for ZGY (the volume has its own geometry).
    fieldsRow_ = new QWidget();
    QHBoxLayout* top = new QHBoxLayout(fieldsRow_);
    top->setContentsMargins(0, 0, 0, 0);
    top->addWidget(caption("Inline"));
    top->addWidget(inlineCombo_);
    top->addWidget(caption("Crossline"));
    top->addWidget(crosslineCombo_);
    top->addWidget(caption("X/Y"));
    top->addWidget(xyCombo_);
    top->addStretch();
    layout->addWidget(fieldsRow_);

    chart_ = new SurveyMapChart(this);
    layout->addWidget(chart_, 1);
    infoLabel_ = new QLabel();
    infoLabel_->setWordWrap(true);
    infoLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    infoLabel_->setStyleSheet(themed("color: #d4d4d8;"));
    layout->addWidget(infoLabel_);
    hoverLabel_ = new QLabel(" ");
    hoverLabel_->setStyleSheet(themed("color: #9a9ca3;"));
    layout->addWidget(hoverLabel_);
    chart_->setHoverCallback([this](const QString& text) { hoverLabel_->setText(text.isEmpty() ? " " : text); });

    for (QComboBox* combo : {inlineCombo_, crosslineCombo_, xyCombo_}) {
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
            if (!syncing_ && onFieldsChanged_) onFieldsChanged_(fields());
        });
    }
    selectFields(SurveyFields{});
}

SurveyFields SurveyMapWindow::fields() const {
    SurveyFields f;
    f.inlineKey = inlineCombo_->currentData().toString().toStdString();
    f.crosslineKey = crosslineCombo_->currentData().toString().toStdString();
    f.xyPair = xyCombo_->currentData().toString().toStdString();
    f.autoSwap = false; // chosen by hand: used as chosen
    return f;
}

void SurveyMapWindow::selectFields(const SurveyFields& f) {
    syncing_ = true;
    inlineCombo_->setCurrentIndex(std::max(0, inlineCombo_->findData(QString::fromStdString(f.inlineKey))));
    crosslineCombo_->setCurrentIndex(std::max(0, crosslineCombo_->findData(QString::fromStdString(f.crosslineKey))));
    xyCombo_->setCurrentIndex(std::max(0, xyCombo_->findData(QString::fromStdString(f.xyPair))));
    syncing_ = false;
}

void SurveyMapWindow::setScanning(const QString& text) {
    if (!text.isEmpty()) infoLabel_->setText(text);
}

void SurveyMapWindow::setViewTraces(int64_t t0, int64_t t1) { chart_->setViewTraces(t0, t1); }

void SurveyMapWindow::setResult(std::shared_ptr<Dataset> dataset, const SurveyFields& fields, const segy::SurveyMap& m,
                                std::shared_ptr<const std::vector<segy::SurveyPoint>> points) {
    dataset_ = std::move(dataset);
    selectFields(fields);
    const bool zgy = dataset_ && dataset_->isZgy();
    fieldsRow_->setVisible(!zgy); // a ZGY volume has its own geometry: nothing to choose
    setWindowTitle(QString("Survey Map %1 %2").arg(kMiddleDot, dataset_ ? QString::fromStdString(dataset_->name) : QString()));
    chart_->setMap(m, std::move(points));

    const QString dot = QString(" %1 ").arg(kMiddleDot);
    const QString dash = "\xe2\x80\x93", deg = "\xc2\xb0";
    if (!m.is3D) {
        infoLabel_->setText(QString("2D %1 %2 %3 traces").arg(QString::fromStdString(m.reason), kMiddleDot).arg(m.traces));
        return;
    }
    // Line 1: what the survey is. Line 2: how it is filled and laid out.
    QStringList first, second;
    first << QString("Inlines %1%2%3").arg(m.inlineMin).arg(dash).arg(m.inlineMax);
    first << QString("Crosslines %1%2%3").arg(m.crosslineMin).arg(dash).arg(m.crosslineMax);
    if (m.hasXY) first << QString("bins %1 %2 %3 m").arg(number(m.inlineSpacing, 2), QString("\xc3\x97"), number(m.crosslineSpacing, 2));
    if (m.inlineStep != 1 || m.crosslineStep != 1) first << QString("steps %1 and %2").arg(m.inlineStep).arg(m.crosslineStep);
    second << QString("%1 traces").arg(m.traces);
    second << QString("%1 % filled")
                  .arg(m.expectedPositions > 0 ? 100.0 * double(m.occupiedPositions) / double(m.expectedPositions) : 0.0, 0, 'f', 1);
    if (m.maxFold > 1) second << QString("fold up to %1").arg(m.maxFold);
    if (m.hasXY) {
        second << QString("inlines %1 km, crosslines %2 km").arg(number(m.inlineLength / 1000.0, 2), number(m.crosslineLength / 1000.0, 2));
        second << QString("inline azimuth %1%2").arg(number(m.inlineAzimuth, 1), deg);
        if (m.misfitRms > 0.5) second << QString("X/Y off the regular grid by %1 m rms").arg(number(m.misfitRms, 1));
    } else {
        second << "no X/Y: drawn in line numbers";
    }
    if (m.swapped) second << "Inline and Crossline swapped: the longest lines are the inlines";
    if (zgy) second << "geometry from the ZGY file";
    infoLabel_->setText(first.join(dot) + "\n" + second.join(dot));
}

} // namespace segyqt
