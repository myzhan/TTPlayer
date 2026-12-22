#include "SpectrumView.h"
#include "Theme.h"

#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QWindow>
#include <QGuiApplication>
#include <cmath>

SpectrumView::SpectrumView(AudioEnginePtr engine, QWidget *parent) : QWidget(parent), m_engine(std::move(engine)) {
    setAttribute(Qt::WA_OpaquePaintEvent, false);
    // 24 fps：常数提到构造，回调里不再拼任何字符串/重算不变量（AGENTS.md 热路径）
    m_timer.setInterval(1000 / 24);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        const auto handle = window()->windowHandle();
        const bool visible = isVisible() && !window()->isMinimized() && handle && handle->isExposed() &&
                             QGuiApplication::applicationState() != Qt::ApplicationSuspended;
        m_engine->setSpectrumEnabled(visible);
        if (visible) {
            const QRect dirty = advanceFrame();
            if (!dirty.isEmpty()) update(dirty);
            emit frameRequested();
        }
    });
    connect(&GlassNotifier::instance(), &GlassNotifier::changed, this, [this] { update(); });
}

void SpectrumView::setSpectrumStyle(SpectrumStyle style) {
    if (m_style == style) return;
    m_style = style;
    update();
}

void SpectrumView::hideEvent(QHideEvent *e) {
    m_timer.stop();
    m_engine->setSpectrumEnabled(false);
    QWidget::hideEvent(e);
}
void SpectrumView::showEvent(QShowEvent *e) {
    m_timer.start();
    QWidget::showEvent(e);
}

QRect SpectrumView::advanceFrame() {
    std::array<float, SpectrumAnalyzer::kBands> next{};
    m_engine->spectrumBands(next.data());
    const qreal dpr = devicePixelRatioF();
    const qreal barWidth = (width() + 1.0) / next.size() - 1.0;
    QRect dirty;
    bool bandsChanged = false;
    // The base of each bar and its gradient are fixed. Only the moving upper
    // edge and peak cap need their old and new pixels repainted.
    auto mark = [&](int band, qreal from, qreal to, qreal thickness) {
        if (from == to) return;
        const qreal low = std::min(from, to);
        const qreal high = std::max(from, to);
        // On integer-scale screens aliased edges cannot cross a pixel centre
        // in this interval. Leave a margin for the rasterizer's fixed point rounding.
        auto sameRow = [dpr](qreal lo, qreal hi) { return std::floor(lo * dpr + 0.46) == std::floor(hi * dpr + 0.54); };
        if (dpr == std::floor(dpr) && sameRow(low, high) && sameRow(low + thickness, high + thickness)) return;
        dirty |= QRectF(band * (barWidth + 1), low - 1, barWidth + 2, high - low + thickness + 2).toAlignedRect();
    };
    for (size_t i = 0; i < next.size(); ++i) {
        // 一阶低通：上升稍快、回落慢，抹掉 FFT 逐窗抖动（24 fps 不动，看着更稳而不是更卡）。
        // 贴近目标就吸附，静下来后 mark 两边相等，不再破坏性重绘。
        const float target = next[i];
        const float previous = m_bands[i];
        const float value = std::abs(target - previous) < 0.002f
                                ? target
                                : previous + (target - previous) * (target > previous ? 0.42f : 0.16f);
        const float peak = std::max(value, m_peaks[i] - 0.018f);
        if (m_style == SpectrumStyle::Bars || m_style == SpectrumStyle::Segments) {
            mark(int(i), height() - height() * previous, height() - height() * value, 0);
            mark(int(i), height() - height() * m_peaks[i], height() - height() * peak, 1.5);
        } else {
            bandsChanged |= previous != value;
        }
        m_bands[i] = value;
        m_peaks[i] = peak;
    }
    return bandsChanged ? rect() : dirty;
}

void SpectrumView::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);
    const QRectF r = rect();
    if (r.width() < 2 || r.height() < 2) return;

    constexpr int n = SpectrumAnalyzer::kBands;
    const qreal gap = 1.0;
    const qreal barW = (r.width() - gap * (n - 1)) / n;

    // 统一毛玻璃：深玻璃上先铺几条水平发丝网格（淡墨，不抢橙柱）。
    p.setPen(QPen(Theme::spectrumGrid, 1));
    for (int g = 1; g <= 3; ++g) {
        const qreal y = r.bottom() - r.height() * g / 4.0;
        p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
    }

    // 整块竖向渐变一次建好（不逐柱各画渐变——那会让 CPU 退化 8 个百分点）
    QLinearGradient grad(r.bottomLeft(), r.topLeft());
    grad.setColorAt(0.0, Theme::spectrumBottom);
    grad.setColorAt(1.0, Theme::spectrumTop);

    if (m_style == SpectrumStyle::Curve) {
        p.setRenderHint(QPainter::Antialiasing);
        QPainterPath curve;
        for (int i = 0; i < n; ++i) {
            const QPointF point(r.width() * i / (n - 1), r.bottom() - m_bands[i] * r.height());
            if (i == 0)
                curve.moveTo(point);
            else
                curve.lineTo(point);
        }
        QPainterPath area = curve;
        area.lineTo(r.bottomRight());
        area.lineTo(r.bottomLeft());
        area.closeSubpath();
        p.fillPath(area, grad);
        p.strokePath(curve, QPen(Theme::spectrumPeak, 1.25));
        return;
    }

    const qreal columnWidth = std::max<qreal>(barW, 0.5);
    if (m_style == SpectrumStyle::Mirror) {
        QPainterPath mirrored;
        for (int i = 0; i < n; ++i) {
            const qreal h = m_bands[i] * r.height();
            mirrored.addRect(QRectF(i * (barW + gap), r.center().y() - h / 2, columnWidth, h));
        }
        grad.setColorAt(0.0, Theme::spectrumTop);
        grad.setColorAt(0.5, Theme::spectrumBottom);
        p.fillPath(mirrored, grad);
        return;
    }

    // 所有柱子合成一条路径裁一次
    QPainterPath bars;
    for (int i = 0; i < n; ++i) {
        const float v = m_bands[i];
        const qreal h = std::max<qreal>(0.0, v * r.height());
        const qreal x = i * (barW + gap);
        bars.addRect(QRectF(x, r.bottom() - h, barW, h));
    }
    if (m_style == SpectrumStyle::Segments) {
        QPainterPath rows;
        const qreal pitch = r.height() / 10;
        for (int i = 0; i < 10; ++i)
            rows.addRect(QRectF(r.left(), i * pitch, r.width(), pitch * 0.72));
        p.save();
        p.setClipPath(rows, Qt::IntersectClip);
        p.fillPath(bars, grad);
        p.restore();
    } else {
        p.fillPath(bars, grad);
    }

    // 柱尖高光一次填充
    p.setPen(Qt::NoPen);
    p.setBrush(Theme::spectrumPeak);
    QPainterPath caps;
    for (int i = 0; i < n; ++i) {
        const qreal y = r.bottom() - m_peaks[i] * r.height();
        caps.addRect(QRectF(i * (barW + gap), y, barW, 1.5));
    }
    p.drawPath(caps);
}
