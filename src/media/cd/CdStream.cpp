#include "CdStream.h"
#include "media/Decoder.h"

#include <QtEndian>
#include <algorithm>
#include <chrono>
#include <cstring>
extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
}

namespace Cd {
using namespace std::chrono_literals;

Drive::Drive(std::shared_ptr<Backend> backend, std::function<void(uint64_t)> onRemoved)
    : m_backend(std::move(backend)), m_onRemoved(std::move(onRemoved)) {
    m_worker.setMaxThreadCount(1);
}

Drive::~Drive() {
    shutdown();
}

void Drive::probe(Device device, std::function<void(Probe)> deliver) {
    const std::lock_guard lock(m_mutex);
    if (!m_stopped)
        m_worker.start(
            [this, device = std::move(device), deliver = std::move(deliver)] { deliver(m_backend->probe(device)); }, 1);
}

void Drive::publish(uint64_t generation) {
    const std::lock_guard lock(m_mutex);
    if (!m_stopped) m_generation = generation;
    m_changed.notify_all();
}

void Drive::invalidate() {
    publish(0);
}

void Drive::wake() {
    const std::lock_guard lock(m_mutex);
    m_changed.notify_all();
}

void Drive::shutdown() {
    {
        const std::lock_guard lock(m_mutex);
        m_stopped = true;
        m_generation = 0;
        m_changed.notify_all();
    }
    m_worker.clear();
    m_worker.waitForDone();
}

bool Drive::idle() const {
    return m_worker.activeThreadCount() == 0;
}

bool Drive::matches(uint64_t generation) const {
    const std::lock_guard lock(m_mutex);
    return generation != 0 && generation == m_generation;
}

Sectors Drive::read(const Device &device, const QByteArray &medium, uint64_t generation, int lba, int count,
                    const std::function<bool()> &cancelled) {
    struct Request {
        Sectors result;
        bool done = false;
        bool abandoned = false;
    };
    std::unique_lock lock(m_mutex);
    if (generation == 0 || generation != m_generation) return {{}, Status::Removed};
    if (cancelled()) return {};
    const auto request = std::make_shared<Request>();
    m_worker.start([this, request, device, medium, generation, lba, count] {
        {
            const std::lock_guard guard(m_mutex);
            if (request->abandoned || generation != m_generation) return;
        }
        // 仅写后台拥有的缓冲，不引用 Decoder 或调用者的输出缓冲。
        auto result = m_backend->read(device, medium, lba, count);
        const std::lock_guard guard(m_mutex);
        if (generation == m_generation && result.status == Status::Removed) {
            m_generation = 0;
            if (m_onRemoved) m_onRemoved(generation);
            m_changed.notify_all();
        } else if (!request->abandoned && generation == m_generation) {
            request->result = std::move(result);
            request->done = true;
            m_changed.notify_all();
        }
    });
    // 外部开流令牌可能只置原子位；显式 cancel() 和介质失效则直接唤醒。
    while (!request->done && generation == m_generation && !cancelled())
        m_changed.wait_for(lock, 15ms);
    request->abandoned = true;
    if (generation != m_generation) return {{}, Status::Removed};
    if (cancelled()) return {};
    return std::move(request->result);
}

namespace {
constexpr int kHeaderSize = 80;
constexpr int kFrameBytes = 4;

QByteArray waveHeader(int64_t bytes) {
    QByteArray header(kHeaderSize, '\0');
    auto *data = header.data();
    std::copy_n("RF64", 4, data);
    qToLittleEndian<quint32>(0xffffffffU, data + 4);
    std::copy_n("WAVEds64", 8, data + 8);
    qToLittleEndian<quint32>(28, data + 16);
    qToLittleEndian<quint64>(quint64(bytes + kHeaderSize - 8), data + 20);
    qToLittleEndian<quint64>(quint64(bytes), data + 28);
    qToLittleEndian<quint64>(quint64(bytes / kFrameBytes), data + 36);
    std::copy_n("fmt ", 4, data + 48);
    qToLittleEndian<quint32>(16, data + 52);
    qToLittleEndian<quint16>(1, data + 56);
    qToLittleEndian<quint16>(2, data + 58);
    qToLittleEndian<quint32>(kSampleRate, data + 60);
    qToLittleEndian<quint32>(kSampleRate * kFrameBytes, data + 64);
    qToLittleEndian<quint16>(kFrameBytes, data + 68);
    qToLittleEndian<quint16>(16, data + 70);
    std::copy_n("data", 4, data + 72);
    qToLittleEndian<quint32>(0xffffffffU, data + 76);
    return header;
}

class Source final : public StreamSource {
public:
    Source(const Disc &disc, TrackRange range, std::shared_ptr<const std::atomic<bool>> cancel)
        : m_device(disc.device), m_medium(disc.medium), m_generation(disc.generation), m_drive(disc.drive),
          m_range(range), m_externalCancel(std::move(cancel)),
          m_size(kHeaderSize + int64_t(range.end - range.start) * kSectorBytes),
          m_header(waveHeader(m_size - kHeaderSize)) {}

