// LAN launcher tab: host a relay-free lobby or join discovered ones.
// The shared LobbyClient carries the session (same launch/chat path as the
// Online tab); discovery is pure UDP and the host answers from PlayerRoom.
// SPDX-License-Identifier: GPL-3.0-or-later.
#include "LanGui.h"
#include "OnlineGui.h"
#include "Pkgs/imgui/imgui.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdio>

namespace {
bool LanPrintable(const char* text) {
  if (!text) return false;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
    if (*p > 32 && *p != 127) return true;
  }
  return false;
}
ImVec4 LanCarBadgeColor(uint32_t car) {
  switch (car) {
    case 1: return ImVec4(1.00f, 0.82f, 0.28f, 1.0f);
    case 2: return ImVec4(0.38f, 0.85f, 1.00f, 1.0f);
    case 3: return ImVec4(0.45f, 0.90f, 0.45f, 1.0f);
    case 4: return ImVec4(0.95f, 0.45f, 0.85f, 1.0f);
    default: return ImVec4(0.68f, 0.68f, 0.68f, 1.0f);
  }
}
const char* LanStateText(uint32_t state) {
  switch (state) {
    case 0: return "Waiting";
    case 1: return "Launching";
    case 2: return "Linked";
    default: return "Closed";
  }
}
}  // namespace

