#ifndef NEXKEYCTL_RECOVERY_TOOL_H
#define NEXKEYCTL_RECOVERY_TOOL_H

#include <cstdint>
#include <string>

namespace nexkeyctl {

struct RecoveryKeygenOptions {
  std::string outPath;
  bool force = false;
};

struct RecoveryKeygenResult {
  bool ok = false;
  std::string publicKeyX; // 43-char unpadded base64url
  std::string error;
};

struct RecoveryIssueOptions {
  std::string reqPath;
  std::string keyPath;
  std::string edition;
  std::string outPath;
  std::string keyId;          // Optional; defaults to "<tenantId>-recovery-1"
  std::string expectedTenant; // Optional --tenant; if non-empty must match req.tenantId
  bool hasExpiresAt = false;
  int64_t expiresAt = 0;      // Unix seconds when hasExpiresAt == true
  int64_t nowOverride = 0;    // 0 = system clock; >0 for deterministic tests
};

struct RecoveryIssueResult {
  bool ok = false;
  std::string tenantId;
  std::string keyId;
  std::string activationId;
  std::string certificateId;
  std::string edition;
  std::string entitlement;
  int64_t issuedAt = 0;
  int64_t expiresAt = 0;
  int64_t offlineValidUntil = 0;
  std::string canonicalPayload;
  std::string warning; // Set when emitting a perpetual certificate (expiresAt == 0)
  std::string error;
};

RecoveryKeygenResult runRecoveryKeygen(const RecoveryKeygenOptions &opts);
RecoveryIssueResult runRecoveryIssue(const RecoveryIssueOptions &opts);
bool parseStrictPositiveInt64(const std::string &text, int64_t &out);

} // namespace nexkeyctl

#endif // NEXKEYCTL_RECOVERY_TOOL_H
