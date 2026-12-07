#ifndef __UDP_DISCOVERY_NETWORK_INTERFACES_H_
#define __UDP_DISCOVERY_NETWORK_INTERFACES_H_

#include <vector>

#include "udp_discovery_network_interface.hpp"

namespace udpdiscovery {
// The IPv4 addresses of the interfaces that are up and can broadcast, without
// loopback, point-to-point links (PPP, tunnels such as Wintun) and link-local
// 169.254.0.0/16 addresses, one entry per address. Empty when none qualifies
// or the system cannot list them.
std::vector<NetworkInterface> EnumBroadcastInterfaces();
}  // namespace udpdiscovery

#endif
