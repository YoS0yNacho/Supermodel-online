// GUI lobby control and room-scoped online chat. No guest memory or game-specific packet code. GPL-3.0-or-later.
#ifndef INCLUDED_ONLINE_LOBBYCLIENT_H
#define INCLUDED_ONLINE_LOBBYCLIENT_H
#include "RaceStandings.h"
#include "ServerDefaults.h"
#include "RoomSettings.h"
#include "Network/Games/Srally2/ResearchBuild.h"
#include "Network/Games/Scud/SixteenPlayerResearch.h"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
namespace Online {
class PlayerHost;
inline constexpr const char* Games[] = {"daytona2", "dayto2pe", "scud", "scudplus", "srally2", "lemans24", "srally2_8p", "dirtdvls", "scudplus_16", Indy500Online::Rom, SrallycOnline::Rom, DaytonaOnline::Rom, Sgt24hOnline::Rom};
inline constexpr const char* Titles[] = {"Daytona USA 2", "Daytona USA 2 Power Edition", "Scud Race", "Scud Race Plus", Srally2Research::Title, "Le Mans 24", Srally2Research::EightTitle, "Dirt Devils", ScudResearch::SixteenTitle, "INDY 500 Twin", SrallycOnline::Title, DaytonaOnline::Title, Sgt24hOnline::Title};
inline constexpr unsigned GameCount = sizeof(Games) / sizeof(Games[0]);
static_assert(GameCount == Sgt24hOnline::Game + 1 && sizeof(Titles) / sizeof(Titles[0]) == GameCount);
inline constexpr uint32_t Indy500Bit = 1u << Indy500Online::Game;
inline constexpr uint32_t SrallycBit = 1u << SrallycOnline::Game;
inline constexpr uint32_t Sgt24hBit = 1u << Sgt24hOnline::Game;
inline constexpr uint32_t DaytonaBit = 1u << DaytonaOnline::Game;
inline constexpr bool Model2RelayGame(unsigned game){return NativeRoomSettings::Model2Game(game);}
inline constexpr uint32_t Model3GameMask = Indy500Bit - 1;
inline constexpr uint32_t GameMaskAll = (1u << GameCount) - 1;
inline constexpr unsigned MaxPlayers(unsigned game) { return game == Sgt24hOnline::Game ? Sgt24hOnline::Cabinets : game == Indy500Online::Game ? Indy500Online::Cabinets : game == SrallycOnline::Game ? SrallycOnline::Cabinets : game == DaytonaOnline::Game ? DaytonaOnline::Cabinets : game < 2 ? 16u : game == 4 ? Srally2Research::StockCapacity : game == 5 ? 6u : game == 7 ? 4u : game == 8 ? ScudResearch::Capacity : 8u; }
// Both Rally entries use the exact same, unmodified owner archive.
inline constexpr const char* RomGame(unsigned game){return game==6?"srally2":game==8?"scudplus":game<GameCount?Games[game]:"";}
inline constexpr size_t MaxChatLength = 159;
inline constexpr const char* DefaultPlayerName = "Player";

struct Member { uint32_t id = 0; std::string name; uint32_t carNumber = 0; uint32_t pingMs = 0; /* RTT to the room host, 0 = not measured */ };
struct Room {
  uint32_t id = 0, game = 0, state = 0, master = 0;
  std::string name;
  uint32_t udpMode=0, udpPort=0;bool hostChecking=false;
  uint32_t options=0;bool optionsSupported=false,nativeSettingsSupported=false,nativeSettingsReceived=false;
  std::vector<Member> members;
};
struct ChatMessage {
  uint32_t seq = 0, scope = 0, car = 0;
  std::string sender, text;
};
struct Snapshot {
  bool connecting = false, connected = false, launch = false, hostedRoom = false;
  bool sgt24hRelay = false, indy500Relay = false, srallycRelay = false, daytonaRelay = false, model2VideoRelay = false, indyNoCpuRelay = false;
  uint32_t self = 0, room = 0, game = 0, index = 0, count = 0, roomOptions = 0, carNumber = 0;
  uint32_t pingMs = 0; // own smoothed RTT to the lobby host (relay or creator), 0 = not measured
  std::string status = "Not connected", error, endpoint, ticket, gameEndpoint;
  // Original discovery server, never overwritten by a creator-room redirect.
  std::string directoryEndpoint;
  // Version check: relay reports its repo git revision; client compares with its own.
  std::string relayVersion, clientVersion, versionStatus;
  std::shared_ptr<PlayerHost> playerHost;
  std::vector<Room> rooms;
  std::vector<ChatMessage> loungeChat;
  std::vector<ChatMessage> roomChat;
};
class LobbyClient {
public:
  LobbyClient();
  ~LobbyClient();
  LobbyClient(const LobbyClient&) = delete;
  LobbyClient& operator=(const LobbyClient&) = delete;
  // Worker owns its socket and state: DNS/connect/IO never block the GUI.
  void Connect(const std::string& endpoint, const std::string& name, uint32_t available, bool asyncEnabled);
  // LAN tab: host a relay-free lobby on this machine (owner self-connects over
  // loopback and the room is advertised via the UDP beacon), or join a lobby
  // found by LanQuery. No central relay is involved on either path.
  void HostLan(uint32_t game, const std::string& title, uint16_t port, const std::string& name,
               uint32_t available, unsigned tickRate = 20);
  void ConnectLan(const std::string& host, uint16_t port, uint32_t game, const std::string& name,
                  uint32_t available);
  void Disconnect();
  Snapshot Get() const;
  // tickRate: update rate ceiling (5-60 Hz) of a self-hosted room; the creator's host
  // lowers it under congestion. Ignored for central relay rooms.
  void Create(uint32_t game, const std::string& title, bool selfHostUdp=false, uint16_t udpPort=1971, unsigned tickRate=20);
  void Join(uint32_t room);
  void Leave();
  // The race is over (Return everyone / clean session end): clear the launch
  // ticket so PollLaunch cannot re-open the game. The room connection itself
  // stays up - everyone lands back in the same room.
  void RaceOver();
  void Start(uint32_t room);
  void SetRoomOptions(uint32_t room, uint32_t options);
  void SetCarNumber(uint32_t room, uint32_t carNumber);
  void SendChat(const std::string& message);
private:
  struct State;
  std::shared_ptr<State> state;
  void Queue(const char* kind, std::vector<uint8_t> body = {});
  static void Worker(std::shared_ptr<State> state, std::string host, uint16_t port,
                     std::string name, uint32_t available, bool asyncEnabled);
};

struct RoomChatSnapshot {
  bool connecting = false, connected = false, closed = false;
  uint32_t room = 0, car = 0, count = 0;
  std::string player, title, status = "Offline", error;
  std::vector<ChatMessage> messages;
  std::vector<StandingRow> standings;
  uint64_t standingsTimeMs = 0;
};
class RoomChatClient {
public:
  RoomChatClient();
  ~RoomChatClient();
  RoomChatClient(const RoomChatClient&) = delete;
  RoomChatClient& operator=(const RoomChatClient&) = delete;
  void Connect(const std::string& endpoint, const std::string& ticketHex, const std::string& fallbackName, std::shared_ptr<PlayerHost> host=nullptr);
  void Disconnect();
  RoomChatSnapshot Get() const;
  void SetStanding(NativeStanding standing);
  void SendChat(const std::string& message);
  void EndSession();
private:
  struct State;
  std::shared_ptr<State> state;
  static void Worker(std::shared_ptr<State> state, std::string host, uint16_t port,
                     std::array<uint8_t, 16> ticket, std::string fallbackName);
};
}
#endif
