// LAN lobby discovery: broadcast queries, unicast replies, host beacon.
// The lobby itself stays on its own TCP port; only discovery uses UDP 1971.
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef INCLUDED_LAN_DISCOVERY_H
#define INCLUDED_LAN_DISCOVERY_H
#include "Network/RelayUpnp.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
namespace Online {
inline constexpr uint16_t LanBeaconPort=1971;
struct LanServer {
  std::string address;                 // responder IPv4
  uint16_t port=0;                     // lobby TCP port of the host
  uint32_t state=0,players=0,maxPlayers=0,game=0;
  std::string title,hostName;
  uint64_t lastSeen=0;                 // client clock (ms), filled by LanQuery users
};
namespace LanWire {
inline constexpr char Query[4]={'S','M','Q','1'};
inline constexpr char Reply[4]={'S','M','L','1'};
// reply = magic(4) + port/state/players/max/game (5*4) + title(64) + host name(32)
inline constexpr size_t ReplySize=4+5*4+64+32;
inline void Put32(uint8_t* p,uint32_t v){for(unsigned i=0;i<4;++i)p[i]=uint8_t(v>>(8*i));}
inline uint32_t Get32(const uint8_t* p){return uint32_t(p[0])|(uint32_t(p[1])<<8)|(uint32_t(p[2])<<16)|(uint32_t(p[3])<<24);}
}
inline uint64_t LanNowMs(){return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());}
inline std::string LanText(const uint8_t* p,size_t n){
  std::string s;for(size_t i=0;i<n&&p[i];++i)s+=p[i]>=32&&p[i]<127?char(p[i]):'?';
  return s;
}
// Client side: sends SMQ1 queries (broadcast + loopback) and drains SML1
// replies. It never binds a fixed port, so any number of clients can query
// alongside the host beacon.
class LanQuery {
public:
  LanQuery()=default;
  ~LanQuery(){Stop();}
  LanQuery(const LanQuery&)=delete;
  LanQuery& operator=(const LanQuery&)=delete;
  bool Open(){
    if(fd!=RelayUpnp::Bad)return true;
#ifdef _WIN32
    if(!winsock){if(WSAStartup(MAKEWORD(2,2),&data))return false;winsock=true;}
#endif
    fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    if(fd==RelayUpnp::Bad){Stop();return false;}
    int yes=1;
    setsockopt(fd,SOL_SOCKET,SO_BROADCAST,reinterpret_cast<char*>(&yes),sizeof(yes));
    if(!RelayUpnp::Nonblock(fd)){Stop();return false;}
    return true;
  }
  void Stop(){
    if(fd!=RelayUpnp::Bad){RelayUpnp::Close(fd);fd=RelayUpnp::Bad;}
#ifdef _WIN32
    if(winsock){WSACleanup();winsock=false;}
#endif
  }
  void Send(){
    if(!Open())return;
    sockaddr_in to{};to.sin_family=AF_INET;to.sin_port=htons(LanBeaconPort);
    to.sin_addr.s_addr=htonl(INADDR_BROADCAST);
    (void)sendto(fd,LanWire::Query,4,0,reinterpret_cast<sockaddr*>(&to),sizeof(to));
    to.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    (void)sendto(fd,LanWire::Query,4,0,reinterpret_cast<sockaddr*>(&to),sizeof(to));
  }
  // Drains one pending reply; returns true when a well-formed SML1 arrived.
  bool Receive(LanServer& out){
    if(fd==RelayUpnp::Bad)return false;
    uint8_t bytes[160];sockaddr_in from{};
#ifdef _WIN32
    int length=sizeof(from);
#else
    socklen_t length=sizeof(from);
#endif
    int n=recvfrom(fd,reinterpret_cast<char*>(bytes),sizeof(bytes),0,reinterpret_cast<sockaddr*>(&from),&length);
    if(n<int(LanWire::ReplySize)||std::memcmp(bytes,LanWire::Reply,4))return false;
    const uint8_t* b=bytes+4;
    out.port=uint16_t(LanWire::Get32(b));
    out.state=LanWire::Get32(b+4);
    out.players=LanWire::Get32(b+8);
    out.maxPlayers=LanWire::Get32(b+12);
    out.game=LanWire::Get32(b+16);
    out.title=LanText(b+20,64);
    out.hostName=LanText(b+84,32);
    char ip[40]{};
#ifdef _WIN32
    if(!inet_ntop(AF_INET,&from.sin_addr,ip,sizeof(ip)))ip[0]='\0';
#else
    if(!inet_ntop(AF_INET,&from.sin_addr,ip,sizeof(ip)))ip[0]='\0';
#endif
    out.address=ip;
    out.lastSeen=LanNowMs();
    return true;
  }
private:
  RelayUpnp::Socket fd=RelayUpnp::Bad;
#ifdef _WIN32
  bool winsock=false;WSADATA data{};
#endif
};
// Host side: answers SMQ1 queries with the live room summary. One beacon per
// hosted lobby; the PlayerHost owns it for the lifetime of the room.
class LanBeacon {
public:
  using Info=std::function<void(LanServer&)>;
  explicit LanBeacon(Info info):info(std::move(info)),worker([this]{Run();}){}
  ~LanBeacon(){stop=true;if(worker.joinable())worker.join();}
  LanBeacon(const LanBeacon&)=delete;
  LanBeacon& operator=(const LanBeacon&)=delete;
private:
  void Run(){
#ifdef _WIN32
    WSADATA data;if(WSAStartup(MAKEWORD(2,2),&data))return;struct Cleanup{~Cleanup(){WSACleanup();}}cleanup;
#endif
    RelayUpnp::Owner owner;owner.fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    if(owner.fd==RelayUpnp::Bad||!RelayUpnp::Nonblock(owner.fd))return;
    int yes=1;
    setsockopt(owner.fd,SOL_SOCKET,SO_REUSEADDR,reinterpret_cast<char*>(&yes),sizeof(yes));
#ifdef SO_REUSEPORT
    setsockopt(owner.fd,SOL_SOCKET,SO_REUSEPORT,reinterpret_cast<char*>(&yes),sizeof(yes));
#endif
    sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_port=htons(LanBeaconPort);addr.sin_addr.s_addr=htonl(INADDR_ANY);
    if(bind(owner.fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))){
      std::fprintf(stderr,"LAN beacon: UDP %u unavailable; this lobby cannot be auto-discovered.\n",unsigned(LanBeaconPort));
      return;
    }
    while(!stop){
      fd_set read;FD_ZERO(&read);FD_SET(owner.fd,&read);timeval tv{0,500000};
      int ready=select(int(owner.fd+1),&read,nullptr,nullptr,&tv);
      if(ready<=0){if(ready<0&&!RelayUpnp::Again())break;continue;}
      uint8_t bytes[64];sockaddr_in from{};
#ifdef _WIN32
      int length=sizeof(from);
#else
      socklen_t length=sizeof(from);
#endif
      int n=recvfrom(owner.fd,reinterpret_cast<char*>(bytes),sizeof(bytes),0,reinterpret_cast<sockaddr*>(&from),&length);
      if(n<4||std::memcmp(bytes,LanWire::Query,4))continue;
      LanServer info_;if(info)info(info_);
      uint8_t reply[LanWire::ReplySize]{};
      std::memcpy(reply,LanWire::Reply,4);
      LanWire::Put32(reply+4,info_.port);
      LanWire::Put32(reply+8,info_.state);
      LanWire::Put32(reply+12,info_.players);
      LanWire::Put32(reply+16,info_.maxPlayers);
      LanWire::Put32(reply+20,info_.game);
      for(size_t i=0;i<63&&i<info_.title.size();++i)reply[24+i]=uint8_t(info_.title[i]);
      for(size_t i=0;i<31&&i<info_.hostName.size();++i)reply[88+i]=uint8_t(info_.hostName[i]);
      (void)sendto(owner.fd,reinterpret_cast<char*>(reply),int(sizeof(reply)),0,reinterpret_cast<sockaddr*>(&from),sizeof(from));
    }
  }
  Info info;std::atomic<bool> stop{false};std::thread worker;
};
}
#endif
