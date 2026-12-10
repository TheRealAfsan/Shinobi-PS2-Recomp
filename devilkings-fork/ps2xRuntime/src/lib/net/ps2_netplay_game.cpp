// LOCAL PATCH (online co-op, 2026-11-29): the game side of the online session (see ps2_netplay.h).
//  - ps2xNetFrame(): once a frame (from ps2_coop.cpp): starts / runs the host session, reports the state.
//  - ps2xNetPad(): player 2's pad port reads the guest's newest pad while connected.
// Starting a host for now (the launcher's Online page comes later):
//   PS2X_NET_HOST=<folder>  writes <folder>/host.code, takes <folder>/guest.code when it appears (copy-paste or the
//                           test tool ShinobiNetTest --guest <folder>)
//   [online] turn = host:port, turn_user, turn_pass in settings.ini for a TURN relay
#include "ps2_netplay.h"
#include "ps2_net_http.h"
#include "ps2_lobby_default.h"

#include <atomic>
#include <mutex>
#include <thread>

#include "runtime/ps2_settings.h"
#include "runtime/ps2_ingame_menu.h"
#include "raylib.h"

#include <algorithm>

int ps2xCoopRespawnInfo(int *secondsLeft); // (ps2_coop.cpp: who is down and the seconds until they are back)
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace
{
    // ---- hosting from the settings ([online] mode = host, set by the launcher's Online page) with the lobby Worker
    // ([online] lobby = https://...): the code goes to the lobby, the room code is shown in the window title, and the
    // guest's answer is collected from the lobby. Without a lobby the code is copied to the clipboard and written to
    // online_code.txt next to the game; the guest's answer is taken from online_answer.txt (the launcher writes it).
    std::mutex g_titleMutex;
    std::string g_titleTag;
    std::string g_room;
    std::string g_roomToken; // (from the lobby with the room: lets this host put a new code in the same room)
    std::atomic<bool> g_roomClipboardDue{false}; // a new room: its code goes on the clipboard (from the window's thread)
    std::atomic<bool> g_listed{false};           // the room is in the server browser now
    std::string g_lobbyUsed;                     // the lobby the room was made at (for unlisting at exit)
    std::atomic<bool> g_lobbyBusy{false};
    std::thread g_lobbyThread;
    bool g_settingsHost = false, g_codePublished = false, g_answerTaken = false;
    bool g_clipboardDue = false;

    void setTitleTag(const std::string &tag)
    {
        std::lock_guard<std::mutex> lock(g_titleMutex);
        g_titleTag = tag;
    }

    // (2026-11-29) the title is not seen in full screen: online events also show as the game's on-screen message
    // (ps2_runtime.cpp takes them with ps2xNetTakeToast)
    std::string g_toast;
    std::string g_roomShown; // (2026-12-03) the room code, shown bottom left for as long as this game hosts
    std::string g_guestToast; // (2026-12-02) the newest message also shown to player 2 (kStatus), with its number
    uint8_t g_guestToastId = 0;
    void toast(const std::string &text)
    {
        std::fprintf(stderr, "[net] on screen: %s\n", text.c_str());
        std::lock_guard<std::mutex> lock(g_titleMutex);
        g_toast = text;
        g_guestToast = text.substr(0, 120);
        ++g_guestToastId;
    }

    // (2026-12-02) host -> guest status (kStatus), twice a second and at once on a change: what player 2's window
    // cannot see from the picture alone - the host has the F1 menu open (the game is paused), who is down and the
    // seconds until they are back, and the newest on-screen message.
    //   u8 flags (bit 0: host menu open / paused), u8 respawn who (0 / 1 / 2), u8 seconds left, u8 message id,
    //   u8 message length, message bytes (UTF-8)
    void sendGuestStatus()
    {
        namespace ingame = ps2x::ingame;
        int left = 0;
        const int who = ps2xCoopRespawnInfo(&left);
        uint8_t flags = ingame::isOpen() ? 1u : 0u;
        std::string text;
        uint8_t id;
        {
            std::lock_guard<std::mutex> lock(g_titleMutex);
            text = g_guestToast;
            id = g_guestToastId;
        }
        static uint32_t s_tick = 0;
        static uint32_t s_last = ~0u;
        const uint32_t now = flags | (static_cast<uint32_t>(who) << 8) | (static_cast<uint32_t>(left) << 16) |
                             (static_cast<uint32_t>(id) << 24);
        if (now == s_last && (++s_tick % 30u) != 0u)
            return;
        s_last = now;
        s_tick = 0;
        std::string body;
        body.push_back(static_cast<char>(flags));
        body.push_back(static_cast<char>(who));
        body.push_back(static_cast<char>(std::min(left, 255)));
        body.push_back(static_cast<char>(id));
        body.push_back(static_cast<char>(text.size()));
        body += text;
        ps2x::net::sendPacket(ps2x::net::kStatus, body.data(), body.size());
    }

    void lobbyHost(std::string lobby, std::string code)
    {
        g_lobbyBusy.store(true);
        if (!lobby.empty() && lobby.back() == '/')
            lobby.pop_back();
        ps2x::net::HttpResult r;
        std::string room;
        // (2026-12-03) after Ctrl+R (the game starts again as a new process) the room comes from the old one
        // (ps2xNetKeepRoomForRestart): the same room, so player 2's viewer, waiting on it, joins again by itself
        if (g_room.empty())
            if (const char *keep = std::getenv("PS2X_NET_KEEP_ROOM"))
            {
                const std::string k = keep;
                const size_t colon = k.find(':');
                if (colon != std::string::npos && colon > 0 && colon + 1 < k.size())
                {
                    g_room = k.substr(0, colon);
                    g_roomToken = k.substr(colon + 1);
                    std::fprintf(stderr, "[net] lobby: room %s kept from before the restart\n", g_room.c_str());
                }
            }
        // (2026-11-29) a later session (player 2 left / was cut off) keeps the same room: the new code goes in with the
        // room's token, and player 2's viewer, waiting on that room, joins again by itself
        if (!g_room.empty() && !g_roomToken.empty())
        {
            r = ps2x::net::httpRequest("PUT", lobby + "/room/" + g_room + "/host", code, 8000, "x-room-token: " + g_roomToken + "\r\n");
            if (r.status == 200)
                room = g_room;
            else
                std::fprintf(stderr, "[net] lobby: room %s could not be renewed (%d): a new room\n", g_room.c_str(), r.status);
        }
        if (room.empty())
        {
            r = ps2x::net::httpRequest("POST", lobby + "/room", code);
            room = ps2x::net::jsonField(r.body, "room");
            g_roomToken = ps2x::net::jsonField(r.body, "token");
        }
        if (r.status != 200 || room.empty())
        {
            std::fprintf(stderr, "[net] lobby: no room (%d %s)\n", r.status, r.error.c_str());
            setTitleTag(" | ONLINE: the lobby could not be reached");
            toast("Online: the lobby could not be reached - check the internet connection");
            g_lobbyBusy.store(false);
            return;
        }
        const bool renewed = r.body.find("\"ok\"") != std::string::npos;
        g_room = room;
        {
            std::lock_guard<std::mutex> lock(g_titleMutex);
            g_roomShown = room; // (2026-12-03) always on screen, bottom left (ps2xNetRoomCode)
        }
        g_lobbyUsed = lobby;
        std::fprintf(stderr, "[net] lobby: room %s%s\n", room.c_str(), renewed ? " (renewed)" : "");
        setTitleTag(" | ONLINE room " + room + (renewed ? ": waiting for player 2 to come back" : " (copied): send it to player 2"));
        if (!renewed)
        {
            g_roomClipboardDue.store(true); // (the window's thread does it: settingsHostFrame)
            toast("Online room " + room + " - copied, send it to player 2");
        }
        else
            toast("Room " + room + " is open again for player 2");
        // (2026-11-29, server browser) [online] public = true: the room is listed with [online] name and the listing is
        // refreshed every 20 s while waiting (the lobby drops rooms not refreshed for 60 s); unlisted once player 2
        // answers (a dropped session reopens the room and lists it again) and when the game closes (ps2xNetShutdown).
        const bool isPublic = ps2x::settings::get("online", "public") == "true";
        const auto listRoom = [&]() {
            std::string name = ps2x::settings::get("online", "name");
            std::string escaped;
            for (const char c : name.empty() ? std::string("Player") : name)
                if (c != '"' && c != '\\' && static_cast<unsigned char>(c) >= 0x20u)
                    escaped += c;
            // (ver: the online protocol - the launcher marks rooms of another version, which could not be joined)
            const ps2x::net::HttpResult lr = ps2x::net::httpRequest(
                "PUT", lobby + "/room/" + room + "/list",
                "{\"name\":\"" + escaped + "\",\"ver\":" + std::to_string(ps2x::net::kVersion) + "}", 5000,
                "x-room-token: " + g_roomToken + "\r\n");
            if (lr.status == 429)
                std::fprintf(stderr, "[net] lobby: not listed (%s)\n", lr.body.c_str());
            if (lr.status == 200)
                g_listed.store(true);
            return lr.status;
        };
        if (isPublic)
        {
            const int st = listRoom();
            std::fprintf(stderr, "[net] lobby: room %s %s\n", room.c_str(), st == 200 ? "listed in the server browser" : "could not be listed");
        }
        // waiting as long as this game hosts, asking every 3 s (2026-12-02: was every second - the free lobby's daily
        // requests last 3x longer; player 2 waits at most 2 s more); the room lives 3 h
        for (int i = 0; ps2x::net::role() == ps2x::net::Role::Host; ++i)
        {
            std::this_thread::sleep_for(std::chrono::seconds(3));
            if (isPublic && (i % 7) == 6) // (the list is refreshed every 21 s; it drops rooms after 60 s)
                listRoom();
            r = ps2x::net::httpRequest("GET", lobby + "/room/" + room + "/guest");
            const std::string guest = ps2x::net::jsonField(r.body, "guest");
            if (r.status == 200 && !guest.empty())
            {
                std::fprintf(stderr, "[net] lobby: player 2 answered\n");
                ps2x::net::acceptGuestCode(guest);
                break;
            }
            if (r.status == 404 && r.body.find("no such room") != std::string::npos)
            {
                std::fprintf(stderr, "[net] lobby: room %s expired\n", room.c_str());
                g_room.clear(); // (the next session makes a new room)
                break;
            }
        }
        if (g_listed.exchange(false))
            ps2x::net::httpRequest("DELETE", lobby + "/room/" + room + "/list", {}, 5000, "x-room-token: " + g_roomToken + "\r\n");
        g_lobbyBusy.store(false);
    }

    std::string g_dir;
    bool g_started = false, g_codeWritten = false, g_guestTaken = false;
    ps2x::net::State g_lastState = ps2x::net::State::Idle;

    std::string readFile(const std::string &path)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f)
            return {};
        std::stringstream s;
        s << f.rdbuf();
        return s.str();
    }

    ps2x::net::Config configFromSettings()
    {
        ps2x::net::Config c;
        const std::string turn = ps2x::settings::get("online", "turn");
        if (!turn.empty())
        {
            const size_t colon = turn.rfind(':');
            c.turnHost = colon == std::string::npos ? turn : turn.substr(0, colon);
            if (colon != std::string::npos)
                c.turnPort = static_cast<uint16_t>(std::atoi(turn.c_str() + colon + 1));
            c.turnUser = ps2x::settings::get("online", "turn_user");
            c.turnPass = ps2x::settings::get("online", "turn_pass");
        }
        const std::string name = ps2x::settings::get("online", "name");
        c.name = name.empty() ? "Host" : name;
        return c;
    }
}

