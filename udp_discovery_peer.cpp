#include "udp_discovery_peer.hpp"

#include <stdlib.h>
#include <string.h>

#include <iostream>
#include <vector>

#include "udp_discovery_protocol.hpp"

// sockets
#if defined(_WIN32)
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET SocketType;
typedef int AddressLenType;
const SocketType kInvalidSocket = INVALID_SOCKET;
#else
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int SocketType;
typedef socklen_t AddressLenType;
const SocketType kInvalidSocket = -1;
#endif

// time
#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <stdint.h>
#endif
#if !defined(_WIN32)
#include <sys/time.h>
#endif
#include <time.h>

// threads
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <stdlib.h>
#endif

static void InitSockets() {
#if defined(_WIN32)
  WSADATA wsa_data;
  WSAStartup(MAKEWORD(2, 2), &wsa_data);
#endif
}

// network interfaces
#if defined(_WIN32)
#include <iphlpapi.h>
#if defined(_MSC_VER)
#pragma comment(lib, "iphlpapi.lib")
#endif
#elif !defined(__ANDROID__) || __ANDROID_API__ >= 24
#include <ifaddrs.h>
#include <net/if.h>
#define UDP_DISCOVERY_HAS_GETIFADDRS
#endif
#include <stdint.h>

#include <algorithm>

static void AddBroadcastAddress(uint32_t ip, uint32_t mask,
                                std::vector<uint32_t>& result) {
  // 169.254.0.0/16 is what an interface without a configured network gets.
  if ((ip & 0xFFFF0000u) == 0xA9FE0000u || (ip & 0xFF000000u) == 0x7F000000u)
    return;
  // A /31 or /32 is a point-to-point link: it has no broadcast address.
  if (mask == 0 || ~mask < 3u) return;

  uint32_t broadcast = ip | ~mask;
  if (std::find(result.begin(), result.end(), broadcast) == result.end())
    result.push_back(broadcast);
}

// Directed broadcast address (host byte order) of every IPv4 network the
// host is on: interfaces that are up and can broadcast, without loopback,
// point-to-point links (PPP, VPN tunnels) and link-local addresses.
static void ListBroadcastAddresses(std::vector<uint32_t>& result) {
  result.clear();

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
  if (ret != NO_ERROR) return;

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
      AddBroadcastAddress(ip, mask, result);
    }
  }
#elif defined(UDP_DISCOVERY_HAS_GETIFADDRS)
  struct ifaddrs* interfaces = 0;
  if (getifaddrs(&interfaces) != 0) return;

  for (struct ifaddrs* i = interfaces; i; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask)
      continue;
    unsigned int flags = i->ifa_flags;
    if (!(flags & IFF_UP) || !(flags & IFF_RUNNING) || !(flags & IFF_BROADCAST))
      continue;
    if (flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) continue;

    uint32_t ip = ntohl(((sockaddr_in*)i->ifa_addr)->sin_addr.s_addr);
    uint32_t mask = ntohl(((sockaddr_in*)i->ifa_netmask)->sin_addr.s_addr);
    AddBroadcastAddress(ip, mask, result);
  }

  freeifaddrs(interfaces);
#endif
}

static void SetSocketTimeout(SocketType sock, int param, int timeout_ms) {
#if defined(_WIN32)
  setsockopt(sock, SOL_SOCKET, param, (const char*)&timeout_ms,
             sizeof(timeout_ms));
#else
  struct timeval timeout;
  timeout.tv_sec = timeout_ms / 1000;
  timeout.tv_usec = 1000 * (timeout_ms % 1000);
  setsockopt(sock, SOL_SOCKET, param, (const char*)&timeout, sizeof(timeout));
#endif
}

static void CloseSocket(SocketType sock) {
#if defined(_WIN32)
  closesocket(sock);
#else
  close(sock);
#endif
}

static bool IsRightTime(long last_action_time, long now_time, long timeout,
                        long& time_to_wait_out) {
  if (last_action_time == 0) {
    time_to_wait_out = timeout;
    return true;
  }

  long time_passed = now_time - last_action_time;
  if (time_passed >= timeout) {
    time_to_wait_out = timeout - (time_passed - timeout);
    return true;
  }

  time_to_wait_out = timeout - time_passed;
  return false;
}