void LanGui::Draw(const std::string& dir, OnlineGui& online) {
  const auto s = online.client.Get();
  const bool busy = s.connected || s.connecting;
  // LAN routes never record a central directory endpoint; Online/mode-3
  // sessions always do (the original discovery server is preserved).
  const bool lanSession = s.connected && s.directoryEndpoint.empty();
  const float scale = ImGui::GetFontSize() / 13.0f;
  const uint32_t available = OnlineGui::Available(dir);

  ImGui::TextUnformatted("LAN lobbies (auto-discovery, no relay needed)");
  if (!error.empty()) ImGui::TextWrapped("%s", error.c_str());
  if (!s.error.empty()) ImGui::TextWrapped("%s", s.error.c_str());
  if (!s.status.empty() && (busy || lanSession)) ImGui::TextDisabled("%s", s.status.c_str());

  // ---------------- In a LAN room: roster + chat (the room view) ----------------
  if (lanSession && s.room) {
    const Online::Room* current = nullptr;
    for (const auto& r : s.rooms) if (r.id == s.room) current = &r;
    if (current) {
      ImGui::Separator();
      const bool isHost = s.playerHost != nullptr;
      ImGui::Text("%s  |  %s  |  %u/%u players%s", current->name.c_str(), Online::Titles[current->game],
                  unsigned(current->members.size()), Online::MaxPlayers(current->game),
                  isHost ? "  |  hosting on this machine" : "  |  joined over LAN");
      if (s.pingMs) {
        ImGui::SameLine();
        ImGui::TextDisabled("|  ping %u ms", unsigned(s.pingMs));
      }
      if (isHost) ImGui::TextDisabled("Discoverable on this network via UDP port %u.", unsigned(Online::LanBeaconPort));
      const bool indy = current->game == Indy500Online::Game;
      const bool rally = current->game == SrallycOnline::Game;
      const bool daytona = current->game == DaytonaOnline::Game;
      for (size_t i = 0; i < current->members.size(); ++i) {
        const auto& m = current->members[i];
        ImGui::TextColored(LanCarBadgeColor(uint32_t(i + 1)), "[Link %u]", unsigned(i + 1));
        if (NativeRoomSettings::CarLimit(current->game) && current->nativeSettingsSupported) {
          ImGui::SameLine();
          if (m.carNumber) ImGui::Text("CAR %u", unsigned(m.carNumber));
          else ImGui::TextDisabled("CAR not selected");
        }
        ImGui::SameLine();
        ImGui::Text("%s  -  %s%s", m.name.c_str(), i == 0 ? "MASTER" : "SLAVE", m.id == s.self ? " (you)" : "");
        ImGui::SameLine();
        if (m.pingMs) ImGui::TextDisabled("%u ms", unsigned(m.pingMs));
      }
      ImGui::Spacing();
      ImGui::BeginDisabled(current->state != 0);
      if (ImGui::Button(isHost ? "Stop hosting" : "Leave lobby")) online.client.Leave();
      ImGui::SameLine();
      ImGui::BeginDisabled(current->master != s.self ||
        (current->nativeSettingsSupported && NativeRoomSettings::CarLimit(current->game) &&
         std::any_of(current->members.begin(), current->members.end(), [](const Online::Member& m) { return !m.carNumber; })));
      if (ImGui::Button("Start Link")) online.client.Start(current->id);
      ImGui::EndDisabled();
      ImGui::SameLine();
      bool openRoomOptions = false;
      if (ImGui::Button("Options")) openRoomOptions = true;
      ImGui::EndDisabled();
      if (indy || rally || daytona) ImGui::TextWrapped("Cabinet IDs are assigned automatically. Let Checking Network finish before using the normal game controls to start.");
      if (rally || daytona) ImGui::TextWrapped("Use Coin and Start on each cabinet to enter the race.");
      if (current->master != s.self) ImGui::TextWrapped("Waiting for the master to start. Your game will load automatically.");
      else ImGui::TextWrapped("Start Link loads the selected game on every cabinet, then links once all are connected. Press Enter in-game to keep chatting.");
      online.DrawRoomOptionsDialog(s, openRoomOptions);
    }

    // Chat pane under the roster.
    ImGui::Separator();
    ImGui::TextUnformatted("Lobby Chat");
    ImGui::SameLine();
    ImGui::TextDisabled("(LAN room - carries into game)");
    const float footerHeight = ImGui::GetFrameHeightWithSpacing() + 4.0f * scale;
    const float logHeight = (std::max)(110.0f * scale, ImGui::GetContentRegionAvail().y - footerHeight);
    if (ImGui::BeginChild("LanChatHistory", ImVec2(0, logHeight), true)) {
      if (s.roomChat.empty()) {
        ImGui::TextDisabled("No lobby messages yet. Messages sent here stay visible once the game launches!");
      } else {
        ImGui::PushTextWrapPos(0.0f);
        for (const auto& m : s.roomChat) {
          if (m.car > 0) ImGui::TextColored(LanCarBadgeColor(m.car), "[Car %u] %s:", unsigned(m.car), m.sender.c_str());
          else ImGui::TextColored(LanCarBadgeColor(0), "%s:", m.sender.c_str());
          ImGui::SameLine(0.0f, 6.0f * scale);
          ImGui::TextUnformatted(m.text.c_str());
        }
        ImGui::PopTextWrapPos();
      }
      const uint32_t newestSeq = s.roomChat.empty() ? 0u : s.roomChat.back().seq;
      if (s.room != lastChatScope || newestSeq != lastChatSeq) {
        ImGui::SetScrollHereY(1.0f);
        lastChatScope = s.room;
        lastChatSeq = newestSeq;
      }
    }
    ImGui::EndChild();
    const float sendWidth = 58.0f * scale;
    ImGui::SetNextItemWidth((std::max)(80.0f * scale, ImGui::GetContentRegionAvail().x - sendWidth - ImGui::GetStyle().ItemSpacing.x));
    const bool pressedEnter = ImGui::InputTextWithHint("##LanChatInput", "Type message and press Enter...", chatInput, sizeof(chatInput), ImGuiInputTextFlags_EnterReturnsTrue);
    if (refocusChat) { ImGui::SetKeyboardFocusHere(-1); refocusChat = false; }
    ImGui::SameLine();
    const bool canSend = LanPrintable(chatInput);
    ImGui::BeginDisabled(!canSend);
    const bool clickedSend = ImGui::Button("Send", ImVec2(sendWidth, 0));
    ImGui::EndDisabled();
    if ((pressedEnter || clickedSend) && canSend) {
      online.client.SendChat(chatInput);
      chatInput[0] = '\0';
      refocusChat = true;
    }
    return;
  }

  // ---------------- Host section ----------------
  ImGui::Separator();
  ImGui::TextUnformatted("Host a lobby");
  ImGui::BeginDisabled(busy);
  if (game < 0 || unsigned(game) >= Online::GameCount) game = 0;
  ImGui::SetNextItemWidth(300.0f * scale);
  if (ImGui::BeginCombo("Selected ROM", Online::Titles[game])) {
    static const auto displayOrder = [] {
      std::array<unsigned, Online::GameCount> ids{};
      for (unsigned i = 0; i < Online::GameCount; ++i) ids[i] = i;
      std::sort(ids.begin(), ids.end(), [](unsigned a, unsigned b) {
        return std::strcmp(Online::Titles[a], Online::Titles[b]) < 0;
      });
      return ids;
    }();
    for (unsigned i : displayOrder) {
      ImGui::BeginDisabled(!(available & (1u << i)));
      if (ImGui::Selectable(Online::Titles[i], unsigned(game) == i)) game = int(i);
      ImGui::EndDisabled();
    }
    ImGui::EndCombo();
  }
  if (!(available & (1u << unsigned(game)))) ImGui::TextDisabled("missing %s.zip", Online::RomGame(unsigned(game)));
  ImGui::SetNextItemWidth(300.0f * scale);
  ImGui::InputText("Lobby name", lanTitle, sizeof(lanTitle));
  ImGui::SetNextItemWidth(110.0f * scale);
  ImGui::InputInt("Host TCP port", &hostPort, 0, 0);
  if (hostPort < 1024) hostPort = 1024;
  if (hostPort > 65535) hostPort = 65535;
  ImGui::SameLine();
  ImGui::TextDisabled("(?)");
  if (ImGui::IsItemHovered()) ImGui::SetTooltip("Other players on your network find this lobby automatically\nthrough UDP discovery (port %u). Pick a port free on this machine.", unsigned(Online::LanBeaconPort));
  const bool canHost = (available & (1u << unsigned(game))) && LanPrintable(lanTitle);
  ImGui::BeginDisabled(!canHost);
  if (ImGui::Button("Start hosting")) {
    error.clear();
    online.client.HostLan(unsigned(game), lanTitle, uint16_t(hostPort), online.player, available);
  }
  ImGui::EndDisabled();
  ImGui::EndDisabled();  // busy
  if (busy) ImGui::TextDisabled("Disconnect in the Online tab first, then host or join from here.");
  ImGui::TextDisabled("Hosting runs the whole lobby in this process: room, chat, launch and the game link. No relay involved.");

  // ---------------- Discovery section ----------------
  ImGui::Separator();
  ImGui::TextUnformatted("Lobbies on this network");
  const double now = ImGui::GetTime();
  if (!busy && now >= nextQuery) {
    if (!queryOpen) queryOpen = discovery.Open();
    if (queryOpen) discovery.Send();
    nextQuery = now + 2.0;
  }
  if (queryOpen) {
    Online::LanServer srv;
    while (discovery.Receive(srv)) {
      const std::string key = srv.address + ":" + std::to_string(srv.port);
      servers[key] = srv;
    }
  }
  for (auto it = servers.begin(); it != servers.end();) {
    if (Online::LanNowMs() - it->second.lastSeen > 8000) it = servers.erase(it);
    else ++it;
  }
  const float tableHeight = (std::max)(95.0f * scale, ImGui::GetContentRegionAvail().y);
  if (ImGui::BeginTable("Lan servers", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY, ImVec2(0, tableHeight))) {
    ImGui::TableSetupColumn("Lobby");
    ImGui::TableSetupColumn("Host");
    ImGui::TableSetupColumn("Address");
    ImGui::TableSetupColumn("Game");
    ImGui::TableSetupColumn("Players");
    ImGui::TableSetupColumn("Status");
    ImGui::TableHeadersRow();
    for (auto& [key, srv] : servers) {
      ImGui::PushID(key.c_str());
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      if (ImGui::Selectable(srv.title.c_str(), selected == key, ImGuiSelectableFlags_SpanAllColumns)) selected = key;
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(srv.hostName.c_str());
      ImGui::TableNextColumn();
      ImGui::Text("%s:%u", srv.address.c_str(), unsigned(srv.port));
      ImGui::TableNextColumn();
      if (srv.game < Online::GameCount) ImGui::TextUnformatted(Online::Titles[srv.game]);
      else ImGui::TextDisabled("?");
      ImGui::TableNextColumn();
      ImGui::Text("%u/%u", unsigned(srv.players), unsigned(srv.maxPlayers));
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(LanStateText(srv.state));
      ImGui::PopID();
    }
    ImGui::EndTable();
  }
  const Online::LanServer* chosen = nullptr;
  for (auto& [key, srv] : servers) if (key == selected) chosen = &srv;
  const bool canJoin = chosen && !busy && chosen->state == 0 && chosen->players < chosen->maxPlayers &&
                       chosen->game < Online::GameCount && (available & (1u << chosen->game));
  ImGui::BeginDisabled(!canJoin);
  if (ImGui::Button("Join Lobby") && chosen) {
    error.clear();
    lastChatScope = ~0u; lastChatSeq = 0;
    online.client.ConnectLan(chosen->address, chosen->port, chosen->game, online.player, available);
  }
  ImGui::EndDisabled();
  if (servers.empty()) {
    ImGui::SameLine();
    ImGui::TextDisabled(queryOpen ? "Searching... hosts answer within 2 seconds." : "Discovery socket unavailable.");
  } else if (chosen && !canJoin && !busy) {
    ImGui::SameLine();
    ImGui::TextDisabled(chosen->state != 0 ? "That lobby is already racing." :
                        chosen->players >= chosen->maxPlayers ? "That lobby is full." :
                        !(available & (1u << chosen->game)) ? "Missing ROM for that game." : "");
  }
}
