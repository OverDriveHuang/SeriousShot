#include "platform/windows/windows_cast_neighbor.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace hdrshot::windows_cast;

void require(bool ok, const char* what) {
  if (!ok) throw std::runtime_error(what);
}

struct Fixture {
  unsigned local_calls{}, peer_calls{};
  ULONG local_result{NO_ERROR}, peer_result{NO_ERROR};
  bool changed{}, unreachable{}, zero_bytes{}, tentative{};
  UINT8 prefix{24};
  ULONG length{6};
  NL_NEIGHBOR_STATE state{NlnsReachable};
} cache;

ULONG WINAPI local_row(MIB_UNICASTIPADDRESS_ROW* row) {
  ++cache.local_calls;
  require(row->InterfaceIndex == 19 && row->Address.si_family == AF_INET &&
              ntohl(row->Address.Ipv4.sin_addr.s_addr) == 0xc0a82301u,
          "wrong local key");
  row->InterfaceLuid.Value = 23;
  row->DadState = cache.tentative ? IpDadStateTentative : IpDadStatePreferred;
  row->OnLinkPrefixLength = cache.prefix;
  row->ValidLifetime = 120;
  return cache.local_result;
}

ULONG WINAPI peer_row(MIB_IPNET_ROW2* row) {
  ++cache.peer_calls;
  require(row->InterfaceIndex == 19 && row->InterfaceLuid.Value == 23 && row->Address.si_family == AF_INET &&
              ntohl(row->Address.Ipv4.sin_addr.s_addr) == 0xc0a82302u,
          "wrong neighbor key");
  if (cache.changed) row->InterfaceLuid.Value = 24;
  row->State = cache.state;
  row->IsUnreachable = cache.unreachable;
  row->PhysicalAddressLength = cache.length;
  if (!cache.zero_bytes) row->PhysicalAddress[0] = 2;
  return cache.peer_result;
}

bool check(QString peer = QStringLiteral("192.168.35.2"), unsigned index = 19) {
  return neighbor_resolved(QStringLiteral("192.168.35.1"), peer, index, local_row, peer_row);
}

void test() {
  require(!check(QStringLiteral("192.168.35.2"), 0), "missing interface");
  for (const auto* peer : {"", "not-an-ip", "localhost", "::1", "8.8.8.8", "192.168.35.1"})
    require(!check(QString::fromLatin1(peer)), "invalid address");
  require(!check(QStringLiteral("192.168.35.2\0x")), "embedded NUL");
  require(!cache.local_calls && !cache.peer_calls, "looked up invalid key");
  for (const auto* peer : {"192.168.36.2", "192.168.35.0", "192.168.35.255"})
    require(!check(QString::fromLatin1(peer)), "invalid on-link endpoint");
  cache.prefix = 32;
  require(!check(), "no on-link destination");
  cache.prefix = 24;
  cache.tentative = true;
  require(!check(), "source not preferred");
  cache.tentative = false;
  cache.local_result = ERROR_NOT_FOUND;
  require(!check() && !cache.peer_calls, "lookup with invalid source");

  cache = {};
  for (auto state : {NlnsPermanent, NlnsReachable, NlnsStale, NlnsDelay, NlnsProbe}) {
    cache.state = state;
    require(check(), "resolved row");
  }
  for (auto state : {NlnsIncomplete, NlnsUnreachable, NlnsMaximum}) {
    cache.state = state;
    require(!check(), "unresolved row");
  }
  cache.state = NlnsReachable;
  cache.unreachable = true;
  require(!check(), "negative reachability flag");
  cache.unreachable = false;
  cache.changed = true;
  require(!check(), "interface raced");
  cache.changed = false;
  cache.zero_bytes = true;
  require(!check(), "zero link address");
  cache.zero_bytes = false;
  for (ULONG n : {0ul, 4096ul}) {
    cache.length = n;
    require(!check(), "invalid link address length");
  }
  cache.length = 6;
  for (ULONG code : {ERROR_NOT_FOUND, ERROR_ACCESS_DENIED}) {
    cache.peer_result = code;
    require(!check(), "failed lookup");
  }
  require(cache.local_calls == cache.peer_calls, "unexpected additional query");
}

}  // namespace

int main() {
  try {
    test();
    std::cout << "Cast neighbor tests passed with synthetic IP Helper tables.\n";
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
