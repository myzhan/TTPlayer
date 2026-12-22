#include "NesWindow.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QVBoxLayout>
#include <SDL3/SDL.h>
#include <algorithm>

namespace {
unsigned keyButton(int key) {
    switch (key) {
    case Qt::Key_Up:
        return NES_UP;
    case Qt::Key_Down:
        return NES_DOWN;
    case Qt::Key_Left:
        return NES_LEFT;
    case Qt::Key_Right:
        return NES_RIGHT;
    case Qt::Key_X:
        return NES_A;
    case Qt::Key_Z:
        return NES_B;
    case Qt::Key_Shift:
        return NES_SELECT;
    case Qt::Key_Enter:
    case Qt::Key_Return:
        return NES_START;
    default:
        return 0;
    }
}
} // namespace

struct NesWindow::Devices {
    Devices() {
        // SDL 不接管 Qt 的窗口；焦点限制由 NesWindow 在取样时执行。
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        gamepads = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        if (gamepads) {
            SDL_SetJoystickEventsEnabled(false);
            SDL_SetGamepadEventsEnabled(false);
        }
        if (qEnvironmentVariableIntValue("TTPLAYER_SILENT_OUTPUT") != 0) return;
        audio = SDL_InitSubSystem(SDL_INIT_AUDIO);
        if (!audio) return;
        const SDL_AudioSpec spec{SDL_AUDIO_F32, 1, NES_AUDIO_RATE};
        stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (stream) SDL_ResumeAudioStreamDevice(stream);
    }

    ~Devices() {
        if (pad) SDL_CloseGamepad(pad);
        if (stream) SDL_DestroyAudioStream(stream);
        if (gamepads) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        if (audio) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }

    bool gamepads = false;
    bool audio = false;
    SDL_Gamepad *pad = nullptr;
    SDL_AudioStream *stream = nullptr;
};

NesWindow::NesWindow(const QString &path) {
    const QFileInfo info(path);
    QFile file(path);
    if (!info.isFile() || info.size() < 16 || info.size() > NES_ROM_LIMIT || !file.open(QIODevice::ReadOnly)) return;
    m_rom = file.read(NES_ROM_LIMIT + 1);
    if (file.error() != QFileDevice::NoError || m_rom.size() != info.size()) return;
    m_core.reset(nesCoreOpen(reinterpret_cast<uint8_t *>(m_rom.data()), size_t(m_rom.size())));
    if (!m_core) return;

    setWindowTitle(QStringLiteral("FC 模拟器 — %1").arg(info.fileName()));
    setFocusPolicy(Qt::StrongFocus);
    m_frame.fill(Qt::black);
    auto *layout = new QVBoxLayout(this);
    m_display = new QWidget(this);
    m_display->setMinimumSize(NES_WIDTH, NES_HEIGHT);
    layout->addWidget(m_display, 1);
    auto *controls = new QLabel(QStringLiteral("方向键移动 · X：A · Z：B · 回车：开始 · Shift：选择\n"
                                               "手柄：方向键 / 左摇杆 · 右侧面键：A · 下方面键：B · Start / Back"),
                                this);
    controls->setWordWrap(true);
    layout->addWidget(controls);
    resize(530, 560);

    m_devices = std::make_unique<Devices>();
    m_timer.setTimerType(Qt::PreciseTimer);
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &NesWindow::tick);
}

NesWindow::~NesWindow() = default;

