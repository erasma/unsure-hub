// Crypto for the flap's "records" sessions (SureNet 802.15.4).
//
// Everything here is the hub-side model that Claude verified in the Sureflap
// source (research/hermes/SureNet.c + wolfSSL chacha.c):
//
//   SecretKey = SHA256("Sing, Goddess, of Achilles' rage" || mac_address)
//   ChaCha20(SecretKey, IV = SecurityKey[0..11], block counter starts at 0)
//
// wolfSSL reads only the first 12 bytes of the 16-byte SecurityKey as the
// nonce words 13..15 and takes the block counter separately as word 12
// (chacha.c:112-129), which is exactly mbedtls's 12-byte-nonce API.
//
// The record layer maps wire bytes [2..] through ChaCha20 with the block counter
// taken from frame byte 1 (the sequence byte); main.c decrypts and encrypts 0x17
// frames there and hands the synthetic 0x01 plaintext to the flap/bridge layer.
#include "cipher.h"

#include <mbedtls/sha256.h>
#include <string.h>

// The ChaCha20 below is software on purpose, as a robustness choice only:
// mbedtls's implementation agrees. The boot MISMATCH of 2026-12-12 was the
// mis-transcribed self-test vector of build 0adc474 (fixed here in b6623b6),
// NOT a mbedtls bug -- the blame below was wrong and is kept out of history
// by this note. The software block still passes the RFC 8439 section 2.4.2
// anchor offline (.scratch/selftest_ref.py) and the keystream must not
// silently depend on a library change, so it stays.

// 32 bytes, no NUL, as the hub source hashes it
static const char CIPHER_SECRET_CONST[] = "Sing, Goddess, of Achilles' rage";

_Static_assert(sizeof CIPHER_SECRET_CONST == 33, "unexpected constant");

void cipher_secret_key(const uint8_t mac8[8], uint8_t key32[32])
{
    // the hub hashes const||mac in ONE sha256 call (mac_address as uint64_t,
    // little-endian on the wire — the verifier tries both byte orders)
    uint8_t buf[sizeof CIPHER_SECRET_CONST - 1 + 8];
    memcpy(buf, CIPHER_SECRET_CONST, sizeof buf - 8);
    memcpy(buf + sizeof buf - 8, mac8, 8);
    mbedtls_sha256(buf, sizeof buf, key32, 0);
    memset(buf, 0, sizeof buf);
}

void cipher_keystream_a(const uint8_t key32[32], const uint8_t sk16[16], uint32_t ctr0,
                        uint8_t *out, size_t n)
{
    if (n == 0) return;
    // zero input, the XOR with the keystream is left implicit — a plain zero
    // buffer receives the keystream itself
    memset(out, 0, n);
    static const uint8_t sigma[16] = {
        'e', 'x', 'p', 'a', 'n', 'd', ' ', '3', '2', '-', 'b', 'y', 't', 'e', ' ', 'k'
    };
    uint8_t block[64];
    size_t done = 0;
    for (uint32_t c = ctr0; done < n; c++) {
        uint32_t s[16], w[16];
        // little-endian words of "expand 32-byte k", then the key, counter, nonce
        for (int i = 0; i < 4; i++)
            s[i] = (uint32_t)sigma[4 * i] | (uint32_t)sigma[4 * i + 1] << 8 |
                   (uint32_t)sigma[4 * i + 2] << 16 | (uint32_t)sigma[4 * i + 3] << 24;
        for (int i = 0; i < 8; i++)
            s[4 + i] = (uint32_t)key32[4 * i] | (uint32_t)key32[4 * i + 1] << 8 |
                       (uint32_t)key32[4 * i + 2] << 16 | (uint32_t)key32[4 * i + 3] << 24;
        s[12] = c;
        for (int i = 0; i < 3; i++)
            s[13 + i] = (uint32_t)sk16[4 * i] | (uint32_t)sk16[4 * i + 1] << 8 |
                        (uint32_t)sk16[4 * i + 2] << 16 | (uint32_t)sk16[4 * i + 3] << 24;
        memcpy(w, s, sizeof w);
        for (int r = 0; r < 10; r++) {
            #define QR(a, b, c, d) do { \
                w[a] += w[b]; w[d] ^= w[a]; w[d] = w[d] << 16 | w[d] >> 16; \
                w[c] += w[d]; w[b] ^= w[c]; w[b] = w[b] << 12 | w[b] >> 20; \
                w[a] += w[b]; w[d] ^= w[a]; w[d] = w[d] << 8 | w[d] >> 24; \
                w[c] += w[d]; w[b] ^= w[c]; w[b] = w[b] << 7 | w[b] >> 25; \
            } while (0)
            QR(0, 4, 8, 12); QR(1, 5, 9, 13); QR(2, 6, 10, 14); QR(3, 7, 11, 15);
            QR(0, 5, 10, 15); QR(1, 6, 11, 12); QR(2, 7, 8, 13); QR(3, 4, 9, 14);
            #undef QR
        }
        for (int i = 0; i < 64; i++) {
            int word = i >> 2, byte = i & 3;
            block[i] = (uint8_t)((w[word] + s[word]) >> (8 * byte));
        }
        size_t take = n - done < 64 ? n - done : 64;
        for (size_t i = 0; i < take; i++)
            out[done + i] ^= block[i];
        done += take;
    }
}

int cipher_selftest(void)
{
    // vector from .scratch/cipher_test.py, cross-checked byte-for-byte against
    // Node.js crypto in this session
    static const uint8_t key[32] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
        0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f
    };
    static const uint8_t sk[16] = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
        0x1c, 0x1d, 0x1e, 0x1f
    };
    static const uint8_t want[96] = {
        // keystream of key 00..1f, IV 10..1b (SK[0..11]), counter 0; cross-checked
        // against the RFC 8439 section 2.4.2 vector in .scratch/selftest_ref.py
        0xe0, 0x2d, 0x37, 0x82, 0xda, 0xa6, 0x40, 0x4b, 0xf2, 0x5a, 0x8c, 0x16,
        0x34, 0x98, 0x7c, 0x24, 0xb5, 0x66, 0x07, 0xcd, 0xe4, 0x02, 0x67, 0xf8,
        0x86, 0x79, 0x86, 0x89, 0x6c, 0x2a, 0xd9, 0xca, 0x9d, 0xe4, 0xf7, 0xe9,
        0x63, 0xc2, 0x4e, 0x91, 0x20, 0x50, 0xbe, 0x29, 0xaf, 0xcb, 0xd9, 0x9b,
        0x53, 0x90, 0x5f, 0xe8, 0x0f, 0x0c, 0x86, 0x67, 0xa9, 0xa6, 0xd6, 0xf4,
        0x5a, 0x2a, 0x01, 0x90, 0x5e, 0xca, 0x45, 0x07, 0x06, 0x19, 0xc6, 0x69,
        0x1b, 0xc6, 0x33, 0x63, 0xd9, 0xab, 0xb5, 0x75, 0x7a, 0x66, 0xf5, 0x29,
        0x84, 0xc2, 0xd6, 0x74, 0x82, 0x93, 0xb7, 0x0d, 0xec, 0xbc, 0xa3, 0xe6
    };
    uint8_t got[96];
    cipher_keystream_a(key, sk, 0, got, sizeof got);
    return memcmp(got, want, sizeof got) == 0 ? 0 : -1;
}
