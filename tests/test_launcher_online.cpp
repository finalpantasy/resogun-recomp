// SPDX-License-Identifier: GPL-2.0-or-later
// The launcher's public list lines, labels, relay codes and relay address (launcher_gui/online_logic.h).
#include <cassert>
#include <string>

#include "../launcher_gui/online_logic.h"

using namespace GolfOnline;

int main() {
    // Lines as server/lobby_board.py list --launcher prints them.
    PublicGame g;
    assert(ParsePublicLine("R2M0-255Y-FPT7-WP1X\tBob's game\t2\t8\t0\tv0.1.13", g));
    assert(g.code == "R2M0-255Y-FPT7-WP1X" && g.name == "Bob's game" && g.players == "2" && g.max == "8" && !g.dedicated &&
           g.version == "v0.1.13");
    assert(PublicLabel(g) == "[public] Bob's game (2/8 players)");
    assert(ParsePublicLine("Y3VJ-7ZQK-PM6H-7Q76\tVolunteer\t\t\t1\t\r", g) && g.dedicated && g.players.empty());
    assert(PublicLabel(g) == "[public] Volunteer (server)");
    assert(ParsePublicLine("R2M0-255Y-FPT7-WP1X\tSolo\t1\t\t0\t", g) && PublicLabel(g) == "[public] Solo (1 player)");
    assert(ParsePublicLine("R2M0-255Y-FPT7-WP1X\tFull\t3\t\t1\t", g) && PublicLabel(g) == "[public] Full (3 players, server)");
    for (const char* bad : {"", "R2M0-255Y-FPT7-WP1X", "R2M0-255Y-FPT7-WP1Y\tTypo\t1\t2\t0\t",
                            "R2M0-255Y-FPT7-WP1X\t\t1\t2\t0\t", "R2M0-255Y-FPT7-WP1X\tName\tmany\t2\t0\t",
                            "R2M0-255Y-FPT7-WP1X\tName\t1\t2\tyes\t", "R2M0-255Y-FPT7-WP1X\tName\t1\t2\t0\tv\t7",
                            "R2M0-255Y-FPT7-WP1X\tA name far longer than thirty-two chars\t1\t2\t0\t",
                            "R2M0-255Y-FPT7-WP1X\tBell\a\t1\t2\t0\t", "R2M0-255Y-FPT7-WP1X\tName\t100\t2\t0\t"})
        assert(!ParsePublicLine(bad, g));

    assert(IsRelayCode("Y3VJ-7ZQK-PM6H-7Q76") && IsRelayCode("y3vj7zqkpm6h7q76"));
    assert(!IsRelayCode("R2M0-255Y-FPT7-WP1X") && !IsRelayCode("192.168.1.2") && !IsRelayCode(""));

    for (const char* good : {"https://egolf-relay.someone.workers.dev", "http://127.0.0.1:8787", "wss://relay.example/golf"})
        assert(ValidRelayUrl(good));
    for (const char* bad : {"", "relay.example", "ftp://x", "https://", "https://a b", "https://x/\"", "https://x/?q=1",
                            "https://-x", "https://x\\y"})
        assert(!ValidRelayUrl(bad));

    // Copy: one code, or the VPN's too when it is another one.
    const std::string one = InviteText("R2M0-255Y-FPT7-WP1X", "", "");
    assert(one == "Join my Everybody's Golf game: in the launcher's Online tab, paste R2M0-255Y-FPT7-WP1X into Join, press "
                  "Play, then pick Online > Open Course.");
    assert(InviteText("R2M0-255Y-FPT7-WP1X", "R2M0-255Y-FPT7-WP1X", "Tailscale") == one);
    assert(InviteText("R2M0-255Y-FPT7-WP1X", "CS30-255Y-FPT7-WP1X", "Tailscale") ==
           one + " If it does not connect and we are both on Tailscale, paste CS30-255Y-FPT7-WP1X instead.");

    assert(LobbyName("Golfer-1234") == "Golfer-1234's game");
    assert(LobbyName("ABCDEFGHIJKLMNOP").size() <= 32);
    return 0;
}