// (2026-11-29, user: "if it's online, one window should only show player 1 and the other window only player 2") this game
// was started to host online: the split screen still runs both passes (player 2's view, cameras, HUDs), but the host's
// window shows player 1's picture whole (no narrow views, no HUD squeeze) and player 2's whole picture goes to the guest
// (gs_pcsx2.cpp). Fixed for the run, so the layout does not jump while player 2 connects or reconnects.
// (2026-12-05) not in lockstep netplay (PS2X_LOCKSTEP): [online] mode = host is set there too, but each PC runs its own
// game - no stream, and no host-only rules (player 2 "away", teleported back) that the guest's game would not follow.
bool ps2xNetOnlineView()
{
    static const bool s_on = []() {
        const char *dir = std::getenv("PS2X_NET_HOST");
        const char *ls = std::getenv("PS2X_LOCKSTEP");
        if (ls && *ls)
            return false;
        return (dir && *dir) || ps2x::settings::get("online", "mode") == "host";
    }();
    return s_on;
}
// (2026-12-04, netplay lockstep) each window shows one player's whole, normal view - layout only (no narrow views, the
// one-player HUD). Both PCs still draw both views so their game memory stays the same; the compositor shows only this
// PC's player (gs_pcsx2.cpp). Unlike ps2xNetOnlineView this changes no game rules (player 2 is never "away" here).
int ps2xLockstepLocalPort();
bool ps2xNetWholeViews()
{
    return ps2xNetOnlineView() || ps2xLockstepLocalPort() >= 0;
}

