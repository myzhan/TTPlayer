#pragma once

#include "CdDevice.h"

#include <QThreadPool>
#include <condition_variable>
#include <mutex>

class StreamSource;

namespace Cd {
// 一个 owner 对应一台物理驱动器。即使调用方已取消，原生 I/O 仍由它收束。
class Drive final {
public:
    explicit Drive(std::shared_ptr<Backend> backend, std::function<void(uint64_t)> onRemoved = {});
    ~Drive();

    void probe(Device device, std::function<void(Probe)> deliver);
    void publish(uint64_t generation);
    void invalidate();
    void wake();
    void shutdown();
    bool idle() const;
    bool matches(uint64_t generation) const;
    Sectors read(const Device &device, const QByteArray &medium, uint64_t generation, int lba, int count,
                 const std::function<bool()> &cancelled);

private:
    const std::shared_ptr<Backend> m_backend;
    const std::function<void(uint64_t)> m_onRemoved;
    QThreadPool m_worker;
    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    uint64_t m_generation = 0;
    bool m_stopped = false;
};

struct Disc {
    Device device;
    QByteArray medium;
    uint64_t generation = 0;
    QList<TrackRange> tracks;
    std::shared_ptr<Drive> drive;
};

std::shared_ptr<StreamSource> openTrack(const Disc &disc, int number,
                                        std::shared_ptr<const std::atomic<bool>> cancel = {});
} // namespace Cd