// The finaliser of MurmurHash3: every input bit changes about half of the
// output bits.
static uint32_t Mix32(uint32_t h) {
  h ^= h >> 16;
  h *= 0x85ebca6bu;
  h ^= h >> 13;
  h *= 0xc2b2ae35u;
  h ^= h >> 16;
  return h;
}

// The id only has to differ from the ids of the other peers, which a peer
// tells apart from its own packets by it. It mixes the time with a sub-second
// resolution, the process id, the address of the peer and a counter: peers
// started in the same second, in one process or in several, get different
// ids. The seed of rand() is left to the application.
static uint32_t MakeRandomId(const void* peer) {
  static uint32_t counter = 0;
  uint32_t id = Mix32((uint32_t)time(0));
#if defined(_WIN32)
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  id = Mix32(id ^ (uint32_t)now.LowPart);
  id = Mix32(id ^ (uint32_t)now.HighPart);
  id = Mix32(id ^ (uint32_t)GetCurrentProcessId());
#else
  struct timeval now;
  gettimeofday(&now, 0);
  id = Mix32(id ^ (uint32_t)now.tv_usec);
  id = Mix32(id ^ (uint32_t)getpid());
#endif
  size_t address = (size_t)peer;
  id = Mix32(id ^ (uint32_t)address);
  id = Mix32(id ^ (uint32_t)(address >> 16 >> 16));
  id = Mix32(id ^ ++counter);
  return id;
}

namespace udpdiscovery {
namespace impl {
long NowTime() {
#if defined(_WIN32)
  LARGE_INTEGER freq;
  if (!QueryPerformanceFrequency(&freq)) {
    return 0;
  }
  LARGE_INTEGER cur;
  QueryPerformanceCounter(&cur);
  return (long)(cur.QuadPart * 1000 / freq.QuadPart);
#elif defined(__APPLE__)
  mach_timebase_info_data_t time_info;
  mach_timebase_info(&time_info);

  uint64_t cur = mach_absolute_time();
  return (long)((cur / (time_info.denom * 1000000)) * time_info.numer);
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
#endif

  return 0;
}

void SleepFor(long time_ms) {
#if defined(_WIN32)
  Sleep((DWORD)time_ms);
#else
  usleep((useconds_t)(time_ms * 1000));
#endif
}

class MinimalisticMutex {
 public:
  MinimalisticMutex() {
#if defined(_WIN32)
    InitializeCriticalSection(&critical_section_);
#else
    pthread_mutex_init(&mutex_, 0);
#endif
  }

  ~MinimalisticMutex() {
#if defined(_WIN32)
    DeleteCriticalSection(&critical_section_);
#else
    pthread_mutex_destroy(&mutex_);
#endif
  }

  void Lock() {
#if defined(_WIN32)
    EnterCriticalSection(&critical_section_);
#else
    pthread_mutex_lock(&mutex_);
#endif
  }

  void Unlock() {
#if defined(_WIN32)
    LeaveCriticalSection(&critical_section_);
#else
    pthread_mutex_unlock(&mutex_);
#endif
  }

 private:
#if defined(_WIN32)
  CRITICAL_SECTION critical_section_;
#else
  pthread_mutex_t mutex_;
#endif
};

class MinimalisticThread : public MinimalisticThreadInterface {
 public:
#if defined(_WIN32)
  MinimalisticThread(LPTHREAD_START_ROUTINE f, void* env) : detached_(false) {
    thread_ = CreateThread(NULL, 0, f, env, 0, NULL);
  }
#else
  MinimalisticThread(void* (*f)(void*), void* env) : detached_(false) {
    pthread_create(&thread_, 0, f, env);
  }
#endif

  ~MinimalisticThread() { detach(); }

  void Detach() { detach(); }

  void Join() {
    if (detached_) return;

#if defined(_WIN32)
    WaitForSingleObject(thread_, INFINITE);
    CloseHandle(thread_);
#else
    pthread_join(thread_, 0);
#endif
    detached_ = true;
  }

 private:
  void detach() {
    if (detached_) return;

#if defined(_WIN32)
    CloseHandle(thread_);
#else
    pthread_detach(thread_);
#endif
    detached_ = true;
  }