// (2026-12-03) Ctrl+R / the menu's Restart start the game again as a new process (it inherits this environment): the
// room and its token go with it, so the restarted game opens the same room (lobbyHost) and player 2 rejoins
void ps2xNetKeepRoomForRestart()
{
    if (!g_room.empty() && !g_roomToken.empty())
    {
        _putenv_s("PS2X_NET_KEEP_ROOM", (g_room + ":" + g_roomToken).c_str());
        std::fprintf(stderr, "[net] restart: room %s goes to the restarted game\n", g_room.c_str());
    }
}

// The game is closing (ps2_runtime.cpp): a connected guest gets BYE now.
void ps2xNetShutdown()
{
    // (server browser) the room leaves the public list now, not 60 s later
    if (g_listed.exchange(false) && !g_lobbyUsed.empty() && !g_room.empty())
        ps2x::net::httpRequest("DELETE", g_lobbyUsed + "/room/" + g_room + "/list", {}, 2000, "x-room-token: " + g_roomToken + "\r\n");
    if (ps2x::net::role() != ps2x::net::Role::None)
        ps2x::net::stop();
}

// (2026-12-05) the stream host only: in lockstep netplay the transport is shared, but nothing is streamed (the Opus
// sound encoder ran in the sound callback and an H.264 encoder on every frame, for nobody)
bool ps2xNetHosting()
{
    static const bool s_lockstep = [] { const char *ls = std::getenv("PS2X_LOCKSTEP"); return ls && *ls; }();
    if (s_lockstep)
        return false;
    return ps2x::net::role() == ps2x::net::Role::Host && ps2x::net::state() == ps2x::net::State::Connected;
}

