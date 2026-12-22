#include "CdDevice.h"

#include <QMap>
#include <QObject>
#include <QtEndian>
#include <algorithm>
#include <iterator>

namespace Cd {
QList<TrackRange> audioTracks(const Toc &toc) {
    struct Session {
        QMap<int, TocEntry> tracks;
        bool conflict = false;
    };
    QMap<int, Session> sessions;
    for (const auto &entry : toc.entries) {
        if (entry.session < 1 || entry.session > 99 ||
            ((entry.number < 1 || entry.number > 99) && entry.number != kLeadOut))
            continue;
        auto &session = sessions[entry.session];
        const auto it = session.tracks.constFind(entry.number);
        if (it == session.tracks.cend())
            session.tracks.insert(entry.number, entry);
        else if (*it != entry)
            session.conflict = true;
    }

    QList<TrackRange> result;
    QMap<int, int> occurrences;
    for (auto s = sessions.cbegin(); s != sessions.cend(); ++s) {
        const auto &tracks = s->tracks;
        for (const auto &entry : tracks)
            if (entry.number != kLeadOut) ++occurrences[entry.number];
        if (s->conflict) continue;
        int previous = -1;
        bool ordered = true;
        for (const auto &entry : tracks) {
            if (entry.lba < 0) continue;
            if (entry.lba <= previous) ordered = false;
            previous = entry.lba;
        }
        if (!ordered) continue;
        int lower = 0;
        int upper = INT32_MAX;
        for (auto other = sessions.cbegin(); other != sessions.cend(); ++other) {
            if (other == s) continue;
            for (const auto &entry : other->tracks) {
                if (entry.lba < 0) continue;
                if (other.key() < s.key())
                    lower = std::max(lower, entry.lba);
                else
                    upper = std::min(upper, entry.lba);
            }
        }
        for (auto it = tracks.cbegin(); it != tracks.cend(); ++it) {
            if (it->number == kLeadOut || it->data || it->lba < lower) continue;
            const auto next = std::next(it);
            if (next == tracks.cend() || (next->number != it->number + 1 && next->number != kLeadOut) ||
                next->lba <= it->lba || next->lba > upper)
                continue;
            result.append({it->number, it->lba, next->lba});
        }
    }
    result.removeIf([&occurrences](const TrackRange &track) { return occurrences.value(track.number) != 1; });
    std::ranges::sort(result, {}, &TrackRange::number);
    return result;
}

Toc parseFullToc(QByteArrayView bytes) {
    constexpr int kHeader = 4;
    constexpr int kDescriptor = 11;
    if (bytes.size() < kHeader) return {};
    const int size = qFromBigEndian<quint16>(bytes.data()) + 2;
    const auto first = uint8_t(bytes[2]);
    const auto last = uint8_t(bytes[3]);
    if (size < kHeader || size > bytes.size() || (size - kHeader) % kDescriptor != 0 || first == 0 || first > last ||
        last > 99)
        return {};
    Toc toc;
    QMap<int, int> lastTracks;
    for (int i = kHeader; i < size; i += kDescriptor) {
        const auto *p = reinterpret_cast<const uint8_t *>(bytes.data() + i);
        const int session = p[0];
        if (session < first || session > last || (p[1] >> 4) != 1) continue;
        const int point = p[3];
        if (point == 0xa1) {
            const int number = p[8];
            if (number < 1 || number > 99 || (lastTracks.contains(session) && lastTracks.value(session) != number))
                lastTracks.insert(session, -1);
            else
                lastTracks.insert(session, number);
            continue;
        }
        if ((point < 1 || point > 99) && point != 0xa2) continue;
        const int lba = p[7] == 0 && p[8] <= 99 && p[9] < 60 && p[10] < kSectorsPerSecond
                            ? (p[8] * 60 + p[9]) * kSectorsPerSecond + p[10] - 150
                            : -1;
        toc.entries.append({session, point == 0xa2 ? kLeadOut : point, lba, point != 0xa2 && (p[1] & 4) != 0});
    }
    // A2 不能替代一个缺失的下一轨；须由 A1 和最后一轨的描述符共同确认。
    QMap<int, int> observed;
    for (const auto &entry : toc.entries)
        if (entry.number != kLeadOut) observed[entry.session] = std::max(observed.value(entry.session), entry.number);
    toc.entries.removeIf([&](const TocEntry &entry) {
        return entry.number == kLeadOut && lastTracks.value(entry.session, -1) != observed.value(entry.session);
    });
    return toc;
}

std::unique_ptr<QObject> Backend::watch(std::function<void(Change)> /*notify*/) {
    return {};
}

QString errorText(Status status) {
    switch (status) {
    case Status::Permission:
        return QStringLiteral("没有读取光驱的权限");
    case Status::Removed:
        return QStringLiteral("光盘已移除或更换");
    case Status::ReadError:
        return QStringLiteral("无法读取完整的 CD 音频扇区");
    case Status::Ok:
        return {};
    }
    return {};
}
} // namespace Cd
