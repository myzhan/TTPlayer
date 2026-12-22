#include "CdCatalog.h"

#include <QSet>

namespace Cd {
Catalog::Catalog(std::shared_ptr<Backend> backend, QObject *parent) : QObject(parent), m_backend(std::move(backend)) {
    m_topology.setMaxThreadCount(1);
    m_poll.setInterval(5000);
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_poll, &QTimer::timeout, this, &Catalog::refresh);
    connect(&m_debounce, &QTimer::timeout, this, &Catalog::enumerate);
}

Catalog::~Catalog() {
    m_watch.reset();
    m_poll.stop();
    m_debounce.stop();
    for (auto &state : m_states)
        state.drive->invalidate();
    m_topology.waitForDone();
    for (auto &state : m_states)
        state.drive->shutdown();
}

void Catalog::start() {
    if (m_started || !m_backend) return;
    m_started = true;
    m_watch = m_backend->watch([this](Change change) {
        QMetaObject::invokeMethod(this, [this, change = std::move(change)] { notify(change); }, Qt::QueuedConnection);
    });
    m_poll.start();
    refresh();
}

void Catalog::refresh() {
    if (m_started && !m_debounce.isActive()) m_debounce.start();
}

QList<Disc> Catalog::discs() const {
    QList<Disc> result;
    for (const auto &state : m_states)
        if (state.disc.generation != 0) result.append(state.disc);
    return result;
}

bool Catalog::invalidate(State &state) {
    ++state.probeTicket;
    state.drive->invalidate();
    if (state.disc.generation == 0) return false;
    state.disc = {};
    return true;
}

void Catalog::notify(const Change &change) {
    ++m_revision;
    bool updated = false;
    for (auto &state : m_states) {
        if (!state.present) continue;
        const auto &device = state.device;
        const quint32 volumeMask = state.details ? state.details->notificationMask : device.notificationMask;
        const bool volumeChanged =
            change.mask != 0 && ((change.mask & volumeMask) != 0 || (!state.details && device.label.isEmpty()));
        if ((!change.id.isEmpty() && change.id == device.id) || volumeChanged ||
            (!change.interfacePath.isEmpty() && change.interfacePath.compare(device.path, Qt::CaseInsensitive) == 0) ||
            (!change.removedMedium.isEmpty() && change.removedMedium == device.medium)) {
            state.needsProbe = false;
            updated |= invalidate(state);
        }
    }
    refresh();
    if (updated) emit changed();
}

void Catalog::enumerate() {
    if (m_scanning) {
        m_scanAgain = true;
        return;
    }
    m_scanning = true;
    m_scanAgain = false;
    m_topology.start([this, revision = m_revision] {
        const auto devices = m_backend->devices();
        QMetaObject::invokeMethod(
            this, [this, revision, devices] { acceptDevices(revision, devices); }, Qt::QueuedConnection);
    });
}

void Catalog::acceptDevices(uint64_t revision, const QList<Device> &devices) {
    m_scanning = false;
    if (m_scanAgain || revision != m_revision) refresh();
    if (revision != m_revision) return;
    bool updated = false;
    QSet<QString> seen;
    for (const auto &device : devices) {
        if (device.id.isEmpty() || device.path.isEmpty() || seen.contains(device.id)) continue;
        seen.insert(device.id);
        auto &state = m_states[device.id];
        if (!state.drive) {
            state.drive = std::make_shared<Drive>(m_backend, [this, id = device.id](uint64_t generation) {
                QMetaObject::invokeMethod(
                    this, [this, id, generation] { readRemoved(id, generation); }, Qt::QueuedConnection);
            });
        }
        if (!state.present || state.device.path != device.path) state.details.reset();
        if (!state.present || state.device.path != device.path || state.device.medium != device.medium)
            updated |= invalidate(state);
        state.device = device;
        state.present = true;
        if (!state.probing)
            startProbe(state);
        else if (state.disc.generation == 0)
            state.needsProbe = true;
    }
    for (auto it = m_states.begin(); it != m_states.end();) {
        auto &state = it.value();
        if (seen.contains(it.key())) {
            ++it;
            continue;
        }
        if (state.present) updated |= invalidate(state);
        state.present = false;
        state.needsProbe = false;
        if (!state.probing && state.drive->idle())
            it = m_states.erase(it);
        else
            ++it;
    }
    if (updated) emit changed();
}

void Catalog::startProbe(State &state) {
    state.probing = true;
    state.needsProbe = false;
    const auto ticket = ++state.probeTicket;
    state.drive->probe(state.device, [this, id = state.device.id, ticket](Probe result) {
        QMetaObject::invokeMethod(
            this, [this, id, ticket, result = std::move(result)] { acceptProbe(id, ticket, result); },
            Qt::QueuedConnection);
    });
}

void Catalog::acceptProbe(const QString &id, uint64_t ticket, const Probe &probe) {
    auto it = m_states.find(id);
    if (it == m_states.end()) return;
    auto &state = it.value();
    state.probing = false;
    if (!state.present) return;
    if (ticket != state.probeTicket) {
        if (state.needsProbe) startProbe(state);
        return;
    }
    state.needsProbe = false;
    if (probe.details) state.details = probe.details;
    auto device = state.device;
    if (state.details) {
        device.label = state.details->label;
        device.notificationMask = state.details->notificationMask;
    }
    if (device.label.isEmpty()) device.label = QStringLiteral("光驱");
    const auto tracks = audioTracks(probe.toc);
    if (tracks.isEmpty()) {
        if (invalidate(state)) emit changed();
        return;
    }
    const auto &disc = state.disc;
    if (!probe.mediaChanged && disc.tracks == tracks && disc.medium == probe.medium &&
        state.drive->matches(disc.generation)) {
        if (disc.device != device) {
            state.disc.device = device;
            emit changed();
        }
        return;
    }
    const auto generation = ++m_generation;
    state.drive->publish(generation);
    state.disc = {device, probe.medium, generation, tracks, state.drive};
    emit changed();
}

void Catalog::readRemoved(const QString &id, uint64_t generation) {
    auto it = m_states.find(id);
    if (it == m_states.end() || it->disc.generation != generation) return;
    const bool updated = invalidate(it.value());
    refresh();
    if (updated) emit changed();
}
} // namespace Cd
