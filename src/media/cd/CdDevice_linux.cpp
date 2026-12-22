#include "CdDevice.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSocketNotifier>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <linux/cdrom.h>
#include <linux/netlink.h>
#include <scsi/sg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace Cd {
namespace {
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
    if (error == ENOENT || error == ENXIO || error == ENODEV || error == ENOMEDIUM) return Status::Removed;
    return Status::ReadError;
}

QByteArray attribute(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.read(256).trimmed() : QByteArray();
}

QByteArray mediumStamp(int fd) {
    // 与内核 ABI 一致；旧发行版的编译头不一定声明这个 ioctl。
    constexpr unsigned long kTimedMediaChange = 0x5396;
    struct {
        qint64 timestamp = 0;
        quint64 flags = 0;
    } change;
    if (ioctl(fd, kTimedMediaChange, &change) == 0) return QByteArray::number(change.timestamp);
    return {};
}

bool changed(int fd, const QByteArray &expected) {
    if (!expected.isEmpty()) return mediumStamp(fd) != expected;
    return ioctl(fd, CDROM_MEDIA_CHANGED, CDSL_CURRENT) > 0;
}

Toc fullToc(int fd) {
    constexpr int kBuffer = 8192;
    QByteArray bytes(kBuffer, Qt::Uninitialized);
    // MMC READ TOC，格式 2（完整 TOC），包含每会话独立的 A2。
    std::array<unsigned char, 10> cmd{0x43, 2, 2, 0, 0, 0, 0, kBuffer >> 8, kBuffer & 0xff, 0};
    std::array<unsigned char, 64> sense{};
    sg_io_hdr_t io{};
    io.interface_id = 'S';
    io.dxfer_direction = SG_DXFER_FROM_DEV;
    io.cmd_len = static_cast<unsigned char>(cmd.size());
    io.mx_sb_len = static_cast<unsigned char>(sense.size());
    io.dxfer_len = kBuffer;
    io.dxferp = bytes.data();
    io.cmdp = cmd.data();
    io.sbp = sense.data();
    io.timeout = 3000;
    if (ioctl(fd, SG_IO, &io) < 0 || (io.info & SG_INFO_OK_MASK) != SG_INFO_OK || io.resid < 0 || io.resid > kBuffer)
        return {};
    return parseFullToc(QByteArrayView(bytes.constData(), kBuffer - io.resid));
}

Toc singleSessionToc(int fd) {
    cdrom_multisession session{};
    session.addr_format = CDROM_LBA;
    if (ioctl(fd, CDROMMULTISESSION, &session) < 0 || session.addr.lba != 0 || session.xa_flag) return {};
    cdrom_tochdr header{};
    if (ioctl(fd, CDROMREADTOCHDR, &header) < 0 || header.cdth_trk0 < 1 || header.cdth_trk0 > header.cdth_trk1 ||
        header.cdth_trk1 > 99)
        return {};
    Toc toc;
    for (int number = header.cdth_trk0; number <= int(header.cdth_trk1) + 1; ++number) {
        cdrom_tocentry entry{};
        const int track = number <= header.cdth_trk1 ? number : CDROM_LEADOUT;
        entry.cdte_track = static_cast<unsigned char>(track);
        entry.cdte_format = CDROM_LBA;
        if (ioctl(fd, CDROMREADTOCENTRY, &entry) < 0) return {};
        toc.entries.append({1, track, entry.cdte_addr.lba, (entry.cdte_ctrl & CDROM_DATA_TRACK) != 0});
    }
    return toc;
}

