#pragma once
// LOCAL PATCH (online co-op, 2026-11-29): the network side of online co-op. Plan and protocol:
// shinobi_port/reference/online_coop_plan.md.
//
// The host runs the game as local split-screen co-op; player 2's pad comes from the guest over the network and player
// 2's picture and the sound go back to the guest. The connection is ICE over UDP (libjuice: STUN to find public
// addresses, TURN relay if configured), set up by swapping two text codes (copy and paste, or through the lobby Worker).

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ps2x::net
{
    enum class Role : uint8_t
    {
        None = 0,
        Host = 1,
        Guest = 2,
    };

    enum class State : uint8_t
    {
        Idle = 0,
        Gathering,   // finding our addresses (STUN)
        WaitingCode, // our code is ready: waiting for the other side's
        Connecting,  // ICE checks
        Connected,
        Failed,
        Closed,
    };

    // The guest's pad, as the game's pad port reads it (DualShock 2 layout).
    struct PadState
    {
        uint32_t frame = 0;       // guest's own counter (newest wins)
        uint16_t buttons = 0;     // active-high, PS2 bit order (bit 0 SELECT ... bit 15 SQUARE)
        uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
        uint8_t pressure[12] = {}; // analog buttons: right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2
    };

    struct Stats
    {
        double rttMs = 0.0;      // smoothed round trip
        uint64_t packetsOut = 0, packetsIn = 0;
        uint64_t bytesOut = 0, bytesIn = 0;
        uint32_t inputAgeMs = 0; // host: how old the newest guest input is
        std::string path;        // "direct" / "relay" / "" (when known)
    };

    struct Config
    {
        std::string stunHost = "stun.l.google.com";
        uint16_t stunPort = 19302;
        // optional TURN relay ([online] turn = host:port, turn_user, turn_pass in settings.ini)
        std::string turnHost, turnUser, turnPass;
        uint16_t turnPort = 3478;
        std::string name = "Player";
    };

    // Starts a session. Host: gathers and makes the code to give to the guest. Guest: takes the host's code first.
    bool startHost(const Config &config);
    bool startGuest(const Config &config, const std::string &hostCode);
    // Host only: the guest's answer code.
    bool acceptGuestCode(const std::string &guestCode);
    void stop();

    Role role();
    State state();
    // The other player's name from their HELLO ("" until it arrived).
    std::string peerName();
    // Why the last code could not be used, in words for the player ("" = nothing to say), e.g. another version.
    std::string lastError();
    const char *stateName(State state);
    // Our code for the other side ("" until our addresses are known).
    std::string localCode();
    Stats stats();

    // Guest -> host: the pad (sent unreliably; call every frame, it is rate-limited to about 120 Hz).
    void sendPad(const PadState &pad);
    // Host: the newest pad from the guest (false if none yet or the connection is down).
    bool latestPad(PadState &out);

    // Raw channel for the media streams (video / audio, see online_coop_plan.md): the payload after the 4-byte header.
    using PacketHandler = std::function<void(uint8_t type, const uint8_t *data, size_t size)>;
    void setPacketHandler(PacketHandler handler);
    bool sendPacket(uint8_t type, const void *data, size_t size);

    // Base64 helpers (also used by the lobby client)
    std::string base64Encode(const std::string &bytes);
    std::string base64Decode(const std::string &text);

    // Packet types
    constexpr uint8_t kHello = 1, kInput = 2, kVideo = 3, kAudio = 4, kAck = 5, kPing = 6, kPong = 7, kBye = 8;
    constexpr uint8_t kNack = 9; // guest -> host: u32 frameId, u16 count, u16 parts[] (send these parts again)
    constexpr uint8_t kAudioOpus = 10; // host -> guest: u32 index of the first sample, then one Opus packet (48 kHz stereo)
    constexpr uint8_t kStatus = 11;    // host -> guest: u8 flags (1 = host menu open / paused), u8 respawn who, u8 seconds
                                       // left, u8 message id, u8 length, message (ps2_netplay_game.cpp sendGuestStatus)
    constexpr uint8_t kPadEcho = 12;   // host -> guest: u32 picture id, u32 the guest's pad frame the picture came after
                                       // (the guest measures pad reading -> picture shown)
    constexpr uint32_t kMagic = 0x4F4E4853u; // 'SHNO'
    constexpr uint16_t kVersion = 6; // 6 (2026-12-09): the flags byte carries a split level (0-2) + the PC's frame time; 5 (2026-12-05): lockstep input entries carry a flags byte (split "take turns"); 2: encrypted (AES-256-GCM), SHN2: codes; 3: netplay lockstep (each PC runs the game)
}

// (2026-12-03) what the bottom-left session lines show (ps2_netplay_game.cpp ps2xNetSessionInfo, drawn in ps2_runtime.cpp)
struct NetSessionInfo
{
    std::string room, peer, path;
    bool joined = false;
    double sessionSeconds = 0.0, joinedSeconds = 0.0, pingMs = 0.0;
};
bool ps2xNetSessionInfo(NetSessionInfo &out); // false: no online session
