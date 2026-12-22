#pragma once

#include "platform/NesCore.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QImage>
#include <QTimer>
#include <QWidget>
#include <memory>

class NesWindow final : public QWidget {
public:
    explicit NesWindow(const QString &path);
    ~NesWindow() override;
    bool loaded() const { return bool(m_core); }

    static constexpr int kRomError = 2;
    static constexpr int kRuntimeError = 3;

protected:
    bool event(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    friend class RegressionTests;
    struct Devices;
    unsigned gamepadButtons();
    bool drawFrame(unsigned buttons);
    void tick();

    QByteArray m_rom;
    std::unique_ptr<NesCore, decltype(&nesCoreClose)> m_core{nullptr, nesCoreClose};
    std::unique_ptr<Devices> m_devices;
    QImage m_frame{NES_WIDTH, NES_HEIGHT, QImage::Format_RGBA8888};
    QWidget *m_display = nullptr;
    QTimer m_timer;
    QElapsedTimer m_clock;
    qint64 m_nextFrameNs = 0;
    unsigned m_keys = 0;
};
