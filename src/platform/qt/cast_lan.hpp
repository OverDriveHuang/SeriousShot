#pragma once

#include <QtCore/QList>
#include <QtCore/QString>
#include <QtNetwork/QNetworkInterface>

namespace hdrshot {
namespace lan {

// Keep the decision independent of the machine's current adapter list.
struct Adapter {
    QString name;
    QString label;
    QNetworkInterface::InterfaceType type;
    QNetworkInterface::InterfaceFlags flags;
    bool physicalLink;
    QList<QNetworkAddressEntry> addresses;
    int index{};
    QList<QHostAddress> unavailable{}; // Still counted for duplicate and peer checks.
};

struct Local {
    QString ip;
    int prefix{};
    unsigned index{};
    bool operator==(const Local&) const = default;
};

struct Snapshot {
    Local selected;
    Local bound;
};

// macOS supplies one primary interface. Windows may have several defaults,
// including multiple gateways on the same interface.
struct DefaultRoute {
    unsigned index{};
    quint32 routeMetric{};
    quint32 interfaceMetric{};
    QString source{};
};

DefaultRoute namedPrimary(const QList<Adapter>& interfaces, const QString& name,
                          const QString& source = {});
Snapshot inspectFrom(const QList<Adapter>& interfaces, const QString& peer, const QString& pinned_ip,
                     const QList<DefaultRoute>& routes = {});
Snapshot inspect(const QString& peer, const QString& pinned_ip);
Local choose(const QString& peer = {});

inline bool unicast(const QHostAddress& ip) {
    if (ip.protocol() != QAbstractSocket::IPv4Protocol) return false;
    const auto first = ip.toIPv4Address() >> 24;
    return first != 0 && first != 127 && first < 224;
}

inline bool subnetBoundary(const QNetworkAddressEntry& entry, const QHostAddress& ip) {
    const auto prefix = entry.prefixLength();
    if (entry.ip().protocol() != QAbstractSocket::IPv4Protocol || prefix < 1 || prefix > 30)
        return false;
    const auto mask = entry.netmask().toIPv4Address();
    const auto network = entry.ip().toIPv4Address() & mask;
    return ip == entry.broadcast() || ip.toIPv4Address() == network ||
           ip.toIPv4Address() == (network | ~mask);
}

bool validPeer(const QList<Adapter>& interfaces, const QString& peer);
Local localSource(const QList<Adapter>& interfaces, const QHostAddress& source, bool hosting);

template<class Lookup>
inline Local chooseFrom(const QList<Adapter>& interfaces, const QString& peer, Lookup lookup,
                        const QList<DefaultRoute>& routes = {}) {
    if (peer.isEmpty()) return inspectFrom(interfaces, {}, {}, routes).selected;
    if (!validPeer(interfaces, peer)) return {};
    return localSource(interfaces, lookup(QHostAddress(peer)), false);
}

struct Neighbor {
    bool changed;
    bool resolved;
};

inline Neighbor neighbor(const Local& pinned, const Local& current) {
    // Preserve the worker protocol without relying on a local ARP cache.
    return {pinned != current || !current.index, false};
}

}  // namespace lan
}  // namespace hdrshot
