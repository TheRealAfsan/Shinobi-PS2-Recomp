// LOCAL PATCH (online co-op, 2026-11-29): the session's encryption (online_coop_plan.md, "Encryption"), with Windows'
// own BCrypt: no extra library. Each side puts a random 32-byte share in its code; the key is SHA-256(host share ||
// guest share); every packet is AES-256-GCM sealed (a lost / forged packet fails its tag and is dropped).
#include "ps2_net_crypto.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

#include <cstring>

namespace ps2x::net
{
#if defined(_WIN32)
    bool randomBytes(uint8_t *out, size_t size)
    {
        return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out, static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
    }

    bool sha256(const uint8_t *data, size_t size, uint8_t out[32])
    {
        return BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(data),
                                         static_cast<ULONG>(size), out, 32));
    }

    Aead::~Aead() { clear(); }

    void Aead::clear()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_key)
            BCryptDestroyKey(static_cast<BCRYPT_KEY_HANDLE>(m_key));
        if (m_alg)
            BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(m_alg), 0);
        m_key = nullptr;
        m_alg = nullptr;
    }

    bool Aead::setKey(const uint8_t key[32])
    {
        clear();
        std::lock_guard<std::mutex> lock(m_mutex);
        BCRYPT_ALG_HANDLE alg = nullptr;
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0)))
            return false;
        if (!BCRYPT_SUCCESS(BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t *>(BCRYPT_CHAIN_MODE_GCM)),
                                              sizeof(BCRYPT_CHAIN_MODE_GCM), 0)))
        {
            BCryptCloseAlgorithmProvider(alg, 0);
            return false;
        }
        BCRYPT_KEY_HANDLE handle = nullptr;
        if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(alg, &handle, nullptr, 0, const_cast<PUCHAR>(key), 32, 0)))
        {
            BCryptCloseAlgorithmProvider(alg, 0);
            return false;
        }
        m_alg = alg;
        m_key = handle;
        return true;
    }

    bool Aead::seal(const uint8_t nonce[12], const uint8_t *in, size_t size, uint8_t *out, uint8_t tag[16])
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_key)
            return false;
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
        BCRYPT_INIT_AUTH_MODE_INFO(info);
        info.pbNonce = const_cast<PUCHAR>(nonce);
        info.cbNonce = 12;
        info.pbTag = tag;
        info.cbTag = 16;
        ULONG written = 0;
        return BCRYPT_SUCCESS(BCryptEncrypt(static_cast<BCRYPT_KEY_HANDLE>(m_key), const_cast<PUCHAR>(in), static_cast<ULONG>(size),
                                            &info, nullptr, 0, out, static_cast<ULONG>(size), &written, 0));
    }

    bool Aead::open(const uint8_t nonce[12], const uint8_t *in, size_t size, const uint8_t tag[16], uint8_t *out)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_key)
            return false;
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
        BCRYPT_INIT_AUTH_MODE_INFO(info);
        info.pbNonce = const_cast<PUCHAR>(nonce);
        info.cbNonce = 12;
        info.pbTag = const_cast<PUCHAR>(tag);
        info.cbTag = 16;
        ULONG written = 0;
        return BCRYPT_SUCCESS(BCryptDecrypt(static_cast<BCRYPT_KEY_HANDLE>(m_key), const_cast<PUCHAR>(in), static_cast<ULONG>(size),
                                            &info, nullptr, 0, out, static_cast<ULONG>(size), &written, 0));
    }
#else
    bool randomBytes(uint8_t *, size_t) { return false; }
    bool sha256(const uint8_t *, size_t, uint8_t *) { return false; }
    Aead::~Aead() {}
    void Aead::clear() {}
    bool Aead::setKey(const uint8_t *) { return false; }
    bool Aead::seal(const uint8_t *, const uint8_t *, size_t, uint8_t *, uint8_t *) { return false; }
    bool Aead::open(const uint8_t *, const uint8_t *, size_t, const uint8_t *, uint8_t *) { return false; }
#endif
}
