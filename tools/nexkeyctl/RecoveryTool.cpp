#include "RecoveryTool.h"

#include "Ed25519Sign.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

namespace nexkeyctl {
namespace {

constexpr std::size_t kEd25519SeedBytes = 32;
constexpr std::size_t kEd25519PublicKeyBytes = 32;
constexpr std::size_t kEd25519SignatureBytes = 64;
constexpr std::size_t kBase64UrlKeyChars = 43;
constexpr std::size_t kMachineBindingHexChars = 64;
constexpr std::size_t kMaxKeyIdLength = 64;
constexpr std::size_t kMaxSlugLength = 100;
constexpr std::size_t kMaxPayloadBytes = 4U * 1024U;
constexpr std::size_t kMaxEnvelopeBytes = 8U * 1024U;
constexpr std::size_t kMaxInputFileBytes = 64U * 1024U;
constexpr int64_t kMaxExactJsonInt = 0x7FFFFFFFFFFFLL;
constexpr int64_t kMaxOfflineGraceSeconds = 365LL * 24LL * 60LL * 60LL; // 31536000s

const char *const kRequestFormat = "nexkeyruntime-activation-request-v1";
const char *const kEnvelopeFormat = "nexkeyruntime-activation-v1";
const char *const kIssuer = "nexkeyruntime-sdkgateway";
const char *const kAudience = "nexkeyruntime";

struct BufferWipeGuard {
  void *ptr = nullptr;
  std::size_t size = 0;
  ~BufferWipeGuard() {
    if (ptr && size > 0) {
      secureWipeBuffer(ptr, size);
    }
  }
};

struct StringWipeGuard {
  std::string *str = nullptr;
  ~StringWipeGuard() {
    if (str) {
      secureWipeString(*str);
    }
  }
};

struct MapWipeGuard {
  std::map<std::string, std::string> *map = nullptr;
  ~MapWipeGuard() {
    if (map) {
      for (auto &kv : *map) {
        secureWipeString(kv.second);
      }
      map->clear();
    }
  }
};

// Fail-closed OS CSPRNG.
bool osRandomBytes(uint8_t *out, std::size_t size) {
  if (!out && size > 0) {
    return false;
  }
  if (size == 0) {
    return true;
  }
#if defined(_WIN32)
  std::size_t offset = 0;
  while (offset < size) {
    const std::size_t chunk = (std::min)<std::size_t>(
        size - offset,
        static_cast<std::size_t>((std::numeric_limits<ULONG>::max)()));
    if (BCryptGenRandom(nullptr, out + offset, static_cast<ULONG>(chunk),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
      secureWipeBuffer(out, size);
      return false;
    }
    offset += chunk;
  }
  return true;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
  arc4random_buf(out, size);
  return true;
#elif defined(__linux__)
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t n = ::getrandom(out + offset, size - offset, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      secureWipeBuffer(out, size);
      return false;
    }
    if (n == 0) {
      secureWipeBuffer(out, size);
      return false;
    }
    offset += static_cast<std::size_t>(n);
  }
  return true;
#else
  (void)out;
  (void)size;
  return false;
#endif
}

std::string base64UrlEncode(const uint8_t *data, std::size_t size) {
  static const char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  if (!data || size == 0) {
    return std::string();
  }
  std::string out;
  out.reserve(((size + 2) / 3) * 4);
  for (std::size_t i = 0; i < size; i += 3) {
    const uint32_t b0 = data[i];
    const bool has1 = (i + 1) < size;
    const bool has2 = (i + 2) < size;
    const uint32_t b1 = has1 ? data[i + 1] : 0U;
    const uint32_t b2 = has2 ? data[i + 2] : 0U;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;

    out.push_back(kAlphabet[(triple >> 18) & 0x3FU]);
    out.push_back(kAlphabet[(triple >> 12) & 0x3FU]);
    if (has1) {
      out.push_back(kAlphabet[(triple >> 6) & 0x3FU]);
    }
    if (has2) {
      out.push_back(kAlphabet[triple & 0x3FU]);
    }
  }
  return out;
}

int decodeBase64UrlChar(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '-') return 62;
  if (c == '_') return 63;
  return -1;
}

bool base64UrlDecode(const std::string &input, std::vector<uint8_t> &out) {
  out.clear();
  if (input.empty() || input.size() % 4 == 1) {
    return false;
  }

  out.reserve((input.size() * 3) / 4);
  uint32_t buffer = 0;
  int bitsInBuffer = 0;
  for (char c : input) {
    const int value = decodeBase64UrlChar(c);
    if (value < 0) {
      if (!out.empty()) {
        secureWipeBuffer(out.data(), out.size());
      }
      out.clear();
      return false;
    }
    buffer = (buffer << 6) | static_cast<uint32_t>(value);
    bitsInBuffer += 6;
    if (bitsInBuffer >= 8) {
      bitsInBuffer -= 8;
      out.push_back(static_cast<uint8_t>((buffer >> bitsInBuffer) & 0xFFU));
    }
  }

  const uint32_t leftoverMask = (1U << bitsInBuffer) - 1U;
  if (bitsInBuffer > 0 && (buffer & leftoverMask) != 0) {
    if (!out.empty()) {
      secureWipeBuffer(out.data(), out.size());
    }
    out.clear();
    return false;
  }
  return true;
}

bool isValidUtf8(const std::string &text) {
  std::size_t index = 0;
  while (index < text.size()) {
    const unsigned char first = static_cast<unsigned char>(text[index]);
    if (first <= 0x7FU) {
      ++index;
      continue;
    }
    std::size_t cont = 0;
    uint32_t cp = 0;
    uint32_t minCp = 0;
    if ((first & 0xE0U) == 0xC0U) {
      cont = 1;
      cp = first & 0x1FU;
      minCp = 0x80U;
    } else if ((first & 0xF0U) == 0xE0U) {
      cont = 2;
      cp = first & 0x0FU;
      minCp = 0x800U;
    } else if ((first & 0xF8U) == 0xF0U) {
      cont = 3;
      cp = first & 0x07U;
      minCp = 0x10000U;
    } else {
      return false;
    }
    if (index + cont >= text.size()) {
      return false;
    }
    for (std::size_t i = 1; i <= cont; ++i) {
      const unsigned char next = static_cast<unsigned char>(text[index + i]);
      if ((next & 0xC0U) != 0x80U) {
        return false;
      }
      cp = (cp << 6U) | (next & 0x3FU);
    }
    if (cp < minCp || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
      return false;
    }
    index += cont + 1;
  }
  return true;
}

void appendUtf8Codepoint(uint32_t cp, std::string &out) {
  if (cp <= 0x7FU) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFU) {
    out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0xFFFFU) {
    out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

// Minimal strict RFC 8259 JSON object parser extracting top-level string fields
// while validating and skipping non-string / nested JSON values.
class StrictObjectJsonParser {
public:
  explicit StrictObjectJsonParser(const std::string &text) : text_(text) {}

  bool parseTopLevelStrings(std::map<std::string, std::string> &outStrings,
                            std::string &error) {
    outStrings.clear();
    if (text_.size() > kMaxInputFileBytes) {
      error = "JSON exceeds maximum allowed byte limit";
      return false;
    }
    skipWs();
    if (pos_ >= text_.size() || text_[pos_] != '{') {
      error = "expected JSON object";
      return false;
    }
    ++pos_;
    skipWs();
    if (pos_ < text_.size() && text_[pos_] == '}') {
      ++pos_;
      skipWs();
      if (pos_ != text_.size()) {
        error = "unexpected trailing JSON content";
        return false;
      }
      return true;
    }

    std::set<std::string> seenKeys;
    for (;;) {
      skipWs();
      std::string key;
      StringWipeGuard keyGuard{&key};
      if (!parseString(key, error)) {
        return false;
      }
      if (!seenKeys.insert(key).second) {
        error = "duplicate JSON key: " + key;
        return false;
      }
      skipWs();
      if (pos_ >= text_.size() || text_[pos_] != ':') {
        error = "expected ':' after JSON key";
        return false;
      }
      ++pos_;
      skipWs();
      if (pos_ >= text_.size()) {
        error = "unexpected end of JSON";
        return false;
      }
      if (text_[pos_] == '"') {
        std::string val;
        StringWipeGuard valGuard{&val};
        if (!parseString(val, error)) {
          return false;
        }
        outStrings.emplace(std::move(key), std::move(val));
      } else {
        if (!skipValue(1, error)) {
          return false;
        }
      }
      skipWs();
      if (pos_ >= text_.size()) {
        error = "unterminated JSON object";
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == '}') {
        ++pos_;
        break;
      }
      error = "expected ',' or '}' in JSON object";
      return false;
    }

    skipWs();
    if (pos_ != text_.size()) {
      error = "unexpected trailing JSON content";
      return false;
    }
    return true;
  }

private:
  static constexpr std::size_t kMaxDepth = 16;
  static constexpr std::size_t kMaxNodes = 4096;

  void skipWs() {
    while (pos_ < text_.size()) {
      const char c = text_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool parseHex4(uint32_t &out) {
    if (pos_ + 4 > text_.size()) {
      return false;
    }
    uint32_t acc = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = text_[pos_ + i];
      uint32_t nibble = 0;
      if (c >= '0' && c <= '9') {
        nibble = static_cast<uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        nibble = static_cast<uint32_t>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        nibble = static_cast<uint32_t>(c - 'A' + 10);
      } else {
        return false;
      }
      acc = (acc << 4U) | nibble;
    }
    pos_ += 4;
    out = acc;
    return true;
  }

  bool parseString(std::string &out, std::string &error) {
    out.clear();
    // Pre-reserve above std::string SSO thresholds so parsed secrets (e.g. 43-char `d`)
    // reside on the heap and can be transferred/wiped without stack SSO leftovers.
    if (out.capacity() < 128) {
      out.reserve(128);
    }
    if (pos_ >= text_.size() || text_[pos_] != '"') {
      error = "expected JSON string";
      return false;
    }
    ++pos_;
    while (pos_ < text_.size()) {
      const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
      if (c == '"') {
        if (!isValidUtf8(out)) {
          secureWipeString(out);
          error = "invalid UTF-8 in JSON string";
          return false;
        }
        return true;
      }
      if (c < 0x20U) {
        secureWipeString(out);
        error = "unescaped control character in JSON string";
        return false;
      }
      if (c != '\\') {
        out.push_back(static_cast<char>(c));
        continue;
      }
      if (pos_ >= text_.size()) {
        secureWipeString(out);
        error = "unterminated escape in JSON string";
        return false;
      }
      const char esc = text_[pos_++];
      switch (esc) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          uint32_t code = 0;
          if (!parseHex4(code)) {
            secureWipeString(out);
            error = "invalid \\u escape in JSON string";
            return false;
          }
          if (code >= 0xD800U && code <= 0xDBFFU) {
            if (pos_ + 2 > text_.size() || text_[pos_] != '\\' ||
                text_[pos_ + 1] != 'u') {
              secureWipeString(out);
              error = "unpaired high surrogate in JSON string";
              return false;
            }
            pos_ += 2;
            uint32_t low = 0;
            if (!parseHex4(low) || low < 0xDC00U || low > 0xDFFFU) {
              secureWipeString(out);
              error = "invalid low surrogate in JSON string";
              return false;
            }
            code = 0x10000U + (((code - 0xD800U) << 10U) | (low - 0xDC00U));
          } else if (code >= 0xDC00U && code <= 0xDFFFU) {
            secureWipeString(out);
            error = "unexpected low surrogate in JSON string";
            return false;
          }
          appendUtf8Codepoint(code, out);
          break;
        }
        default:
          secureWipeString(out);
          error = "unsupported JSON escape sequence";
          return false;
      }
    }
    secureWipeString(out);
    error = "unterminated JSON string";
    return false;
  }

  bool consumeLiteral(const char *lit) {
    const std::size_t len = std::strlen(lit);
    if (pos_ + len > text_.size() || text_.compare(pos_, len, lit) != 0) {
      return false;
    }
    pos_ += len;
    return true;
  }

  bool skipNumber(std::string &error) {
    const std::size_t start = pos_;
    if (pos_ < text_.size() && text_[pos_] == '-') {
      ++pos_;
    }
    if (pos_ >= text_.size()) {
      error = "invalid JSON number";
      return false;
    }
    if (text_[pos_] == '0') {
      ++pos_;
    } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    } else {
      error = "invalid JSON number";
      return false;
    }
    if (pos_ < text_.size() && text_[pos_] == '.') {
      ++pos_;
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        error = "invalid JSON fraction";
        return false;
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    }
    if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
        ++pos_;
      }
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        error = "invalid JSON exponent";
        return false;
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    }
    return pos_ > start;
  }

  bool skipValue(std::size_t depth, std::string &error) {
    if (depth > kMaxDepth) {
      error = "JSON nesting exceeds limit";
      return false;
    }
    if (++nodes_ > kMaxNodes) {
      error = "JSON node count exceeds limit";
      return false;
    }
    if (pos_ >= text_.size()) {
      error = "unexpected end of JSON";
      return false;
    }
    const char c = text_[pos_];
    if (c == '"') {
      std::string dummy;
      StringWipeGuard dummyGuard{&dummy};
      return parseString(dummy, error);
    }
    if (c == 'n') {
      if (!consumeLiteral("null")) {
        error = "invalid null literal";
        return false;
      }
      return true;
    }
    if (c == 't') {
      if (!consumeLiteral("true")) {
        error = "invalid true literal";
        return false;
      }
      return true;
    }
    if (c == 'f') {
      if (!consumeLiteral("false")) {
        error = "invalid false literal";
        return false;
      }
      return true;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      return skipNumber(error);
    }
    if (c == '[') {
      ++pos_;
      skipWs();
      if (pos_ < text_.size() && text_[pos_] == ']') {
        ++pos_;
        return true;
      }
      for (;;) {
        skipWs();
        if (!skipValue(depth + 1, error)) {
          return false;
        }
        skipWs();
        if (pos_ >= text_.size()) {
          error = "unterminated JSON array";
          return false;
        }
        if (text_[pos_] == ',') {
          ++pos_;
          continue;
        }
        if (text_[pos_] == ']') {
          ++pos_;
          return true;
        }
        error = "expected ',' or ']' in JSON array";
        return false;
      }
    }
    if (c == '{') {
      ++pos_;
      skipWs();
      if (pos_ < text_.size() && text_[pos_] == '}') {
        ++pos_;
        return true;
      }
      std::set<std::string> keys;
      for (;;) {
        skipWs();
        std::string key;
        StringWipeGuard keyGuard{&key};
        if (!parseString(key, error)) {
          return false;
        }
        if (!keys.insert(key).second) {
          error = "duplicate JSON key";
          return false;
        }
        skipWs();
        if (pos_ >= text_.size() || text_[pos_] != ':') {
          error = "expected ':' in JSON object";
          return false;
        }
        ++pos_;
        skipWs();
        if (!skipValue(depth + 1, error)) {
          return false;
        }
        skipWs();
        if (pos_ >= text_.size()) {
          error = "unterminated JSON object";
          return false;
        }
        if (text_[pos_] == ',') {
          ++pos_;
          continue;
        }
        if (text_[pos_] == '}') {
          ++pos_;
          return true;
        }
        error = "expected ',' or '}' in JSON object";
        return false;
      }
    }
    error = "unexpected JSON token";
    return false;
  }

  const std::string &text_;
  std::size_t pos_ = 0;
  std::size_t nodes_ = 0;
};

