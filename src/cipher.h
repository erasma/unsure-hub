// Crypto for the flap's "records" sessions — see cipher.c. Interface only.
#ifndef CIPHER_H
#define CIPHER_H

#include <stdint.h>
#include <stddef.h>

// SecretKey = SHA256(const || mac8), mac in the byte order the hub hashes it
// (the offline verifier tries both orders against a capture)
void cipher_secret_key(const uint8_t mac8[8], uint8_t key32[32]);

// Candidate A keystream: ChaCha20 with 12-byte IV = sk16[0..11] and the block
// counter starting at ctr0 (wolfSSL model). Candidate C (djb 16-byte-IV layout)
// is only implemented in the offline verifier and is added here if it wins.
void cipher_keystream_a(const uint8_t key32[32], const uint8_t sk16[16], uint32_t ctr0,
                        uint8_t *out, size_t n);

// returns 0 when the ChaCha20 core matches the Node-verified vector, -1 else
int cipher_selftest(void);

#endif