void ps2xNetSetClipboard(const std::string &text)
{
    if (!text.empty())
        SetClipboardText(text.c_str());
}

// An on-screen message from elsewhere in the game (co-op: "Player 2 is back!"), shown like the online ones.
void ps2xNetToastText(const std::string &text) { toast(text); }

// (called once a frame by the window loop, which also runs while the game is paused in the F1 menu: the guest's status
// goes from here, so player 2 hears about the pause)
// (2026-12-04) a message on screen from elsewhere (lockstep: what online play does not allow)
void ps2xNetToast(const std::string &text) { toast(text); }

std::string ps2xNetTakeToast()
{
    if (ps2xNetHosting())
        sendGuestStatus();
    std::lock_guard<std::mutex> lock(g_titleMutex);
    std::string t;
    t.swap(g_toast);
    return t;
}

// (2026-12-03, user: "the code should be in the bottom left of the game always, simple and easy to see") the room code
// while this game hosts ("" otherwise); *joined: player 2 is connected now
std::string ps2xNetRoomCode(bool *joined)
{
    if (joined)
        *joined = ps2xNetHosting();
    if (ps2x::net::role() != ps2x::net::Role::Host)
        return {};
    std::lock_guard<std::mutex> lock(g_titleMutex);
    return g_roomShown;
}