  bool detached_;
#if defined(_WIN32)
  HANDLE thread_;
#else
  pthread_t thread_;
#endif
};

class PeerEnv : public PeerEnvInterface {
 public:
  PeerEnv()
      : binding_sock_(kInvalidSocket),
        sock_(kInvalidSocket),
        packet_index_(0),
        ref_count_(0),
        exit_(false) {}

  ~PeerEnv() {
    if (binding_sock_ != kInvalidSocket) {
      CloseSocket(binding_sock_);
    }

    if (sock_ != kInvalidSocket) {
      CloseSocket(sock_);
    }
  }

  bool Start(const PeerParameters& parameters, const std::string& user_data) {
    parameters_ = parameters;
    user_data_ = user_data;

    if (!parameters_.can_use_broadcast() && !parameters_.can_use_multicast()) {
      std::cerr
          << "udpdiscovery::Peer can't use broadcast and can't use multicast."
          << std::endl;
      return false;
    }

    if (!parameters_.can_discover() && !parameters_.can_be_discovered()) {
      std::cerr << "udpdiscovery::Peer can't discover and can't be discovered."
                << std::endl;
      return false;
    }

    InitSockets();

    peer_id_ = MakeRandomId(this);

    sock_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock_ == kInvalidSocket) {
      std::cerr << "udpdiscovery::Peer can't create socket." << std::endl;
      return false;
    }

    {
      int value = 1;
      setsockopt(sock_, SOL_SOCKET, SO_BROADCAST, (const char*)&value,
                 sizeof(value));
    }

    if (parameters_.can_discover()) {
      binding_sock_ = socket(AF_INET, SOCK_DGRAM, 0);
      if (binding_sock_ == kInvalidSocket) {
        std::cerr << "udpdiscovery::Peer can't create binding socket."
                  << std::endl;

        CloseSocket(sock_);
        sock_ = kInvalidSocket;
      }

      {
        int reuse_addr = 1;
        setsockopt(binding_sock_, SOL_SOCKET, SO_REUSEADDR,
                   (const char*)&reuse_addr, sizeof(reuse_addr));
#ifdef SO_REUSEPORT
        int reuse_port = 1;
        setsockopt(binding_sock_, SOL_SOCKET, SO_REUSEPORT,
                   (const char*)&reuse_port, sizeof(reuse_port));
#endif
      }

      if (parameters_.can_use_multicast()) {
        struct ip_mreq mreq;
        mreq.imr_multiaddr.s_addr =
            htonl(parameters_.multicast_group_address());
        mreq.imr_interface.s_addr = INADDR_ANY;
        setsockopt(binding_sock_, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                   (const char*)&mreq, sizeof(mreq));
      }

      sockaddr_in addr;
      memset((char*)&addr, 0, sizeof(sockaddr_in));
      addr.sin_family = AF_INET;
      addr.sin_port = htons(parameters_.port());
      addr.sin_addr.s_addr = htonl(INADDR_ANY);

      if (bind(binding_sock_, (struct sockaddr*)&addr, sizeof(sockaddr_in)) <
          0) {
        CloseSocket(binding_sock_);
        binding_sock_ = kInvalidSocket;

        CloseSocket(sock_);
        sock_ = kInvalidSocket;

        std::cerr << "udpdiscovery::Peer can't bind socket." << std::endl;
        return false;
      }

      // TODO: Implement the way to unblock recvfrom without timeouting.
      SetSocketTimeout(binding_sock_, SO_RCVTIMEO, 1000);
    }

    return true;
  }

  void SetUserData(const std::string& user_data) {
    lock_.Lock();
    user_data_ = user_data;
    lock_.Unlock();
  }

  std::list<DiscoveredPeer> ListDiscovered() {
    std::list<DiscoveredPeer> result;

    lock_.Lock();
    result = discovered_peers_;
    lock_.Unlock();

    return result;
  }

  void Exit() {
    lock_.Lock();
    exit_ = true;
    lock_.Unlock();
  }

