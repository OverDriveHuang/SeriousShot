#include "platform/windows/windows_cast_neighbor.hpp"
#include "ui/qt/cast_player.hpp"

#include <algorithm>
#include <cstdint>

namespace hdrshot::windows_cast {
namespace {

bool private_ipv4(const QString& text, IN_ADDR& ip) {
  if (text.isEmpty() || text.size() > 15 || text.contains(QChar::Null) ||
      InetPtonW(AF_INET, reinterpret_cast<PCWSTR>(text.utf16()), &ip) != 1)
    return false;
  const auto bytes = ip.S_un.S_un_b;
  return bytes.s_b1 == 10 || (bytes.s_b1 == 172 && bytes.s_b2 >= 16 && bytes.s_b2 <= 31) ||
         (bytes.s_b1 == 192 && bytes.s_b2 == 168);
}

bool on_link(const IN_ADDR& source, const IN_ADDR& peer, unsigned prefix) {
  if (prefix == 0 || prefix >= 32) return false;
  const auto host = UINT32_MAX >> prefix;
  const auto destination = ntohl(peer.s_addr);
  if ((ntohl(source.s_addr) ^ destination) & ~host) return false;
  // A /31 has two endpoints and no directed broadcast.
  return prefix == 31 || ((destination & host) != 0 && (destination & host) != host);
}

}  // namespace

bool neighbor_resolved(const QString& local, const QString& peer, unsigned interface_index,
                       decltype(&GetUnicastIpAddressEntry) unicast, decltype(&GetIpNetEntry2) neighbor) {
  IN_ADDR source{}, destination{};
  if (!interface_index || !private_ipv4(local, source) || !private_ipv4(peer, destination) ||
      source.s_addr == destination.s_addr)
    return false;

  MIB_UNICASTIPADDRESS_ROW address{};
  address.InterfaceIndex = interface_index;
  address.Address.Ipv4.sin_family = AF_INET;
  address.Address.Ipv4.sin_addr = source;
  if (unicast(&address) != NO_ERROR || address.InterfaceIndex != interface_index ||
      address.Address.si_family != AF_INET || address.Address.Ipv4.sin_addr.s_addr != source.s_addr ||
      address.DadState != IpDadStatePreferred || !address.ValidLifetime || address.SkipAsSource ||
      !on_link(source, destination, address.OnLinkPrefixLength))
    return false;

  MIB_IPNET_ROW2 row{};
  row.InterfaceIndex = interface_index;
  row.InterfaceLuid = address.InterfaceLuid;
  row.Address.Ipv4.sin_family = AF_INET;
  row.Address.Ipv4.sin_addr = destination;
  if (neighbor(&row) != NO_ERROR || row.InterfaceIndex != interface_index ||
      row.InterfaceLuid.Value != address.InterfaceLuid.Value ||
      row.Address.si_family != AF_INET || row.Address.Ipv4.sin_addr.s_addr != destination.s_addr ||
      row.IsUnreachable || !row.PhysicalAddressLength ||
      row.PhysicalAddressLength > sizeof(row.PhysicalAddress) ||
      std::all_of(row.PhysicalAddress, row.PhysicalAddress + row.PhysicalAddressLength,
                  [](unsigned char b) { return !b; }))
    return false;

  // A cached link address can be stale while remaining resolved. This is a hint
  // for retry timing only; a positive result does not prove peer reachability.
  return row.State == NlnsReachable || row.State == NlnsPermanent || row.State == NlnsStale ||
         row.State == NlnsDelay || row.State == NlnsProbe;
}

}  // namespace hdrshot::windows_cast

bool hdrshot::cast_neighbor_resolved(const QString& local, const QString& peer, unsigned interface_index) {
  return windows_cast::neighbor_resolved(local, peer, interface_index, GetUnicastIpAddressEntry, GetIpNetEntry2);
}