std::filesystem::path utf8ToFsPath(const std::string &utf8) {
  return std::filesystem::u8path(utf8);
}

bool pathExists(const std::string &utf8Path) {
  std::error_code ec;
  const std::filesystem::file_status st =
      std::filesystem::symlink_status(utf8ToFsPath(utf8Path), ec);
  return !ec && std::filesystem::exists(st);
}

std::filesystem::path normalizeForComparison(const std::filesystem::path &p) {
  std::error_code ec;
  std::filesystem::path canonical = std::filesystem::weakly_canonical(p, ec);
  if (!ec) {
    return canonical.lexically_normal();
  }
  return p.lexically_normal();
}

bool pathsReferToSameFile(const std::string &a, const std::string &b) {
  if (a.empty() || b.empty()) {
    return false;
  }
  const std::filesystem::path pa = utf8ToFsPath(a);
  const std::filesystem::path pb = utf8ToFsPath(b);

  std::error_code ec;
  if (std::filesystem::equivalent(pa, pb, ec) && !ec) {
    return true;
  }
  return normalizeForComparison(pa) == normalizeForComparison(pb);
}

std::string toLowerHex(const uint8_t *data, std::size_t size) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(kHex[(data[i] >> 4) & 0x0FU]);
    out.push_back(kHex[data[i] & 0x0FU]);
  }
  return out;
}