  void SendingThreadFunc() {
    lock_.Lock();
    ++ref_count_;
    lock_.Unlock();

    long last_send_time_ms = 0;
    long last_delete_idle_ms = 0;

    while (true) {
      lock_.Lock();
      if (exit_) {
        for (int protocol_version =
                 parameters_.min_supported_protocol_version();
             protocol_version <= parameters_.max_supported_protocol_version();
             ++protocol_version) {
          send(/* under_lock= */ true, (ProtocolVersion)protocol_version,
               kPacketIAmOutOfHere);
        }

        decreaseRefCountAndMaybeDestroySelfAndUnlock();
        return;
      }
      lock_.Unlock();

      long cur_time_ms = NowTime();
      long to_sleep_ms = 0;

      if (parameters_.can_be_discovered()) {
        if (IsRightTime(last_send_time_ms, cur_time_ms,
                        parameters_.send_timeout_ms(), to_sleep_ms)) {
          for (int protocol_version =
                   parameters_.min_supported_protocol_version();
               protocol_version <= parameters_.max_supported_protocol_version();
               ++protocol_version) {
            send(/* under_lock= */ false, (ProtocolVersion)protocol_version,
                 kPacketIAmHere);
          }
          last_send_time_ms = cur_time_ms;
        }
      }

      if (parameters_.can_discover()) {
        long to_sleep_until_next_delete_idle = 0;
        if (IsRightTime(last_delete_idle_ms, cur_time_ms,
                        parameters_.discovered_peer_ttl_ms(),
                        to_sleep_until_next_delete_idle)) {
          deleteIdle(cur_time_ms);
          last_delete_idle_ms = cur_time_ms;
        }

        if (to_sleep_ms > to_sleep_until_next_delete_idle) {
          to_sleep_ms = to_sleep_until_next_delete_idle;
        }
      }

      SleepFor(to_sleep_ms);
    }
  }

  void ReceivingThreadFunc() {
    lock_.Lock();
    ++ref_count_;
    lock_.Unlock();

    while (true) {
      sockaddr_in from_addr;
      AddressLenType addr_length = sizeof(sockaddr_in);

      std::string buffer;
      buffer.resize(kMaxPacketSize);

      int length = (int)recvfrom(binding_sock_, &buffer[0], buffer.size(), 0,
                                 (struct sockaddr*)&from_addr, &addr_length);

      lock_.Lock();
      if (exit_) {
        decreaseRefCountAndMaybeDestroySelfAndUnlock();
        return;
      }
      lock_.Unlock();

      if (length <= 0) {
        continue;
      }

      IpPort from;
      from.set_port(ntohs(from_addr.sin_port));
      from.set_ip(ntohl(from_addr.sin_addr.s_addr));

      buffer.resize(length);
      processReceivedBuffer(NowTime(), from, buffer);
    }
  }

 private:
  void decreaseRefCountAndMaybeDestroySelfAndUnlock() {
    --ref_count_;
    int cur_ref_count = ref_count_;

    // This method is performed when the mutex is locked.
    lock_.Unlock();

    if (cur_ref_count <= 0) {
      if (cur_ref_count < 0) {
        // Shouldn't be there.
        std::cerr << "Strangly ref count is less than 0." << std::endl;
      }

      delete this;
    }
  }

  void processReceivedBuffer(long cur_time_ms, const IpPort& from,
                             const std::string& buffer) {
    Packet packet;

    ProtocolVersion packet_version = packet.Parse(buffer);
    bool is_supported_packet_version =
        (packet_version >= parameters_.min_supported_protocol_version() &&
         packet_version <= parameters_.max_supported_protocol_version());

    if (packet_version != kProtocolVersionUnknown &&
        is_supported_packet_version) {
      bool accept_packet = false;
      if (parameters_.application_id() == packet.application_id()) {
        if (!parameters_.discover_self()) {
          if (packet.peer_id() != peer_id_) {
            accept_packet = true;
          }
        } else {
          accept_packet = true;
        }
      }

      if (accept_packet) {
        lock_.Lock();

        std::list<DiscoveredPeer>::iterator find_it = discovered_peers_.end();
        for (std::list<DiscoveredPeer>::iterator it = discovered_peers_.begin();
             it != discovered_peers_.end(); ++it) {
          if (Same(parameters_.same_peer_mode(), (*it).ip_port(), from)) {
            find_it = it;
            break;
          }
        }

        if (packet.packet_type() == kPacketIAmHere) {
          if (find_it == discovered_peers_.end()) {
            discovered_peers_.push_back(DiscoveredPeer());
            discovered_peers_.back().set_ip_port(from);
            discovered_peers_.back().SetUserData(packet.user_data(),
                                                 packet.snapshot_index());
            discovered_peers_.back().set_last_updated(cur_time_ms);
          } else {
            bool update_user_data =
                ((*find_it).last_received_packet() < packet.snapshot_index());
            if (update_user_data) {
              (*find_it).SetUserData(packet.user_data(),
                                     packet.snapshot_index());
            }
            (*find_it).set_last_updated(cur_time_ms);
          }
        } else if (packet.packet_type() == kPacketIAmOutOfHere) {
          if (find_it != discovered_peers_.end()) {
            discovered_peers_.erase(find_it);
          }
        }

        lock_.Unlock();
      }
    }
  }

