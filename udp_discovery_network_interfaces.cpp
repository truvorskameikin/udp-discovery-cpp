#include "udp_discovery_network_interfaces.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

// After winsock2.h, which it needs.
#include <iphlpapi.h>
#if defined(_MSC_VER)
#pragma comment(lib, "iphlpapi.lib")
#endif
#elif !defined(__ANDROID__) || __ANDROID_API__ >= 24
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#define UDP_DISCOVERY_HAS_GETIFADDRS
#endif

namespace udpdiscovery {
namespace {
#if defined(_WIN32) || defined(UDP_DISCOVERY_HAS_GETIFADDRS)
void AddInterface(const std::string& name, uint32_t ip, uint32_t mask,
                  std::vector<NetworkInterface>& result) {
  // Skip link-local 169.254.0.0/16 (what an interface without a configured
  // network gets) and loopback 127.0.0.0/8.
  if ((ip & 0xFFFF0000u) == 0xA9FE0000u || (ip & 0xFF000000u) == 0x7F000000u)
    return;
  // No address yet, and a /31 or /32, which is a point-to-point link: no
  // broadcast address.
  if (ip == 0 || mask == 0 || ~mask < 3u) return;

  NetworkInterface network_interface;
  network_interface.set_name(name);
  network_interface.set_ip_address(ip);
  network_interface.set_broadcast_address(ip | ~mask);
  result.push_back(network_interface);
}
#endif
}  // namespace

std::vector<NetworkInterface> EnumBroadcastInterfaces() {
  std::vector<NetworkInterface> result;

#if defined(_WIN32)
  ULONG size = 16384;
  std::vector<char> buffer;
  ULONG ret = ERROR_BUFFER_OVERFLOW;
  for (int attempt = 0; attempt < 3 && ret == ERROR_BUFFER_OVERFLOW;
       ++attempt) {
    buffer.resize(size);
    ret = GetAdaptersAddresses(AF_INET,
                               GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                   GAA_FLAG_SKIP_DNS_SERVER |
                                   GAA_FLAG_SKIP_FRIENDLY_NAME,
                               NULL, (PIP_ADAPTER_ADDRESSES)&buffer[0], &size);
  }
  if (ret != NO_ERROR) return result;

  for (PIP_ADAPTER_ADDRESSES a = (PIP_ADAPTER_ADDRESSES)&buffer[0]; a;
       a = a->Next) {
    if (a->OperStatus != IfOperStatusUp) continue;
    // IF_TYPE_PROP_VIRTUAL: layer 3 tunnels such as Wintun (WireGuard).
    if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_PPP ||
        a->IfType == IF_TYPE_TUNNEL || a->IfType == IF_TYPE_PROP_VIRTUAL)
      continue;

    for (PIP_ADAPTER_UNICAST_ADDRESS u = a->FirstUnicastAddress; u;
         u = u->Next) {
      if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET)
        continue;
      uint32_t ip =
          ntohl(((sockaddr_in*)u->Address.lpSockaddr)->sin_addr.s_addr);
      unsigned int prefix = u->OnLinkPrefixLength;
      uint32_t mask =
          (prefix == 0)
              ? 0
              : (prefix >= 32 ? 0xFFFFFFFFu : ~((1u << (32 - prefix)) - 1u));
      AddInterface(a->AdapterName, ip, mask, result);
    }
  }
#elif defined(UDP_DISCOVERY_HAS_GETIFADDRS)
  struct ifaddrs* interfaces = 0;
  if (getifaddrs(&interfaces) != 0) return result;

  for (struct ifaddrs* i = interfaces; i; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask)
      continue;
    unsigned int flags = i->ifa_flags;
    if (!(flags & IFF_UP) || !(flags & IFF_RUNNING) || !(flags & IFF_BROADCAST))
      continue;
    if (flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) continue;

    uint32_t ip = ntohl(((sockaddr_in*)i->ifa_addr)->sin_addr.s_addr);
    uint32_t mask = ntohl(((sockaddr_in*)i->ifa_netmask)->sin_addr.s_addr);
    AddInterface(i->ifa_name, ip, mask, result);
  }

  freeifaddrs(interfaces);
#endif

  return result;
}
}  // namespace udpdiscovery
