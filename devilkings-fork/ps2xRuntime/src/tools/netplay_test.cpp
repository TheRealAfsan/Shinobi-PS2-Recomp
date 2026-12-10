// LOCAL PATCH (online co-op, 2026-11-29): loopback / LAN test of the online session without the game.
//   ShinobiNetTest --host  <dir>   writes <dir>/host.code, waits for <dir>/guest.code, prints the guest's pads
//   ShinobiNetTest --guest <dir>   reads <dir>/host.code, writes <dir>/guest.code, sends a moving pad for 10 s
// Exit code 0 when the session connected and pads (host) / pongs (guest) went through.
#include "../lib/net/ps2_netplay.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace
{
    std::string readFile(const std::string &path)
    {
        std::ifstream f(path, std::ios::binary);
        std::stringstream s;
        s << f.rdbuf();
        return s.str();
    }

    bool waitForFile(const std::string &path, std::string &out, int seconds)
    {
        for (int i = 0; i < seconds * 10; ++i)
        {
            out = readFile(path);
            if (!out.empty())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    }

    bool waitForCode(std::string &code, int seconds)
    {
        for (int i = 0; i < seconds * 10; ++i)
        {
            code = ps2x::net::localCode();
            if (!code.empty())
                return true;
            if (ps2x::net::state() == ps2x::net::State::Failed)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: ShinobiNetTest --host|--guest <dir>\n");
        return 2;
    }
    const bool host = std::strcmp(argv[1], "--host") == 0;
    const std::string dir = argv[2];
    ps2x::net::Config config;
    config.name = host ? "test host" : "test guest";
    std::string code;
    if (host)
    {
        std::remove((dir + "/guest.code").c_str());
        if (!ps2x::net::startHost(config) || !waitForCode(code, 15))
        {
            std::fprintf(stderr, "host: no code (%s)\n", ps2x::net::stateName(ps2x::net::state()));
            return 1;
        }
        std::ofstream(dir + "/host.code") << code;
        std::string guestCode;
        if (!waitForFile(dir + "/guest.code", guestCode, 30) || !ps2x::net::acceptGuestCode(guestCode))
        {
            std::fprintf(stderr, "host: no guest code\n");
            return 1;
        }
        uint32_t pads = 0, lastFrame = 0;
        for (int i = 0; i < 150; ++i) // 15 s
        {
            ps2x::net::PadState pad;
            if (ps2x::net::latestPad(pad) && pad.frame != lastFrame)
            {
                ++pads;
                lastFrame = pad.frame;
                if (pads % 20 == 1)
                    std::fprintf(stderr, "host: pad #%u frame %u buttons %04x stick %u,%u\n", pads, pad.frame, pad.buttons, pad.lx, pad.ly);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (ps2x::net::state() == ps2x::net::State::Closed)
                break;
        }
        const ps2x::net::Stats s = ps2x::net::stats();
        std::fprintf(stderr, "host: %s, path %s, pads seen %u, packets in %llu, rtt %.1f ms\n",
                     ps2x::net::stateName(ps2x::net::state()), s.path.c_str(), pads,
                     static_cast<unsigned long long>(s.packetsIn), s.rttMs);
        ps2x::net::stop();
        return pads > 10 ? 0 : 1;
    }
    std::string hostCode;
    if (!waitForFile(dir + "/host.code", hostCode, 30) || !ps2x::net::startGuest(config, hostCode) || !waitForCode(code, 15))
    {
        std::fprintf(stderr, "guest: could not start (%s)\n", ps2x::net::stateName(ps2x::net::state()));
        return 1;
    }
    std::ofstream(dir + "/guest.code") << code;
    for (int i = 0; i < 200 && ps2x::net::state() != ps2x::net::State::Connected; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::fprintf(stderr, "guest: %s\n", ps2x::net::stateName(ps2x::net::state()));
    ps2x::net::PadState pad;
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(10))
    {
        ++pad.frame;
        pad.buttons = static_cast<uint16_t>(1u << ((pad.frame / 30u) % 16u));
        pad.lx = static_cast<uint8_t>(pad.frame & 0xFFu);
        ps2x::net::sendPad(pad);
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    const ps2x::net::Stats s = ps2x::net::stats();
    std::fprintf(stderr, "guest: sent %llu packets, rtt %.1f ms, path %s\n", static_cast<unsigned long long>(s.packetsOut), s.rttMs, s.path.c_str());
    const bool ok = ps2x::net::state() == ps2x::net::State::Connected && s.rttMs > 0.0;
    ps2x::net::stop();
    return ok ? 0 : 1;
}
