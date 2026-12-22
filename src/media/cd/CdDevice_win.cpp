#include "CdDevice.h"

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <windows.h>
#include <cfgmgr32.h>
#include <dbt.h>
#include <setupapi.h>
#include <winioctl.h>
#include <ntddcdrm.h>

namespace Cd {
namespace {
// GUID_DEVINTERFACE_CDROM；本地常量避免依赖 SDK 的 GUID 实例化顺序。
constexpr GUID kCdInterface{0x53f56308, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
constexpr int kTocBuffer = 8192;

class Handle {
public:
    Handle(const QString &path, DWORD access)
        : value(CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, 0, nullptr)) {}
    ~Handle() {
        if (valid()) CloseHandle(value);
    }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    bool valid() const { return value != INVALID_HANDLE_VALUE; }
    HANDLE value;
};

class DeviceInfo {
public:
    DeviceInfo()
        : value(SetupDiGetClassDevsW(&kCdInterface, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE)) {}
    ~DeviceInfo() {
        if (value != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(value);
    }
    DeviceInfo(const DeviceInfo &) = delete;
    DeviceInfo &operator=(const DeviceInfo &) = delete;
    HDEVINFO value;
};

Status ioStatus(DWORD error) {
    if (error == ERROR_ACCESS_DENIED) return Status::Permission;
    if (error == ERROR_INVALID_HANDLE || error == ERROR_FILE_NOT_FOUND || error == ERROR_DEVICE_NOT_CONNECTED ||
        error == ERROR_NO_MEDIA_IN_DRIVE || error == ERROR_NOT_READY || error == ERROR_MEDIA_CHANGED)
        return Status::Removed;
    return Status::ReadError;
}

QByteArray stamp(HANDLE device) {
    DWORD count = 0;
    DWORD size = 0;
    if (DeviceIoControl(device, IOCTL_STORAGE_CHECK_VERIFY2, nullptr, 0, &count, sizeof(count), &size, nullptr) &&
        size == sizeof(count))
        return QByteArray::number(count);
    return {};
}

QByteArray readToc(HANDLE device, UCHAR format, bool msf) {
    CDROM_READ_TOC_EX request{};
    request.Format = format;
    request.Msf = msf;
    QByteArray bytes(kTocBuffer, Qt::Uninitialized);
    DWORD size = 0;
    if (!DeviceIoControl(device, IOCTL_CDROM_READ_TOC_EX, &request, sizeof(request), bytes.data(), kTocBuffer, &size,
                         nullptr) ||
        size > kTocBuffer)
        return {};
    bytes.resize(size);
    return bytes;
}

Toc singleSessionToc(HANDLE device) {
    const auto session = readToc(device, CDROM_READ_TOC_EX_FORMAT_SESSION, false);
    if (session.size() < 4 || session.at(2) != 1 || session.at(3) != 1) return {};
    const auto bytes = readToc(device, CDROM_READ_TOC_EX_FORMAT_TOC, false);
    if (bytes.size() < 4) return {};
    const int size = qFromBigEndian<quint16>(bytes.constData()) + 2;
    const int first = uint8_t(bytes.at(2));
    const int last = uint8_t(bytes.at(3));
    if (first < 1 || last > 99 || first > last || size > bytes.size() || size != 4 + 8 * (last - first + 2)) return {};
    Toc toc;
    for (int i = 4; i < size; i += 8) {
        const auto *p = reinterpret_cast<const uint8_t *>(bytes.constData() + i);
        const int number = i + 8 == size ? kLeadOut : first + (i - 4) / 8;
        if (p[2] != number) return {};
        toc.entries.append({1, number, qFromBigEndian<qint32>(p + 4), (p[1] & 4) != 0});
    }
    return toc;
}

QPair<quint32, QString> aliases(const QString &path) {
    const Handle handle(path, 0);
    DWORD got = 0;
    STORAGE_DEVICE_NUMBER number{};
    if (!handle.valid() ||
        !DeviceIoControl(handle.value, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &number, sizeof(number), &got,
                         nullptr) ||
        got != sizeof(number))
        return {};
    const QString name = QStringLiteral("\\Device\\CdRom%1").arg(number.DeviceNumber);
    quint32 mask = 0;
    QString letter;
    const DWORD available = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        const quint32 bit = quint32(1) << i;
        if ((available & bit) == 0) continue;
        const std::array<wchar_t, 3> drive{wchar_t(L'A' + i), L':', L'\0'};
        std::array<wchar_t, 512> target{};
        if (QueryDosDeviceW(drive.data(), target.data(), DWORD(target.size())) == 0 ||
            name.compare(QString::fromWCharArray(target.data()), Qt::CaseInsensitive) != 0)
            continue;
        mask |= bit;
        if (letter.isEmpty()) letter = QString::fromWCharArray(drive.data());
    }
    return {mask, letter.isEmpty() ? QString::number(number.DeviceNumber + 1U) : letter};
}

class Watch final : public QObject, public QAbstractNativeEventFilter {
public:
    explicit Watch(std::function<void(Change)> notify) : m_notify(std::move(notify)) {
        QCoreApplication::instance()->installNativeEventFilter(this);
        CM_NOTIFY_FILTER filter{};
        filter.cbSize = sizeof(filter);
        filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
        filter.u.DeviceInterface.ClassGuid = kCdInterface;
        if (CM_Register_Notification(&filter, this, notification, &m_registration) != CR_SUCCESS)
            m_registration = nullptr;
    }
    ~Watch() override {
        if (m_registration) CM_Unregister_Notification(m_registration);
        QCoreApplication::instance()->removeNativeEventFilter(this);
    }
    bool nativeEventFilter(const QByteArray &, void *message, qintptr *) override {
        const auto *msg = static_cast<const MSG *>(message);
        if (!msg || msg->message != WM_DEVICECHANGE) return false;
        if (msg->wParam == DBT_DEVNODES_CHANGED) {
            m_notify({});
        } else if ((msg->wParam == DBT_DEVICEARRIVAL || msg->wParam == DBT_DEVICEREMOVECOMPLETE) && msg->lParam) {
            const auto *hdr = reinterpret_cast<const DEV_BROADCAST_HDR *>(msg->lParam);
            if (hdr->dbch_devicetype == DBT_DEVTYP_VOLUME && hdr->dbch_size >= sizeof(DEV_BROADCAST_VOLUME)) {
                const auto *volume = reinterpret_cast<const DEV_BROADCAST_VOLUME *>(hdr);
                if (volume->dbcv_flags & DBTF_MEDIA) m_notify({{}, volume->dbcv_unitmask, {}});
            }
        }
        return false;
    }

private:
    static DWORD CALLBACK notification(HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action,
                                       PCM_NOTIFY_EVENT_DATA data, DWORD) {
        if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL || action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) {
            auto *watch = static_cast<Watch *>(context);
            QString path;
            if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
                path = QString::fromWCharArray(data->u.DeviceInterface.SymbolicLink);
            QMetaObject::invokeMethod(
                watch, [watch, path = std::move(path)] { watch->m_notify({{}, 0, {}, path}); }, Qt::QueuedConnection);
        }
        return ERROR_SUCCESS;
    }
    const std::function<void(Change)> m_notify;
    HCMNOTIFICATION m_registration = nullptr;
};

class WindowsBackend final : public Backend {
public:
    QList<Device> devices() override {
        const DeviceInfo info;
        if (info.value == INVALID_HANDLE_VALUE) return {};
        QList<Device> devices;
        for (DWORD index = 0;; ++index) {
            SP_DEVICE_INTERFACE_DATA iface{};
            iface.cbSize = sizeof(iface);
            if (!SetupDiEnumDeviceInterfaces(info.value, nullptr, &kCdInterface, index, &iface)) break;
            DWORD size = 0;
            SetupDiGetDeviceInterfaceDetailW(info.value, &iface, nullptr, 0, &size, nullptr);
            if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) || size > 65536) continue;
            QByteArray buffer(size, Qt::Uninitialized);
            auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(buffer.data());
            detail->cbSize = sizeof(*detail);
            SP_DEVINFO_DATA node{};
            node.cbSize = sizeof(node);
            if (!SetupDiGetDeviceInterfaceDetailW(info.value, &iface, detail, size, nullptr, &node)) continue;
            std::array<wchar_t, MAX_DEVICE_ID_LEN> instance{};
            if (!SetupDiGetDeviceInstanceIdW(info.value, &node, instance.data(), DWORD(instance.size()), nullptr))
                continue;
            devices.append({QString::fromWCharArray(instance.data()).toCaseFolded(),
                            QString::fromWCharArray(detail->DevicePath),
                            {},
                            {}});
        }
        std::sort(devices.begin(), devices.end(), [](const Device &left, const Device &right) {
            return left.path.compare(right.path, Qt::CaseInsensitive) < 0;
        });
        return devices;
    }

    Probe probe(const Device &device) override {
        const auto [mask, name] = aliases(device.path);
        Probe result;
        if (!name.isEmpty()) result.details = Probe::DeviceDetails{QStringLiteral("光驱 (%1)").arg(name), mask};
        const Handle handle(device.path, GENERIC_READ);
        if (!handle.valid()) return result;
        const auto before = stamp(handle.value);
        auto toc = parseFullToc(readToc(handle.value, CDROM_READ_TOC_EX_FORMAT_FULL_TOC, true));
        if (toc.entries.isEmpty()) toc = singleSessionToc(handle.value);
        if (stamp(handle.value) != before) return result;
        result.toc = std::move(toc);
        result.medium = before;
        return result;
    }

    Sectors read(const Device &device, const QByteArray &medium, int lba, int count) override {
        const Handle handle(device.path, GENERIC_READ);
        if (!handle.valid()) return {{}, ioStatus(GetLastError())};
        if (!medium.isEmpty() && stamp(handle.value) != medium) return {{}, Status::Removed};
        RAW_READ_INFO info{};
        info.DiskOffset.QuadPart = int64_t(lba) * 2048;
        info.TrackMode = CDDA;
        info.SectorCount = ULONG(count);
        const DWORD expected = DWORD(count * kSectorBytes);
        QByteArray bytes(expected, Qt::Uninitialized);
        DWORD done = 0;
        if (!DeviceIoControl(handle.value, IOCTL_CDROM_RAW_READ, &info, sizeof(info), bytes.data(), expected, &done,
                             nullptr))
            return {{}, ioStatus(GetLastError())};
        if (!medium.isEmpty() && stamp(handle.value) != medium) return {{}, Status::Removed};
        if (done != expected) return {};
        return {std::move(bytes), Status::Ok, ByteOrder::Little};
    }

    std::unique_ptr<QObject> watch(std::function<void(Change)> notify) override {
        return std::make_unique<Watch>(std::move(notify));
    }
};
} // namespace

std::shared_ptr<Backend> nativeBackend() {
    return std::make_shared<WindowsBackend>();
}
} // namespace Cd