class Watch final : public QObject {
public:
    explicit Watch(std::function<void(Change)> notify) : m_notify(std::move(notify)) {
        m_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
        if (m_fd < 0) return;
        sockaddr_nl address{};
        address.nl_family = AF_NETLINK;
        address.nl_groups = 1;
        if (bind(m_fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0) return;
        m_notifier = std::make_unique<QSocketNotifier>(m_fd, QSocketNotifier::Read);
        connect(m_notifier.get(), &QSocketNotifier::activated, this, &Watch::drain);
    }
    ~Watch() override {
        m_notifier.reset();
        if (m_fd >= 0) ::close(m_fd);
    }

private:
    void drain() {
        std::array<char, 8192> buffer{};
        // 有界排空，避免其他设备的事件拖住 Qt 线程。
        for (int i = 0; i < 32; ++i) {
            sockaddr_nl source{};
            socklen_t length = sizeof(source);
            const auto count =
                recvfrom(m_fd, buffer.data(), buffer.size(), MSG_TRUNC, reinterpret_cast<sockaddr *>(&source), &length);
            if (count <= 0) {
                if (errno == ENOBUFS) m_notify({});
                break;
            }
            if (source.nl_pid != 0 || count > qsizetype(buffer.size())) continue;
            const auto fields = QByteArray(buffer.data(), count).split('\0');
            if (!fields.contains("SUBSYSTEM=block") || !fields.contains("DEVTYPE=disk")) continue;
            if (fields.contains("ACTION=remove") || fields.contains("DISK_MEDIA_CHANGE=1")) {
                for (const auto &field : fields) {
                    if (!field.startsWith("DEVPATH=/devices/")) continue;
                    m_notify({QStringLiteral("/sys") + QString::fromUtf8(field.sliced(8)), 0, {}});
                    break;
                }
            } else if (fields.contains("ACTION=add") || fields.contains("ACTION=change")) {
                m_notify({});
            }
        }
    }
    const std::function<void(Change)> m_notify;
    int m_fd = -1;
    std::unique_ptr<QSocketNotifier> m_notifier;
};

class LinuxBackend final : public Backend {
public:
    QList<Device> devices() override {
        const QDir blocks(QStringLiteral("/sys/class/block"));
        QList<Device> result;
        for (const auto &entry : blocks.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString base = entry.absoluteFilePath();
            const QString canonical = entry.canonicalFilePath();
            if (canonical.isEmpty() || attribute(base + QStringLiteral("/device/type")) != "5") continue;
            const QString name = entry.fileName();
            result.append({canonical, QStringLiteral("/dev/") + name, QStringLiteral("光驱 (%1)").arg(name),
                           attribute(base + QStringLiteral("/diskseq"))});
        }
        return result;
    }

    Probe probe(const Device &device) override {
        const File file(device.path);
        if (file.fd < 0 || ioctl(file.fd, CDROM_DRIVE_STATUS, CDSL_CURRENT) != CDS_DISC_OK) return {};
        const auto stamp = mediumStamp(file.fd);
        const bool mediaChanged = stamp.isEmpty() && changed(file.fd, stamp);
        auto toc = fullToc(file.fd);
        if (toc.entries.isEmpty()) toc = singleSessionToc(file.fd);
        if (changed(file.fd, stamp)) return {};
        return {std::move(toc), stamp, mediaChanged};
    }

    Sectors read(const Device &device, const QByteArray &medium, int lba, int count) override {
        const File file(device.path);
        if (file.fd < 0) return {{}, ioStatus(errno)};
        if (changed(file.fd, medium)) return {{}, Status::Removed};
        QByteArray bytes(qsizetype(count) * kSectorBytes, Qt::Uninitialized);
        cdrom_read_audio request{};
        request.addr_format = CDROM_LBA;
        request.addr.lba = lba;
        request.nframes = count;
        request.buf = reinterpret_cast<unsigned char *>(bytes.data());
        if (ioctl(file.fd, CDROMREADAUDIO, &request) < 0) return {{}, ioStatus(errno)};
        if (changed(file.fd, medium)) return {{}, Status::Removed};
        return {std::move(bytes), Status::Ok, ByteOrder::Little};
    }

    std::unique_ptr<QObject> watch(std::function<void(Change)> notify) override {
        return std::make_unique<Watch>(std::move(notify));
    }
};
} // namespace

std::shared_ptr<Backend> nativeBackend() {
    return std::make_shared<LinuxBackend>();
}
} // namespace Cd
