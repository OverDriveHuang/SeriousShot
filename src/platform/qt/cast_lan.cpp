#include "platform/qt/cast_lan.hpp"

#include <QtCore/QDeadlineTimer>
#include <algorithm>
#include <limits>
#include <memory>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#ifdef Q_OS_MACOS
#include <SystemConfiguration/SystemConfiguration.h>
#endif
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace hdrshot::lan {
namespace {

bool physicalLink(const QNetworkInterface &nic)
{
#ifdef Q_OS_WIN
    // Qt can report a virtual adapter as Ethernet, even after a user renames it.
    if (nic.index() <= 0) return false;
    MIB_IF_ROW2 row{};
    row.InterfaceIndex = static_cast<NET_IFINDEX>(nic.index());
    if (GetIfEntry2(&row) != NO_ERROR) return false;
    const auto &flags = row.InterfaceAndOperStatusFlags;
    return flags.HardwareInterface && !flags.FilterInterface && !flags.NotMediaConnected
        && row.OperStatus == IfOperStatusUp && row.MediaConnectState == MediaConnectStateConnected;
#elif defined(Q_OS_MACOS)
    // Darwin also reports AWDL, low-latency Wi-Fi and soft APs as Wifi.
    const QString name = nic.name();
    if (!name.startsWith("en") || name.size() <= 2) return false;
    for (qsizetype i = 2; i < name.size(); ++i)
        if (!name.at(i).isDigit()) return false;
    return true;
#else
    Q_UNUSED(nic)
    return false;
#endif
}

bool active(const Adapter &nic)
{
    using I = QNetworkInterface;
    return nic.index > 0 && nic.flags.testFlag(I::IsUp) && nic.flags.testFlag(I::IsRunning)
        && !nic.flags.testFlag(I::IsLoopBack);
}

bool hostAdapter(const Adapter &nic)
{
    using I = QNetworkInterface;
    if (!nic.physicalLink || (nic.type != I::Wifi && nic.type != I::Ethernet)
        || !nic.flags.testFlag(I::CanBroadcast) || nic.flags.testFlag(I::IsPointToPoint))
        return false;
    const QString names = (nic.name + ' ' + nic.label).toLower();
    for (const char *marker : {"virtual", "vethernet", "hyper-v", "vmware", "vmnet", "vbox",
                               "bridge", "docker", "veth", "vpn", "wireguard", "tailscale",
                               "zerotier", "utun", "wintun", "tap-windows", "awdl", "llw"})
        if (names.contains(QLatin1StringView(marker))) return false;
    return true;
}

// Ask the kernel for the outgoing IPv4 address. There is no DNS lookup,
// datagram, receive or wait for the remote machine in a UDP connect.
QHostAddress routeSource(const QHostAddress& peer) {
    if (!unicast(peer)) return {};
    sockaddr_in destination{}, source{};
#ifdef Q_OS_WIN
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return {};
    int size = sizeof(source);
#else
    socklen_t size = sizeof(source);
#ifdef Q_OS_MACOS
    destination.sin_len = sizeof(destination);
#endif
#endif
    destination.sin_family = AF_INET;
    destination.sin_addr.s_addr = htonl(peer.toIPv4Address());
    destination.sin_port = htons(9);
    const auto socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#ifdef Q_OS_WIN
    const bool opened = socket != INVALID_SOCKET;
#else
    const bool opened = socket >= 0;
#endif
    const bool found = opened &&
        ::connect(socket, reinterpret_cast<const sockaddr*>(&destination), sizeof(destination)) == 0 &&
        ::getsockname(socket, reinterpret_cast<sockaddr*>(&source), &size) == 0 &&
        size == sizeof(source) && source.sin_family == AF_INET;
#ifdef Q_OS_WIN
    if (opened) ::closesocket(socket);
    WSACleanup();
#else
    if (opened) ::close(socket);
#endif
    return found ? QHostAddress(ntohl(source.sin_addr.s_addr)) : QHostAddress{};
}

QList<Adapter> adapters(bool hosting) {
    QList<Adapter> result;
    for (const auto& nic : QNetworkInterface::allInterfaces()) {
        Adapter row{nic.name(), nic.humanReadableName(), nic.type(), nic.flags(),
                    hosting && physicalLink(nic), nic.addressEntries(), nic.index()};
#ifdef Q_OS_WIN
        // Qt exposes the prefix but not SkipAsSource or the DAD state. Do not
        // remove these entries: a duplicate on another NIC is still ambiguous.
        if (hosting && active(row) && hostAdapter(row)) {
            for (const auto& entry : std::as_const(row.addresses)) {
                const auto ip = entry.ip();
                if (!unicast(ip)) continue;
                MIB_UNICASTIPADDRESS_ROW address{};
                address.InterfaceIndex = static_cast<NET_IFINDEX>(row.index);
                address.Address.Ipv4.sin_family = AF_INET;
                address.Address.Ipv4.sin_addr.s_addr = htonl(ip.toIPv4Address());
                if (GetUnicastIpAddressEntry(&address) != NO_ERROR || address.SkipAsSource ||
                    address.DadState != IpDadStatePreferred || !address.ValidLifetime ||
                    address.OnLinkPrefixLength != entry.prefixLength())
                    row.unavailable.append(ip);
            }
        }
#endif
        result.append(std::move(row));
    }
    return result;
}

#ifdef Q_OS_MACOS
using Property = std::unique_ptr<const void, decltype(&CFRelease)>;

CFTypeRef field(CFTypeRef dict, CFStringRef key, CFTypeID type) {
    if (!dict || CFGetTypeID(dict) != CFDictionaryGetTypeID()) return nullptr;
    const auto value = CFDictionaryGetValue(static_cast<CFDictionaryRef>(dict), key);
    return value && CFGetTypeID(value) == type ? value : nullptr;
}

QList<DefaultRoute> systemRoutes(const QList<Adapter>& interfaces) {
    const Property global(SCDynamicStoreCopyValue(nullptr, CFSTR("State:/Network/Global/IPv4")), CFRelease);
    const auto name = static_cast<CFStringRef>(
        field(global.get(), kSCDynamicStorePropNetPrimaryInterface, CFStringGetTypeID()));
    if (!name) return {};
    auto route = namedPrimary(interfaces, QString::fromCFString(name));
    if (!route.index) return {};
    // A service with one address can identify the primary among aliases.
    // Never assume that the first entry returned by getifaddrs is preferred.
    const auto service = static_cast<CFStringRef>(
        field(global.get(), kSCDynamicStorePropNetPrimaryService, CFStringGetTypeID()));
    if (!service) return {route};
    const Property key(SCDynamicStoreKeyCreateNetworkServiceEntity(
        nullptr, kSCDynamicStoreDomainState, service, kSCEntNetIPv4), CFRelease);
    if (!key) return {route};
    const Property state(SCDynamicStoreCopyValue(nullptr, static_cast<CFStringRef>(key.get())), CFRelease);
    const auto owner = field(state.get(), kSCPropInterfaceName, CFStringGetTypeID());
    const auto ips = static_cast<CFArrayRef>(field(state.get(), kSCPropNetIPv4Addresses, CFArrayGetTypeID()));
    if (owner && CFEqual(owner, name) && ips && CFArrayGetCount(ips) == 1) {
        const auto source = CFArrayGetValueAtIndex(ips, 0);
        if (source && CFGetTypeID(source) == CFStringGetTypeID())
            route.source = QString::fromCFString(static_cast<CFStringRef>(source));
    }
    return {route};
}
#elif defined(Q_OS_WIN)
QList<DefaultRoute> systemRoutes(const QList<Adapter>&) {
    MIB_IPFORWARD_TABLE2* raw = nullptr;
    if (GetIpForwardTable2(AF_INET, &raw) != NO_ERROR || !raw) return {};
    const std::unique_ptr<MIB_IPFORWARD_TABLE2, decltype(&FreeMibTable)> table(raw, FreeMibTable);
    QList<DefaultRoute> routes;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const auto& row = table->Table[i];
        const auto& dst = row.DestinationPrefix;
        if (!row.InterfaceIndex || row.Loopback || !row.ValidLifetime ||
            dst.Prefix.si_family != AF_INET || dst.PrefixLength || dst.Prefix.Ipv4.sin_addr.s_addr)
            continue;
        MIB_IPINTERFACE_ROW nic{};
        nic.Family = AF_INET;
        nic.InterfaceLuid = row.InterfaceLuid;
        if (GetIpInterfaceEntry(&nic) != NO_ERROR || nic.InterfaceIndex != row.InterfaceIndex ||
            !nic.Connected || nic.DisableDefaultRoutes) continue;
        DefaultRoute route{row.InterfaceIndex, row.Metric, nic.Metric};
        // A routing-table lookup on this interface's own gateway, no traffic.
        MIB_IPFORWARD_ROW2 best{};
        SOCKADDR_INET source{};
        if (row.NextHop.si_family == AF_INET && row.NextHop.Ipv4.sin_addr.s_addr &&
            GetBestRoute2(&nic.InterfaceLuid, row.InterfaceIndex, nullptr, &row.NextHop,
                          0, &best, &source) == NO_ERROR &&
            best.InterfaceIndex == row.InterfaceIndex && source.si_family == AF_INET)
            route.source = QHostAddress(ntohl(source.Ipv4.sin_addr.s_addr)).toString();
        routes.append(route);
    }
    return routes;
}
#else
QList<DefaultRoute> systemRoutes(const QList<Adapter>&) { return {}; }
#endif

Local preferred(const QList<Local>& choices, const QList<DefaultRoute>& routes) {
    quint64 minimum = std::numeric_limits<quint64>::max();
    Local selected;
    for (const auto& route : routes) {
        const quint64 cost = quint64(route.routeMetric) + route.interfaceMetric;
        if (cost > minimum) continue;
        Local match;
        int count = 0;
        for (const auto& local : choices) {
            if (local.index != route.index) continue;
            if (!count || route.source == local.ip) match = local;
            ++count;
        }
        if (!count) continue;
        // An unresolved best interface must not fall through to a worse one.
        if (count > 1 && match.ip != route.source) match = {};
        if (cost < minimum) selected = match;
        else if (selected != match) selected = {};
        minimum = cost;
    }
    return selected;
}

template<class Defaults>
Snapshot snapshot(const QList<Adapter>& interfaces, const QString& peer, const QString& pinned_ip,
                  Defaults defaults) {
    const bool hosting = peer.isEmpty();
    if (!hosting && !validPeer(interfaces, peer)) return {};
    Snapshot result;
    const QHostAddress pinned(pinned_ip);
    if (!pinned_ip.isEmpty() && pinned.toString() == pinned_ip)
        result.bound = localSource(interfaces, pinned, hosting);
    if (!hosting) return result; // No fresh route lookup for a live viewer.

    QList<Local> regular, linkLocal;
    for (const auto& nic : interfaces) {
        if (!active(nic) || !hostAdapter(nic) || nic.name.isEmpty()) continue;
        if (std::any_of(interfaces.cbegin(), interfaces.cend(), [&](const Adapter& other) {
                return &other != &nic && active(other) &&
                       (other.name == nic.name || other.index == nic.index);
            })) continue;
        for (const auto& entry : nic.addresses) {
            const auto address = localSource(interfaces, entry.ip(), true);
            if (address.index) (entry.ip().isLinkLocal() ? linkLocal : regular).append(address);
        }
    }
    const auto& choices = regular.isEmpty() ? linkLocal : regular;
    if (choices.size() == 1) result.selected = choices.front();
    else if (choices.size() > 1) result.selected = preferred(choices, defaults(interfaces));
    return result;
}

}  // namespace