  void deleteIdle(long cur_time_ms) {
    lock_.Lock();

    std::vector<std::list<DiscoveredPeer>::iterator> to_delete;
    for (std::list<DiscoveredPeer>::iterator it = discovered_peers_.begin();
         it != discovered_peers_.end(); ++it) {
      if (cur_time_ms - (*it).last_updated() >
          parameters_.discovered_peer_ttl_ms())
        to_delete.push_back(it);
    }

    for (size_t i = 0; i < to_delete.size(); ++i)
      discovered_peers_.erase(to_delete[i]);

    lock_.Unlock();
  }

  void send(bool under_lock, ProtocolVersion protocol_version,
            PacketType packet_type) {
    if (!under_lock) {
      lock_.Lock();
    }
    std::string user_data = user_data_;
    if (!under_lock) {
      lock_.Unlock();
    }

    Packet packet;
    packet.set_packet_type(packet_type);
    packet.set_application_id(parameters_.application_id());
    packet.set_peer_id(peer_id_);
    packet.set_snapshot_index(packet_index_);
    packet.SwapUserData(user_data);

    ++packet_index_;

    std::string packet_data;
    if (!packet.Serialize(protocol_version, packet_data)) {
      return;
    }

    std::vector<uint32_t> destinations;
    if (parameters_.can_use_broadcast()) {
      // The limited broadcast 255.255.255.255 leaves through one interface
      // only, the one the system picks (on Windows the lowest metric, often
      // a VPN or virtual adapter): send a directed broadcast on each network
      // instead. Receivers listen on INADDR_ANY and accept both. The limited
      // broadcast stays as the fallback when no interface qualifies.
      ListBroadcastAddresses(destinations);
      if (destinations.empty()) destinations.push_back(INADDR_BROADCAST);
    }
    if (parameters_.can_use_multicast())
      destinations.push_back(parameters_.multicast_group_address());

    for (size_t i = 0; i < destinations.size(); ++i) {
      sockaddr_in addr;
      memset((char*)&addr, 0, sizeof(sockaddr_in));
      addr.sin_family = AF_INET;
      addr.sin_port = htons(parameters_.port());
      addr.sin_addr.s_addr = htonl(destinations[i]);

      sendto(sock_, packet_data.data(), packet_data.size(), 0,
             (struct sockaddr*)&addr, sizeof(sockaddr_in));
    }
  }

 private:
  PeerParameters parameters_;
  uint32_t peer_id_;
  SocketType binding_sock_;
  SocketType sock_;
  uint64_t packet_index_;

  MinimalisticMutex lock_;
  int ref_count_;
  bool exit_;
  std::string user_data_;
  std::list<DiscoveredPeer> discovered_peers_;
};

#if defined(_WIN32)
DWORD WINAPI SendingThreadFunc(void* env_typeless) {
  PeerEnv* env = (PeerEnv*)env_typeless;
  env->SendingThreadFunc();

  return 0;
}
#else
void* SendingThreadFunc(void* env_typeless) {
  PeerEnv* env = (PeerEnv*)env_typeless;
  env->SendingThreadFunc();

  return 0;
}
#endif

#if defined(_WIN32)
DWORD WINAPI ReceivingThreadFunc(void* env_typeless) {
  PeerEnv* env = (PeerEnv*)env_typeless;
  env->ReceivingThreadFunc();

  return 0;
}
#else
void* ReceivingThreadFunc(void* env_typeless) {
  PeerEnv* env = (PeerEnv*)env_typeless;
  env->ReceivingThreadFunc();

  return 0;
}
#endif
};  // namespace impl