unsigned NesWindow::gamepadButtons() {
    auto &devices = *m_devices;
    if (!devices.gamepads) return 0;
    SDL_PumpEvents();
    SDL_UpdateGamepads();
    if (devices.pad && !SDL_GamepadConnected(devices.pad)) {
        SDL_CloseGamepad(devices.pad);
        devices.pad = nullptr;
    }
    if (!devices.pad) {
        int count = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&count);
        for (int i = 0; ids && i < count && !devices.pad; ++i)
            devices.pad = SDL_OpenGamepad(ids[i]);
        SDL_free(ids);
    }
    if (!devices.pad) return 0;

    const auto pressed = [&devices](SDL_GamepadButton button) { return SDL_GetGamepadButton(devices.pad, button); };
    constexpr int deadZone = 16000;
    const int x = SDL_GetGamepadAxis(devices.pad, SDL_GAMEPAD_AXIS_LEFTX);
    const int y = SDL_GetGamepadAxis(devices.pad, SDL_GAMEPAD_AXIS_LEFTY);
    unsigned buttons = 0;
    if (pressed(SDL_GAMEPAD_BUTTON_EAST)) buttons |= NES_A;
    if (pressed(SDL_GAMEPAD_BUTTON_SOUTH)) buttons |= NES_B;
    if (pressed(SDL_GAMEPAD_BUTTON_START)) buttons |= NES_START;
    if (pressed(SDL_GAMEPAD_BUTTON_BACK)) buttons |= NES_SELECT;
    if (pressed(SDL_GAMEPAD_BUTTON_DPAD_UP) || y < -deadZone) buttons |= NES_UP;
    if (pressed(SDL_GAMEPAD_BUTTON_DPAD_DOWN) || y > deadZone) buttons |= NES_DOWN;
    if (pressed(SDL_GAMEPAD_BUTTON_DPAD_LEFT) || x < -deadZone) buttons |= NES_LEFT;
    if (pressed(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || x > deadZone) buttons |= NES_RIGHT;
    return buttons;
}

bool NesWindow::drawFrame(unsigned buttons) {
    const float *audio = nullptr;
    const int count = nesCoreFrame(m_core.get(), buttons, reinterpret_cast<uint32_t *>(m_frame.bits()), &audio);
    if (count < 0) return false;
    if (auto *stream = m_devices->stream; stream && count > 0) {
        constexpr int maxQueued = NES_AUDIO_RATE / 10 * int(sizeof(float));
        if (SDL_GetAudioStreamQueued(stream) < maxQueued)
            SDL_PutAudioStreamData(stream, audio, count * int(sizeof(float)));
    }
    update(m_display->geometry());
    return true;
}

void NesWindow::tick() {
    if (!isVisible() || isMinimized()) return;
    if (!drawFrame(isActiveWindow() ? m_keys | gamepadButtons() : 0U)) {
        QCoreApplication::exit(kRuntimeError);
        return;
    }
    const auto now = m_clock.nsecsElapsed();
    const auto interval = qint64(nesCoreFrameNs(m_core.get()));
    m_nextFrameNs += interval;
    if (m_nextFrameNs < now - interval) m_nextFrameNs = now + interval;
    m_timer.start(int(std::max<qint64>(0, m_nextFrameNs - now + 999999) / 1000000));
}

bool NesWindow::event(QEvent *event) {
    if (event->type() == QEvent::WindowDeactivate || event->type() == QEvent::FocusOut) m_keys = 0;
    return QWidget::event(event);
}

void NesWindow::keyPressEvent(QKeyEvent *event) {
    if (const unsigned button = keyButton(event->key())) {
        m_keys |= button;
        event->accept();
    } else {
        QWidget::keyPressEvent(event);
    }
}

void NesWindow::keyReleaseEvent(QKeyEvent *event) {
    if (const unsigned button = keyButton(event->key())) {
        if (!event->isAutoRepeat()) m_keys &= ~button;
        event->accept();
    } else {
        QWidget::keyReleaseEvent(event);
    }
}

void NesWindow::paintEvent(QPaintEvent *) {
    if (!m_display) return;
    QPainter painter(this);
    const auto area = m_display->geometry();
    painter.fillRect(area, Qt::black);
    const QSize size = m_frame.size().scaled(area.size(), Qt::KeepAspectRatio);
    const auto origin = area.topLeft() + QPoint((area.width() - size.width()) / 2, (area.height() - size.height()) / 2);
    painter.drawImage(QRect(origin, size), m_frame);
}

void NesWindow::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    if (!m_core) return;
    m_clock.start();
    m_nextFrameNs = 0;
    m_timer.start(0);
}

void NesWindow::hideEvent(QHideEvent *event) {
    m_timer.stop();
    m_keys = 0;
    if (m_devices && m_devices->stream) SDL_ClearAudioStream(m_devices->stream);
    QWidget::hideEvent(event);
}
