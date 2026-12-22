#include "CdDevice.h"

#include <QFile>
#include <QObject>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/storage/IOCDMediaBSDClient.h>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace Cd {
namespace {
constexpr auto kMediaClass = "IOCDMedia";
constexpr int kTocBuffer = 8192;

class Entry {
public:
    explicit Entry(io_object_t object = IO_OBJECT_NULL) : value(object) {}
    ~Entry() {
        if (value) IOObjectRelease(value);
    }
    Entry(const Entry &) = delete;
    Entry &operator=(const Entry &) = delete;
    io_object_t value;
};

QByteArray mediaId(io_registry_entry_t entry) {
    uint64_t id = 0;
    return IORegistryEntryGetRegistryEntryID(entry, &id) == KERN_SUCCESS ? QByteArray::number(qulonglong(id))
                                                                         : QByteArray();
}

QString bsdName(io_registry_entry_t entry) {
    const auto property = IORegistryEntryCreateCFProperty(entry, CFSTR("BSD Name"), kCFAllocatorDefault, 0);
    if (!property) return {};
    QString name;
    if (CFGetTypeID(property) == CFStringGetTypeID()) name = QString::fromCFString(static_cast<CFStringRef>(property));
    CFRelease(property);
    return name;
}

class File {
public:
    explicit File(const QString &path)
        : fd(::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)) {}
    ~File() {
        if (fd >= 0) ::close(fd);
    }
    File(const File &) = delete;
    File &operator=(const File &) = delete;
    const int fd;
};

Status ioStatus(int error) {
    if (error == EACCES || error == EPERM) return Status::Permission;
    if (error == ENOENT || error == ENODEV || error == ENXIO) return Status::Removed;
    return Status::ReadError;
}

bool matches(const Device &device) {
    if (device.medium.isEmpty()) return false;
    const auto bsd = QFile::encodeName(device.path.mid(6)); // /dev/rdiskN → diskN
    const Entry current(
        IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, bsd.constData())));
    return current.value && mediaId(current.value) == device.medium;
}

class Watch final : public QObject {
public:
    explicit Watch(std::function<void(Change)> notify) : m_notify(std::move(notify)) {
        m_port = IONotificationPortCreate(kIOMainPortDefault);
        if (!m_port) return;
        m_source = IONotificationPortGetRunLoopSource(m_port);
        if (!m_source) return;
        CFRunLoopAddSource(CFRunLoopGetMain(), m_source, kCFRunLoopCommonModes);
        IOServiceAddMatchingNotification(m_port, kIOFirstMatchNotification, IOServiceMatching(kMediaClass), arrived,
                                         this, &m_added);
        IOServiceAddMatchingNotification(m_port, kIOTerminatedNotification, IOServiceMatching(kMediaClass), removed,
                                         this, &m_removed);
        drain(m_added);
        drain(m_removed);
    }
    ~Watch() override {
        if (m_source) CFRunLoopRemoveSource(CFRunLoopGetMain(), m_source, kCFRunLoopCommonModes);
        if (m_added) IOObjectRelease(m_added);
        if (m_removed) IOObjectRelease(m_removed);
        if (m_port) IONotificationPortDestroy(m_port);
    }

private:
    static void drain(io_iterator_t iterator) {
        if (!iterator) return;
        for (;;) {
            const Entry entry(IOIteratorNext(iterator));
            if (!entry.value) break;
        }
    }
    static void arrived(void *context, io_iterator_t iterator) {
        drain(iterator);
        static_cast<Watch *>(context)->m_notify({});
    }
    static void removed(void *context, io_iterator_t iterator) {
        auto &notify = static_cast<Watch *>(context)->m_notify;
        for (;;) {
            const Entry entry(IOIteratorNext(iterator));
            if (!entry.value) break;
            notify({{}, 0, mediaId(entry.value)});
        }
    }

    const std::function<void(Change)> m_notify;
    IONotificationPortRef m_port = nullptr;
    CFRunLoopSourceRef m_source = nullptr;
    io_iterator_t m_added = IO_OBJECT_NULL;
    io_iterator_t m_removed = IO_OBJECT_NULL;
};

class MacBackend final : public Backend {
public:
    QList<Device> devices() override {
        io_iterator_t iterator = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(kMediaClass), &iterator) != KERN_SUCCESS)
            return {};
        const Entry owner(iterator);
        QList<Device> devices;
        for (;;) {
            const Entry entry(IOIteratorNext(owner.value));
            if (!entry.value) break;
            io_registry_entry_t parent = IO_OBJECT_NULL;
            if (IORegistryEntryGetParentEntry(entry.value, kIOServicePlane, &parent) != KERN_SUCCESS) continue;
            const Entry physical(parent);
            const auto id = mediaId(physical.value);
            const auto medium = mediaId(entry.value);
            const QString bsd = bsdName(entry.value);
            if (id.isEmpty() || medium.isEmpty() || bsd.isEmpty()) continue;
            devices.append({QString::fromLatin1(id), QStringLiteral("/dev/r") + bsd,
                            QStringLiteral("光驱 (%1)").arg(bsd), medium});
        }
        return devices;
    }

    Probe probe(const Device &device) override {
        const File file(device.path);
        if (file.fd < 0 || !matches(device)) return {};
        QByteArray bytes(kTocBuffer, Qt::Uninitialized);
        dk_cd_read_toc_t request{};
        request.format = kCDTOCFormatTOC;
        request.formatAsTime = 1;
        request.bufferLength = kTocBuffer;
        request.buffer = bytes.data();
        if (ioctl(file.fd, DKIOCCDREADTOC, &request) < 0 || request.bufferLength > bytes.size() || !matches(device))
            return {};
        return {parseFullToc(QByteArrayView(bytes.constData(), request.bufferLength)), device.medium};
    }

    Sectors read(const Device &device, const QByteArray &, int lba, int count) override {
        const File file(device.path);
        if (file.fd < 0) return {{}, ioStatus(errno)};
        if (!matches(device)) return {{}, Status::Removed};
        QByteArray bytes(qsizetype(count) * kSectorBytes, Qt::Uninitialized);
        dk_cd_read_t request{};
        request.offset = uint64_t(lba) * kSectorBytes;
        request.sectorArea = kCDSectorAreaUser;
        request.sectorType = kCDSectorTypeCDDA;
        request.bufferLength = uint32_t(bytes.size());
        request.buffer = bytes.data();
        if (ioctl(file.fd, DKIOCCDREAD, &request) < 0) return {{}, ioStatus(errno)};
        if (!matches(device)) return {{}, Status::Removed};
        if (request.bufferLength != bytes.size()) return {};
        return {std::move(bytes), Status::Ok, ByteOrder::Little};
    }

    std::unique_ptr<QObject> watch(std::function<void(Change)> notify) override {
        return std::make_unique<Watch>(std::move(notify));
    }
};
} // namespace

std::shared_ptr<Backend> nativeBackend() {
    return std::make_shared<MacBackend>();
}
} // namespace Cd
