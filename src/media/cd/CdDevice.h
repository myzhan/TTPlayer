#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

class QObject;

namespace Cd {
inline constexpr int kSectorBytes = 2352;
inline constexpr int kSectorsPerSecond = 75;
inline constexpr int kSampleRate = 44100;
inline constexpr int kReadSectors = 12;
inline constexpr int kLeadOut = 0xaa;

struct TrackRange {
    int number = 0;
    int start = 0;
    int end = 0; // LBA，右开区间
    bool operator==(const TrackRange &) const = default;
};

struct TocEntry {
    int session = 0;
    int number = 0;
    int lba = -1;
    bool data = false;
    bool operator==(const TocEntry &) const = default;
};

struct Toc {
    QList<TocEntry> entries;
    bool operator==(const Toc &) const = default;
};

QList<TrackRange> audioTracks(const Toc &toc);
Toc parseFullToc(QByteArrayView bytes);

struct Device {
    QString id;
    QString path;
    QString label;
    QByteArray medium; // 设备枚举能提供的盘实例标记，例如 IORegistry entry ID。
    quint32 notificationMask = 0;
    bool operator==(const Device &) const = default;
};

struct Probe {
    struct DeviceDetails {
        QString label;
        quint32 notificationMask = 0;
    };
    Toc toc;
    QByteArray medium;         // 驱动器报告的介质变更计数或时间戳。
    bool mediaChanged = false; // 只有破坏性变更查询的旧驱动器使用。
    std::optional<DeviceDetails> details{};
};

enum class Status : uint8_t { Ok, Permission, Removed, ReadError };
enum class ByteOrder : uint8_t { Little, Big };

struct Sectors {
    QByteArray bytes;
    Status status = Status::ReadError;
    ByteOrder order = ByteOrder::Big;
};

// 通知只标识受影响设备；无标识表示重新枚举，但不使其他盘的代际失效。
struct Change {
    QString id;
    quint32 mask = 0;
    QByteArray removedMedium;
    QString interfacePath{};
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual QList<Device> devices() = 0;
    // 同一 id 的 probe 和 read 由 owner 串行调用，不同 id 可以并行。
    virtual Probe probe(const Device &device) = 0;
    virtual Sectors read(const Device &device, const QByteArray &medium, int lba, int count) = 0;
    // 在 Qt 线程注册；回调只投递通知，不调用阻塞设备 I/O。
    virtual std::unique_ptr<QObject> watch(std::function<void(Change)> notify);
};

std::shared_ptr<Backend> nativeBackend();
QString errorText(Status status);
} // namespace Cd
