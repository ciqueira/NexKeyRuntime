#include "Ed25519Sign.h"

#include <cstring>

#if defined(NEXKEYRUNTIME_USE_LIBSODIUM)
#include <sodium.h>
#elif defined(NEXKEYRUNTIME_USE_MONOCYPHER)
#include "monocypher.h"
// Needs monocypher-ed25519.h (SHA-512, RFC 8032) rather than BLAKE2b crypto_eddsa_*.
#include "monocypher-ed25519.h"
#else
#error "No Ed25519 backend selected. Define NEXKEYRUNTIME_USE_LIBSODIUM or NEXKEYRUNTIME_USE_MONOCYPHER."
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nexkeyctl {

void secureWipeBuffer(void *data, std::size_t size) {
  if (!data || size == 0) {
    return;
  }
#if defined(NEXKEYRUNTIME_USE_LIBSODIUM)
  sodium_memzero(data, size);
#elif defined(NEXKEYRUNTIME_USE_MONOCYPHER)
  crypto_wipe(data, size);
#elif defined(_WIN32)
  SecureZeroMemory(data, size);
#else
  volatile unsigned char *p = static_cast<volatile unsigned char *>(data);
  while (size--) {
    *p++ = 0;
  }
#endif
}

void secureWipeString(std::string &value) {
  if (!value.empty()) {
    secureWipeBuffer(&value[0], value.size());
  }
  value.clear();
}

bool ed25519DerivePublicKey(const uint8_t seed[32], uint8_t outPublicKey[32]) {
  if (!seed || !outPublicKey) {
    return false;
  }
  uint8_t sk[64] = {};
  uint8_t seedCopy[32] = {};
  std::memcpy(seedCopy, seed, sizeof(seedCopy));
#if defined(NEXKEYRUNTIME_USE_LIBSODIUM)
  if (sodium_init() < 0) {
    return false;
  }
  const int rc = crypto_sign_ed25519_seed_keypair(outPublicKey, sk, seedCopy);
#else
  crypto_ed25519_key_pair(sk, outPublicKey, seedCopy);
  const int rc = 0;
#endif
  secureWipeBuffer(sk, sizeof(sk));
  secureWipeBuffer(seedCopy, sizeof(seedCopy));
  return rc == 0;
}

bool ed25519Sign(uint8_t outSignature[64], const uint8_t seed[32],
                 const uint8_t *message, std::size_t messageSize) {
  if (!outSignature || !seed || (!message && messageSize > 0)) {
    return false;
  }
  uint8_t sk[64] = {};
  uint8_t pk[32] = {};
  uint8_t seedCopy[32] = {};
  std::memcpy(seedCopy, seed, sizeof(seedCopy));
#if defined(NEXKEYRUNTIME_USE_LIBSODIUM)
  if (sodium_init() < 0) {
    secureWipeBuffer(seedCopy, sizeof(seedCopy));
    return false;
  }
  int rc = crypto_sign_ed25519_seed_keypair(pk, sk, seedCopy);
  if (rc == 0) {
    unsigned long long sigLen = 0;
    rc = crypto_sign_ed25519_detached(
        outSignature, &sigLen, message,
        static_cast<unsigned long long>(messageSize), sk);
    if (rc == 0 && sigLen != 64) {
      rc = -1;
    }
  }
#else
  crypto_ed25519_key_pair(sk, pk, seedCopy);
  crypto_ed25519_sign(outSignature, sk, message, messageSize);
  const int rc = 0;
#endif
  secureWipeBuffer(pk, sizeof(pk));
  secureWipeBuffer(sk, sizeof(sk));
  secureWipeBuffer(seedCopy, sizeof(seedCopy));
  return rc == 0;
}

bool ed25519Verify(const uint8_t signature[64], const uint8_t publicKey[32],
                   const uint8_t *message, std::size_t messageSize) {
  if (!signature || !publicKey || (!message && messageSize > 0)) {
    return false;
  }
#if defined(NEXKEYRUNTIME_USE_LIBSODIUM)
  if (sodium_init() < 0) {
    return false;
  }
  return crypto_sign_ed25519_verify_detached(
             signature, message,
             static_cast<unsigned long long>(messageSize), publicKey) == 0;
#else
  return crypto_ed25519_check(signature, publicKey, message, messageSize) == 0;
#endif
}

} // namespace nexkeyctl
