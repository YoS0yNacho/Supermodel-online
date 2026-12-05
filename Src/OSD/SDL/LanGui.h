// Launcher LAN tab: host a relay-free lobby or join discovered ones. GPL-3.0-or-later.
#ifndef INCLUDED_LANGUI_H
#define INCLUDED_LANGUI_H
#include "Network/Online/LanDiscovery.h"
#include <cstdint>
#include <map>
#include <string>
struct OnlineGui;
struct LanGui {
  int game = 0;
  int hostPort = 1970;                 // lobby TCP port other machines connect to
  char lanTitle[64] = "LAN lobby";
  char chatInput[160] = "";
  uint32_t lastChatScope = ~0u, lastChatSeq = 0;
  bool refocusChat = false;
  // Discovery state: one query every 2 s while the tab is visible.
  Online::LanQuery discovery;
  bool queryOpen = false;
  double nextQuery = 0.0;
  std::map<std::string, Online::LanServer> servers;  // key: "ip:port"
  std::string selected;
  std::string error;
  void Draw(const std::string& romDirectory, OnlineGui& online);
};
#endif // INCLUDED_LANGUI_H