// (2026-12-03, user: "statistics in the bottom left: the room, the session, the code, how long the session's been
// running, in small text") everything the bottom-left session lines show; false while there is no online session.
bool ps2xNetSessionInfo(NetSessionInfo &out)
{
    using clock = std::chrono::steady_clock;
    static clock::time_point s_start{}, s_joinedAt{};
    static bool s_wasJoined = false;
    out = {};
    out.room = ps2xNetRoomCode(&out.joined);
    if (out.room.empty())
    {
        s_start = {};
        return false;
    }
    const auto now = clock::now();
    if (s_start == clock::time_point{})
        s_start = now;
    if (out.joined && !s_wasJoined)
        s_joinedAt = now;
    s_wasJoined = out.joined;
    out.sessionSeconds = std::chrono::duration<double>(now - s_start).count();
    if (out.joined)
    {
        out.joinedSeconds = std::chrono::duration<double>(now - s_joinedAt).count();
        out.peer = ps2x::net::peerName();
        const ps2x::net::Stats st = ps2x::net::stats();
        out.pingMs = st.rttMs;
        out.path = st.path;
    }
    return true;
}

std::string ps2xNetTitleTag()
{
    std::lock_guard<std::mutex> lock(g_titleMutex);
    return g_titleTag;
}

static void settingsHostFrame()
{
    // (2026-11-29) relay credentials first, when the lobby has a relay (GET /turn, Cloudflare Realtime TURN) and none is set
    // by hand ([online] turn): fetched once on a thread (the game keeps running), kept for the session's restarts (24 h)
    static std::atomic<int> s_turnStep{0}; // 0 not asked, 1 asking, 2 ready
    static ps2x::net::Config s_config;
    if (s_turnStep.load() == 0)
    {
        s_config = configFromSettings();
        std::string lobby = ps2x::settings::get("online", "lobby");
        if (lobby.empty())
            lobby = PS2X_DEFAULT_LOBBY;
        if (s_config.turnHost.empty() && !lobby.empty())
        {
            s_turnStep.store(1);
            setTitleTag(" | ONLINE: getting ready");
            std::thread([lobby]() {
                std::string host, user, pass;
                unsigned short port = 0;
                if (ps2x::net::lobbyTurn(lobby, host, port, user, pass))
                {
                    s_config.turnHost = host;
                    s_config.turnPort = port;
                    s_config.turnUser = user;
                    s_config.turnPass = pass;
                    std::fprintf(stderr, "[net] relay ready (%s:%u) for players who cannot connect directly\n", host.c_str(), port);
                }
                else
                    std::fprintf(stderr, "[net] the lobby has no relay: direct connections only\n");
                s_turnStep.store(2);
            }).detach();
        }
        else
            s_turnStep.store(2);
    }
    if (s_turnStep.load() != 2)
        return;
    if (!g_settingsHost)
    {
        g_settingsHost = true;
        if (!ps2x::net::startHost(s_config))
        {
            setTitleTag(" | ONLINE: could not start");
            return;
        }
        ps2x::net::setPacketHandler([](uint8_t type, const uint8_t *body, size_t size) {
            extern void ps2xNetVideoKeyFrame();
            extern void ps2xNetVideoResend(const uint8_t *, size_t);
            if (type == ps2x::net::kAck)
                ps2xNetVideoKeyFrame();
            else if (type == ps2x::net::kNack)
                ps2xNetVideoResend(body, size);
        });
        std::remove("online_answer.txt");
        setTitleTag(" | ONLINE: getting ready");
    }
    if (!g_codePublished)
    {
        const std::string code = ps2x::net::localCode();
        if (code.empty())
            return;
        g_codePublished = true;
        std::string lobby = ps2x::settings::get("online", "lobby");
        if (lobby.empty())
            lobby = PS2X_DEFAULT_LOBBY;
        if (!lobby.empty())
        {
            g_lobbyThread = std::thread(lobbyHost, lobby, code);
            g_lobbyThread.detach(); // (it ends by itself; never joined at exit)
        }
        else
        {
            std::ofstream("online_code.txt", std::ios::binary) << code;
            g_clipboardDue = true;
            setTitleTag(" | ONLINE: your code is on the clipboard - send it to player 2");
        }
    }
    if (g_roomClipboardDue.exchange(false) && !g_room.empty())
        ps2xNetSetClipboard(g_room);
    if (g_clipboardDue)
    {
        g_clipboardDue = false;
        extern void ps2xNetSetClipboard(const std::string &);
        ps2xNetSetClipboard(ps2x::net::localCode());
    }
    if (!g_answerTaken && ps2x::net::state() != ps2x::net::State::Connected)
    {
        static uint32_t s_tick = 0;
        if ((++s_tick % 30u) == 0u)
        {
            const std::string answer = readFile("online_answer.txt");
            if (!answer.empty())
            {
                g_answerTaken = true;
                ps2x::net::acceptGuestCode(answer);
            }
        }
    }
    static ps2x::net::State s_shown = ps2x::net::State::Idle;
    const ps2x::net::State st = ps2x::net::state();
    static uint32_t s_rttTick = 0;
    // "<name> joined" once the guest's HELLO (with its name) is in, or after a second without it
    static uint32_t s_joinWait = 0;
    if (st == ps2x::net::State::Connected && st != s_shown)
        s_joinWait = 1;
    if (s_joinWait && st == ps2x::net::State::Connected)
    {
        const std::string who = ps2x::net::peerName();
        if (!who.empty() || ++s_joinWait > 60u)
        {
            s_joinWait = 0;
            toast((who.empty() ? std::string("Player 2") : who) + " joined online as player 2");
        }
    }
    else if (st != ps2x::net::State::Connected)
        s_joinWait = 0;
    if (st == ps2x::net::State::Connected && (st != s_shown || (++s_rttTick % 120u) == 0u))
        setTitleTag(" | ONLINE: player 2 connected (" + std::to_string(static_cast<int>(ps2x::net::stats().rttMs + 0.5)) + " ms)");
    else if (st != s_shown && (st == ps2x::net::State::Closed || st == ps2x::net::State::Failed))
    {
        setTitleTag(st == ps2x::net::State::Closed ? " | ONLINE: player 2 left - opening the room again"
                                                   : " | ONLINE: lost player 2 - opening the room again");
        const std::string who = ps2x::net::peerName();
        toast(st == ps2x::net::State::Closed ? (who.empty() ? std::string("Player 2") : who) + " left"
                                             : "Lost the connection to " + (who.empty() ? std::string("player 2") : who));
    }
    s_shown = st;
    // (2026-11-29) after player 2 leaves or the connection fails, a new session (new code / room) starts by itself 3 s
    // later, so player 2 can join again without the host restarting the game. Player 2's character stays meanwhile
    // (its pad reads the local port 2 again: nothing pressed).
    static uint64_t s_endedMs = 0;
    if (st == ps2x::net::State::Closed || st == ps2x::net::State::Failed)
    {
        const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                       std::chrono::steady_clock::now().time_since_epoch()).count());
        if (!s_endedMs)
            s_endedMs = now;
        else if (now - s_endedMs >= 3000u && !g_lobbyBusy.load())
        {
            s_endedMs = 0;
            std::fprintf(stderr, "[net] the session ended (%s): opening a new one\n", ps2x::net::stateName(st));
            ps2x::net::stop();
            g_settingsHost = g_codePublished = g_answerTaken = false; // (g_room / g_roomToken kept: the same room)
        }
    }
    else
        s_endedMs = 0;
}

