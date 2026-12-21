// =============================================================================
// MCArchival.h
// -----------------------------------------------------------------------------
// Reusable Render-Safe Archival (mcnexus-attestation-v1) primitives for plugins.
//
// Copy this header alongside MCLicense.h / MCNotice.h into your plugin's source
// tree. Keep plugin-specific canonical parameter serialization (and a unique
// domain prefix such as "<vendor>-<plugin>:r1:") inside your plugin, using
// appendQuantizedFloat() and hashCanonicalPayload() below.
//
// C++14-compatible, header-only, zero OpenFX or internal SDK dependencies.
// =============================================================================

#ifndef MC_ARCHIVAL_H
#define MC_ARCHIVAL_H

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

namespace mc {
namespace archival {
namespace detail {

inline std::uint32_t rotr32(std::uint32_t x, std::uint32_t n) {
  return (x >> n) | (x << (32U - n));
}

} // namespace detail

// Self-contained FIPS 180-4 SHA-256 returning a 64-char lowercase hex digest.
inline std::string sha256Hex(const std::uint8_t *data, std::size_t len) {
  static const std::uint32_t kRoundK[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
      0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
      0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
      0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
      0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
      0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
      0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

  std::uint32_t h[8] = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

  const std::uint64_t totalBits = static_cast<std::uint64_t>(len) * 8ULL;
  const std::size_t rem = len % 64U;
  const std::size_t padLen = (rem < 56U) ? (56U - rem) : (120U - rem);
  const std::size_t paddedLen = len + padLen + 8U;

  auto readByte = [&](std::size_t idx) -> std::uint8_t {
    if (idx < len) return data[idx];
    if (idx == len) return 0x80U;
    if (idx < len + padLen) return 0x00U;
    const std::size_t shift = (7U - (idx - (len + padLen))) * 8U;
    return static_cast<std::uint8_t>((totalBits >> shift) & 0xFFU);
  };

  for (std::size_t offset = 0; offset < paddedLen; offset += 64U) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      const std::size_t b = offset + static_cast<std::size_t>(i) * 4U;
      w[i] = (static_cast<std::uint32_t>(readByte(b)) << 24U) |
             (static_cast<std::uint32_t>(readByte(b + 1U)) << 16U) |
             (static_cast<std::uint32_t>(readByte(b + 2U)) << 8U) |
             static_cast<std::uint32_t>(readByte(b + 3U));
    }
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t s0 = detail::rotr32(w[i - 15], 7U) ^
                               detail::rotr32(w[i - 15], 18U) ^
                               (w[i - 15] >> 3U);
      const std::uint32_t s1 = detail::rotr32(w[i - 2], 17U) ^
                               detail::rotr32(w[i - 2], 19U) ^
                               (w[i - 2] >> 10U);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = h[0];
    std::uint32_t b = h[1];
    std::uint32_t c = h[2];
    std::uint32_t d = h[3];
    std::uint32_t e = h[4];
    std::uint32_t f = h[5];
    std::uint32_t g = h[6];
    std::uint32_t hh = h[7];

    for (int i = 0; i < 64; ++i) {
      const std::uint32_t S1 = detail::rotr32(e, 6U) ^
                               detail::rotr32(e, 11U) ^
                               detail::rotr32(e, 25U);
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t temp1 = hh + S1 + ch + kRoundK[i] + w[i];
      const std::uint32_t S0 = detail::rotr32(a, 2U) ^
                               detail::rotr32(a, 13U) ^
                               detail::rotr32(a, 22U);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = S0 + maj;

      hh = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }

  static const char kHexDigits[] = "0123456789abcdef";
  std::string out(64U, '0');
  for (int i = 0; i < 8; ++i) {
    for (int j = 0; j < 8; ++j) {
      const std::uint32_t nib =
          (h[i] >> static_cast<unsigned>((7 - j) * 4)) & 0xFU;
      out[static_cast<std::size_t>(i * 8 + j)] = kHexDigits[nib];
    }
  }
  return out;
}

inline std::string hashCanonicalPayload(const std::string &payload) {
  return sha256Hex(reinterpret_cast<const std::uint8_t *>(payload.data()),
                   payload.size());
}

// Quantizes a finite float at 1e-6 precision (normalizing -0.0 -> +0.0) and
// fails closed on NaN, Inf, or out-of-range values (> 1e12).
inline bool appendQuantizedFloat(std::string &out, float v) {
  if (!std::isfinite(v)) return false;
  double dv = static_cast<double>(v);
  if (std::fabs(dv) > 1e12) return false;
  if (dv == 0.0) dv = 0.0;
  const std::int64_t q =
      static_cast<std::int64_t>(std::llround(dv * 1000000.0));
  out += std::to_string(q);
  out.push_back(';');
  return true;
}

struct RenderDecision {
  bool renderEffect;
  bool showDemoChart;
};

// Combines active license state with offline archival verification:
// - No active license (!licenseAllowed): denies effect processing (passthrough/neutral),
//   even if an archival proof is embedded.
// - Full/Beta (licenseAllowed && !licenseDemoChart): renders clean.
// - Demo with verified archival state (licenseAllowed && licenseDemoChart && archivalVerified):
//   renders clean without demo chart/watermark.
// - Unverified Demo: renders with demo chart/watermark.
inline RenderDecision resolveRenderDecision(bool licenseAllowed,
                                            bool licenseDemoChart,
                                            bool archivalVerified) {
  if (!licenseAllowed) {
    return RenderDecision{false, false};
  }
  if (!licenseDemoChart || archivalVerified) {
    return RenderDecision{true, false};
  }
  return RenderDecision{true, true};
}

} // namespace archival
} // namespace mc

#endif // MC_ARCHIVAL_H
