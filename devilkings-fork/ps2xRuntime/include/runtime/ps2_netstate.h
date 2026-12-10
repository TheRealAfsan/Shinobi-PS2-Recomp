#pragma once
// LOCAL PATCH (netplay resync / join, 2026-12-05): the port's own gameplay variables that live outside the game's memory
// (co-op steps and players, HUD timers, mod cameras...). A save state holds the PS2's memory and chips; these were left
// out, so a state loaded on another PC (resync, joining mid-game) went on differently from the PC that saved it (test R0:
// the co-op and HUD code there still had the title screen's values). Each such variable registers here once; in netplay
// mode a state carries them all (section "netplay-statics", after "end") and a load puts them back.
//
// A variable is registered by name: <file>:<line>:<name>. Both PCs run the same build (the session checks the version),
// so the names match. Function-local statics register at their first use (PS2X_NETSTATE right after the declaration):
// a loaded value for one not registered yet is kept and given to it then. A registered variable the state does not have
// (the saving PC never reached it) goes back to its first value.
#include <algorithm>
#include <cstddef>
#include <utility>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace ps2x::netstate
{
    // plain bytes (numbers, arrays, plain structs, lock-free atomics)
    bool addBytes(const std::string &key, void *p, size_t size);
    // anything else (containers): save appends bytes, load gets them back, reset puts the first value back
    bool addCustom(const std::string &key, std::function<void(std::vector<uint8_t> &)> save,
                   std::function<void(const uint8_t *, size_t)> load, std::function<void()> reset);
    std::vector<uint8_t> save();
    void load(const uint8_t *data, size_t size);
    size_t count();

    // helpers for containers of plain values
    template <typename V> void appendVector(std::vector<uint8_t> &out, const V &v)
    {
        const size_t n = v.size() * sizeof(typename V::value_type);
        const size_t at = out.size();
        out.resize(at + n);
        if (n)
            std::memcpy(out.data() + at, v.data(), n);
    }
    template <typename V> void readVector(V &v, const uint8_t *p, size_t size)
    {
        V fresh;
        fresh.resize(size / sizeof(typename V::value_type));
        if (!fresh.empty())
            std::memcpy(fresh.data(), p, fresh.size() * sizeof(typename V::value_type));
        v.swap(fresh);
    }
    // a map / unordered_map of plain keys and values: written in key order, read back into a fresh one (the same
    // contents and the same insertion order on every PC)
    template <typename M> void appendMap(std::vector<uint8_t> &out, const M &m)
    {
        using K = typename M::key_type;
        using T = typename M::mapped_type;
        std::vector<std::pair<K, T>> sorted(m.begin(), m.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        for (const auto &[k, v] : sorted)
        {
            const size_t at = out.size();
            out.resize(at + sizeof(K) + sizeof(T));
            std::memcpy(out.data() + at, &k, sizeof(K));
            std::memcpy(out.data() + at + sizeof(K), &v, sizeof(T));
        }
    }
    template <typename M> void readMap(M &m, const uint8_t *p, size_t size)
    {
        using K = typename M::key_type;
        using T = typename M::mapped_type;
        M fresh;
        for (size_t i = 0; i + sizeof(K) + sizeof(T) <= size; i += sizeof(K) + sizeof(T))
        {
            K k;
            T v;
            std::memcpy(&k, p + i, sizeof(K));
            std::memcpy(&v, p + i + sizeof(K), sizeof(T));
            fresh.emplace(k, v);
        }
        m.swap(fresh);
    }
}

#define PS2X_NETSTATE_CAT2(a, b) a##b
#define PS2X_NETSTATE_CAT(a, b) PS2X_NETSTATE_CAT2(a, b)
#define PS2X_NETSTATE_STR2(x) #x
#define PS2X_NETSTATE_STR(x) PS2X_NETSTATE_STR2(x)
#define PS2X_NETSTATE_KEY(v) (std::string(__FILE__ ":" PS2X_NETSTATE_STR(__LINE__) ":") + #v)
// function-local static (put right after its declaration) or namespace-scope variable
#define PS2X_NETSTATE(v)                                                                                                    \
    static const bool PS2X_NETSTATE_CAT(s_netstateReg, __COUNTER__) = ::ps2x::netstate::addBytes(PS2X_NETSTATE_KEY(v), (void *)&(v), sizeof(v))
// a std::vector / std::string of plain values
#define PS2X_NETSTATE_VECTOR(v)                                                                                             \
    static const bool PS2X_NETSTATE_CAT(s_netstateReg, __COUNTER__) = ::ps2x::netstate::addCustom(                              \
        PS2X_NETSTATE_KEY(v), [](std::vector<uint8_t> &o) { ::ps2x::netstate::appendVector(o, v); },                         \
        [](const uint8_t *p, size_t n) { ::ps2x::netstate::readVector(v, p, n); }, [] { decltype(v) e; (v).swap(e); })
// a std::map / std::unordered_map of plain keys and values
#define PS2X_NETSTATE_MAP(v)                                                                                                \
    static const bool PS2X_NETSTATE_CAT(s_netstateReg, __COUNTER__) = ::ps2x::netstate::addCustom(                              \
        PS2X_NETSTATE_KEY(v), [](std::vector<uint8_t> &o) { ::ps2x::netstate::appendMap(o, v); },                            \
        [](const uint8_t *p, size_t n) { ::ps2x::netstate::readMap(v, p, n); }, [] { decltype(v) e; (v).swap(e); })
