#ifndef NEXKEYCTL_ED25519_SIGN_H
#define NEXKEYCTL_ED25519_SIGN_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace nexkeyctl {

void secureWipeBuffer(void *data, std::size_t size);
void secureWipeString(std::string &value);

// Derives the 32-byte Ed25519 public key from a 32-byte seed (RFC 8032 / SHA-512).
bool ed25519DerivePublicKey(const uint8_t seed[32], uint8_t outPublicKey[32]);

// Produces a 64-byte detached Ed25519 signature over `message` using a 32-byte seed.
bool ed25519Sign(uint8_t outSignature[64], const uint8_t seed[32],
                 const uint8_t *message, std::size_t messageSize);

// Verifies a 64-byte detached Ed25519 signature over `message`.
bool ed25519Verify(const uint8_t signature[64], const uint8_t publicKey[32],
                   const uint8_t *message, std::size_t messageSize);

} // namespace nexkeyctl

#endif // NEXKEYCTL_ED25519_SIGN_H
