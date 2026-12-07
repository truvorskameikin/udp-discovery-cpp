#ifndef __UDP_DISCOVERY_NETWORK_INTERFACE_H_
#define __UDP_DISCOVERY_NETWORK_INTERFACE_H_

#include <stdint.h>

#include <string>

namespace udpdiscovery {
// An IPv4 address of a network interface and the directed broadcast address
// of its network, both in host byte order. The name is the one the system
// gives the interface (the adapter GUID on Windows).
class NetworkInterface {
 public:
  NetworkInterface() : ip_address_(0), broadcast_address_(0) {}

  const std::string& name() const { return name_; }

  void set_name(const std::string& name) { name_ = name; }

  uint32_t ip_address() const { return ip_address_; }

  void set_ip_address(uint32_t ip_address) { ip_address_ = ip_address; }

  uint32_t broadcast_address() const { return broadcast_address_; }

  void set_broadcast_address(uint32_t broadcast_address) {
    broadcast_address_ = broadcast_address;
  }

 private:
  std::string name_;
  uint32_t ip_address_;
  uint32_t broadcast_address_;
};
}  // namespace udpdiscovery

#endif