Peer::Peer() : env_(0), sending_thread_(0), receiving_thread_(0) {}

Peer::~Peer() { Stop(false); }

bool Peer::Start(const PeerParameters& parameters,
                 const std::string& user_data) {
  Stop(false);

  impl::PeerEnv* env = new impl::PeerEnv();
  if (!env->Start(parameters, user_data)) {
    delete env;
    env = 0;

    return false;
  }

  env_ = env;

  sending_thread_ = new impl::MinimalisticThread(impl::SendingThreadFunc, env_);

  if (parameters.can_discover()) {
    receiving_thread_ =
        new impl::MinimalisticThread(impl::ReceivingThreadFunc, env_);
  }

  return true;
}

void Peer::SetUserData(const std::string& user_data) {
  if (env_) {
    env_->SetUserData(user_data);
  }
}

std::list<DiscoveredPeer> Peer::ListDiscovered() const {
  std::list<DiscoveredPeer> result;
  if (env_) {
    result = env_->ListDiscovered();
  }
  return result;
}

void Peer::Stop() { Stop(/* wait_for_threads= */ false); }

void Peer::StopAndWaitForThreads() { Stop(/* wait_for_threads= */ true); }

void Peer::Stop(bool wait_for_threads) {
  if (!env_) {
    return;
  }

  env_->Exit();

  // Threads live longer than the object itself. So env will be deleted in one
  // of the threads.
  env_ = 0;

  if (wait_for_threads) {
    if (sending_thread_) {
      sending_thread_->Join();
    }

    if (receiving_thread_) {
      receiving_thread_->Join();
    }
  } else {
    if (sending_thread_) {
      sending_thread_->Detach();
    }

    if (receiving_thread_) {
      receiving_thread_->Detach();
    }
  }

  delete sending_thread_;
  sending_thread_ = 0;
  delete receiving_thread_;
  receiving_thread_ = 0;
}

bool Same(PeerParameters::SamePeerMode mode, const IpPort& lhv,
          const IpPort& rhv) {
  switch (mode) {
    case PeerParameters::kSamePeerIp:
      return lhv.ip() == rhv.ip();

    case PeerParameters::kSamePeerIpAndPort:
      return (lhv.ip() == rhv.ip()) && (lhv.port() == rhv.port());
  }

  return false;
}

bool Same(PeerParameters::SamePeerMode mode,
          const std::list<DiscoveredPeer>& lhv,
          const std::list<DiscoveredPeer>& rhv) {
  for (std::list<DiscoveredPeer>::const_iterator lhv_it = lhv.begin();
       lhv_it != lhv.end(); ++lhv_it) {
    std::list<DiscoveredPeer>::const_iterator in_rhv = rhv.end();
    for (std::list<DiscoveredPeer>::const_iterator rhv_it = rhv.begin();
         rhv_it != rhv.end(); ++rhv_it) {
      if (Same(mode, (*lhv_it).ip_port(), (*rhv_it).ip_port())) {
        in_rhv = rhv_it;
        break;
      }
    }

    if (in_rhv == rhv.end()) {
      return false;
    }
  }

  for (std::list<DiscoveredPeer>::const_iterator rhv_it = rhv.begin();
       rhv_it != rhv.end(); ++rhv_it) {
    std::list<DiscoveredPeer>::const_iterator in_lhv = lhv.end();
    for (std::list<DiscoveredPeer>::const_iterator lhv_it = lhv.begin();
         lhv_it != lhv.end(); ++lhv_it) {
      if (Same(mode, (*rhv_it).ip_port(), (*lhv_it).ip_port())) {
        in_lhv = lhv_it;
        break;
      }
    }

    if (in_lhv == lhv.end()) {
      return false;
    }
  }

  return true;
}
};  // namespace udpdiscovery
