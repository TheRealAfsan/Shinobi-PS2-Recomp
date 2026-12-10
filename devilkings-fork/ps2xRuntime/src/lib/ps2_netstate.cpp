// LOCAL PATCH (netplay resync / join, 2026-12-05): see include/runtime/ps2_netstate.h.
#include "runtime/ps2_netstate.h"

#include <cstdio>
#include <map>
#include <mutex>
#include <unordered_map>

namespace
{
    struct Entry
    {
        void *p = nullptr;
        size_t size = 0;
        std::vector<uint8_t> first; // its value when registered (plain bytes)
        std::function<void(std::vector<uint8_t> &)> save;
        std::function<void(const uint8_t *, size_t)> load;
        std::function<void()> reset;
    };
    struct Registry
    {
        std::mutex mutex;
        std::map<std::string, Entry> entries;                         // (sorted: the same order on every PC)
        std::unordered_map<std::string, std::vector<uint8_t>> pending; // loaded for names not registered yet
    };
    Registry &reg()
    {
        static Registry r;
        return r;
    }
    void putLocked(Entry &e, const uint8_t *p, size_t n)
    {
        if (e.load)
            e.load(p, n);
        else if (n == e.size)
            std::memcpy(e.p, p, n);
    }
    void resetLocked(Entry &e)
    {
        if (e.reset)
            e.reset();
        else
            std::memcpy(e.p, e.first.data(), e.size);
    }
}

namespace ps2x::netstate
{
    bool addBytes(const std::string &key, void *p, size_t size)
    {
        Registry &r = reg();
        std::lock_guard lock(r.mutex);
        Entry &e = r.entries[key];
        e.p = p;
        e.size = size;
        e.first.assign(static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + size);
        if (auto it = r.pending.find(key); it != r.pending.end())
        {
            putLocked(e, it->second.data(), it->second.size());
            r.pending.erase(it);
        }
        return true;
    }

    bool addCustom(const std::string &key, std::function<void(std::vector<uint8_t> &)> save,
                   std::function<void(const uint8_t *, size_t)> load, std::function<void()> reset)
    {
        Registry &r = reg();
        std::lock_guard lock(r.mutex);
        Entry &e = r.entries[key];
        e.save = std::move(save);
        e.load = std::move(load);
        e.reset = std::move(reset);
        if (auto it = r.pending.find(key); it != r.pending.end())
        {
            putLocked(e, it->second.data(), it->second.size());
            r.pending.erase(it);
        }
        return true;
    }

    size_t count()
    {
        Registry &r = reg();
        std::lock_guard lock(r.mutex);
        return r.entries.size();
    }

    // u32 count, then per variable: u16 name length, name, u32 size, bytes
    std::vector<uint8_t> save()
    {
        Registry &r = reg();
        std::lock_guard lock(r.mutex);
        std::vector<uint8_t> out;
        auto put32 = [&out](uint32_t v) { out.insert(out.end(), reinterpret_cast<uint8_t *>(&v), reinterpret_cast<uint8_t *>(&v) + 4); };
        put32(static_cast<uint32_t>(r.entries.size()));
        std::vector<uint8_t> body;
        for (auto &[key, e] : r.entries)
        {
            const uint16_t n = static_cast<uint16_t>(key.size());
            out.insert(out.end(), reinterpret_cast<const uint8_t *>(&n), reinterpret_cast<const uint8_t *>(&n) + 2);
            out.insert(out.end(), key.begin(), key.end());
            body.clear();
            if (e.save)
                e.save(body);
            else
                body.assign(static_cast<const uint8_t *>(e.p), static_cast<const uint8_t *>(e.p) + e.size);
            put32(static_cast<uint32_t>(body.size()));
            out.insert(out.end(), body.begin(), body.end());
        }
        return out;
    }

    void load(const uint8_t *data, size_t size)
    {
        Registry &r = reg();
        std::lock_guard lock(r.mutex);
        std::unordered_map<std::string, std::vector<uint8_t>> got;
        size_t pos = 0;
        auto get = [&](void *dst, size_t n) {
            if (pos + n > size)
                return false;
            std::memcpy(dst, data + pos, n);
            pos += n;
            return true;
        };
        uint32_t count = 0;
        if (!get(&count, 4))
            return;
        for (uint32_t i = 0; i < count; ++i)
        {
            uint16_t n = 0;
            uint32_t len = 0;
            if (!get(&n, 2) || pos + n > size)
                break;
            std::string key(reinterpret_cast<const char *>(data + pos), n);
            pos += n;
            if (!get(&len, 4) || pos + len > size)
                break;
            got[key].assign(data + pos, data + pos + len);
            pos += len;
        }
        size_t put = 0, reset = 0;
        for (auto &[key, e] : r.entries)
        {
            if (auto it = got.find(key); it != got.end())
            {
                putLocked(e, it->second.data(), it->second.size());
                got.erase(it);
                ++put;
            }
            else
            {
                resetLocked(e);
                ++reset;
            }
        }
        r.pending = std::move(got); // (for function-local statics this PC has not reached yet)
        std::fprintf(stderr, "[netstate] loaded %zu port variables (%zu back to their first value, %zu waiting for first use)\n",
                     put, reset, r.pending.size());
    }
}
