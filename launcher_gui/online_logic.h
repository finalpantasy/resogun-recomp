// SPDX-License-Identifier: GPL-2.0-or-later
// The launcher's public lobby list and relay settings, without Windows: the lines
// tools\server\lobby_board.py list --launcher prints, how a public game shows in the list, relay
// invite codes and the relay address. launcher_gui/main.cpp runs the tools; tests/test_launcher_online.cpp
// checks this part.
#pragma once

#include <cctype>
#include <string>
#include <vector>

#include "../src/invite_code.h"

namespace GolfOnline {

struct PublicGame {
    std::string code, name, players, max, version;
    bool dedicated = false;
};

inline std::vector<std::string> SplitTabs(const std::string& line) {
    std::vector<std::string> fields(1);
    for (char c : line) {
        if (c == '\t') fields.emplace_back();
        else fields.back() += c;
    }
    return fields;
}

inline bool Printable(const std::string& text, size_t limit) {
    if (text.size() > limit) return false;
    for (unsigned char c : text)
        if (c < 32 || c > 126) return false;
    return true;
}

inline bool SmallNumber(const std::string& text) {
    return text.empty() || (text.size() <= 2 && text.find_first_not_of("0123456789") == std::string::npos);
}

// One line of `lobby_board.py list --launcher`: code, name, players, max, dedicated (0/1), version.
inline bool ParsePublicLine(std::string line, PublicGame& out) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::vector<std::string> f = SplitTabs(line);
    GolfInvite code;
    if (f.size() != 6 || !golf_invite_decode(f[0].c_str(), &code) || f[1].empty() || !Printable(f[1], 32) ||
        !SmallNumber(f[2]) || !SmallNumber(f[3]) || (f[4] != "0" && f[4] != "1") || !Printable(f[5], 32))
        return false;
    out = {f[0], f[1], f[2], f[3], f[5], f[4] == "1"};
    return true;
}

// How a public game shows in the found-games list.
// What Copy puts on the clipboard for a friend: the invite code and, when the host is on a VPN such as
// Tailscale, that network's code for the case that the first one does not connect.
inline std::string InviteText(const std::string& code, const std::string& vpn_code, const std::string& vpn_name) {
    std::string text = "Join my Everybody's Golf game: in the launcher's Online tab, paste " + code +
                       " into Join, press Play, then pick Online > Open Course.";
    if (!vpn_code.empty() && vpn_code != code)
        text += " If it does not connect and we are both on " + vpn_name + ", paste " + vpn_code + " instead.";
    return text;
}

inline std::string PublicLabel(const PublicGame& g) {
    std::string label = "[public] " + g.name;
    std::string about;
    if (!g.players.empty()) about = g.players + (g.max.empty() ? "" : "/" + g.max) + (g.players == "1" && g.max.empty() ? " player" : " players");
    if (g.dedicated) about += std::string(about.empty() ? "" : ", ") + "server";
    if (!about.empty()) label += " (" + about + ")";
    return label;
}

inline bool IsRelayCode(const std::string& text) {
    GolfInvite code;
    return golf_invite_decode(text.c_str(), &code) && golf_invite_is_relay(&code);
}

// relay_url in launcher.ini: http(s):// or ws(s):// and a host name, no spaces or quotes.
inline bool ValidRelayUrl(const std::string& url) {
    if (url.empty() || url.size() > 200) return false;
    size_t start = 0;
    for (const char* scheme : {"https://", "http://", "wss://", "ws://"})
        if (url.rfind(scheme, 0) == 0) { start = std::string(scheme).size(); break; }
    if (!start || start == url.size()) return false;
    for (unsigned char c : url)
        if (c <= 32 || c > 126 || c == '"' || c == '\'' || c == '\\' || c == '?' || c == '#' || c == '%') return false;
    return isalnum((unsigned char)url[start]) != 0;
}

// The public list's name for a host: its online name and "'s game", at most 32 characters.
inline std::string LobbyName(const std::string& online_name) {
    return (online_name + "'s game").substr(0, 32);
}

}  // namespace GolfOnline
