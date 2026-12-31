#include "ui/qt/cast_player.hpp"
#include "platform/macos/macos_qt_window_activation.hpp"
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace hdrshot::neighbor {
enum State : int { Unknown = 0, Resolved = 1, Incomplete = 2, Rejected = 3, PathChanged = 4 };

struct Request {
    rt_msghdr header{};
    sockaddr_in dst{};
    sockaddr_dl ifp{};

    Request(in_addr peer, int sequence, unsigned index) {
        header.rtm_index = static_cast<decltype(header.rtm_index)>(index);
        header.rtm_msglen = sizeof(*this);
        header.rtm_version = RTM_VERSION;
        header.rtm_type = RTM_GET;
        header.rtm_addrs = RTA_DST | RTA_IFP; // XNU also returns the chosen IPv4 IFA.
        header.rtm_pid = getpid();
        header.rtm_seq = sequence;
        dst.sin_len = sizeof(dst);
        dst.sin_family = AF_INET;
        dst.sin_addr = peer;
        ifp.sdl_len = sizeof(ifp);
        ifp.sdl_family = AF_LINK;
    }

    bool matches(const rt_msghdr &h) const {
        return h.rtm_version == RTM_VERSION && h.rtm_type == RTM_GET &&
               h.rtm_index == header.rtm_index && h.rtm_pid == header.rtm_pid && h.rtm_seq == header.rtm_seq &&
               !h.rtm_errno && (h.rtm_flags & RTF_DONE);
    }
};

// Darwin rounds each sockaddr to four bytes, even on 64-bit systems.
// Read only the AF_LINK prefix. Never inspect or copy the hardware address.
inline bool link(const unsigned char *addr, unsigned index, sockaddr_dl &prefix) {
    constexpr size_t size = offsetof(sockaddr_dl, sdl_data);
    if (!addr || addr[0] < size || addr[1] != AF_LINK) return false;
    std::memcpy(&prefix, addr, size);
    return prefix.sdl_index == index &&
           size + prefix.sdl_nlen + prefix.sdl_alen + prefix.sdl_slen <= prefix.sdl_len;
}

inline State classify(const Request &request, in_addr source, const unsigned char *bytes,
                      size_t length, std::time_t now) {
    rt_msghdr h{};
    if (length < sizeof(h)) return Unknown;
    std::memcpy(&h, bytes, sizeof(h));
    if (!request.matches(h) || h.rtm_msglen != length || !h.rtm_index ||
        !(h.rtm_flags & RTF_UP) || (h.rtm_addrs >> RTAX_MAX)) return Unknown;

    const unsigned char *addr[RTAX_MAX]{};
    size_t pos = sizeof(h);
    for (unsigned i = 0; i < RTAX_MAX; ++i) {
        if (!(h.rtm_addrs & (1 << i))) continue;
        if (pos >= length) return Unknown;
        addr[i] = bytes + pos;
        const unsigned len = bytes[pos];
        pos += len ? (len + 3u) & ~3u : 4u;
        if (pos > length) return Unknown;
    }
    if (pos != length) return Unknown;
    auto ipv4 = [](const unsigned char *p, sockaddr_in &ip) {
        if (!p || p[0] != sizeof(ip) || p[1] != AF_INET) return false;
        std::memcpy(&ip, p, sizeof(ip));
        return true;
    };
    sockaddr_in dst{}, ifa{};
    sockaddr_dl ifp{}, gateway{};
    if (!ipv4(addr[RTAX_DST], dst) || !ipv4(addr[RTAX_IFA], ifa) ||
        !link(addr[RTAX_IFP], h.rtm_index, ifp)) return Unknown;

    // A missing host entry usually returns the covering subnet or default route.
    const bool host = h.rtm_flags & RTF_HOST;
    in_addr mask{INADDR_BROADCAST};
    if (!host) {
        const auto *p = addr[RTAX_NETMASK];
        if (!p || p[0] > sizeof(sockaddr_in)) return Unknown;
        sockaddr_in compact{};
        std::memcpy(&compact, p, p[0]);
        mask = compact.sin_addr;
    }
    if ((request.dst.sin_addr.s_addr & mask.s_addr) != dst.sin_addr.s_addr) return Unknown;
    if (ifa.sin_addr.s_addr != source.s_addr || (h.rtm_flags &
        (RTF_GATEWAY | RTF_LOCAL | RTF_BLACKHOLE | RTF_BROADCAST | RTF_MULTICAST)))
        return PathChanged;
    if (!host || !(h.rtm_flags & RTF_LLINFO) ||
        !link(addr[RTAX_GATEWAY], h.rtm_index, gateway)) return Unknown;

    // During ARP resolution XNU can set expiry to the current second. An empty
    // LLINFO entry only says "incomplete", never that probes failed or are active.
    const auto expires = h.rtm_rmx.rmx_expire;
    if (now < 0 || expires < 0 || (expires && expires < now)) return Unknown;
    if (h.rtm_flags & RTF_REJECT) return expires == now ? Unknown : Rejected;
    if (!gateway.sdl_alen) return Incomplete;
    return expires == now ? Unknown : Resolved;
}

// One local route lookup. No route dump, monitoring loop, refresh or IP socket.
inline State query(int fd, const Request &request, in_addr source) {
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        send(fd, &request, sizeof(request), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(request))
        return Unknown;
    pollfd event{fd, POLLIN, 0};
    if (poll(&event, 1, 30) != 1 || !(event.revents & POLLIN)) return Unknown;
    // Other PF_ROUTE events may have shorter headers. Peek only through errno
    // to check our message type, PID and sequence before reading the payload.
    rt_msghdr first{};
    constexpr auto prefix = offsetof(rt_msghdr, rtm_use);
    if (recv(fd, &first, prefix, MSG_PEEK | MSG_DONTWAIT) != prefix ||
        !request.matches(first)) return Unknown;
    unsigned char reply[1024];
    const auto n = recv(fd, reply, sizeof(reply), MSG_DONTWAIT);
    const State result = n > 0 ? classify(request, source, reply, n, std::time(nullptr)) : Unknown;
    for (volatile auto &byte : reply) byte = 0;
    return result;
}
} // namespace hdrshot::neighbor


namespace hdrshot {
bool cast_neighbor_resolved(const QString& local, const QString& peer, unsigned index) {
    in_addr source{}, target{};
    if (!index || index > 65535 || inet_pton(AF_INET, local.toLatin1().constData(), &source) != 1 ||
        inet_pton(AF_INET, peer.toLatin1().constData(), &target) != 1) return false;
    const neighbor::Request request(target, 1 + arc4random_uniform(0x7fffffff), index);
    const int fd = socket(PF_ROUTE, SOCK_RAW, AF_INET);
    if (fd < 0) return false;
    const auto state = neighbor::query(fd, request, source);
    close(fd);
    return state == neighbor::Resolved;
}

bool protect_cast_window(QWidget* window) {
    const auto check = MacQtRecordingWindows::cast_check_.lock();
    return window && check && (*check)(window);
}
}  // namespace hdrshot
