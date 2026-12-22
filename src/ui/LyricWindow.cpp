#include "LyricWindow.h"
#include "Theme.h"
#include "Painter.h"

#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QStyle>
#include <QVBoxLayout>
#include <QtMath>

LyricWindow::LyricWindow(PlayerController *controller, QWidget *parent)
    : SkinWindow(QStringLiteral("歌词"), TitleButtons::None, parent), m_controller(controller) {
    resize(480, 260 + 30); // 高度补上自绘标题条（~30）
    setMinimumSize(320, 160);

    auto *layout = new QVBoxLayout(body());
    layout->setContentsMargins(14, 10, 14, 10);
    m_plainText = new QPlainTextEdit(body());
    m_plainText->setObjectName(QStringLiteral("plainLyrics"));
    m_plainText->setReadOnly(true);
    m_plainText->setFrameShape(QFrame::NoFrame);
    m_plainText->setFont(Fonts::base);
    m_plainText->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    layout->addWidget(m_plainText);
    auto *bar = m_plainText->verticalScrollBar();
    const int barWidth = bar->sizeHint().width();
    const int minHandle = bar->style()->pixelMetric(QStyle::PM_ScrollBarSliderMin, nullptr, bar);
    const auto updateTextStyle = [this, bar, barWidth, minHandle] {
        m_plainText->setStyleSheet(QStringLiteral("QPlainTextEdit{background:transparent;color:%1;border:none;}")
                                       .arg(Theme::inkOnGlass.name()));
        m_plainText->setAutoFillBackground(false);
        m_plainText->viewport()->setAutoFillBackground(false);
        QColor handle = Theme::inkOnGlassSoft;
        handle.setAlphaF(GlassStyle::enabled() ? GlassStyle::glassAlpha() : 1.0f);
        bar->setStyleSheet(
            QStringLiteral(
                "QScrollBar:vertical{background:transparent;width:%1px;margin:0;border:none;}"
                "QScrollBar::handle:vertical{background:rgba(%2,%3,%4,%5);border-radius:3px;min-height:%6px;}"
                "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0;background:transparent;}"
                "QScrollBar::add-page:vertical,QScrollBar::sub-page:vertical{background:transparent;}")
                .arg(barWidth)
                .arg(handle.red())
                .arg(handle.green())
                .arg(handle.blue())
                .arg(handle.alpha())
                .arg(minHandle));
        bar->setAutoFillBackground(false);
    };
    connect(&GlassNotifier::instance(), &GlassNotifier::changed, this, updateTextStyle);
    updateTextStyle();

    constexpr int kScrollMs = 220;
    m_scrollAnimation.setDuration(kScrollMs);
    m_scrollAnimation.setEasingCurve(QEasingCurve::OutCubic);
    connect(&m_scrollAnimation, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
        m_scrollIndex = value.toReal();
        update(body()->geometry());
    });

    connect(m_controller, &PlayerController::trackChanged, this, &LyricWindow::reload);
    connect(m_controller, &PlayerController::lyricShiftChanged, this, &LyricWindow::reload);
    connect(m_controller, &PlayerController::positionTicked, this, [this](double pos, double) {
        // 查行只认控制器对齐后的歌词时间轴（整盘词加段起点、用户校准减掉）
        const int idx = m_lyric.lineIndexAt(m_controller->alignedLyricTime(pos));
        if (idx == m_index) return;
        // 高亮立即跟上。相邻行从当前画面继续滚；跨多行定位直接落到目标。
        const bool animate = isVisible() && !isMinimized() && qAbs(idx - m_index) == 1;
        m_index = idx;
        m_scrollAnimation.stop();
        if (animate) {
            m_scrollAnimation.setStartValue(m_scrollIndex);
            m_scrollAnimation.setEndValue(qreal(m_index));
            m_scrollAnimation.start();
        } else {
            m_scrollIndex = m_index;
        }
        update(body()->geometry());
    });
    reload();
}

void LyricWindow::reload() {
    m_scrollAnimation.stop();
    m_lyric = m_controller->currentLyric(); // 控制器统一持有当前歌词
    m_index = m_lyric.lineIndexAt(m_controller->alignedLyricTime(m_controller->position()));
    m_scrollIndex = m_index;
    if (m_plainText->toPlainText() != m_lyric.plainText()) m_plainText->setPlainText(m_lyric.plainText());
    m_plainText->setVisible(!m_lyric.plainText().isEmpty());
    update();
}

void LyricWindow::hideEvent(QHideEvent *event) {
    m_scrollAnimation.stop();
    m_scrollIndex = m_index;
    SkinWindow::hideEvent(event);
}

void LyricWindow::paintBody(QPainter *p, const QRectF &r) {
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    p->translate(r.topLeft());
    const QRectF box(0, 0, r.width(), r.height());
    // 统一毛玻璃：与主窗/列表窗同一层浅玻璃（不再铺深蓝 well），单一 alpha。
    const float wA = GlassStyle::enabled() ? GlassStyle::wellAlpha() : 1.0f;
    Painter::drawWell(p, box.adjusted(0.5, 0.5, -0.5, -0.5), Theme::windowTop, Theme::windowBottom, wA, 5);

    const QRectF area = box.adjusted(14, 10, -14, -10);
    if (m_lyric.isEmpty()) {
        p->setFont(Fonts::title);
        p->setPen(Theme::inkOnGlassSoft);
        p->drawText(area, Qt::AlignCenter, QStringLiteral("纯音乐 / 无歌词"));
        p->restore();
        return;
    }

    if (!m_lyric.isTimed()) {
        p->restore(); // 纯文本由透明只读控件绘制、滚动与复制。
        return;
    }
    const auto &lines = m_lyric.lines();
    const qreal lineH = 30;
    const qreal center = area.center().y();
    const qreal visibleRows = area.height() / (2 * lineH) + 1;
    const int first = qMax(0, qCeil(m_scrollIndex - visibleRows));
    const int last = qMin(int(lines.size()) - 1, qFloor(m_scrollIndex + visibleRows));
    p->setClipRect(box, Qt::IntersectClip);
    for (int i = first; i <= last; ++i) {
        const qreal y = center + (i - m_scrollIndex) * lineH;
        const int dist = qAbs(i - m_index);
        QFont f = Fonts::base;
        QColor color = Theme::inkOnGlassSoft;
        if (dist == 0) {
            f = Fonts::title;
#ifndef Q_OS_WIN
            f.setPixelSize(17);
#endif
            f.setBold(true);
            color = Theme::inkOnGlassAccent;
        } else if (dist == 1) {
            color = Theme::inkOnGlass;
        }
        // 越远越淡
        float alpha = dist == 0 ? 1.0f : (dist == 1 ? 0.7f : 0.35f);
        color.setAlphaF(color.alphaF() * alpha);
        p->setFont(f);
        p->setPen(color);
        const QRectF rr(area.left(), y - lineH / 2, area.width(), lineH);
        p->drawText(rr, Qt::AlignCenter, lines[i].text);
    }
    p->restore();
}