DefaultRoute namedPrimary(const QList<Adapter>& interfaces, const QString& name, const QString& source) {
    if (name.isEmpty()) return {};
    unsigned index = 0;
    for (const auto& nic : interfaces) {
        if (nic.name != name || !active(nic)) continue;
        if (index || !hostAdapter(nic)) return {};
        index = unsigned(nic.index);
    }
    return {index, 0, 0, source};
}

bool validPeer(const QList<Adapter>& interfaces, const QString& peer) {
    const QHostAddress remote(peer);
    if (!unicast(remote) || remote.toString() != peer) return false;
    // Include aliases and excluded interfaces. Neither a local address nor
    // a known subnet boundary becomes a peer by routing via another NIC.
    for (const auto& nic : interfaces)
        for (const auto& entry : nic.addresses)
            if (remote == entry.ip() || subnetBoundary(entry, remote)) return false;
    return true;
}

Local localSource(const QList<Adapter>& interfaces, const QHostAddress& source, bool hosting) {
    if (!unicast(source)) return {};
    Local local;
    for (const auto& nic : interfaces) {
        if (!active(nic)) continue;
        for (const auto& entry : nic.addresses) {
            if (entry.ip() != source) continue;
            const int prefix = entry.prefixLength();
            if (local.index || prefix < 1 || prefix > 32 || subnetBoundary(entry, source) ||
                (entry.isLifetimeKnown() && entry.validityLifetime().hasExpired()) ||
                nic.unavailable.contains(source) || (hosting && !hostAdapter(nic))) return {};
            local = {source.toString(), prefix, unsigned(nic.index)};
        }
    }
    return local;
}

Snapshot inspectFrom(const QList<Adapter>& interfaces, const QString& peer, const QString& pinned_ip,
                     const QList<DefaultRoute>& routes) {
    return snapshot(interfaces, peer, pinned_ip, [&](const auto&) { return routes; });
}

Snapshot inspect(const QString& peer, const QString& pinned_ip) {
    return snapshot(adapters(peer.isEmpty()), peer, pinned_ip, systemRoutes);
}

Local choose(const QString& peer) {
    if (peer.isEmpty()) return inspect({}, {}).selected;
    return chooseFrom(adapters(false), peer, routeSource);
}

}  // namespace hdrshot::lan