void ps2xNetFrame()
{
    // (2026-12-04) online play is netplay lockstep now (net/ps2_lockstep.cpp): each PC runs its own game; the streaming
    // host below stays off then
    if (ps2xLockstepLocalPort() >= 0)
        return;
    static const char *s_dir = std::getenv("PS2X_NET_HOST");
    if (!s_dir || !*s_dir)
    {
        static const bool s_host = ps2x::settings::get("online", "mode") == "host";
        if (s_host)
            settingsHostFrame();
        return;
    }
    if (!g_started)
    {
        g_started = true;
        g_dir = s_dir;
        std::remove((g_dir + "/guest.code").c_str());
        if (!ps2x::net::startHost(configFromSettings()))
            std::fprintf(stderr, "[net] the online session could not start\n");
        else
        {
            std::fprintf(stderr, "[net] hosting: the code goes to %s/host.code\n", g_dir.c_str());
            // the guest asks for a key frame when it lost part of a picture
            ps2x::net::setPacketHandler([](uint8_t type, const uint8_t *body, size_t size) {
                extern void ps2xNetVideoKeyFrame();
                extern void ps2xNetVideoResend(const uint8_t *, size_t);
                if (type == ps2x::net::kAck)
                    ps2xNetVideoKeyFrame();
                else if (type == ps2x::net::kNack)
                    ps2xNetVideoResend(body, size);
            });
        }
    }
    if (!g_codeWritten)
    {
        const std::string code = ps2x::net::localCode();
        if (!code.empty())
        {
            std::ofstream(g_dir + "/host.code", std::ios::binary) << code;
            g_codeWritten = true;
        }
    }
    else if (!g_guestTaken)
    {
        static uint32_t s_tick = 0;
        if ((++s_tick % 30u) == 0u) // twice a second
        {
            const std::string guest = readFile(g_dir + "/guest.code");
            if (!guest.empty())
            {
                g_guestTaken = true;
                if (!ps2x::net::acceptGuestCode(guest))
                    std::fprintf(stderr, "[net] the guest's code could not be used\n");
            }
        }
    }
    const ps2x::net::State s = ps2x::net::state();
    if (s != g_lastState)
    {
        g_lastState = s;
        std::fprintf(stderr, "[net] online: %s\n", ps2x::net::stateName(s));
    }
    static uint32_t s_statTick = 0;
    if (s == ps2x::net::State::Connected && (++s_statTick % 600u) == 0u)
    {
        const ps2x::net::Stats st = ps2x::net::stats();
        std::fprintf(stderr, "[net] %s, round trip %.1f ms, guest input %u ms old, in %llu / out %llu packets\n",
                     st.path.c_str(), st.rttMs, st.inputAgeMs, static_cast<unsigned long long>(st.packetsIn),
                     static_cast<unsigned long long>(st.packetsOut));
    }
}

// Player 2's pad port while hosting online: the guest's newest pad (true = data filled, the local devices are skipped).
bool ps2xNetPad(int port, uint8_t *data)
{
    if (port != 1 || !ps2xNetHosting())
        return false;
    ps2x::net::PadState pad;
    if (!ps2x::net::latestPad(pad))
        return false;
    const uint16_t pressed = pad.buttons;
    const uint16_t btns = static_cast<uint16_t>(~pressed); // the report is active-low
    data[2] = static_cast<uint8_t>(btns & 0xFFu);
    data[3] = static_cast<uint8_t>(btns >> 8);
    data[4] = pad.rx;
    data[5] = pad.ry;
    data[6] = pad.lx;
    data[7] = pad.ly;
    std::memcpy(data + 8, pad.pressure, 12);
    return true;
}
