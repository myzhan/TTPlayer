#pragma once

#include "CdStream.h"

#include <QMap>
#include <QObject>
#include <QTimer>

namespace Cd {
// Qt 线程只管理快照/代际；枚举、TOC 和音频扇区都由明确的后台 owner 执行。
class Catalog final : public QObject {
    Q_OBJECT
public:
    explicit Catalog(std::shared_ptr<Backend> backend = nativeBackend(), QObject *parent = nullptr);
    ~Catalog() override;
    void start();
    void refresh();
    QList<Disc> discs() const;

signals:
    void changed();

private:
    struct State {
        Device device;
        std::optional<Probe::DeviceDetails> details;
        std::shared_ptr<Drive> drive;
        Disc disc;
        uint64_t probeTicket = 0;
        bool present = false;
        bool probing = false;
        bool needsProbe = false;
    };
    void notify(const Change &change);
    void enumerate();
    void acceptDevices(uint64_t revision, const QList<Device> &devices);
    void startProbe(State &state);
    void acceptProbe(const QString &id, uint64_t ticket, const Probe &probe);
    void readRemoved(const QString &id, uint64_t generation);
    static bool invalidate(State &state);

    const std::shared_ptr<Backend> m_backend;
    std::unique_ptr<QObject> m_watch;
    QThreadPool m_topology;
    QTimer m_poll;
    QTimer m_debounce;
    QMap<QString, State> m_states;
    uint64_t m_revision = 0;
    uint64_t m_generation = 0;
    bool m_started = false;
    bool m_scanning = false;
    bool m_scanAgain = false;
};
} // namespace Cd
