#ifndef NEXKEYCTL_ATTEST_TOOL_H
#define NEXKEYCTL_ATTEST_TOOL_H

#include <nexkeyruntime/nexkeyruntime.h>

#include <string>

namespace nexkeyctl {

struct AttestInspectResult {
  bool ok = false;
  std::string format;
  std::string tenantId;
  std::string keyId;
  std::string digest;
  std::uint32_t recipeVersion = 0;
  std::int64_t issuedAt = 0;
  std::string error;
};

AttestInspectResult inspectAttestProof(const std::string &proof);

int runAttestInspectCli(const char *proof);

int runAttestVerifyCli(const char *digestHex,
                       const char *proof,
                       const char *tenantId,
                       const char *tenantSource,
                       const std::string &productDataBlob,
                       const char *(*resultNameFn)(NexKeyRuntimeResult));

} // namespace nexkeyctl

#endif // NEXKEYCTL_ATTEST_TOOL_H
