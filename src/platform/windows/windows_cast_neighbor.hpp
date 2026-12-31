#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <QString>

namespace hdrshot::windows_cast {

// Tests supply synthetic rows. These functions only read a single keyed table entry.
bool neighbor_resolved(const QString& local, const QString& peer, unsigned interface_index,
                       decltype(&GetUnicastIpAddressEntry) unicast, decltype(&GetIpNetEntry2) neighbor);

}  // namespace hdrshot::windows_cast
