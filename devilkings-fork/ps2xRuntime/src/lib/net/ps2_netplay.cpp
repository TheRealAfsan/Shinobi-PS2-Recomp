// LOCAL PATCH (online co-op, 2026-11-29): see ps2_netplay.h and shinobi_port/reference/online_coop_plan.md.
#include "ps2_netplay.h"
#include "ps2_net_crypto.h"

#include <juice/juice.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <mutex>
#include <shared_mutex>

namespace ps2x::net
{
    namespace
    {
        // SHN2: base64 of the ICE description, ".", base64 of this side's 32-byte key share (online_coop_plan.md)
        constexpr const char *kCodePrefix = "SHN2:";

        uint64_t nowUs()
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count());
        }

        struct Session
        {
            std::mutex mutex;
            juice_agent_t *agent = nullptr;
            Role role = Role::None;
            std::atomic<State> state{State::Idle};
            std::string localCode;
            Config config;
            std::string turnHost; // kept alive for the agent's config
            Stats stats;
            PadState pad;
            bool havePad = false;
            uint64_t padAtUs = 0;
            uint64_t lastPadSendUs = 0;
            uint64_t lastPingUs = 0;
            uint16_t seq = 0;
            PacketHandler handler;
            bool helloSent = false;
            // encryption: our share, the key from both shares (host's first), a sealer / opener each
            uint8_t share[32] = {};
            Aead sealer, opener;
            std::atomic<bool> keyed{false};
            std::atomic<uint64_t> sendCounter{0};
            std::atomic<uint64_t> lastRecvUs{0}; // (the last packet that passed its check: silence = the peer is gone)
            std::string peerName;                // the other player's name (from their HELLO), "" until it arrives
        };
        // (2026-11-29) a peer that went silent (PC off, cable out, game crashed) is noticed here, long before ICE's own
        // consent check fails: the guest sends its pad every frame and the host pictures / sound / pings all the time.
        constexpr uint64_t kSilenceUs = 10u * 1000u * 1000u;
        Session g_session;

        // (2026-12-02) why the last session could not start, in words for the player ("" = nothing to say)
        std::mutex g_errorMutex;
        std::string g_lastError;
        void setLastError(const std::string &text)
        {
            std::lock_guard<std::mutex> lock(g_errorMutex);
            g_lastError = text;
        }

        void writeHeader(uint8_t *out, uint8_t type, uint16_t seq)
        {
            out[0] = type;
            out[1] = 0;
            std::memcpy(out + 2, &seq, 2);
        }

        // (2026-11-29) sends come from the game, the video encoder, the sound callback and libjuice's own thread; the agent
        // may be taken away by stop() (a new room after player 2 left): every send holds this while it uses the agent.
        // stop() takes the agent out under it and destroys it after letting go (libjuice's thread may be sending).
        // (2026-12-02, test m3_aspect219: the host's video stopped and it lost the guest) it was an exclusive lock: the
        // encoder thread held it inside juice_send, which waits for libjuice's own lock, while libjuice's thread - holding
        // that lock in its receive callback - answered a ping (sendRaw) and waited for this one: deadlock. Senders now
        // share it (any number at once); only stop() takes it alone, and stop() never runs on libjuice's thread.
        std::shared_mutex g_sendMutex;

        bool sendRaw(uint8_t type, const void *data, size_t size)
        {
            std::shared_lock<std::shared_mutex> sendLock(g_sendMutex);
            juice_agent_t *agent = g_session.agent;
            if (!agent || size > 1400u)
                return false;
            // test: PS2X_NET_LOSS=<percent> drops that share of the packets we send (a bad connection)
            static const int s_lossPercent = []() { const char *e = std::getenv("PS2X_NET_LOSS"); return e ? std::atoi(e) : 0; }();
            // (PS2X_NET_LOSS_UNTIL=<seconds>: the loss stops that long after the first send - a connection that recovers)
            static const uint64_t s_lossUntilUs = []() { const char *e = std::getenv("PS2X_NET_LOSS_UNTIL"); return e ? static_cast<uint64_t>(std::atof(e) * 1e6) : 0ull; }();
            static const uint64_t s_firstSendUs = nowUs();
            const bool lossOn = !s_lossUntilUs || nowUs() - s_firstSendUs < s_lossUntilUs;
            if (s_lossPercent > 0 && lossOn && type != kHello && type != kBye)
            {
                static uint32_t s_rng = 0x12345678u;
                s_rng = s_rng * 1664525u + 1013904223u;
                if (static_cast<int>((s_rng >> 8) % 100u) < s_lossPercent)
                    return true;
            }
            uint8_t buffer[1404];
            writeHeader(buffer, type, g_session.seq++);
            if (size)
                std::memcpy(buffer + 4, data, size);
            if (!g_session.keyed.load())
                return false; // (never in the clear: the key is set before the connection can open)
            // sealed: u64 counter, ciphertext, 16-byte tag; nonce = our role, 3 zero bytes, the counter
            uint8_t sealed[8 + 1404 + 16];
            const uint64_t counter = g_session.sendCounter.fetch_add(1);
            uint8_t nonce[12] = {static_cast<uint8_t>(g_session.role), 0, 0, 0};
            std::memcpy(nonce + 4, &counter, 8);
            std::memcpy(sealed, &counter, 8);
            if (!g_session.sealer.seal(nonce, buffer, size + 4u, sealed + 8, sealed + 8 + size + 4u))
                return false;
            if (juice_send(agent, reinterpret_cast<const char *>(sealed), 8u + size + 4u + 16u) != 0)
                return false;
            std::lock_guard<std::mutex> lock(g_session.mutex);
            ++g_session.stats.packetsOut;
            g_session.stats.bytesOut += size + 4u;
            return true;
        }

        void sendHello()
        {
            uint8_t body[4 + 2 + 1 + 32] = {};
            std::memcpy(body, &kMagic, 4);
            std::memcpy(body + 4, &kVersion, 2);
            body[6] = static_cast<uint8_t>(g_session.role);
            const std::string &name = g_session.config.name;
            size_t n = std::min<size_t>(name.size(), 32u);
            if (n < name.size()) // (not inside a UTF-8 character)
                while (n > 0u && (static_cast<unsigned char>(name[n]) & 0xC0u) == 0x80u)
                    --n;
            std::memcpy(body + 7, name.data(), n);
            sendRaw(kHello, body, sizeof(body));
        }

        // (2026-11-29, the host never got the guest's name) HELLO is one unreliable packet, sent the moment this side is
        // connected - which can be before the other side is ready, so it was lost. Both sides send it again every 0.5 s
        // for the first 5 s of a connection (whether or not they have the other's: that says nothing about whether the
        // other has theirs). Called from the senders that run all the time.
        std::atomic<uint64_t> g_connectedAtUs{0}, g_lastHelloUs{0};
        void maybeResendHello()
        {
            const uint64_t since = g_connectedAtUs.load();
            if (!since || g_session.state.load() != State::Connected)
                return;
            const uint64_t now = nowUs();
            if (now - since > 5000000u)
                return;
            uint64_t last = g_lastHelloUs.load();
            if (now - last < 500000u || !g_lastHelloUs.compare_exchange_strong(last, now))
                return;
            sendHello();
        }

        void onState(juice_agent_t *, juice_state_t s, void *)
        {
            State next = g_session.state.load();
            switch (s)
            {
            case JUICE_STATE_CONNECTING:
                // (libjuice reports this from the start of gathering: it only counts once both codes are in)
                if (next == State::WaitingCode)
                    next = State::Connecting;
                break;
            case JUICE_STATE_CONNECTED:
            case JUICE_STATE_COMPLETED:
                next = State::Connected;
                break;
            case JUICE_STATE_FAILED:
                next = State::Failed;
                break;
            default:
                break;
            }
            g_session.state.store(next);
            std::fprintf(stderr, "[net] connection: %s\n", juice_state_to_string(s));
            if (next == State::Connected && !g_session.helloSent)
            {
                g_session.helloSent = true;
                g_connectedAtUs.store(nowUs());
                g_lastHelloUs.store(nowUs());
                sendHello();
                char local[JUICE_MAX_CANDIDATE_SDP_STRING_LEN] = {}, remote[JUICE_MAX_CANDIDATE_SDP_STRING_LEN] = {};
                if (juice_get_selected_candidates(g_session.agent, local, sizeof(local), remote, sizeof(remote)) == 0)
                {
                    std::lock_guard<std::mutex> lock(g_session.mutex);
                    g_session.stats.path = (std::strstr(local, "relay") || std::strstr(remote, "relay")) ? "relay" : "direct";
                    // (2026-12-05) only the kind of each address (host / srflx / prflx / relay, IPv4 / IPv6), never the
                    // address: online logs are meant to be attached to GitHub issues, and they showed both players' IPs
                    const auto describe = [](const char *c) {
                        int colons = 0;
                        for (const char *p = c; *p; ++p)
                            colons += *p == ':' ? 1 : 0;
                        const char *t = std::strstr(c, " typ ");
                        std::string k = t ? std::string(t + 5) : std::string("?");
                        return std::string(colons > 2 ? "IPv6 " : "IPv4 ") + k.substr(0, k.find(' '));
                    };
                    std::fprintf(stderr, "[net] path: %s | local %s | remote %s\n", g_session.stats.path.c_str(),
                                 describe(local).c_str(), describe(remote).c_str());
                }
            }
        }

        void onGatheringDone(juice_agent_t *agent, void *)
        {
            char sdp[JUICE_MAX_SDP_STRING_LEN] = {};
            if (juice_get_local_description(agent, sdp, sizeof(sdp)) != 0)
            {
                g_session.state.store(State::Failed);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(g_session.mutex);
                g_session.localCode = std::string(kCodePrefix) + base64Encode(sdp) + "." +
                                      base64Encode(std::string(reinterpret_cast<const char *>(g_session.share), 32));
            }
            State expected = State::Gathering;
            g_session.state.compare_exchange_strong(expected, State::WaitingCode);
            std::fprintf(stderr, "[net] our code is ready (%zu characters)\n", g_session.localCode.size());
        }

        void onRecv(juice_agent_t *, const char *sealedData, size_t sealedSize, void *)
        {
            // open: u64 counter, ciphertext, tag (the peer's role in the nonce); a packet that fails is dropped
            if (sealedSize < 8u + 4u + 16u || sealedSize > 8u + 1404u + 16u || !g_session.keyed.load())
                return;
            const uint8_t *in = reinterpret_cast<const uint8_t *>(sealedData);
            const size_t size = sealedSize - 8u - 16u;
            uint8_t plain[1404];
            const uint8_t peerRole = g_session.role == Role::Host ? static_cast<uint8_t>(Role::Guest) : static_cast<uint8_t>(Role::Host);
            uint8_t nonce[12] = {peerRole, 0, 0, 0};
            std::memcpy(nonce + 4, in, 8);
            if (!g_session.opener.open(nonce, in + 8, size, in + 8 + size, plain))
            {
                static uint32_t s_bad = 0;
                if (++s_bad <= 5u)
                    std::fprintf(stderr, "[net] a packet failed its check (dropped)\n");
                return;
            }
            g_session.lastRecvUs.store(nowUs());
            const char *data = reinterpret_cast<const char *>(plain);
            if (size < 4u)
                return;
            const uint8_t *p = reinterpret_cast<const uint8_t *>(data);
            const uint8_t type = p[0];
            const uint8_t *body = p + 4;
            const size_t bodySize = size - 4u;
            PacketHandler handler;
            {
                std::lock_guard<std::mutex> lock(g_session.mutex);
                ++g_session.stats.packetsIn;
                g_session.stats.bytesIn += size;
                if (type == kInput && bodySize >= sizeof(PadState) && g_session.role == Role::Host)
                {
                    PadState pad;
                    std::memcpy(&pad, body, sizeof(pad));
                    // newest wins (the guest's counter; a restart of the guest's counter is taken too)
                    if (!g_session.havePad || pad.frame > g_session.pad.frame || pad.frame + 1000u < g_session.pad.frame)
                    {
                        g_session.pad = pad;
                        g_session.havePad = true;
                        g_session.padAtUs = nowUs();
                    }
                    return;
                }
                if (type == kPong && bodySize >= 8u)
                {
                    uint64_t sent = 0;
                    std::memcpy(&sent, body, 8);
                    const double rtt = static_cast<double>(nowUs() - sent) / 1000.0;
                    g_session.stats.rttMs = g_session.stats.rttMs == 0.0 ? rtt : g_session.stats.rttMs * 0.875 + rtt * 0.125;
                    return;
                }
                handler = g_session.handler;
            }
            if (type == kPing && bodySize >= 8u)
            {
                sendRaw(kPong, body, 8u);
                return;
            }
            if (type == kHello && bodySize >= 7u)
            {
                uint32_t magic = 0;
                uint16_t version = 0;
                std::memcpy(&magic, body, 4);
                std::memcpy(&version, body + 4, 2);
                char name[33] = {};
                std::memcpy(name, body + 7, std::min<size_t>(bodySize - 7u, 32u));
                bool first = false;
                {
                    std::lock_guard<std::mutex> lock(g_session.mutex);
                    first = g_session.peerName.empty();
                }
                if (first) // (HELLO is repeated for the first seconds: logged once)
                    std::fprintf(stderr, "[net] hello from %s (%s, protocol %u)%s\n", name, body[6] == 1 ? "host" : "guest",
                                 version, magic == kMagic && version == kVersion ? "" : " - NOT COMPATIBLE");
                {
                    // (2026-11-29) the other player's name, for the messages ("Afsan joined"): printable characters only
                    std::string clean;
                    for (const char *c = name; *c; ++c)
                        if (static_cast<unsigned char>(*c) >= 0x20u)
                            clean += *c;
                    std::lock_guard<std::mutex> lock(g_session.mutex);
                    g_session.peerName = clean;
                }
                return;
            }
            if (type == kBye)
            {
                g_session.state.store(State::Closed);
                std::fprintf(stderr, "[net] the other side left\n");
                return;
            }
            if (handler)
                handler(type, body, bodySize);
        }

        bool createAgent(const Config &config, Role role)
        {
            stop();
            std::lock_guard<std::mutex> lock(g_session.mutex);
            g_session.role = role;
            g_session.config = config;
            g_session.stats = {};
            g_session.havePad = false;
            g_session.helloSent = false;
            g_session.localCode.clear();
            g_session.keyed.store(false);
            g_session.sendCounter.store(0);
            g_session.lastRecvUs.store(0);
            g_session.peerName.clear();
            setLastError("");
            g_session.sealer.clear();
            g_session.opener.clear();
            randomBytes(g_session.share, sizeof(g_session.share));

            juice_config_t jc;
            std::memset(&jc, 0, sizeof(jc));
            jc.stun_server_host = g_session.config.stunHost.c_str();
            jc.stun_server_port = g_session.config.stunPort;
            static juice_turn_server_t turn;
            if (!g_session.config.turnHost.empty())
            {
                std::memset(&turn, 0, sizeof(turn));
                turn.host = g_session.config.turnHost.c_str();
                turn.port = g_session.config.turnPort;
                turn.username = g_session.config.turnUser.c_str();
                turn.password = g_session.config.turnPass.c_str();
                jc.turn_servers = &turn;
                jc.turn_servers_count = 1;
            }
            jc.cb_state_changed = onState;
            jc.cb_gathering_done = onGatheringDone;
            jc.cb_recv = onRecv;
            jc.user_ptr = nullptr;
            g_session.agent = juice_create(&jc);
            if (!g_session.agent)
            {
                g_session.state.store(State::Failed);
                return false;
            }
            g_session.state.store(State::Gathering);
            return true;
        }

        bool setRemote(const std::string &code)
        {
            const std::string trimmed = code.substr(code.find_first_not_of(" \t\r\n") == std::string::npos ? 0 : code.find_first_not_of(" \t\r\n"));
            if (trimmed.rfind("SHN1:", 0) == 0)
            {
                setLastError("The other player has an older version of the game. Both players need the same version: update "
                             "from the launcher.");
                std::fprintf(stderr, "[net] that code is from an older version of the game: both players need the same version\n");
                return false;
            }
            if (trimmed.rfind(kCodePrefix, 0) != 0)
            {
                // (2026-12-02) another version's code (SHN<n>:) says so - players need the same version
                const bool otherVersion = trimmed.size() > 5u && trimmed.rfind("SHN", 0) == 0 &&
                                          std::isdigit(static_cast<unsigned char>(trimmed[3])) && trimmed[4] == ':';
                setLastError(otherVersion ? "The other player has a different version of the game. Both players need the same "
                                            "version: update from the launcher."
                                          : "That is not a Shinobi connection code.");
                std::fprintf(stderr, "[net] %s\n", otherVersion ? "that code is from another version of the game" : "that is not a Shinobi code");
                return false;
            }
            const std::string body = trimmed.substr(std::strlen(kCodePrefix));
            const size_t dot = body.find('.');
            const std::string peerShare = dot == std::string::npos ? std::string() : base64Decode(body.substr(dot + 1));
            if (peerShare.size() != 32u)
            {
                std::fprintf(stderr, "[net] the code is incomplete (copy all of it)\n");
                return false;
            }
            const std::string sdp = base64Decode(body.substr(0, dot));
            // the key: SHA-256(host's share, guest's share)
            uint8_t both[64], key[32];
            const bool host = g_session.role == Role::Host;
            std::memcpy(both, host ? g_session.share : reinterpret_cast<const uint8_t *>(peerShare.data()), 32);
            std::memcpy(both + 32, host ? reinterpret_cast<const uint8_t *>(peerShare.data()) : g_session.share, 32);
            if (!sha256(both, sizeof(both), key) || !g_session.sealer.setKey(key) || !g_session.opener.setKey(key))
            {
                std::fprintf(stderr, "[net] the session key could not be made\n");
                return false;
            }
            g_session.keyed.store(true);
            if (sdp.empty() || juice_set_remote_description(g_session.agent, sdp.c_str()) != 0)
            {
                std::fprintf(stderr, "[net] the code could not be read\n");
                return false;
            }
            juice_set_remote_gathering_done(g_session.agent);
            return true;
        }
    }

    bool startHost(const Config &config)
    {
        if (!createAgent(config, Role::Host))
            return false;
        return juice_gather_candidates(g_session.agent) == 0;
    }

    bool startGuest(const Config &config, const std::string &hostCode)
    {
        if (!createAgent(config, Role::Guest))
            return false;
        if (!setRemote(hostCode))
        {
            g_session.state.store(State::Failed);
            return false;
        }
        return juice_gather_candidates(g_session.agent) == 0;
    }

    bool acceptGuestCode(const std::string &guestCode)
    {
        if (g_session.role != Role::Host || !g_session.agent)
            return false;
        if (!setRemote(guestCode))
            return false;
        State expected = State::WaitingCode;
        g_session.state.compare_exchange_strong(expected, State::Connecting);
        return true;
    }

    void stop()
    {
        if (g_session.agent)
        {
            if (g_session.state.load() == State::Connected)
                sendRaw(kBye, nullptr, 0);
            juice_agent_t *agent = nullptr;
            {
                std::unique_lock<std::shared_mutex> sendLock(g_sendMutex); // (alone: no send is using the agent now)
                agent = g_session.agent;
                g_session.agent = nullptr;
            }
            juice_destroy(agent);
        }
        g_session.role = Role::None;
        g_session.state.store(State::Idle);
    }

    Role role() { return g_session.role; }

    std::string lastError()
    {
        std::lock_guard<std::mutex> lock(g_errorMutex);
        return g_lastError;
    }

    std::string peerName()
    {
        std::lock_guard<std::mutex> lock(g_session.mutex);
        return g_session.peerName;
    }
    State state()
    {
        State s = g_session.state.load();
        if (s == State::Connected)
        {
            const uint64_t last = g_session.lastRecvUs.load();
            if (last && nowUs() - last > kSilenceUs)
            {
                State expected = State::Connected;
                if (g_session.state.compare_exchange_strong(expected, State::Failed))
                    std::fprintf(stderr, "[net] nothing from the other side for %llu s: connection lost\n",
                                 static_cast<unsigned long long>(kSilenceUs / 1000000u));
                s = g_session.state.load();
            }
        }
        return s;
    }

    const char *stateName(State s)
    {
        switch (s)
        {
        case State::Idle: return "idle";
        case State::Gathering: return "finding your address";
        case State::WaitingCode: return "waiting for the other code";
        case State::Connecting: return "connecting";
        case State::Connected: return "connected";
        case State::Failed: return "failed";
        case State::Closed: return "closed";
        }
        return "?";
    }

    std::string localCode()
    {
        std::lock_guard<std::mutex> lock(g_session.mutex);
        return g_session.localCode;
    }

    Stats stats()
    {
        std::lock_guard<std::mutex> lock(g_session.mutex);
        Stats s = g_session.stats;
        if (g_session.havePad)
            s.inputAgeMs = static_cast<uint32_t>((nowUs() - g_session.padAtUs) / 1000u);
        return s;
    }

    void sendPad(const PadState &pad)
    {
        if (g_session.state.load() != State::Connected)
            return;
        const uint64_t now = nowUs();
        if (now - g_session.lastPadSendUs < 8000u) // about 120 Hz
            return;
        g_session.lastPadSendUs = now;
        maybeResendHello();
        sendRaw(kInput, &pad, sizeof(pad));
        if (now - g_session.lastPingUs > 500000u)
        {
            g_session.lastPingUs = now;
            sendRaw(kPing, &now, sizeof(now));
        }
    }

    bool latestPad(PadState &out)
    {
        std::lock_guard<std::mutex> lock(g_session.mutex);
        if (!g_session.havePad || g_session.state.load() != State::Connected)
            return false;
        out = g_session.pad;
        return true;
    }

    void setPacketHandler(PacketHandler handler)
    {
        std::lock_guard<std::mutex> lock(g_session.mutex);
        g_session.handler = std::move(handler);
    }

    bool sendPacket(uint8_t type, const void *data, size_t size)
    {
        if (g_session.state.load() != State::Connected)
            return false;
        maybeResendHello();
        if (g_session.role == Role::Host)
        {
            const uint64_t now = nowUs();
            if (now - g_session.lastPingUs > 500000u)
            {
                g_session.lastPingUs = now;
                sendRaw(kPing, &now, sizeof(now));
            }
        }
        return sendRaw(type, data, size);
    }

    std::string base64Encode(const std::string &bytes)
    {
        static const char *k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((bytes.size() + 2) / 3 * 4);
        size_t i = 0;
        for (; i + 2 < bytes.size(); i += 3)
        {
            const uint32_t v = (uint8_t(bytes[i]) << 16) | (uint8_t(bytes[i + 1]) << 8) | uint8_t(bytes[i + 2]);
            out += k[(v >> 18) & 63];
            out += k[(v >> 12) & 63];
            out += k[(v >> 6) & 63];
            out += k[v & 63];
        }
        if (i + 1 == bytes.size())
        {
            const uint32_t v = uint8_t(bytes[i]) << 16;
            out += k[(v >> 18) & 63];
            out += k[(v >> 12) & 63];
            out += "==";
        }
        else if (i + 2 == bytes.size())
        {
            const uint32_t v = (uint8_t(bytes[i]) << 16) | (uint8_t(bytes[i + 1]) << 8);
            out += k[(v >> 18) & 63];
            out += k[(v >> 12) & 63];
            out += k[(v >> 6) & 63];
            out += '=';
        }
        return out;
    }

    std::string base64Decode(const std::string &text)
    {
        auto value = [](char c) -> int {
            if (c >= 'A' && c <= 'Z') return c - 'A';
            if (c >= 'a' && c <= 'z') return c - 'a' + 26;
            if (c >= '0' && c <= '9') return c - '0' + 52;
            if (c == '+' || c == '-') return 62;
            if (c == '/' || c == '_') return 63;
            return -1;
        };
        std::string out;
        uint32_t buffer = 0;
        int bits = 0;
        for (char c : text)
        {
            const int v = value(c);
            if (v < 0)
                continue; // padding, spaces, line breaks
            buffer = (buffer << 6) | static_cast<uint32_t>(v);
            bits += 6;
            if (bits >= 8)
            {
                bits -= 8;
                out += static_cast<char>((buffer >> bits) & 0xFFu);
            }
        }
        return out;
    }
}