#if defined(_WIN32)
bool utf8ToWide(const std::string &value, std::wstring &out) {
  if (value.empty()) {
    out.clear();
    return true;
  }
  const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                       value.c_str(), -1, nullptr, 0);
  if (size <= 0) return false;
  std::vector<wchar_t> buffer(static_cast<std::size_t>(size));
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.c_str(), -1,
                          buffer.data(), size) != size) {
    return false;
  }
  out.assign(buffer.data());
  return true;
}

bool buildOwnerOnlySecurityDescriptor(PSECURITY_DESCRIPTOR *outSd) {
  *outSd = nullptr;
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    return false;
  }
  DWORD needed = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
  if (needed == 0) {
    CloseHandle(token);
    return false;
  }
  std::vector<uint8_t> buf(needed);
  if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
    CloseHandle(token);
    return false;
  }
  CloseHandle(token);

  const TOKEN_USER *user = reinterpret_cast<const TOKEN_USER *>(buf.data());
  LPWSTR sidStr = nullptr;
  if (!ConvertSidToStringSidW(user->User.Sid, &sidStr) || !sidStr) {
    return false;
  }
  const std::wstring sddl = L"D:P(A;;FA;;;" + std::wstring(sidStr) + L")";
  LocalFree(sidStr);

  return ConvertStringSecurityDescriptorToSecurityDescriptorW(
             sddl.c_str(), SDDL_REVISION_1, outSd, nullptr) != FALSE;
}
#else
bool writeAllAndSync(int fd, const std::string &contents, const std::string &path,
                     std::string &error) {
  std::size_t written = 0;
  while (written < contents.size()) {
    const ssize_t n =
        ::write(fd, contents.data() + written, contents.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      error = "failed to write output file " + path + ": " + std::strerror(errno);
      return false;
    }
    written += static_cast<std::size_t>(n);
  }
  if (::fsync(fd) != 0) {
    error = "failed to flush output file " + path + ": " + std::strerror(errno);
    return false;
  }
  return true;
}