    bool seekable() const override { return true; }
    void cancel() override {
        m_cancelled.store(true);
        m_drive->wake();
    }
    QString ioError() const override { return errorText(m_drive->matches(m_generation) ? m_error : Status::Removed); }
    int64_t seek(int64_t offset, int whence) override {
        if (whence & AVSEEK_SIZE) return m_size;
        whence &= ~AVSEEK_FORCE;
        if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) return AVERROR(EINVAL);
        const int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? m_position : m_size;
        if (offset < -base || offset > m_size - base) return AVERROR(EINVAL);
        m_position = base + offset;
        return m_position;
    }
    int64_t read(uint8_t *buffer, int size) override {
        if (size < 0) return AVERROR(EINVAL);
        if (cancelled()) return AVERROR_EXIT;
        if (!m_drive->matches(m_generation)) m_error = Status::Removed;
        if (m_error != Status::Ok) return AVERROR(EIO);
        if (size == 0 || m_position == m_size) return 0;
        if (m_position < kHeaderSize) {
            const auto count = std::min<int64_t>(size, kHeaderSize - m_position);
            std::memcpy(buffer, m_header.constData() + m_position, size_t(count));
            m_position += count;
            return count;
        }
        const int64_t offset = m_position - kHeaderSize;
        const int lba = m_range.start + int(offset / kSectorBytes);
        if (lba < m_cachedLba || lba - m_cachedLba >= m_cache.size() / kSectorBytes) {
            const int count = std::min(kReadSectors, m_range.end - lba);
            auto result = m_drive->read(m_device, m_medium, m_generation, lba, count, [this] { return cancelled(); });
            if (cancelled()) return AVERROR_EXIT;
            if (result.status != Status::Ok || result.bytes.size() != qsizetype(count) * kSectorBytes) {
                m_error = result.status == Status::Ok ? Status::ReadError : result.status;
                return AVERROR(EIO);
            }
            if (result.order == ByteOrder::Big) {
                auto *bytes = result.bytes.data();
                for (qsizetype i = 0; i < result.bytes.size(); i += 2)
                    std::swap(bytes[i], bytes[i + 1]);
            }
            m_cache = std::move(result.bytes);
            m_cachedLba = lba;
        }
        if (!m_drive->matches(m_generation)) {
            m_error = Status::Removed;
            return AVERROR(EIO);
        }
        const int64_t cacheOffset = offset - int64_t(m_cachedLba - m_range.start) * kSectorBytes;
        const auto count = std::min<int64_t>(size, m_cache.size() - cacheOffset);
        std::memcpy(buffer, m_cache.constData() + cacheOffset, size_t(count));
        m_position += count;
        return count;
    }

private:
    bool cancelled() const { return m_cancelled.load() || (m_externalCancel && m_externalCancel->load()); }

    const Device m_device;
    const QByteArray m_medium;
    const uint64_t m_generation;
    const std::shared_ptr<Drive> m_drive;
    const TrackRange m_range;
    const std::shared_ptr<const std::atomic<bool>> m_externalCancel;
    const int64_t m_size;
    const QByteArray m_header;
    std::atomic<bool> m_cancelled{false};
    Status m_error = Status::Ok;
    int64_t m_position = 0;
    int m_cachedLba = -1;
    QByteArray m_cache;
};
} // namespace

std::shared_ptr<StreamSource> openTrack(const Disc &disc, int number, std::shared_ptr<const std::atomic<bool>> cancel) {
    if (!disc.drive || !disc.drive->matches(disc.generation)) return {};
    const auto found = std::ranges::find(disc.tracks, number, &TrackRange::number);
    if (found == disc.tracks.cend() || found->start < 0 || found->end <= found->start) return {};
    return std::make_shared<Source>(disc, *found, std::move(cancel));
}
} // namespace Cd
