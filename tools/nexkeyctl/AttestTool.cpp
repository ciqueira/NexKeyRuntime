#include "AttestTool.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <vector>

namespace nexkeyctl {
namespace {

constexpr std::size_t kMaxProofChars = 2048U;
constexpr std::size_t kMaxPayloadBytes = 1024U;
constexpr std::size_t kEd25519SigBytes = 64U;
constexpr std::int64_t kMax47BitInt = (1LL << 47) - 1LL;
constexpr std::int64_t kMaxRecipeVersion = 4294967295LL;

int b64UrlCharValue(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '-') return 62;
  if (c == '_') return 63;
  return -1;
}

bool decodeBase64UrlStrict(const std::string &in, std::vector<std::uint8_t> &out) {
  out.clear();
  if (in.empty()) return false;
  const std::size_t rem = in.size() % 4U;
  if (rem == 1U) return false;

  std::size_t i = 0;
  while (i + 4U <= in.size()) {
    const int a = b64UrlCharValue(static_cast<unsigned char>(in[i]));
    const int b = b64UrlCharValue(static_cast<unsigned char>(in[i + 1]));
    const int c = b64UrlCharValue(static_cast<unsigned char>(in[i + 2]));
    const int d = b64UrlCharValue(static_cast<unsigned char>(in[i + 3]));
    if (a < 0 || b < 0 || c < 0 || d < 0) return false;
    const std::uint32_t triple =
        (static_cast<std::uint32_t>(a) << 18) |
        (static_cast<std::uint32_t>(b) << 12) |
        (static_cast<std::uint32_t>(c) << 6) |
        static_cast<std::uint32_t>(d);
    out.push_back(static_cast<std::uint8_t>((triple >> 16) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((triple >> 8) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(triple & 0xFFU));
    i += 4U;
  }

  if (rem == 2U) {
    const int a = b64UrlCharValue(static_cast<unsigned char>(in[i]));
    const int b = b64UrlCharValue(static_cast<unsigned char>(in[i + 1]));
    if (a < 0 || b < 0 || (b & 0x0F) != 0) return false;
    out.push_back(static_cast<std::uint8_t>((a << 2) | (b >> 4)));
  } else if (rem == 3U) {
    const int a = b64UrlCharValue(static_cast<unsigned char>(in[i]));
    const int b = b64UrlCharValue(static_cast<unsigned char>(in[i + 1]));
    const int c = b64UrlCharValue(static_cast<unsigned char>(in[i + 2]));
    if (a < 0 || b < 0 || c < 0 || (c & 0x03) != 0) return false;
    out.push_back(static_cast<std::uint8_t>((a << 2) | (b >> 4)));
    out.push_back(static_cast<std::uint8_t>(((b & 0x0F) << 4) | (c >> 2)));
  }
  return true;
}

void skipWs(const std::string &s, std::size_t &pos) {
  while (pos < s.size() &&
         (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
    ++pos;
  }
}

bool parseJsonString(const std::string &s, std::size_t &pos, std::string &out) {
  out.clear();
  if (pos >= s.size() || s[pos] != '"') return false;
  ++pos;
  while (pos < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[pos++]);
    if (c == '"') return true;
    if (c < 0x20U) return false;
    if (c == '\\') {
      if (pos >= s.size()) return false;
      const char esc = s[pos++];
      switch (esc) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        default: return false;
      }
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return false;
}

bool parseJsonInt64(const std::string &s, std::size_t &pos, std::int64_t &out) {
  if (pos >= s.size()) return false;
  std::size_t start = pos;
  if (s[pos] == '0') {
    ++pos;
    if (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
      return false;
    }
  } else if (s[pos] >= '1' && s[pos] <= '9') {
    while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
      ++pos;
    }
  } else {
    return false;
  }
  if (pos < s.size() &&
      (s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E')) {
    return false;
  }
  const std::string numStr = s.substr(start, pos - start);
  char *endPtr = nullptr;
  const long long parsed = std::strtoll(numStr.c_str(), &endPtr, 10);
  if (!endPtr || *endPtr != '\0') return false;
  out = static_cast<std::int64_t>(parsed);
  return true;
}

struct FlatPayloadMap {
  std::map<std::string, std::string> strings;
  std::map<std::string, std::int64_t> ints;
};

bool parseFlatJsonObject(const std::string &s, FlatPayloadMap &out) {
  std::size_t pos = 0;
  skipWs(s, pos);
  if (pos >= s.size() || s[pos] != '{') return false;
  ++pos;
  skipWs(s, pos);
  if (pos < s.size() && s[pos] == '}') {
    ++pos;
    skipWs(s, pos);
    return pos == s.size();
  }
  for (;;) {
    skipWs(s, pos);
    std::string key;
    if (!parseJsonString(s, pos, key)) return false;
    if (out.strings.count(key) || out.ints.count(key)) return false;
    skipWs(s, pos);
    if (pos >= s.size() || s[pos] != ':') return false;
    ++pos;
    skipWs(s, pos);
    if (pos >= s.size()) return false;
    if (s[pos] == '"') {
      std::string val;
      if (!parseJsonString(s, pos, val)) return false;
      out.strings[key] = std::move(val);
    } else {
      std::int64_t val = 0;
      if (!parseJsonInt64(s, pos, val)) return false;
      out.ints[key] = val;
    }
    skipWs(s, pos);
    if (pos >= s.size()) return false;
    if (s[pos] == '}') {
      ++pos;
      skipWs(s, pos);
      return pos == s.size();
    }
    if (s[pos] != ',') return false;
    ++pos;
  }
}

bool isValidDigestHex(const std::string &s) {
  if (s.size() != 64U) return false;
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool isValidKeyId(const std::string &s) {
  if (s.empty() || s.size() > 64U) return false;
  for (char c : s) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
      return false;
    }
  }
  return true;
}

std::string formatIso8601Utc(std::int64_t unixSec) {
  std::time_t tt = static_cast<std::time_t>(unixSec);
  std::tm utc{};
#if defined(_WIN32)
  if (gmtime_s(&utc, &tt) != 0) return "(invalid time)";
#else
  if (!gmtime_r(&tt, &utc)) return "(invalid time)";
#endif
  char buf[32];
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
    return "(invalid time)";
  }
  return std::string(buf);
}

} // namespace

AttestInspectResult inspectAttestProof(const std::string &proof) {
  AttestInspectResult res;
  if (proof.empty() || proof.size() > kMaxProofChars) {
    res.error = "proof is empty or exceeds size limit";
    return res;
  }
  if (proof.compare(0, 5, "mcn1.") != 0) {
    res.error = "proof must begin with 'mcn1.'";
    return res;
  }
  const std::size_t secondDot = proof.find('.', 5);
  if (secondDot == std::string::npos ||
      proof.find('.', secondDot + 1) != std::string::npos) {
    res.error = "proof must contain exactly 3 dot-separated segments";
    return res;
  }

  std::vector<std::uint8_t> payloadBytes;
  std::vector<std::uint8_t> sigBytes;
  if (!decodeBase64UrlStrict(proof.substr(5, secondDot - 5), payloadBytes) ||
      !decodeBase64UrlStrict(proof.substr(secondDot + 1), sigBytes)) {
    res.error = "invalid unpadded base64url encoding in proof";
    return res;
  }
  if (payloadBytes.empty() || payloadBytes.size() > kMaxPayloadBytes ||
      sigBytes.size() != kEd25519SigBytes) {
    res.error = "invalid payload or signature byte length";
    return res;
  }

  const std::string payloadStr(
      reinterpret_cast<const char *>(payloadBytes.data()), payloadBytes.size());
  FlatPayloadMap map;
  if (!parseFlatJsonObject(payloadStr, map)) {
    res.error = "payload is not a valid flat JSON object";
    return res;
  }

  if (map.strings.size() + map.ints.size() != 6U ||
      !map.strings.count("d") || !map.strings.count("f") ||
      !map.strings.count("k") || !map.strings.count("t") ||
      !map.ints.count("i") || !map.ints.count("r")) {
    res.error = "payload contains missing or unsupported fields";
    return res;
  }

  const std::string &format = map.strings["f"];
  const std::string &digest = map.strings["d"];
  const std::string &tenantId = map.strings["t"];
  const std::string &keyId = map.strings["k"];
  const std::int64_t issuedAt = map.ints["i"];
  const std::int64_t recipeVersion = map.ints["r"];

  if (format != "mcnexus-attestation-v1") {
    res.error = "unexpected format claim";
    return res;
  }
  if (!isValidDigestHex(digest)) {
    res.error = "invalid 64-hex digest claim";
    return res;
  }
  if (tenantId.empty() || tenantId.size() > 100U) {
    res.error = "invalid tenantId claim";
    return res;
  }
  if (!isValidKeyId(keyId)) {
    res.error = "invalid keyId claim";
    return res;
  }
  if (issuedAt < 0 || issuedAt > kMax47BitInt ||
      recipeVersion < 1 || recipeVersion > kMaxRecipeVersion) {
    res.error = "issuedAt or recipeVersion out of range";
    return res;
  }

  res.ok = true;
  res.format = format;
  res.tenantId = tenantId;
  res.keyId = keyId;
  res.digest = digest;
  res.recipeVersion = static_cast<std::uint32_t>(recipeVersion);
  res.issuedAt = issuedAt;
  return res;
}

int runAttestInspectCli(const char *proof) {
  if (!proof || proof[0] == '\0') {
    std::fprintf(stderr, "nexkeyctl: --attest-inspect requires --proof=STRING\n");
    return 2;
  }
  const AttestInspectResult inspected = inspectAttestProof(proof);
  if (!inspected.ok) {
    std::fprintf(stderr, "nexkeyctl: invalid attestation proof: %s\n",
                 inspected.error.c_str());
    return 1;
  }
  std::printf("format         : %s\n", inspected.format.c_str());
  std::printf("tenantId       : %s\n", inspected.tenantId.c_str());
  std::printf("keyId          : %s\n", inspected.keyId.c_str());
  std::printf("digest         : %s\n", inspected.digest.c_str());
  std::printf("recipeVersion  : %u\n", inspected.recipeVersion);
  std::printf("issuedAt       : %lld (%s)\n",
              static_cast<long long>(inspected.issuedAt),
              formatIso8601Utc(inspected.issuedAt).c_str());
  return 0;
}

int runAttestVerifyCli(const char *digestHex,
                       const char *proof,
                       const char *tenantId,
                       const char *tenantSource,
                       const std::string &productDataBlob,
                       const char *(*resultNameFn)(NexKeyRuntimeResult)) {
  if (!digestHex || digestHex[0] == '\0' || !proof || proof[0] == '\0') {
    std::fprintf(stderr,
                 "nexkeyctl: --attest-verify requires --digest=HEX and --proof=STRING\n");
    return 2;
  }

  NexKeyRuntimeLicenseHandle *handle = nexkeyruntime_license_create();
  if (!handle) {
    std::fprintf(stderr, "nexkeyctl: could not create a license handle\n");
    return 1;
  }

  NexKeyRuntimeResult step =
      nexkeyruntime_license_set_product_data(handle, productDataBlob.c_str());
  if (step != NEXKEYRUNTIME_OK) {
    std::fprintf(stderr, "nexkeyctl: set_product_data failed (%s)\n",
                 resultNameFn(step));
    nexkeyruntime_license_destroy(handle);
    return 1;
  }

  step = nexkeyruntime_license_set_tenant_id(handle, tenantId);
  if (step != NEXKEYRUNTIME_OK) {
    std::fprintf(stderr, "nexkeyctl: set_tenant_id failed (%s)\n",
                 resultNameFn(step));
    nexkeyruntime_license_destroy(handle);
    return 1;
  }

  const NexKeyRuntimeResult verified =
      nexkeyruntime_attest_verify(handle, digestHex, proof);
  nexkeyruntime_license_destroy(handle);

  std::printf("tenant         : %s  (%s)\n", tenantId, tenantSource);
  std::printf("digest         : %s\n", digestHex);
  std::printf("verify         : %s\n", resultNameFn(verified));
  return verified == NEXKEYRUNTIME_OK ? 0 : 1;
}

} // namespace nexkeyctl