void syncParentDirectory(const std::string &path) {
  std::string parent = utf8ToFsPath(path).parent_path().string();
  if (parent.empty()) {
    parent = ".";
  }
  const int dirFd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY);
  if (dirFd >= 0) {
    if (::fsync(dirFd) != 0) {
      // Best effort: some virtual/network filesystems return EINVAL/EROFS.
    }
    ::close(dirFd);
  }
}
#endif

bool atomicWriteFileRestricted(const std::string &path,
                               const std::string &contents,
                               bool restricted0600,
                               bool allowOverwrite,
                               std::string &error) {
#if defined(_WIN32)
  uint8_t nonce[8] = {};
  if (!osRandomBytes(nonce, sizeof(nonce))) {
    error = "OS CSPRNG failed while generating temporary file name";
    return false;
  }
  const std::string tempPath = path + ".tmp." + toLowerHex(nonce, sizeof(nonce));
  std::wstring tempWide;
  std::wstring destWide;
  if (!utf8ToWide(tempPath, tempWide) || !utf8ToWide(path, destWide)) {
    error = "invalid UTF-8 output path: " + path;
    return false;
  }

  PSECURITY_DESCRIPTOR sd = nullptr;
  SECURITY_ATTRIBUTES sa{};
  LPSECURITY_ATTRIBUTES psa = nullptr;
  if (restricted0600) {
    if (!buildOwnerOnlySecurityDescriptor(&sd)) {
      error = "failed to construct owner-only ACL for recovery key";
      return false;
    }
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    psa = &sa;
  }

  const HANDLE h = CreateFileW(tempWide.c_str(), GENERIC_WRITE, 0, psa,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (sd) {
    LocalFree(sd);
  }
  if (h == INVALID_HANDLE_VALUE) {
    error = "failed to create temporary output file for " + path;
    return false;
  }

  bool ok = true;
  DWORD written = 0;
  if (!contents.empty()) {
    ok = WriteFile(h, contents.data(), static_cast<DWORD>(contents.size()),
                   &written, nullptr) &&
         written == contents.size();
  }
  if (ok && !FlushFileBuffers(h)) {
    ok = false;
  }
  CloseHandle(h);
  if (!ok) {
    DeleteFileW(tempWide.c_str());
    error = "failed to write output file " + path;
    return false;
  }

  const DWORD flags = allowOverwrite ? MOVEFILE_REPLACE_EXISTING : 0;
  if (!MoveFileExW(tempWide.c_str(), destWide.c_str(), flags)) {
    const DWORD err = GetLastError();
    DeleteFileW(tempWide.c_str());
    if (!allowOverwrite &&
        (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS)) {
      error = "output file already exists (pass --force to overwrite): " + path;
    } else {
      error = "failed to move temporary file to " + path;
    }
    return false;
  }
  return true;
#else
  uint8_t nonce[8] = {};
  if (!osRandomBytes(nonce, sizeof(nonce))) {
    error = "OS CSPRNG failed while generating temporary file name";
    return false;
  }
  const std::string tempPath = path + ".tmp." + toLowerHex(nonce, sizeof(nonce));
  const mode_t mode = restricted0600 ? static_cast<mode_t>(0600)
                                     : static_cast<mode_t>(0644);
  const int fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);
  if (fd < 0) {
    error = "failed to create output file " + path + ": " + std::strerror(errno);
    return false;
  }

  bool ok = writeAllAndSync(fd, contents, path, error);
  if (::close(fd) != 0 && ok) {
    ok = false;
    error = "failed to close output file " + path + ": " + std::strerror(errno);
  }
  if (!ok) {
    ::unlink(tempPath.c_str());
    return false;
  }

  if (allowOverwrite) {
    if (::rename(tempPath.c_str(), path.c_str()) != 0) {
      error = "failed to move temporary file to " + path + ": " +
              std::strerror(errno);
      ::unlink(tempPath.c_str());
      return false;
    }
  } else {
    // Atomic link avoids TOCTOU overwrite between existence check and rename.
    if (::link(tempPath.c_str(), path.c_str()) == 0) {
      ::unlink(tempPath.c_str());
    } else {
      const int linkErr = errno;
      ::unlink(tempPath.c_str());
      if (linkErr == EEXIST) {
        error = "output file already exists (pass --force to overwrite): " +
                path;
        return false;
      }
      if (linkErr == ENOTSUP || linkErr == EPERM) {
        // Fallback for filesystems without hard links (e.g., exFAT/FAT32 USB):
        // O_CREAT | O_EXCL still guarantees atomic non-overwrite at creation.
        const int directFd =
            ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);
        if (directFd < 0) {
          if (errno == EEXIST) {
            error = "output file already exists (pass --force to overwrite): " +
                    path;
          } else {
            error = "failed to create output file " + path + ": " +
                    std::strerror(errno);
          }
          return false;
        }
        const bool directOk = writeAllAndSync(directFd, contents, path, error);
        if (::close(directFd) != 0 && directOk) {
          error = "failed to close output file " + path + ": " +
                  std::strerror(errno);
          ::unlink(path.c_str());
          return false;
        }
        if (!directOk) {
          ::unlink(path.c_str());
          return false;
        }
      } else {
        error = "failed to link output file " + path + ": " +
                std::strerror(linkErr);
        return false;
      }
    }
  }

  syncParentDirectory(path);
  return true;
