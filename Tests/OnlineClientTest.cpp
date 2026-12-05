#include "ResultsStandingFixture.h"
// Actual C++ launcher client + actual CNetBoardLink, no ROMs. GPL-3.0-or-later.
#include "Network/Online/LobbyClient.h"
#include "Network/Online/PlayerRoom.h"
#include "Network/Online/RoomSettings.h"
#include "Network/Online/LanDiscovery.h"
#include "Network/RelayProtocol.h"
#include "Model3/NetBoardLink.h"
#include "OSD/Logger.h"
#include <cassert>
#include <chrono>
#include <thread>
#include <iostream>
#include <cstdarg>
Result ErrorLog(const char* fmt,...) { va_list a;va_start(a,fmt);vfprintf(stderr,fmt,a);va_end(a);fputc('\n',stderr);return Result::FAIL; }
void InfoLog(const char*,...) {}
std::string SupermodelVersion() { return "test-version"; }
void DebugLog(const char*,...) {}
template<class F> void Wait(F f) {
  const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(12);
  while(!f()) {assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(10));}
}
enum class Model2Rate { Native, Hz60, LegacyRelay };
void TestModel2(uint16_t port,unsigned count,bool roomOptions,bool rally=false,bool probeBoth=false,
                bool daytona=false,bool tryDaytona=false,Model2Rate rate=Model2Rate::Native,bool sgt=false,bool trySgt=false,bool noCpu=false,bool oldNoCpuRelay=false) {
  const unsigned game=sgt?Sgt24hOnline::Game:daytona?DaytonaOnline::Game:rally?SrallycOnline::Game:Indy500Online::Game;
  const uint64_t guid=sgt?Sgt24hOnline::Guid:daytona?DaytonaOnline::Guid:rally?SrallycOnline::Guid:Indy500Online::Guid;
  const size_t payloadSize=sgt?Sgt24hOnline::PayloadSize:daytona?DaytonaOnline::PayloadSize:rally?SrallycOnline::PayloadSize:Indy500Online::PayloadSize;
  const uint32_t mask=Online::Indy500Bit | ((daytona || rally || probeBoth || !roomOptions)?Online::SrallycBit:0) |
                      ((daytona || tryDaytona)?Online::DaytonaBit:0) | ((sgt || trySgt)?Online::Sgt24hBit:0);
  const std::string endpoint="127.0.0.1:"+std::to_string(port);
  // Actual C++ discovery and launch parsing using the same client and RLA1
  // handler as the GUI. AsyncNet is not involved in Indy gameplay.
  std::vector<std::unique_ptr<Online::LobbyClient>> seats;
  for(unsigned i=0;i<count;++i) {
    seats.push_back(std::make_unique<Online::LobbyClient>());
    seats.back()->Connect(endpoint,"Model 2 cabinet "+std::to_string(i+1),mask,true);
    Wait([&]{return seats.back()->Get().connected;});
    const auto view=seats.back()->Get();
    assert(view.indy500Relay && view.srallycRelay==(rally||daytona) && view.daytonaRelay==daytona);
    assert(view.sgt24hRelay==(sgt || (trySgt && noCpu)));
    assert(view.model2VideoRelay==(rate!=Model2Rate::LegacyRelay));
    if(noCpu) assert(view.indyNoCpuRelay && !oldNoCpuRelay);
    if(oldNoCpuRelay) assert(!view.indyNoCpuRelay);
  }
  auto& master=*seats[0];
  master.Create(game,"Native Model 2 cabinets");
  Wait([&]{return master.Get().room!=0;});const auto room=master.Get().room;
  for(unsigned i=1;i<count;++i) {
    seats[i]->Join(room);
    Wait([&]{return seats[i]->Get().room==room;});
  }
  uint32_t options=roomOptions && !sgt ? NativeRoomSettings::WithMode(NativeRoomSettings::WithDifficulty(NativeRoomSettings::Defaults(game),(rally||daytona)?3:4),rally?2:1) : 0;
  if(rate==Model2Rate::Hz60) options|=NativeRoomSettings::Video60;
  if(noCpu) options|=NativeRoomSettings::RealPlayers;
  if(roomOptions) master.SetRoomOptions(room,options);
  for (auto& seat : seats) Wait([&]{
    const auto view=seat->Get();
    for (auto& r : view.rooms) if (r.id==room && r.members.size()==count)
      return r.optionsSupported==roomOptions && r.nativeSettingsSupported==roomOptions && r.options==options;
    return false;
  });
  master.Start(room);
  std::vector<std::shared_ptr<CNetServer>> servers(count);
  std::vector<std::unique_ptr<CNetBoardLink>> links(count);
  for(unsigned i=count;i-- > 0;) {
    auto& seat=*seats[i];Wait([&]{return seat.Get().launch;});const auto a=seat.Get();
    assert(a.game==game&&a.index==i&&a.count==count);
    assert(a.gameEndpoint==endpoint&&a.roomOptions==options&&a.carNumber==(game==DaytonaOnline::Game ? i+1 : 0));
    seat.Disconnect();
    servers[i]=std::make_shared<CNetServer>(0,"Model 2 test cabinet",false);
    assert(servers[i]->Start());
    links[i]=std::make_unique<CNetBoardLink>(servers[i],"127.0.0.1",port,true,guid,a.ticket);
    assert(links[i]->Connect());
  }
  for(unsigned i=0;i<count;++i) {
    Wait([&]{return links[i]->Connected();});
    assert(links[i]->RelayIndex()==int(i)&&links[i]->RelayCount()==count);
    assert(!links[i]->UdpActive()&&!links[i]->RelayStar()&&!links[i]->RelayAdaptiveTick());
  }
  for(unsigned i=0;i<count;++i) {
    std::vector<uint8_t> payload(payloadSize,uint8_t(i+1)),received;
    const unsigned next=(i+count-1)%count;
    assert(!links[next]->WaitForDataUntil(std::chrono::steady_clock::now()+std::chrono::milliseconds(5)));
    links[i]->Send(payload.data(),payload.size());
    assert(links[next]->WaitForDataUntil(std::chrono::steady_clock::now()+std::chrono::seconds(3)));
    assert(links[next]->TryReceive(received)==CNetBoardLink::ReceiveResult::Data);
    assert(received==payload);
  }
  links.back().reset();
  for(unsigned i=0;i+1<count;++i) Wait([&]{return links[i]->RelayIndex()==-2;});
  std::cout<<"PASS "<<Online::Games[game]<<" C++ discovery -> "<<count<<" native TCP tickets -> ordered board ring -> disconnect, room options "<<(roomOptions?"applied":"legacy fallback")
           <<", rate="<<(rate==Model2Rate::Hz60?"60 Hz":rate==Model2Rate::LegacyRelay?"native (old relay)":"native")<<std::endl;
}
// Older GUI builds send OLV1 on every connection, including creator rooms.
// Accept only the well-formed message after registration, without replying.
void TestSelfHostVersionCompatibility() {
  using Room=Online::PlayerRoom;
  Room::Settings settings;settings.id=1;settings.game=7;settings.port=12345;settings.owner.fill(0x5a);
  unsigned sends=0;
  Room room(settings,[&](uint32_t,const Room::Bytes&){++sends;return true;},
            [](unsigned,unsigned,const std::vector<Room::Member>&){return false;});
  Room::Bytes hello;Room::Put(hello,1);Room::Put(hello,Online::Model3GameMask);Room::Put(hello,511);
  Room::Text(hello,"Owner",32);hello.insert(hello.end(),settings.owner.begin(),settings.owner.end());
  const uint32_t local=htonl(0x7f000001);
  Room::Bytes version;Room::Put(version,1);Room::Text(version,"legacy-build",64);
  assert(!room.Message(99,local,Room::Frame("OLV1",version))); // must register first
  assert(room.Message(1,local,Room::Frame("OEH6",hello)));
  const unsigned before=sends;
  assert(room.Message(1,local,Room::Frame("OLV1",version)) && sends==before);
  auto invalid=version;invalid[0]=2;
  assert(!room.Message(1,local,Room::Frame("OLV1",invalid)));
  invalid=version;invalid.pop_back();
  assert(!room.Message(1,local,Room::Frame("OLV1",invalid)));
  assert(room.Message(1,local,Room::Frame("OLQ1"))); // valid polling still works
  std::cout<<"PASS creator room accepts legacy version frame and rejects malformed frames"<<std::endl;
}
void TestSelfHost(uint16_t port,unsigned game) {
  const std::string endpoint="127.0.0.1:"+std::to_string(port);
  const uint64_t guids[]={0x5bf177da34878,0x5bf177da34875,0x5bf177da34876,0x5bf177da34877,0x5bf177da34879,0x5bf177da3487a,0x5bf177da3487b,0x5bf177da3487c,0x5bf177da3487d,Indy500Online::Guid,SrallycOnline::Guid,DaytonaOnline::Guid,Sgt24hOnline::Guid};
  const size_t sizes[]={848,848,1024,1024,2048,3264,2048,3584,1024,Indy500Online::PayloadSize,SrallycOnline::PayloadSize,DaytonaOnline::PayloadSize,Sgt24hOnline::PayloadSize};
  {
    // Self-hosted room (Hosting = "Self-host room + TCP/UDP"): after the relay's
    // reachability test the creator is handed off to its own PlayerHost
    // (127.0.0.1), joiners are redirected to the creator and the central relay
    // only lists the room. The hosted room must accept the current GUI HELLO, including the native Indy game bit.
    // Model 3 ROM bits and capability bits up to 256 (60 Hz video) remain unchanged.
    const uint16_t hostPort=uint16_t(20000+(port*7+game*71)%30000);
    Online::LobbyClient master,slave,third;
    const bool indy=game==Indy500Online::Game;const unsigned memberCount=indy?3:2;
    master.Connect(endpoint,"Self Host",Online::GameMaskAll,true);slave.Connect(endpoint,"Self Guest",Online::GameMaskAll,true);if(indy)third.Connect(endpoint,"Self Guest 2",Online::GameMaskAll,true);
    Wait([&]{return master.Get().connected&&slave.Get().connected&&(!indy||third.Get().connected);});
    master.Create(game,"self-host regression",true,hostPort,20);
    // Handoff completes only after the host answered the TCP+UDP probe: the creator must
    // end up connected to its own room, not "Disconnected" with an error.
    Wait([&]{const auto v=master.Get();if(!v.error.empty())std::cerr<<"creator error: "<<v.error<<" status: "<<v.status<<std::endl;assert(v.error.empty());return v.connected&&v.hostedRoom&&v.room!=0;});
    const auto hosted=master.Get();assert(hosted.playerHost&&hosted.endpoint=="127.0.0.1:"+std::to_string(hostPort)&&hosted.directoryEndpoint==endpoint);
    assert(hosted.rooms.size()==1&&hosted.rooms[0].id==hosted.room&&hosted.rooms[0].game==game&&hosted.rooms[0].udpMode==3&&hosted.rooms[0].udpPort==hostPort&&hosted.rooms[0].members.size()==1);
    Wait([&]{for(const auto& r:slave.Get().rooms)if(r.id==hosted.room&&r.udpMode==3&&!r.hostChecking)return true;return false;});
    slave.Join(hosted.room);
    Wait([&]{const auto v=slave.Get();assert(v.error.empty());return v.connected&&v.hostedRoom&&v.room==hosted.room;});
    if(indy){third.Join(hosted.room);Wait([&]{const auto v=third.Get();assert(v.error.empty());return v.connected&&v.hostedRoom&&v.room==hosted.room;});}
    Wait([&]{return master.Get().rooms.size()==1&&master.Get().rooms[0].members.size()==memberCount&&slave.Get().rooms.size()==1&&slave.Get().rooms[0].members.size()==memberCount&&(!indy||(third.Get().rooms.size()==1&&third.Get().rooms[0].members.size()==memberCount));});
    assert(master.Get().rooms[0].members[0].name=="Self Host"&&master.Get().rooms[0].members[1].name=="Self Guest");
    master.SendChat("Hosted lobby chat");
    Wait([&]{return !slave.Get().roomChat.empty()&&slave.Get().roomChat.back().text=="Hosted lobby chat"&&slave.Get().roomChat.back().car==1;});
    const uint32_t chosen=NativeRoomSettings::Defaults(game) |
      (NativeRoomSettings::SupportsNoCollisions(game)?NativeRoomSettings::NoCollisions:0u) |
      (indy?NativeRoomSettings::RealPlayers:0u);
    if(NativeRoomSettings::SupportsNoCollisions(game)||indy||game==SrallycOnline::Game||game==DaytonaOnline::Game) {
      master.SetRoomOptions(hosted.room,chosen);
      for(auto* client : {&master,&slave}) Wait([&]{const auto view=client->Get();return view.rooms.size()==1&&view.rooms[0].options==chosen;});
      if(indy)Wait([&]{const auto view=third.Get();return view.rooms.size()==1&&view.rooms[0].options==chosen;});
    }
    slave.Start(hosted.room);Wait([&]{return !slave.Get().error.empty();});assert(!slave.Get().launch);
    master.Start(hosted.room);
    Wait([&]{return master.Get().launch&&slave.Get().launch&&(!indy||third.Get().launch);});
    const auto a=master.Get(),b=slave.Get(),c=third.Get();
    assert(a.game==game&&b.game==game&&a.index==0&&b.index==1&&a.count==memberCount&&b.count==memberCount&&a.ticket!=b.ticket);
    if(indy)assert(c.game==game&&c.index==2&&c.count==memberCount&&c.ticket!=a.ticket&&c.ticket!=b.ticket);
    if(NativeRoomSettings::SupportsNoCollisions(game))assert(a.roomOptions==chosen&&b.roomOptions==chosen&&NativeRoomSettings::HasNoCollisions(game,a.roomOptions));else if(game==SrallycOnline::Game||game==DaytonaOnline::Game)assert(a.roomOptions==chosen&&b.roomOptions==chosen);
    if(indy)assert(a.roomOptions==chosen&&b.roomOptions==chosen&&c.roomOptions==chosen&&NativeRoomSettings::HasRealPlayers(game,a.roomOptions));
    assert(a.gameEndpoint=="127.0.0.1:"+std::to_string(hostPort)&&b.gameEndpoint==a.gameEndpoint&&(!indy||c.gameEndpoint==a.gameEndpoint));
    const auto host=a.playerHost; // Main.cpp keeps the creator's host alive for the session
    master.Disconnect();slave.Disconnect();if(indy)third.Disconnect();
    auto s0=std::make_shared<CNetServer>(0,"Self-host master",false),s1=std::make_shared<CNetServer>(0,"Self-host slave",false),s2=std::make_shared<CNetServer>(0,"Self-host slave 2",false);
    assert(s0->Start()&&s1->Start()&&(!indy||s2->Start()));
    CNetBoardLink l0(s0,"127.0.0.1",hostPort,true,guids[game],a.ticket),l1(s1,"127.0.0.1",hostPort,true,guids[game],b.ticket),l2(s2,"127.0.0.1",hostPort,true,guids[game],c.ticket);
    assert(l0.Connect()&&l1.Connect()&&(!indy||l2.Connect()));
    if(indy)Wait([&]{return l0.RelayIndex()>=0&&l1.RelayIndex()>=0&&l2.RelayIndex()>=0;});else Wait([&]{return l0.RelayIndex()>=0&&l1.RelayIndex()>=0;});
    assert(l0.RelayIndex()==0&&l1.RelayIndex()==1&&l0.RelayCount()==memberCount&&l1.RelayCount()==memberCount);
    if(indy)assert(l2.RelayIndex()==2&&l2.RelayCount()==memberCount);
    std::vector<uint8_t> payload(sizes[game],0x5A),received;
    if(indy){l0.Send(payload.data(),payload.size());Wait([&]{return l2.TryReceive(received)==CNetBoardLink::ReceiveResult::Data;});assert(received==payload);l2.Send(payload.data(),payload.size());Wait([&]{return l1.TryReceive(received)==CNetBoardLink::ReceiveResult::Data;});assert(received==payload);}
    else{l0.Send(payload.data(),payload.size());Wait([&]{return l1.TryReceive(received)==CNetBoardLink::ReceiveResult::Data;});assert(received==payload);l1.Send(payload.data(),payload.size());Wait([&]{return l0.TryReceive(received)==CNetBoardLink::ReceiveResult::Data;});assert(received==payload);}
    std::cout<<"PASS self-hosted room: creator/joiner handoff -> hosted lobby/options/chat -> launch -> creator-hosted native ring: "<<Online::Games[game]<<std::endl;
  }
}
void TestLan(uint16_t port,unsigned game) {
  // Relay-free LAN lobby: HostLan binds a PlayerHost (UPnP off), starts the
  // UDP discovery beacon and self-connects the owner over loopback; guests
  // ConnectLan straight to the host. Everything else (roster, chat, options,
  // launch, tickets) is the same hosted-room state machine as mode 3.
  const uint16_t hostPort=uint16_t(22000+(port*17+game*131)%30000);
  const std::string title="LAN regression";
  Online::LobbyClient host,guest;
  host.HostLan(game,title,hostPort,"LAN Host",Online::GameMaskAll,20);
  Wait([&]{const auto v=host.Get();if(!v.error.empty())std::cerr<<"lan host error: "<<v.error<<" status: "<<v.status<<std::endl;assert(v.error.empty());return v.connected&&v.hostedRoom&&v.room!=0;});
  const auto h=host.Get();
  assert(h.playerHost&&h.endpoint=="127.0.0.1:"+std::to_string(hostPort)&&h.directoryEndpoint.empty());
  assert(h.rooms.size()==1&&h.rooms[0].id==h.room&&h.rooms[0].game==game&&h.rooms[0].name==title&&h.rooms[0].members.size()==1&&h.rooms[0].udpMode==3&&h.rooms[0].udpPort==hostPort);
  // The beacon answers discovery queries with the live room summary.
  Online::LanQuery query;Online::LanServer found;bool got=false;
  for(unsigned i=0;i<50&&!got;++i){
    query.Send();Online::LanServer srv;
    while(query.Receive(srv))if(srv.port==hostPort){found=srv;got=true;break;}
    if(!got)std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  assert(got);
  assert(found.title==title&&found.hostName=="LAN Host"&&found.game==game&&found.state==0&&found.players==1&&found.maxPlayers==Online::MaxPlayers(game)&&!found.address.empty());
  // Guest joins directly, exactly like the LAN tab's Join button.
  guest.ConnectLan("127.0.0.1",hostPort,game,"LAN Guest",Online::GameMaskAll);
  Wait([&]{const auto v=guest.Get();if(!v.error.empty())std::cerr<<"lan guest error: "<<v.error<<std::endl;assert(v.error.empty());return v.connected&&v.hostedRoom&&v.room==h.room;});
  Wait([&]{return host.Get().rooms.size()==1&&host.Get().rooms[0].members.size()==2&&guest.Get().rooms.size()==1&&guest.Get().rooms[0].members.size()==2;});
  assert(host.Get().rooms[0].members[0].name=="LAN Host"&&host.Get().rooms[0].members[1].name=="LAN Guest");
  host.SendChat("LAN lobby chat");
  Wait([&]{return !guest.Get().roomChat.empty()&&guest.Get().roomChat.back().text=="LAN lobby chat"&&guest.Get().roomChat.back().car==1;});
  const uint32_t chosen=NativeRoomSettings::Defaults(game);
  if(chosen){
    host.SetRoomOptions(h.room,chosen);
    Wait([&]{const auto v=guest.Get();return v.rooms.size()==1&&v.rooms[0].optionsSupported&&v.rooms[0].options==chosen;});
  }
  guest.Start(h.room);
  Wait([&]{return !guest.Get().error.empty();}); // only the master may start
  host.Start(h.room);
  Wait([&]{return host.Get().launch&&guest.Get().launch;});
  const auto hl=host.Get(),gl=guest.Get();
  assert(hl.index==0&&gl.index==1&&hl.count==2&&gl.count==2&&hl.game==game&&gl.game==game);
  assert(hl.gameEndpoint=="127.0.0.1:"+std::to_string(hostPort)&&gl.gameEndpoint==hl.gameEndpoint);
  assert(!hl.ticket.empty()&&hl.ticket!=gl.ticket);
  if(chosen)assert(hl.roomOptions==chosen&&gl.roomOptions==chosen);
  guest.Leave();
  Wait([&]{return !guest.Get().connected;});
  host.Leave();
  Wait([&]{return !host.Get().connected;});
  std::this_thread::sleep_for(std::chrono::milliseconds(200)); // beacon/port teardown
  std::cout<<"PASS LAN host/join/discovery/chat/options/launch: "<<Online::Games[game]<<std::endl;
}
int main(int argc,char**argv) {
  const std::string mode=argc>2?argv[2]:"";
  assert(argc==2 || (argc==3 && (mode=="pre-sgt24h" || mode=="legacy-indy" || mode=="pre-srallyc" || mode=="pre-daytona" || mode=="pre-model2-video" || mode=="pre-indy-nocpu" || mode=="indy-nocpu" || mode=="self-host-only" || mode=="indy-self-host-only" || mode=="lan")));
  uint16_t port=uint16_t(std::stoi(argv[1]));std::string endpoint="127.0.0.1:"+std::to_string(port);
  TestSelfHostVersionCompatibility();
  if(mode=="indy-self-host-only") { TestSelfHost(port,Indy500Online::Game); return 0; }
  if(mode=="self-host-only") { for(unsigned game : {0u,1u,7u,8u,Indy500Online::Game,SrallycOnline::Game,DaytonaOnline::Game,Sgt24hOnline::Game}) TestSelfHost(port,game); return 0; }
  if(mode=="lan") { for(unsigned game : {0u,SrallycOnline::Game}) TestLan(port,game); return 0; }
  if(argc==3) {
    constexpr auto legacy=Model2Rate::LegacyRelay;
    if(mode=="indy-nocpu") { TestModel2(port,2,true,false,false,false,false,Model2Rate::Native,false,false,true); TestModel2(port,2,true,false,false,false,false,Model2Rate::Native,false,true,true); }
    else if(mode=="pre-indy-nocpu") TestModel2(port,2,true,false,true,true,false,Model2Rate::Native,true,false,false,true);
    else if(mode=="pre-sgt24h") TestModel2(port,2,true,false,true,true,false,Model2Rate::Native,false,true);
    else if(mode=="pre-model2-video") TestModel2(port,2,true,false,true,true,false,legacy);
    else if(mode=="pre-daytona") TestModel2(port,2,true,true,true,false,true,legacy);
    else TestModel2(port,2,mode=="pre-srallyc",false,true,false,true,legacy);
    return 0;
  }
  TestModel2(port,2,true,false,false,false,false,Model2Rate::Native,false,false,true);
  TestModel2(port,2,true,false,false,false,false,Model2Rate::Native,false,true,true);
  for(unsigned n:{2u,3u,4u}) TestModel2(port,n,true,false,true,true,false,Model2Rate::Native,true);
  {
    std::string defHost; uint16_t defPort=0;
    // Defaults moved to ServerDefaults.h: check consistency, not a hard-coded host.
    assert(std::string(Online::DefaultRelayEndpoint)==std::string(Online::DefaultRelayHost)+":"+std::to_string(Online::DefaultRelayPort));
    assert(std::string(Online::DefaultRelayEndpoints[0])==Online::DefaultRelayEndpoint);
    assert(Online::DefaultRelayPort==1970);
    assert(std::string(Online::DefaultPlayerName)=="Player");
    assert(RelayProtocol::ParseEndpoint(Online::DefaultRelayEndpoint,defHost,defPort)&&defHost==Online::DefaultRelayHost&&defPort==Online::DefaultRelayPort);
  }
  uint8_t ticket[16];assert(!RelayProtocol::ParseTicket("",ticket));assert(!RelayProtocol::ParseTicket(std::string(32,'0'),ticket));assert(!RelayProtocol::ParseTicket(std::string(32,'x'),ticket));assert(RelayProtocol::ParseTicket(std::string(32,'a'),ticket));
  Online::LobbyClient invalid;invalid.Connect("invalid:::address","test",Online::GameMaskAll,true);assert(!invalid.Get().error.empty());
  Online::LobbyClient cancelling;cancelling.Connect("192.0.2.1:1970","test",Online::GameMaskAll,true);
  const auto before=std::chrono::steady_clock::now();cancelling.Disconnect();assert(std::chrono::steady_clock::now()-before<std::chrono::milliseconds(100));
  Online::RoomChatClient badChat;badChat.Connect("invalid:::ep","abcd","P");assert(badChat.Get().closed&&!badChat.Get().error.empty());
  Online::RoomChatClient cancelChat;cancelChat.Connect("192.0.2.1:1970",std::string(32,'a'),"P");
  const auto beforeChat=std::chrono::steady_clock::now();cancelChat.Disconnect();assert(std::chrono::steady_clock::now()-beforeChat<std::chrono::milliseconds(100));
  const uint64_t guids[]={0x5bf177da34878,0x5bf177da34875,0x5bf177da34876,0x5bf177da34877,0x5bf177da34879,0x5bf177da3487a,0x5bf177da3487b,0x5bf177da3487c,0x5bf177da3487d};
  const size_t sizes[]={848,848,1024,1024,2048,3264,2048,3584,1024};
  static_assert(sizeof(guids)/sizeof(*guids)==Indy500Online::Game);
  static_assert(sizeof(sizes)/sizeof(*sizes)==Indy500Online::Game);
  for(unsigned game=0;game<Indy500Online::Game;++game) {
    Online::LobbyClient master,slave;
    master.Connect(endpoint,"C++ Master",Online::GameMaskAll,true);slave.Connect(endpoint,"C++ Slave",Online::GameMaskAll,true);
    Wait([&]{return master.Get().connected&&slave.Get().connected;});
    if(game==0) {
      master.SendChat("Anyone up for Daytona?");
      Wait([&]{return !slave.Get().loungeChat.empty()&&slave.Get().loungeChat.back().text=="Anyone up for Daytona?";});
    }
    master.Create(game,"C++ client test");Wait([&]{return master.Get().room!=0;});uint32_t room=master.Get().room;
    master.SendChat("Lobby ready!");
    Wait([&]{return !master.Get().roomChat.empty();});
    slave.Join(room);Wait([&]{return slave.Get().room==room&&!slave.Get().roomChat.empty();});
    assert(slave.Get().roomChat.back().car==1&&slave.Get().roomChat.back().text=="Lobby ready!");
    slave.SendChat("Joined as car 2!");
    Wait([&]{return master.Get().roomChat.size()>=2&&master.Get().roomChat.back().car==2;});
    if(game==0) {
      // Lobby ping: each client measures its own RTT from the OLQ2/OLP2 poll and the
      // relay lists every member's reported RTT (ORP1) in the room snapshot.
      auto roomPings=[&](const Online::Snapshot& v){std::vector<uint32_t> p;for(const auto& r:v.rooms)if(r.id==room)for(const auto& m:r.members)p.push_back(m.pingMs);return p;};
      auto both=[&]{auto p=roomPings(master.Get()),q=roomPings(slave.Get());return p.size()==2&&q.size()==2&&p[0]>0&&p[1]>0&&q[0]>0&&q[1]>0;};
      Wait([&]{return master.Get().pingMs>0&&slave.Get().pingMs>0&&both();});
      assert(master.Get().pingMs<=9999&&slave.Get().pingMs<=9999); // both views carry every member's reported RTT
    }
    const uint32_t chosen=NativeRoomSettings::Defaults(game) | NativeRoomSettings::NoCollisions;
    if(game<2) {
      master.SetRoomOptions(room,chosen);
      for(auto* client : {&master,&slave}) Wait([&]{
        const auto view=client->Get();
        for(const auto& r:view.rooms) if(r.id==room) return r.options==chosen;
        return false;
      });
    }
    slave.Start(room);Wait([&]{return !slave.Get().error.empty();});assert(!slave.Get().launch);
    master.Start(room);Wait([&]{return master.Get().launch&&slave.Get().launch;});
    auto a=master.Get(),b=slave.Get();assert(a.game==game&&b.game==game&&a.index==0&&b.index==1&&a.count==2&&b.count==2&&a.ticket!=b.ticket);
    if(game<2) assert(a.roomOptions==chosen&&b.roomOptions==chosen&&NativeRoomSettings::HasNoCollisions(game,a.roomOptions));
    master.Disconnect();slave.Disconnect(); // exactly the GUI -> emulator handoff
    Online::RoomChatClient chat0,chat1;
    chat0.Connect(endpoint,a.ticket,"C++ Master");chat1.Connect(endpoint,b.ticket,"C++ Slave");
    Wait([&]{return chat0.Get().connected&&chat1.Get().connected&&chat0.Get().messages.size()>=2&&chat1.Get().messages.size()>=2;});
    assert(chat0.Get().car==1&&chat1.Get().car==2);
    chat0.SetStanding({true, 4});chat1.SetStanding({true, 1});
    Wait([&]{const auto rows=chat0.Get().standings;return rows.size()==2&&rows[0].car==2&&rows[0].rank==1&&rows[1].rank==4;});
    assert(chat0.Get().standings[0].name=="C++ Slave");
    chat0.SetStanding({true, 1});chat1.SetStanding({true, 3});
    Wait([&]{const auto rows=chat1.Get().standings;return rows.size()==2&&rows[0].car==1&&rows[0].rank==1&&rows[1].rank==3;});
    chat0.SetStanding({true, 3});
    Wait([&]{const auto rows=chat1.Get().standings;return rows.size()==2&&rows[0].car==1&&rows[0].rank==3&&rows[1].rank==3;});
    // Active native race with temporarily missing rank must stay connected,
    // submit valid unknown wire rank, and recover when native data returns.
    for(uint32_t missing : {0u,41u,0xffffffffu}) {
      chat0.SetStanding({true, missing});
      Wait([&]{const auto view=chat0.Get();return view.connected&&view.standings.size()==2&&view.standings.back().car==1&&view.standings.back().rank==0;});
      chat0.SetStanding({true, 3});
      Wait([&]{const auto view=chat0.Get();return view.connected&&view.standings.size()==2&&view.standings[0].rank==3;});
    }
    // Actual native sampler -> per-session lifecycle -> authenticated C++
    // worker/relay, including both Rally catalog entries and every result phase.
    ResultsStandingFixture mem0(game),mem1(game);
    Online::StandingLifecycle life0,life1;
    mem0.Rank(4);mem1.Rank(2);
    chat0.SetStanding(life0.Update(mem0.Sample()));chat1.SetStanding(life1.Update(mem1.Sample()));
    for(auto phase:mem0.ResultPhases()) {
      mem0.Results(phase);mem1.Results(phase);mem0.Rank(3);mem1.Rank(1);
      chat0.SetStanding(life0.Update(mem0.Sample()));chat1.SetStanding(life1.Update(mem1.Sample()));
      Wait([&]{auto v=chat0.Get();return v.connected&&v.standings.size()==2&&v.standings[0].car==2&&v.standings[0].rank==1&&v.standings[1].rank==3;});
      mem0.Rank(0);mem1.Rank(0);
      chat0.SetStanding(life0.Update(mem0.Sample()));chat1.SetStanding(life1.Update(mem1.Sample()));
      assert(chat0.Get().connected&&chat1.Get().connected);
    }
    mem0.Race();mem0.Rank(0);chat0.SetStanding(life0.Update(mem0.Sample()));
    Wait([&]{auto v=chat1.Get();return v.connected&&v.standings.size()==2&&v.standings.back().car==1&&v.standings.back().rank==0;});
    mem0.Inactive();life0.Update(mem0.Sample());
    mem0.Results(mem0.ResultPhases()[0]);assert(!life0.Update(mem0.Sample()).Visible());
    std::cout<<"PASS authenticated native results/final-sort/retention/new-race clearing: "<<Online::Games[game]<<std::endl;
    chat0.SetStanding({false, 0});
    Wait([&]{const auto rows=chat1.Get().standings;return rows.size()==2&&rows[0].car==2&&rows[1].rank==0;});
    std::cout<<"PASS native standing exchange, overtake, identity, tie, race reset: "<<Online::Games[game]<<std::endl;

    auto s0=std::make_shared<CNetServer>(0,"Online test master",false),s1=std::make_shared<CNetServer>(0,"Online test slave",false);
    assert(s0->Start()&&s1->Start());
    CNetBoardLink l0(s0,"127.0.0.1",port,true,guids[game],a.ticket),l1(s1,"127.0.0.1",port,true,guids[game],b.ticket);
    // Slave opens its actual two outbound channels first; no premature assignment.
    assert(l1.Connect());assert(l1.RelayIndex()<0);assert(l0.Connect());
    Wait([&]{return l0.RelayIndex()>=0&&l1.RelayIndex()>=0;});
    assert(l0.RelayIndex()==0&&l1.RelayIndex()==1&&l0.RelayCount()==2&&l1.RelayCount()==2);
    chat1.SendChat("¡Buena suerte en pista!");
    Wait([&]{return chat0.Get().messages.back().text=="¡Buena suerte en pista!"&&chat0.Get().messages.back().car==2;});
    std::vector<uint8_t> payload(sizes[game],0x37),received;
    l0.Send(payload.data(),payload.size());Wait([&]{return l1.TryReceive(received)==CNetBoardLink::ReceiveResult::Data;});assert(received==payload);
    l1.Send(payload.data(),payload.size());Wait([&]{return l0.TryReceive(received)==CNetBoardLink::ReceiveResult::Data;});assert(received==payload);
    chat0.Disconnect();chat1.Disconnect();
    std::cout<<"PASS C++ GUI client + lobby/in-game chat -> ticket -> production two-channel link: "<<Online::Games[game]<<std::endl;
  }
  TestModel2(port,2,true);
  TestModel2(port,8,true);
  TestModel2(port,4,true,true);
  TestModel2(port,2,true,false,false,true);
  TestModel2(port,8,true,false,false,true);
  TestModel2(port,2,true,false,false,false,false,Model2Rate::Hz60);
  TestModel2(port,4,true,true,false,false,false,Model2Rate::Hz60);
  TestModel2(port,8,true,false,false,true,false,Model2Rate::Hz60);
  TestSelfHost(port,7);
  for (unsigned game : {0u, 1u, 8u}) { // both Daytona editions and Scud Race Plus - 16 Player
    constexpr unsigned count = 16;
    std::vector<std::unique_ptr<Online::LobbyClient>> players;
    for (unsigned i = 0; i <= count; ++i) {
      players.emplace_back(new Online::LobbyClient);
      players.back()->Connect(endpoint, "Cab " + std::to_string(i+1), Online::GameMaskAll, true);
    }
    Wait([&]{for(auto& p:players) if(!p->Get().connected) return false;return true;});
    players[0]->Create(game,"16-cab regression");
    Wait([&]{return players[0]->Get().room != 0;});
    const auto room = players[0]->Get().room;
    for (unsigned i=1;i<count;++i) {
      players[i]->Join(room);
      Wait([&]{return players[i]->Get().room==room;});
    }
    Wait([&]{return players[0]->Get().rooms.back().members.size()==count;});
    players[count]->Join(room);
    Wait([&]{return !players[count]->Get().error.empty();});
    assert(players[count]->Get().room==0);
    players[0]->Start(room);
    Wait([&]{for(unsigned i=0;i<count;++i) if(!players[i]->Get().launch) return false;return true;});
    std::vector<std::shared_ptr<CNetServer>> servers;
    std::vector<std::unique_ptr<CNetBoardLink>> links;
    std::vector<std::unique_ptr<Online::RoomChatClient>> rankChats;
    for (unsigned i=0;i<count;++i) {
      auto launch=players[i]->Get();
      assert(launch.index==i&&launch.count==count);
      players[i]->Disconnect();
      rankChats.emplace_back(new Online::RoomChatClient);
      rankChats.back()->Connect(endpoint,launch.ticket,"spoofed fallback");
      rankChats.back()->SetStanding({true, count-i});
      auto server=std::make_shared<CNetServer>(0,"16-cab link",false);
      assert(server->Start());servers.push_back(server);
      links.emplace_back(new CNetBoardLink(server,"127.0.0.1",port,true,guids[game],launch.ticket));
      assert(links.back()->Connect());
    }
    Wait([&]{for(auto& l:links) if(l->RelayIndex()<0) return false;return true;});
    for(unsigned i=0;i<count;++i) assert(links[i]->RelayIndex()==int(i)&&links[i]->RelayCount()==count);
    Wait([&]{for(auto& chat:rankChats) {
      auto view=chat->Get();if(!view.connected||view.standings.size()!=count) return false;
      for(unsigned i=0;i<count;++i) if(view.standings[i].car!=count-i||view.standings[i].rank!=i+1||view.standings[i].name!="Cab "+std::to_string(count-i)) return false;
    }return true;});
    assert(rankChats.back()->Get().car==16&&rankChats.back()->Get().count==16);
    std::vector<uint8_t> payload(sizes[game],0xA5),received;
    links[15]->Send(payload.data(),payload.size());
    Wait([&]{return links[0]->TryReceive(received)==CNetBoardLink::ReceiveResult::Data;});
    assert(received==payload);
    // This is the master Return-to-lobby action: tear down board channels.
    links[0].reset();
    Wait([&]{for(unsigned i=1;i<count;++i) if(links[i]->RelayIndex()!=-2) return false;return true;});
    rankChats.clear();links.clear();servers.clear();
    Online::LobbyClient returned;
    returned.Connect(endpoint,"Returned player",Online::GameMaskAll,true);
    Wait([&]{return returned.Get().connected;});
    assert(returned.Get().room==0&&!returned.Get().launch&&returned.Get().ticket.empty());
    std::cout<<"PASS 16 cabinets + car16 chat + 17th rejection + master teardown notifies all + fresh lobby: "<<Online::Games[game]<<std::endl;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  std::cout<<"PASS ticket parser, nonblocking cancellation, creator order, all eleven Online entries"<<std::endl;
}
