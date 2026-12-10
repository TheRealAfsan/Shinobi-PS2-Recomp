#pragma once
// LOCAL PATCH (online co-op, 2026-11-29): AES-256-GCM / SHA-256 / random from Windows' BCrypt (ps2_net_crypto.cpp).
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace ps2x::net
{
    bool randomBytes(uint8_t *out, size_t size);
    bool sha256(const uint8_t *data, size_t size, uint8_t out[32]);

    class Aead
    {
    public:
        Aead() = default;
        ~Aead();
        Aead(const Aead &) = delete;
        Aead &operator=(const Aead &) = delete;

        bool setKey(const uint8_t key[32]);
        bool ready() const { return m_key != nullptr; }
        // out gets size bytes of ciphertext; tag 16 bytes. nonce 12 bytes.
        bool seal(const uint8_t nonce[12], const uint8_t *in, size_t size, uint8_t *out, uint8_t tag[16]);
        bool open(const uint8_t nonce[12], const uint8_t *in, size_t size, const uint8_t tag[16], uint8_t *out);
        void clear();

    private:
        void *m_alg = nullptr;
        void *m_key = nullptr;
        std::mutex m_mutex;
    };
}