#endif
}

bool readFileUtf8(const std::string &path, std::size_t maxBytes,
                  std::string &out, std::string &error) {
#if defined(_WIN32)
  std::wstring widePath;
  if (!utf8ToWide(path, widePath)) {
    error = "invalid UTF-8 file path: " + path;
    return false;
  }
  const HANDLE h = CreateFileW(widePath.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    error = "could not open file: " + path;
    return false;
  }
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 ||
      static_cast<unsigned long long>(size.QuadPart) > maxBytes) {
    CloseHandle(h);
    error = "file exceeds maximum allowed size or cannot be sized: " + path;
    return false;
  }
  std::string buffer(static_cast<std::size_t>(size.QuadPart), '\0');
  DWORD readBytes = 0;
  if (!buffer.empty()) {
    if (!ReadFile(h, &buffer[0], static_cast<DWORD>(buffer.size()), &readBytes,
                  nullptr) ||
        readBytes != buffer.size()) {
      secureWipeString(buffer);
      CloseHandle(h);
      error = "could not read file: " + path;
      return false;
    }
  }
  CloseHandle(h);
  out = std::move(buffer);
  return true;
#else
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    error = "could not open file " + path + ": " + std::strerror(errno);
    return false;
  }

  std::string buffer;
  buffer.resize(maxBytes);
  std::size_t total = 0;
  bool tooLarge = false;
  bool ioError = false;
  int savedErrno = 0;

  for (;;) {
    const ssize_t n = ::read(fd, &buffer[total], buffer.size() - total);
    if (n < 0) {
      if (errno == EINTR) continue;
      ioError = true;
      savedErrno = errno;
      break;
    }
    if (n == 0) break;
    total += static_cast<std::size_t>(n);
    if (total == buffer.size()) {
      char probe = 0;
      const ssize_t p = ::read(fd, &probe, 1);
      if (p < 0 && errno != EINTR) {
        ioError = true;
        savedErrno = errno;
      } else if (p > 0) {
        tooLarge = true;
      }
      break;
    }
  }
  ::close(fd);

  if (ioError) {
    secureWipeString(buffer);
    error = "could not read file " + path + ": " + std::strerror(savedErrno);
    return false;
  }
  if (tooLarge) {
    secureWipeString(buffer);
    error = "file exceeds maximum allowed size: " + path;
    return false;
  }
  buffer.resize(total);
  out = std::move(buffer);
  return true;
#endif
}

bool generateUuidV4(std::string &out) {
  uint8_t bytes[16] = {};
  if (!osRandomBytes(bytes, sizeof(bytes))) {
    return false;
  }
  bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0FU) | 0x40U);
  bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3FU) | 0x80U);

  char buf[37] = {};
  std::snprintf(
      buf, sizeof(buf),
      "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6],
      bytes[7], bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13],
      bytes[14], bytes[15]);
  out.assign(buf, 36);
  return true;
}

std::string jsonEscapeString(const std::string &input) {
  std::string out;
  out.reserve(input.size() + 2);
  out.push_back('"');
  for (unsigned char c : input) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20U) {
          char hex[7] = {};
          std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned int>(c));
          out += hex;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

bool isValidEdition(const std::string &edition) {
  return edition == "full" || edition == "demo" || edition == "trial" ||
         edition == "beta";
}

bool isValidKeyId(const std::string &keyId) {
  if (keyId.empty() || keyId.size() > kMaxKeyIdLength) {
    return false;
  }
  return std::all_of(keyId.begin(), keyId.end(), [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
  });
}

bool isSlug(const std::string &value, std::size_t maxLength) {
  if (value.empty() || value.size() > maxLength ||
      !((value.front() >= 'a' && value.front() <= 'z') ||
        (value.front() >= '0' && value.front() <= '9'))) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
           c == ':';
  });
}

bool isValidHex64(const std::string &value) {
  if (value.size() != kMachineBindingHexChars) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
  });
}

std::string toLowerAscii(std::string value) {
  for (char &c : value) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return value;
}

const std::string *optionalStringField(
    const std::map<std::string, std::string> &obj, const char *key) {
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &it->second;
}

bool constantTimeEqual32(const uint8_t a[32], const uint8_t b[32]) {
  uint8_t diff = 0;
  for (std::size_t i = 0; i < 32; ++i) {
    diff |= static_cast<uint8_t>(a[i] ^ b[i]);
  }
  return diff == 0;
}

int64_t currentUnixSeconds() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(now).count());
}

} // namespace

bool parseStrictPositiveInt64(const std::string &text, int64_t &out) {
  if (text.empty()) {
    return false;
  }
  int64_t acc = 0;
  for (unsigned char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
    const int64_t digit = static_cast<int64_t>(c - '0');
    if (acc > (std::numeric_limits<int64_t>::max() - digit) / 10) {
      return false;
    }
    acc = acc * 10 + digit;
  }
  if (acc <= 0) {
    return false;
  }
  out = acc;
  return true;
}

RecoveryKeygenResult runRecoveryKeygen(const RecoveryKeygenOptions &opts) {
  RecoveryKeygenResult result;
  if (opts.outPath.empty()) {
    result.error = "--out path is required";
    return result;
  }
  if (!opts.force && pathExists(opts.outPath)) {
    result.error = "output file already exists (pass --force to overwrite): " +
                   opts.outPath;
    return result;
  }

  uint8_t seed[kEd25519SeedBytes] = {};
  BufferWipeGuard seedGuard{seed, sizeof(seed)};
  if (!osRandomBytes(seed, sizeof(seed))) {
    result.error = "OS CSPRNG failed while generating Ed25519 seed";
    return result;
  }

  uint8_t pub[kEd25519PublicKeyBytes] = {};
  if (!ed25519DerivePublicKey(seed, pub)) {
    result.error = "failed to derive Ed25519 public key";
    return result;
  }

  const std::string x = base64UrlEncode(pub, sizeof(pub));
  std::string d = base64UrlEncode(seed, sizeof(seed));
  StringWipeGuard dGuard{&d};

  if (x.size() != kBase64UrlKeyChars || d.size() != kBase64UrlKeyChars) {
    result.error = "internal error: invalid base64url key length";
    return result;
  }

  // Append directly into pre-reserved buffer so no heap temporary holds `d`.
  std::string jwkJson;
  StringWipeGuard jwkGuard{&jwkJson};
  jwkJson.reserve(256);
  jwkJson += "{\n  \"kty\": \"OKP\",\n  \"crv\": \"Ed25519\",\n  \"x\": \"";
  jwkJson += x;
  jwkJson += "\",\n  \"d\": \"";
  jwkJson += d;
  jwkJson += "\"\n}\n";

  std::string writeError;
  if (!atomicWriteFileRestricted(opts.outPath, jwkJson, true, opts.force,
                                 writeError)) {
    result.error = writeError;
    return result;
  }

  result.ok = true;
  result.publicKeyX = x;
  return result;
}

RecoveryIssueResult runRecoveryIssue(const RecoveryIssueOptions &opts) {
  RecoveryIssueResult result;
  if (opts.reqPath.empty() || opts.keyPath.empty() || opts.edition.empty() ||
      opts.outPath.empty()) {
    result.error = "--req, --key, --edition, and --out are all required";
    return result;
  }

  if (pathsReferToSameFile(opts.outPath, opts.keyPath)) {
    result.error = "refusing to overwrite --key file with --out: " + opts.outPath;
    return result;
  }
  if (pathsReferToSameFile(opts.outPath, opts.reqPath)) {
    result.error = "refusing to overwrite --req file with --out: " + opts.outPath;
    return result;
  }

  if (!isValidEdition(opts.edition)) {
    result.error =
        "invalid --edition \"" + opts.edition + "\" (must be full, demo, trial, or beta)";
    return result;
  }

  const int64_t issuedAt =
      opts.nowOverride > 0 ? opts.nowOverride : currentUnixSeconds();
  if (issuedAt <= 0 || issuedAt > kMaxExactJsonInt - kMaxOfflineGraceSeconds) {
    result.error = "system clock outside valid certificate timestamp bounds";
    return result;
  }
  int64_t expiresAt = 0;
  if (opts.hasExpiresAt) {
    if (opts.expiresAt <= issuedAt) {
      result.error = "--expires-at must be strictly in the future (unix seconds > now)";
      return result;
    }
    if (opts.expiresAt > kMaxExactJsonInt) {
      result.error = "--expires-at exceeds maximum supported JSON integer timestamp";
      return result;
    }
    expiresAt = opts.expiresAt;
  }

  std::string reqText;
  std::string ioErr;
  if (!readFileUtf8(opts.reqPath, kMaxInputFileBytes, reqText, ioErr)) {
    result.error = "could not read activation request: " + ioErr;
    return result;
  }
  std::map<std::string, std::string> reqStrings;
  std::string parseErr;
  if (!StrictObjectJsonParser(reqText).parseTopLevelStrings(reqStrings, parseErr)) {
    result.error = "activation request at " + opts.reqPath + " is not valid JSON";
    return result;
  }

  const std::string *format = optionalStringField(reqStrings, "format");
  if (!format || *format != kRequestFormat) {
    result.error = "unrecognized request format in " + opts.reqPath +
                   " (expected " + kRequestFormat + ")";
    return result;
  }
  const std::string *tenantId = optionalStringField(reqStrings, "tenantId");
  const std::string *machineBindingRaw =
      optionalStringField(reqStrings, "machineBinding");
  const std::string *entitlement = optionalStringField(reqStrings, "entitlement");
  if (!tenantId || tenantId->empty() || !machineBindingRaw ||
      machineBindingRaw->empty() || !entitlement || entitlement->empty()) {
    result.error = opts.reqPath +
                   " is missing required tenantId, machineBinding, or entitlement";
    return result;
  }
  if (!isSlug(*tenantId, kMaxSlugLength)) {
    result.error = opts.reqPath +
                   " has invalid tenantId (must match ^[a-z0-9][a-z0-9-:]{0,99}$)";
    return result;
  }
  if (!isSlug(*entitlement, kMaxSlugLength)) {
    result.error = opts.reqPath +
                   " has invalid entitlement (must match ^[a-z0-9][a-z0-9-:]{0,99}$)";
    return result;
  }
  if (!isValidHex64(*machineBindingRaw)) {
    result.error = opts.reqPath +
                   " has invalid machineBinding (expected 64 hex characters)";
    return result;
  }
  const std::string machineBinding = toLowerAscii(*machineBindingRaw);

  if (!opts.expectedTenant.empty() && opts.expectedTenant != *tenantId) {
    result.error = "--tenant \"" + opts.expectedTenant +
                   "\" does not match request tenantId \"" + *tenantId + "\"";
    return result;
  }

  const std::string keyId =
      opts.keyId.empty() ? (*tenantId + "-recovery-1") : opts.keyId;
  if (!isValidKeyId(keyId)) {
    result.error = "invalid keyId \"" + keyId +
                   "\" (must match ^[a-z0-9-]{1,64}$)";
    return result;
  }

  uint8_t seed[kEd25519SeedBytes] = {};
  BufferWipeGuard seedGuard{seed, sizeof(seed)};
  uint8_t derivedPub[kEd25519PublicKeyBytes] = {};
  {
    std::string rawKeyText;
    StringWipeGuard rawKeyGuard{&rawKeyText};
    if (!readFileUtf8(opts.keyPath, kMaxInputFileBytes, rawKeyText, ioErr)) {
      result.error = "could not read recovery key: " + ioErr;
      return result;
    }

    std::map<std::string, std::string> jwkStrings;
    MapWipeGuard jwkMapGuard{&jwkStrings};
    if (!StrictObjectJsonParser(rawKeyText).parseTopLevelStrings(jwkStrings, parseErr)) {
      result.error = "recovery key at " + opts.keyPath + " is not valid JSON";
      return result;
    }

    const std::string *kty = optionalStringField(jwkStrings, "kty");
    const std::string *crv = optionalStringField(jwkStrings, "crv");
    const std::string *xVal = optionalStringField(jwkStrings, "x");
    const std::string *dVal = optionalStringField(jwkStrings, "d");
    if (!kty || *kty != "OKP" || !crv || *crv != "Ed25519") {
      result.error = opts.keyPath +
                     " is not an Ed25519 OKP JWK (expected kty=\"OKP\", crv=\"Ed25519\")";
      return result;
    }
    if (!dVal || dVal->empty()) {
      result.error = opts.keyPath +
                     " is missing private component \"d\" (looks like a public-only key)";
      return result;
    }
    if (!xVal || xVal->size() != kBase64UrlKeyChars) {
      result.error = opts.keyPath +
                     " must carry a 43-char unpadded base64url public key \"x\"";
      return result;
    }
    if (dVal->size() != kBase64UrlKeyChars) {
      result.error = opts.keyPath +
                     " must carry a 43-char unpadded base64url private key \"d\"";
      return result;
    }

    std::vector<uint8_t> xBytes;
    if (!base64UrlDecode(*xVal, xBytes) ||
        xBytes.size() != kEd25519PublicKeyBytes) {
      result.error = opts.keyPath + " has invalid base64url public key \"x\"";
      return result;
    }

    std::vector<uint8_t> dBytes;
    const bool decodedD = base64UrlDecode(*dVal, dBytes);
    BufferWipeGuard dBytesGuard{dBytes.data(), dBytes.size()};
    if (!decodedD || dBytes.size() != kEd25519SeedBytes) {
      result.error = opts.keyPath + " has invalid base64url private key \"d\"";
      return result;
    }
    std::memcpy(seed, dBytes.data(), kEd25519SeedBytes);

    if (!ed25519DerivePublicKey(seed, derivedPub)) {
      result.error = "failed to derive public key from \"d\" in " + opts.keyPath;
      return result;
    }
    if (!constantTimeEqual32(derivedPub, xBytes.data())) {
      result.error = "recovery key JWK is inconsistent: public key \"x\" does "
                     "not match private key \"d\"";
      return result;
    }
  }

  std::string activationUuid;
  std::string certificateId;
  if (!generateUuidV4(activationUuid) || !generateUuidV4(certificateId)) {
    result.error = "OS CSPRNG failed while generating certificate UUIDs";
    return result;
  }
  const std::string activationId = "recovery-" + activationUuid;
  const int64_t notBefore = issuedAt;
  const int64_t syncAfter = issuedAt + kMaxOfflineGraceSeconds;
  const int64_t offlineValidUntil = issuedAt + kMaxOfflineGraceSeconds;
  constexpr int64_t kRecoveryPolicyRevision = 1;

  // Canonical JSON (RFC 8785) with keys in exact ASCII lexicographical order:
  // activationId, audience, certificateId, edition, entitlement, expiresAt,
  // formatVersion, issuedAt, issuer, machineBinding, notBefore,
  // offlineValidUntil, policyRevision, status, syncAfter, tenantId, type.
  std::string canonical;
  canonical.reserve(512);
  canonical += "{";
  canonical += "\"activationId\":" + jsonEscapeString(activationId) + ",";
  canonical += "\"audience\":" + jsonEscapeString(kAudience) + ",";
  canonical += "\"certificateId\":" + jsonEscapeString(certificateId) + ",";
  canonical += "\"edition\":" + jsonEscapeString(opts.edition) + ",";
  canonical += "\"entitlement\":" + jsonEscapeString(*entitlement) + ",";
  canonical += "\"expiresAt\":" + std::to_string(expiresAt) + ",";
  canonical += "\"formatVersion\":1,";
  canonical += "\"issuedAt\":" + std::to_string(issuedAt) + ",";
  canonical += "\"issuer\":" + jsonEscapeString(kIssuer) + ",";
  canonical += "\"machineBinding\":" + jsonEscapeString(machineBinding) + ",";
  canonical += "\"notBefore\":" + std::to_string(notBefore) + ",";
  canonical += "\"offlineValidUntil\":" + std::to_string(offlineValidUntil) + ",";
  canonical += "\"policyRevision\":" + std::to_string(kRecoveryPolicyRevision) + ",";
  canonical += "\"status\":\"active\",";
  canonical += "\"syncAfter\":" + std::to_string(syncAfter) + ",";
  canonical += "\"tenantId\":" + jsonEscapeString(*tenantId) + ",";
  canonical += "\"type\":\"activation\"";
  canonical += "}";

  if (canonical.size() > kMaxPayloadBytes) {
    result.error = "canonical certificate payload exceeds 4096-byte SDK limit";
    return result;
  }

  uint8_t signature[kEd25519SignatureBytes] = {};
  if (!ed25519Sign(
          signature, seed, reinterpret_cast<const uint8_t *>(canonical.data()),
          canonical.size())) {
    result.error = "Ed25519 signing failed";
    return result;
  }

  const std::string payloadB64 = base64UrlEncode(
      reinterpret_cast<const uint8_t *>(canonical.data()), canonical.size());
  const std::string sigB64 = base64UrlEncode(signature, sizeof(signature));

  std::vector<uint8_t> decodedPayload;
  std::vector<uint8_t> decodedSig;
  if (!base64UrlDecode(payloadB64, decodedPayload) ||
      decodedPayload.size() != canonical.size() ||
      std::memcmp(decodedPayload.data(), canonical.data(), canonical.size()) != 0 ||
      !base64UrlDecode(sigB64, decodedSig) ||
      decodedSig.size() != sizeof(signature) ||
      !ed25519Verify(decodedSig.data(), derivedPub, decodedPayload.data(),
                     decodedPayload.size())) {
    result.error = "internal certificate self-check failed";
    return result;
  }

  std::string envelopeJson;
  envelopeJson.reserve(payloadB64.size() + sigB64.size() + 128);
  envelopeJson += "{";
  envelopeJson += "\"format\":" + jsonEscapeString(kEnvelopeFormat) + ",";
  envelopeJson += "\"keyId\":" + jsonEscapeString(keyId) + ",";
  envelopeJson += "\"payload\":" + jsonEscapeString(payloadB64) + ",";
  envelopeJson += "\"signature\":" + jsonEscapeString(sigB64);
  envelopeJson += "}";

  if (envelopeJson.size() > kMaxEnvelopeBytes) {
    result.error = "certificate envelope exceeds 8192-byte SDK limit";
    return result;
  }

  std::string writeErr;
  if (!atomicWriteFileRestricted(opts.outPath, envelopeJson, false, true,
                                 writeErr)) {
    result.error = writeErr;
    return result;
  }

  if (!opts.hasExpiresAt) {
    result.warning =
        "WARNING: --expires-at omitted; issued a perpetual recovery certificate "
        "(expiresAt=0) with no expiration date that cannot be revoked after delivery.";
  }

  result.ok = true;
  result.tenantId = *tenantId;
  result.keyId = keyId;
  result.activationId = activationId;
  result.certificateId = certificateId;
  result.edition = opts.edition;
  result.entitlement = *entitlement;
  result.issuedAt = issuedAt;
  result.expiresAt = expiresAt;
  result.offlineValidUntil = offlineValidUntil;
  result.canonicalPayload = std::move(canonical);
  return result;
}

} // namespace nexkeyctl
