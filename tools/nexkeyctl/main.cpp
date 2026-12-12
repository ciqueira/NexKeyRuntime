// nexkeyctl — activate, deactivate and inspect a NexKeyRuntime license from
// the command line, in a process that is NOT the OFX host.
//
// When one process writes the receipt and a different process reads it from
// inside DaVinci Resolve, a sandboxed host (such as Resolve from the Mac App
// Store) redirects ~/Library/Application Support into its own container, so an
// external activation would not be visible there. `--status` prints the
// resolved path so it can be compared against the path the plugin reports from
// inside the host.
//
// It is also a minimal standalone client for the same Profile B calls in a
// separate process from the plugin.
//
// --updates covers the OTHER handle, for a different reason: not that a second
// process is needed, but to provide a standalone CLI runner for release discovery
// and product notices outside the OFX host environment.

#include <nexkeyruntime/nexkeyruntime.h>

#include "AttestTool.h"
#include "RecoveryTool.h"

#if __has_include("DctlPackager.h")
#define NEXKEYCTL_HAS_DCTL_PACKAGER 1
#include "DctlPackager.h"
#elif __has_include("dctl/DctlPackager.h")
#define NEXKEYCTL_HAS_DCTL_PACKAGER 1
#include "dctl/DctlPackager.h"
#else
#define NEXKEYCTL_HAS_DCTL_PACKAGER 0
#endif

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

// Baked in so the common case needs no flag, overridable so the tool stays
// general across products. Resolution order: --tenant, then $NEXKEYRUNTIME_TENANT, then this.
//
// Whichever wins is always PRINTED. A tool that silently defaults to a tenant
// and does not say so can deactivate the wrong license and look like it
// worked.
#ifndef NEXKEYCTL_DEFAULT_TENANT
#define NEXKEYCTL_DEFAULT_TENANT "mcnexus-sandbox"
#endif

const char *statusName(NexKeyRuntimeLicenseStatus status) {
  switch (status) {
    case NEXKEYRUNTIME_LICENSE_UNKNOWN: return "UNKNOWN";
    case NEXKEYRUNTIME_LICENSE_NOT_ACTIVATED: return "NOT_ACTIVATED";
    case NEXKEYRUNTIME_LICENSE_ACTIVATING: return "ACTIVATING";
    case NEXKEYRUNTIME_LICENSE_ACTIVE: return "ACTIVE";
    case NEXKEYRUNTIME_LICENSE_OFFLINE_GRACE: return "OFFLINE_GRACE";
    case NEXKEYRUNTIME_LICENSE_OFFLINE_GRACE_EXPIRED: return "OFFLINE_GRACE_EXPIRED";
    case NEXKEYRUNTIME_LICENSE_EXPIRED: return "EXPIRED";
    case NEXKEYRUNTIME_LICENSE_SUSPENDED: return "SUSPENDED";
    case NEXKEYRUNTIME_LICENSE_REVOKED: return "REVOKED";
    case NEXKEYRUNTIME_LICENSE_ACTIVATION_REMOVED: return "ACTIVATION_REMOVED";
    case NEXKEYRUNTIME_LICENSE_DEVICE_MISMATCH: return "DEVICE_MISMATCH";
    case NEXKEYRUNTIME_LICENSE_CERTIFICATE_INVALID: return "CERTIFICATE_INVALID";
    case NEXKEYRUNTIME_LICENSE_CLOCK_ROLLBACK: return "CLOCK_ROLLBACK";
    case NEXKEYRUNTIME_LICENSE_SERVICE_UNAVAILABLE: return "SERVICE_UNAVAILABLE";
    case NEXKEYRUNTIME_LICENSE_INTERNAL_ERROR: return "INTERNAL_ERROR";
  }
  return "?";
}

const char *resultName(NexKeyRuntimeResult result) {
  switch (result) {
    case NEXKEYRUNTIME_OK: return "OK";
    case NEXKEYRUNTIME_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
    case NEXKEYRUNTIME_INVALID_CONFIG: return "INVALID_CONFIG";
    // 3-9 reach this tool only through --updates: the licensing calls never
    // return them, which is why they were missing until that command existed
    // and printed a bare "code_5" for an HTTP error.
    case NEXKEYRUNTIME_BUSY: return "BUSY";
    case NEXKEYRUNTIME_NETWORK_ERROR: return "NETWORK_ERROR";
    case NEXKEYRUNTIME_HTTP_ERROR: return "HTTP_ERROR";
    case NEXKEYRUNTIME_INVALID_MANIFEST: return "INVALID_MANIFEST";
    case NEXKEYRUNTIME_UNSUPPORTED_SCHEMA: return "UNSUPPORTED_SCHEMA";
    case NEXKEYRUNTIME_NOT_AVAILABLE: return "NOT_AVAILABLE";
    case NEXKEYRUNTIME_BUFFER_TOO_SMALL: return "BUFFER_TOO_SMALL";
    case NEXKEYRUNTIME_INTERNAL_ERROR: return "INTERNAL_ERROR";
    case NEXKEYRUNTIME_E_PRODUCT_DATA: return "E_PRODUCT_DATA";
    case NEXKEYRUNTIME_E_PRODUCT_DATA_EXPIRED: return "E_PRODUCT_DATA_EXPIRED";
    case NEXKEYRUNTIME_E_ABI_MISMATCH: return "E_ABI_MISMATCH";
    case NEXKEYRUNTIME_E_LICENSE_KEY: return "E_LICENSE_KEY";
    case NEXKEYRUNTIME_E_ACTIVATION_LIMIT: return "E_ACTIVATION_LIMIT";
    case NEXKEYRUNTIME_E_LICENSE_EXPIRED: return "E_LICENSE_EXPIRED";
    case NEXKEYRUNTIME_E_LICENSE_SUSPENDED: return "E_LICENSE_SUSPENDED";
    case NEXKEYRUNTIME_E_LICENSE_REVOKED: return "E_LICENSE_REVOKED";
    case NEXKEYRUNTIME_E_PRODUCT_ACTIVATED: return "E_PRODUCT_ACTIVATED";
    case NEXKEYRUNTIME_E_WRONG_TENANT: return "E_WRONG_TENANT";
    case NEXKEYRUNTIME_E_ACTIVATION_NOT_FOUND: return "E_ACTIVATION_NOT_FOUND";
    case NEXKEYRUNTIME_E_NO_RECEIPT: return "E_NO_RECEIPT";
    case NEXKEYRUNTIME_E_SIGNATURE: return "E_SIGNATURE";
    case NEXKEYRUNTIME_E_DEVICE_MISMATCH: return "E_DEVICE_MISMATCH";
    case NEXKEYRUNTIME_E_ENTITLEMENT: return "E_ENTITLEMENT";
    case NEXKEYRUNTIME_E_CLOCK: return "E_CLOCK";
    case NEXKEYRUNTIME_E_STORAGE: return "E_STORAGE";
    case NEXKEYRUNTIME_ATTEST_QUEUED: return "ATTEST_QUEUED";
    case NEXKEYRUNTIME_ATTEST_NOT_FOUND: return "ATTEST_NOT_FOUND";
    case NEXKEYRUNTIME_ATTEST_KEY_UNKNOWN: return "ATTEST_KEY_UNKNOWN";
    case NEXKEYRUNTIME_ATTEST_LICENSE_REQUIRED: return "ATTEST_LICENSE_REQUIRED";
    case NEXKEYRUNTIME_ATTEST_FEATURE_DISABLED: return "ATTEST_FEATURE_DISABLED";
    case NEXKEYRUNTIME_ATTEST_RATE_LIMITED: return "ATTEST_RATE_LIMITED";
    default: break;
  }
  static char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "code_%d", static_cast<int>(result));
  return buffer;
}

// Recomputed here rather than exposed by the ABI. Deliberate: the SDK does
// not publish its storage location, and it should not start doing so for a
// diagnostic. If these two ever disagree that is itself worth knowing, which
// is why --status prints what it checked as well as what it found.
std::string receiptsDirectory(const std::string &tenantId) {
#if defined(_WIN32)
  const char *base = std::getenv("LOCALAPPDATA");
  const std::string root = base ? std::string(base) : std::string();
  if (root.empty()) return std::string();
  return root + "\\NexKeyRuntime\\" + tenantId + "\\receipts";
#else
  const char *home = std::getenv("HOME");
  const std::string root = home ? std::string(home) : std::string();
  if (root.empty()) return std::string();
  return root + "/Library/Application Support/NexKeyRuntime/" + tenantId + "/receipts";
#endif
}

// Counting receipts rather than only checking directory existence:
// directory creation happens automatically on resolve, so a sandboxed host
// would create its own redirected directory and appear healthy. Printing the
// path string together with this count makes container redirection visible.
int receiptCount(const std::string &path) {
  if (path.empty()) return -1;
  std::error_code ec;
  if (!std::filesystem::is_directory(path, ec) || ec) return -1;
  int found = 0;
  for (const auto &entry : std::filesystem::directory_iterator(path, ec)) {
    const std::string name = entry.path().filename().string();
    if (name.size() > 5 && name.compare(name.size() - 5, 5, ".json") == 0) {
      ++found;
    }
  }
  return ec ? -1 : found;
}

std::string readFileText(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  std::string text = buffer.str();
  while (!text.empty() &&
         (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
    text.pop_back();
  }
  return text;
}

const char *getArgValue(int argc, char **argv, const char *name) {
  const std::size_t length = std::strlen(name);
  for (int i = 1; i < argc; ++i) {
    if (std::strncmp(argv[i], name, length) == 0) {
      if (argv[i][length] == '=') {
        return argv[i] + length + 1;
      }
      if (argv[i][length] == '\0' && i + 1 < argc &&
          std::strncmp(argv[i + 1], "--", 2) != 0) {
        return argv[i + 1];
      }
    }
  }
  return nullptr;
}

std::string findRepoAsset(const char *argv0, const std::string &relativePath) {
  std::error_code ec;
  const std::filesystem::path rel(relativePath);
  std::filesystem::path prefix;
  for (int depth = 0; depth <= 3; ++depth) {
    const std::filesystem::path candidate = prefix.empty() ? rel : (prefix / rel);
    if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
      return candidate.string();
    }
    prefix /= "..";
  }

  if (argv0 && argv0[0] != '\0') {
    std::filesystem::path exePath(argv0);
    std::filesystem::path canonical = std::filesystem::weakly_canonical(exePath, ec);
    if (!ec && !canonical.empty()) {
      exePath = canonical;
    }
    std::filesystem::path dir = exePath.parent_path();
    for (int depth = 0; depth <= 4 && !dir.empty(); ++depth) {
      const std::filesystem::path candidate = dir / rel;
      if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
        return candidate.string();
      }
      const std::filesystem::path parent = dir.parent_path();
      if (parent == dir) break;
      dir = parent;
    }
  }
  return std::string();
}

std::vector<std::string> getMultiArgValues(int argc, char **argv, const char *name) {
  std::vector<std::string> result;
  const std::size_t length = std::strlen(name);
  for (int i = 1; i < argc; ++i) {
    if (std::strncmp(argv[i], name, length) == 0) {
      if (argv[i][length] == '=') {
        result.push_back(argv[i] + length + 1);
      } else if (argv[i][length] == '\0' && i + 1 < argc) {
        result.push_back(argv[++i]);
      }
    }
  }
  return result;
}

bool hasFlag(int argc, char **argv, const char *name) {
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], name) == 0) return true;
  }
  return false;
}

std::string formatIsoUtc(int64_t unixSeconds) {
  std::time_t raw = static_cast<std::time_t>(unixSeconds);
  std::tm utcTm{};
#if defined(_WIN32)
  if (gmtime_s(&utcTm, &raw) != 0) {
    return std::to_string(unixSeconds);
  }
#else
  if (!gmtime_r(&raw, &utcTm)) {
    return std::to_string(unixSeconds);
  }
#endif
  char buf[32] = {};
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utcTm) == 0) {
    return std::to_string(unixSeconds);
  }
  return std::string(buf);
}

bool parseRecoveryOption(int argc, char **argv, int &index,
                         const char *flagName, bool &seen,
                         std::string &outValue, std::string &err) {
  const std::size_t len = std::strlen(flagName);
  const char *arg = argv[index];
  if (std::strcmp(arg, flagName) == 0) {
    if (seen) {
      err = std::string("duplicate flag: ") + flagName;
      return true;
    }
    if (index + 1 >= argc || argv[index + 1][0] == '\0' ||
        std::strncmp(argv[index + 1], "--", 2) == 0) {
      err = std::string(flagName) + " requires a value";
      return true;
    }
    seen = true;
    outValue = argv[++index];
    return true;
  }
  if (std::strncmp(arg, flagName, len) == 0 && arg[len] == '=') {
    if (seen) {
      err = std::string("duplicate flag: ") + flagName;
      return true;
    }
    const char *val = arg + len + 1;
    if (val[0] == '\0') {
      err = std::string(flagName) + " cannot be empty";
      return true;
    }
    seen = true;
    outValue = val;
    return true;
  }
  return false;
}

int runRecoveryKeygenCli(int argc, char **argv) {
  nexkeyctl::RecoveryKeygenOptions opts;
  bool seenCmd = false;
  bool seenOut = false;
  bool seenForce = false;

  for (int i = 1; i < argc; ++i) {
    const char *arg = argv[i];
    if (std::strcmp(arg, "--recovery-keygen") == 0) {
      if (seenCmd) {
        std::fprintf(stderr, "nexkeyctl: duplicate flag: --recovery-keygen\n");
        return 2;
      }
      seenCmd = true;
      continue;
    }
    if (std::strcmp(arg, "--force") == 0) {
      if (seenForce) {
        std::fprintf(stderr, "nexkeyctl: duplicate flag: --force\n");
        return 2;
      }
      seenForce = true;
      opts.force = true;
      continue;
    }
    std::string parseErr;
    if (parseRecoveryOption(argc, argv, i, "--out", seenOut, opts.outPath,
                            parseErr)) {
      if (!parseErr.empty()) {
        std::fprintf(stderr, "nexkeyctl: %s\n", parseErr.c_str());
        return 2;
      }
      continue;
    }
    std::fprintf(
        stderr,
        "nexkeyctl: unknown or invalid argument for --recovery-keygen: %s\n",
        arg);
    return 2;
  }

  if (!seenOut || opts.outPath.empty()) {
    std::fprintf(stderr,
                 "nexkeyctl: --recovery-keygen needs --out=PATH [--force]\n");
    return 2;
  }

  const nexkeyctl::RecoveryKeygenResult res = nexkeyctl::runRecoveryKeygen(opts);
  if (!res.ok) {
    std::fprintf(stderr, "nexkeyctl: recovery-keygen failed: %s\n",
                 res.error.c_str());
    return 1;
  }

  std::printf("wrote              : %s\n", opts.outPath.c_str());
  std::printf("public key (x)     : %s\n", res.publicKeyX.c_str());
  return 0;
}

int runRecoveryIssueCli(int argc, char **argv) {
  nexkeyctl::RecoveryIssueOptions opts;
  std::string expiresAtStr;
  bool seenCmd = false;
  bool seenReq = false;
  bool seenKey = false;
  bool seenEdition = false;
  bool seenOut = false;
  bool seenKeyId = false;
  bool seenTenant = false;
  bool seenExpiresAt = false;

  for (int i = 1; i < argc; ++i) {
    const char *arg = argv[i];
    if (std::strcmp(arg, "--recovery-issue") == 0) {
      if (seenCmd) {
        std::fprintf(stderr, "nexkeyctl: duplicate flag: --recovery-issue\n");
        return 2;
      }
      seenCmd = true;
      continue;
    }
    std::string parseErr;
    if (parseRecoveryOption(argc, argv, i, "--req", seenReq, opts.reqPath,
                            parseErr) ||
        parseRecoveryOption(argc, argv, i, "--key", seenKey, opts.keyPath,
                            parseErr) ||
        parseRecoveryOption(argc, argv, i, "--edition", seenEdition,
                            opts.edition, parseErr) ||
        parseRecoveryOption(argc, argv, i, "--out", seenOut, opts.outPath,
                            parseErr) ||
        parseRecoveryOption(argc, argv, i, "--key-id", seenKeyId, opts.keyId,
                            parseErr) ||
        parseRecoveryOption(argc, argv, i, "--tenant", seenTenant,
                            opts.expectedTenant, parseErr) ||
        parseRecoveryOption(argc, argv, i, "--expires-at", seenExpiresAt,
                            expiresAtStr, parseErr)) {
      if (!parseErr.empty()) {
        std::fprintf(stderr, "nexkeyctl: %s\n", parseErr.c_str());
        return 2;
      }
      continue;
    }
    std::fprintf(
        stderr,
        "nexkeyctl: unknown or invalid argument for --recovery-issue: %s\n",
        arg);
    return 2;
  }

  if (!seenReq || !seenKey || !seenEdition || !seenOut ||
      opts.reqPath.empty() || opts.keyPath.empty() || opts.edition.empty() ||
      opts.outPath.empty()) {
    std::fprintf(
        stderr,
        "nexkeyctl: --recovery-issue needs --req=PATH --key=PATH "
        "--edition=full|demo|trial|beta --out=PATH [--expires-at=UNIX] "
        "[--tenant=ID] [--key-id=ID]\n");
    return 2;
  }

  if (seenExpiresAt) {
    int64_t parsedExpiresAt = 0;
    if (!nexkeyctl::parseStrictPositiveInt64(expiresAtStr, parsedExpiresAt)) {
      std::fprintf(stderr,
                   "nexkeyctl: --expires-at must be a positive integer (unix "
                   "seconds), got \"%s\"\n",
                   expiresAtStr.c_str());
      return 2;
    }
    opts.hasExpiresAt = true;
    opts.expiresAt = parsedExpiresAt;
  }

  const nexkeyctl::RecoveryIssueResult res = nexkeyctl::runRecoveryIssue(opts);
  if (!res.ok) {
    std::fprintf(stderr, "nexkeyctl: recovery-issue failed: %s\n",
                 res.error.c_str());
    return 1;
  }
  if (!res.warning.empty()) {
    std::fprintf(stderr, "%s\n", res.warning.c_str());
  }

  std::printf("wrote              : %s\n", opts.outPath.c_str());
  std::printf("  tenant           : %s\n", res.tenantId.c_str());
  std::printf("  keyId            : %s\n", res.keyId.c_str());
  std::printf("  activationId     : %s\n", res.activationId.c_str());
  std::printf("  edition          : %s\n", res.edition.c_str());
  std::printf("  entitlement      : %s\n", res.entitlement.c_str());
  std::printf("  policyRevision   : 1\n");
  std::printf("  expiresAt        : %s\n",
              res.expiresAt == 0 ? "never" : formatIsoUtc(res.expiresAt).c_str());
  std::printf("  offlineValidUntil: %s\n",
              formatIsoUtc(res.offlineValidUntil).c_str());
  return 0;
}

#if NEXKEYCTL_HAS_DCTL_PACKAGER
int runGenerateAssetKeys(int argc, char **argv) {
  const char *productId = getArgValue(argc, argv, "--product-id");
  const char *output = getArgValue(argc, argv, "--output");
  if (!output) output = ".";

  if (!productId || productId[0] == '\0') {
    std::fprintf(stderr, "Error: --product-id <id> is required for generate-asset-keys\n");
    return 2;
  }

  std::string err;
  if (!nexdctl::generateAssetKeys(productId, output, err)) {
    std::fprintf(stderr, "Error: %s\n", err.c_str());
    return 1;
  }

  std::printf("[OK] Generated asset keys for %s in %s\n", productId, output);
  return 0;
}

int runPackageDctl(int argc, char **argv) {
  nexdctl::PackageOptions opts;
  const char *input = getArgValue(argc, argv, "--input");
  const char *name = getArgValue(argc, argv, "--name");
  const char *bundleName = getArgValue(argc, argv, "--bundle-name");
  const char *group = getArgValue(argc, argv, "--group");
  const char *productId = getArgValue(argc, argv, "--product-id");
  const char *version = getArgValue(argc, argv, "--version");
  const char *tenant = getArgValue(argc, argv, "--tenant");
  const char *variant = getArgValue(argc, argv, "--variant");
  const char *nexkeydat = getArgValue(argc, argv, "--nexkeydat");
  const char *keys = getArgValue(argc, argv, "--keys");
  const char *output = getArgValue(argc, argv, "--output");
  const char *runner = getArgValue(argc, argv, "--runner");
  const char *dumpMsl = getArgValue(argc, argv, "--dump-msl");
  const char *dumpOpencl = getArgValue(argc, argv, "--dump-opencl");
  bool sandbox = hasFlag(argc, argv, "--sandbox");
  bool debug = hasFlag(argc, argv, "--debug");
  bool allowUncompiledMetal = hasFlag(argc, argv, "--allow-uncompiled-metal-source");

  if (!input || input[0] == '\0') {
    std::fprintf(stderr, "Error: --input <file.dctl> is required for package-dctl\n");
    return 2;
  }

  if (sandbox) {
    if (productId && productId[0] != '\0') {
      std::fprintf(stderr, "Error: --product-id cannot be used with --sandbox (product ID is strictly derived as com.mcnexus.sandbox.<name>)\n");
      return 2;
    }
    if (keys && keys[0] != '\0') {
      std::fprintf(stderr, "Error: --keys cannot be used with --sandbox (sandbox uses immutable built-in test keys)\n");
      return 2;
    }
    if (nexkeydat && nexkeydat[0] != '\0') {
      std::fprintf(stderr, "Error: --nexkeydat cannot be used with --sandbox (sandbox uses immutable built-in test envelope)\n");
      return 2;
    }
    if (tenant && tenant[0] != '\0') {
      std::fprintf(stderr, "Error: --tenant cannot be used with --sandbox (sandbox tenant is strictly locked to 'mcnexus-sandbox')\n");
      return 2;
    }
    if (variant && variant[0] != '\0') {
      std::fprintf(stderr, "Error: --variant cannot be used with --sandbox (sandbox variant is strictly locked to 'download:default')\n");
      return 2;
    }
  } else {
    if (!productId || productId[0] == '\0') {
      std::fprintf(stderr, "Error: --product-id <id> is required in production mode (or use --sandbox)\n");
      return 2;
    }
    if (!keys || keys[0] == '\0') {
      std::fprintf(stderr, "Error: --keys <file.keys> is required in production mode (or use --sandbox)\n");
      return 2;
    }
    if (!runner || runner[0] == '\0') {
      std::fprintf(stderr, "Error: --runner <path> is required in production mode (or use --sandbox)\n");
      return 2;
    }
    if (!nexkeydat || nexkeydat[0] == '\0') {
      std::fprintf(stderr, "Error: --nexkeydat <file.nexkeydat> is required in production mode (or use --sandbox)\n");
      return 2;
    }
    if (!tenant || tenant[0] == '\0') {
      std::fprintf(stderr, "Error: --tenant <id> is required in production mode (or use --sandbox)\n");
      return 2;
    }
    if (!variant || variant[0] == '\0') {
      std::fprintf(stderr, "Error: --variant <slug> is required in production mode (or use --sandbox)\n");
      return 2;
    }
    if (debug) {
      std::fprintf(stderr, "Error: --debug is strictly forbidden in production mode (can only be used with --sandbox)\n");
      return 2;
    }
  }

  opts.inputPath = input;
  if (name) opts.pluginName = name;
  if (bundleName) opts.bundleName = bundleName;
  if (group) opts.pluginGroup = group;
  if (productId) opts.productId = productId;
  opts.version = (version && version[0] != '\0') ? version : "1.0.0";
  if (tenant) opts.tenantId = tenant;
  if (variant) opts.variant = variant;
  if (nexkeydat) opts.nexkeydatPath = nexkeydat;
  if (keys) opts.keysPath = keys;
  opts.outputDir = (output && output[0] != '\0') ? output : "dist";
  std::string resolvedRunner = (runner && runner[0] != '\0') ? runner : "";
  if (resolvedRunner.empty() && sandbox) {
#if defined(__APPLE__)
    resolvedRunner = findRepoAsset(argv[0], "sandbox/dctl-to-ofx/runners/macos/NexDCTLRunner.ofx");
#elif defined(_WIN32)
    resolvedRunner = findRepoAsset(argv[0], "sandbox/dctl-to-ofx/runners/windows/NexDCTLRunner.ofx");
#endif
  }
  if (!resolvedRunner.empty()) opts.runnerPath = resolvedRunner;
  if (dumpMsl) opts.dumpMslPath = dumpMsl;
  if (dumpOpencl) opts.dumpOpenclPath = dumpOpencl;
  opts.sandbox = sandbox;
  opts.debug = debug;
  opts.allowUncompiledMetalSource = allowUncompiledMetal;
  opts.includeDirs = getMultiArgValues(argc, argv, "-I");

  std::string err;
  if (!nexdctl::packageAsset(opts, err)) {
    std::fprintf(stderr, "Error packaging DCTL: %s\n", err.c_str());
    return 1;
  }

  std::printf("[PACKAGED] %s\n", opts.outputDir.c_str());
  std::printf("  Product ID: %s\n", opts.productId.c_str());
  if (!opts.pluginName.empty()) {
    std::printf("  Name:       %s\n", opts.pluginName.c_str());
  }
  if (!opts.runnerPath.empty()) {
    std::printf("  Runner:     %s\n", opts.runnerPath.c_str());
  }
  return 0;
}
#else
int runGenerateAssetKeys(int /*argc*/, char **/*argv*/) {
  std::fprintf(stderr,
    "Error: generate-asset-keys requires the official precompiled nexkeyctl binary.\n"
    "Please download it from https://github.com/ciqueira/NexKeyRuntime/releases\n");
  return 1;
}

int runPackageDctl(int /*argc*/, char **/*argv*/) {
  std::fprintf(stderr,
    "Error: package-dctl requires the official precompiled nexkeyctl binary.\n"
    "Please download it from https://github.com/ciqueira/NexKeyRuntime/releases\n");
  return 1;
}
#endif

const char *updateStatusName(NexKeyRuntimeUpdateStatus status) {
  switch (status) {
    case NEXKEYRUNTIME_UPDATE_IDLE: return "IDLE";
    case NEXKEYRUNTIME_UPDATE_CHECKING: return "CHECKING";
    case NEXKEYRUNTIME_UPDATE_UP_TO_DATE: return "UP_TO_DATE";
    case NEXKEYRUNTIME_UPDATE_AVAILABLE: return "AVAILABLE";
    case NEXKEYRUNTIME_UPDATE_OFFLINE: return "OFFLINE";
    case NEXKEYRUNTIME_UPDATE_ERROR: return "ERROR";
  }
  return "?";
}

const char *noticeTypeName(NexKeyRuntimeNoticeType type) {
  switch (type) {
    case NEXKEYRUNTIME_NOTICE_UPDATE: return "update";
    case NEXKEYRUNTIME_NOTICE_COMPATIBILITY: return "compatibility";
    case NEXKEYRUNTIME_NOTICE_SECURITY: return "security";
    case NEXKEYRUNTIME_NOTICE_MAINTENANCE: return "maintenance";
    case NEXKEYRUNTIME_NOTICE_MIGRATION: return "migration";
    case NEXKEYRUNTIME_NOTICE_DEPRECATION: return "deprecation";
  }
  return "?";
}

const char *noticeSeverityName(NexKeyRuntimeNoticeSeverity severity) {
  switch (severity) {
    case NEXKEYRUNTIME_NOTICE_INFO: return "info";
    case NEXKEYRUNTIME_NOTICE_RECOMMENDED: return "recommended";
    case NEXKEYRUNTIME_NOTICE_CRITICAL: return "critical";
  }
  return "?";
}

// The update handle has no defaults for these two — nexkeyruntime_create()
// rejects a config that omits either — so the tool supplies the machine it is
// running on and lets --platform/--architecture override. Overriding lets you
// query what a Windows client would be offered from a Mac, for example.
const char *defaultPlatform() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#else
  return "";
#endif
}

const char *defaultArchitecture() {
#if defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#else
  return "x86_64";
#endif
}

// Updates and notices, in a process that is not the OFX host — the same
// reason the licensing commands above exist, for the other handle.
//
// It provides a standalone client to exercise the update and notice half
// of the ABI against real gateway responses outside host plugins.
//
// No ProductData here, deliberately: the update handle does not take one.
// Manifests are public and unsigned by design — they say "0.1.2 exists",
// which is not a claim that needs a signature. The certificate keyring belongs
// to the licensing handle, and keeping the two apart is what lets a plugin
// ship updates without licensing, or the reverse.
int runUpdates(int argc, char **argv, const char *tenant,
               const char *tenantSource) {
  NexKeyRuntimeConfig config;
  nexkeyruntime_config_init(&config);

  const char *artifact = getArgValue(argc, argv, "--artifact");
  const char *platform = getArgValue(argc, argv, "--platform");
  const char *architecture = getArgValue(argc, argv, "--architecture");
  const char *channel = getArgValue(argc, argv, "--channel");
  const char *currentVersion = getArgValue(argc, argv, "--current-version");
  const char *baseUrl = getArgValue(argc, argv, "--base-url");
  const char *locale = getArgValue(argc, argv, "--locale");
  const char *hostName = getArgValue(argc, argv, "--host-name");
  const char *hostVersion = getArgValue(argc, argv, "--host-version");
  const char *timeoutText = getArgValue(argc, argv, "--timeout-ms");

  if (!currentVersion || currentVersion[0] == '\0') {
    std::fprintf(stderr,
                 "nexkeyctl: --updates needs --current-version=X.Y.Z (the version "
                 "you are pretending to be)\n");
    return 2;
  }

  config.tenant_id = tenant;
  config.current_version = currentVersion;
  config.platform = (platform && platform[0] != '\0') ? platform : defaultPlatform();
  config.architecture =
      (architecture && architecture[0] != '\0') ? architecture : defaultArchitecture();
  if (artifact && artifact[0] != '\0') config.artifact_id = artifact;
  if (channel && channel[0] != '\0') config.channel = channel;
  if (baseUrl && baseUrl[0] != '\0') config.base_url = baseUrl;
  if (locale && locale[0] != '\0') config.locale = locale;
  if (hostName && hostName[0] != '\0') config.host_name = hostName;
  if (hostVersion && hostVersion[0] != '\0') config.host_version = hostVersion;
  if (timeoutText && timeoutText[0] != '\0') {
    config.request_timeout_ms =
        static_cast<uint32_t>(std::strtoul(timeoutText, nullptr, 10));
  }

  // Printed BEFORE nexkeyruntime_create, because create() answers a rejected
  // config with a null pointer and no reason. For a diagnostic that is the
  // worst possible pairing: the operator sees "could not create" and cannot
  // tell which field was refused. Showing the resolved values first makes the
  // culprit obvious — an empty platform on Linux, a --current-version that is
  // not a version, a --base-url that is not https.
  std::printf("tenant          : %s  (%s)\n", tenant, tenantSource);
  std::printf("artifact        : %s\n", config.artifact_id);
  std::printf("target          : %s/%s  channel=%s\n", config.platform,
              config.architecture, config.channel);
  std::printf("current version : %s\n", config.current_version);
  std::printf("base url        : %s\n", config.base_url);
  if (config.host_name || config.host_version) {
    std::printf("host            : %s %s\n",
                config.host_name ? config.host_name : "(unnamed)",
                config.host_version ? config.host_version : "");
  }

  NexKeyRuntimeHandle *handle = nexkeyruntime_create(&config);
  if (!handle) {
    std::fprintf(stderr,
                 "nexkeyctl: could not create an update handle — one of the "
                 "values above was rejected\n");
    return 1;
  }

  // force=1 always. Without it the handle honours the manifest's
  // checkAfterSeconds and answers OK without going anywhere, which for a
  // one-shot command reads as a successful check that fetched nothing.
  const NexKeyRuntimeResult started = nexkeyruntime_request_check(handle, 1);
  if (started != NEXKEYRUNTIME_OK) {
    std::fprintf(stderr, "nexkeyctl: request_check failed (%s)\n",
                 resultName(started));
    nexkeyruntime_destroy(handle);
    return 1;
  }

  // The check runs on a worker thread and there is no completion callback in
  // the ABI, so a one-shot process has to poll the snapshot until the status
  // leaves CHECKING. The deadline is the request timeout plus slack: past
  // that, the interesting output is the timeout itself, not a longer wait.
  NexKeyRuntimeUpdateSnapshot snapshot{};
  snapshot.struct_size = sizeof(snapshot);
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(config.request_timeout_ms + 3000);
  bool settled = false;
  while (std::chrono::steady_clock::now() < deadline) {
    snapshot.struct_size = sizeof(snapshot);
    if (nexkeyruntime_get_snapshot(handle, &snapshot) == NEXKEYRUNTIME_OK &&
        snapshot.status != NEXKEYRUNTIME_UPDATE_CHECKING) {
      settled = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  if (!settled) {
    std::fprintf(stderr, "nexkeyctl: the check did not finish in time\n");
    nexkeyruntime_destroy(handle);
    return 1;
  }

  std::printf("check           : %s\n", updateStatusName(snapshot.status));
  std::printf("last result     : %s\n", resultName(snapshot.last_result));
  std::printf("has update      : %s\n", snapshot.has_update ? "yes" : "no");
  if (snapshot.latest_version[0] != '\0') {
    std::printf("latest version  : %s\n", snapshot.latest_version);
  }
  if (snapshot.release_id[0] != '\0') {
    std::printf("release id      : %s\n", snapshot.release_id);
  }
  if (snapshot.notes_url[0] != '\0') {
    std::printf("notes url       : %s\n", snapshot.notes_url);
  }
  if (snapshot.deep_link[0] != '\0') {
    std::printf("deep link       : %s\n", snapshot.deep_link);
  }
  if (snapshot.fallback_url[0] != '\0') {
    std::printf("fallback url    : %s\n", snapshot.fallback_url);
  }
  // The manifest's checkAfterSeconds, made visible: this is the one field
  // that says whether the server's polling policy actually reached the
  // client, and it is invisible in the manifest body alone.
  if (snapshot.has_checked) {
    std::printf("next check in   : %lld s\n",
                static_cast<long long>(snapshot.next_check_at - snapshot.checked_at));
  }

  NexKeyRuntimeNotice notice{};
  notice.struct_size = sizeof(notice);
  const NexKeyRuntimeResult noticeResult =
      nexkeyruntime_get_active_notice(handle, &notice);
  if (noticeResult == NEXKEYRUNTIME_OK && notice.available) {
    std::printf("notice          : %s  (%s, %s)\n", notice.id,
                noticeTypeName(notice.type), noticeSeverityName(notice.severity));
    std::printf("notice title    : %s\n", notice.title);
    std::printf("notice message  : %s\n", notice.message);
    std::printf("notice revision : %d  dismissible=%s\n", notice.revision,
                notice.dismissible ? "yes" : "no");
    if (notice.deep_link[0] != '\0') {
      std::printf("notice link     : %s\n", notice.deep_link);
    }

    // Both act on THIS handle and nothing else: dismissals and snoozes live
    // in the handle's memory and are never written to disk, so they die with
    // the process. That makes them untestable across runs and perfectly
    // testable within one — show the notice, dismiss it, watch the evaluator
    // drop it. Anything more would need the integrator to persist the state,
    // which is where that responsibility sits today.
    const bool dismiss = hasFlag(argc, argv, "--dismiss");
    const bool remindLater = hasFlag(argc, argv, "--remind-later");
    if (dismiss || remindLater) {
      const NexKeyRuntimeResult acted =
          dismiss ? nexkeyruntime_dismiss_notice(handle, notice.id, notice.revision)
                  : nexkeyruntime_remind_notice_later(handle, notice.id);
      std::printf("%-16s: %s\n", dismiss ? "dismiss" : "remind later",
                  resultName(acted));

      NexKeyRuntimeNotice after{};
      after.struct_size = sizeof(after);
      const NexKeyRuntimeResult again =
          nexkeyruntime_get_active_notice(handle, &after);
      std::printf("notice now      : %s\n",
                  (again == NEXKEYRUNTIME_OK && after.available) ? after.id
                                                                 : "(none)");
      std::printf("                  (in-memory only — gone on the next run)\n");
    }
  } else if (noticeResult == NEXKEYRUNTIME_NOT_AVAILABLE) {
    // Not a failure: notices are filtered by host and version audience rules.
    std::printf("notice          : none for this audience\n");
  } else {
    std::printf("notice          : %s\n", resultName(noticeResult));
  }

  nexkeyruntime_destroy(handle);
  return (snapshot.status == NEXKEYRUNTIME_UPDATE_UP_TO_DATE ||
          snapshot.status == NEXKEYRUNTIME_UPDATE_AVAILABLE)
             ? 0
             : 1;
}

void usage() {
  std::printf(
      "nexkeyctl %s — NexKeyRuntime license, update and DCTL asset control\n\n"
      "  nexkeyctl generate-asset-keys --product-id=ID [--output=DIR]\n"
      "  nexkeyctl package-dctl        --input=FILE.dctl [--sandbox] [--debug]\n"
      "                                [--runner=RUNNER_PATH] [--output=DIR]\n"
      "                                  (--sandbox auto-detects the platform runner; --output defaults to dist)\n"
      "                                [Production mode requires: --product-id=ID --keys=KEYS_FILE\n"
      "                                 --runner=RUNNER_PATH --nexkeydat=DAT_FILE --tenant=ID --variant=SLUG]\n"
      "                                [--name=NAME] [--bundle-name=NAME] [--group=GROUP] [--version=X.Y.Z]\n"
      "                                [-I DIR] [--dump-msl=FILE] [--dump-opencl=FILE]\n\n"
      "  nexkeyctl --activate       --key=KEY [--tenant=ID] [--product-file=PATH] [--variant=SLUG]\n"
      "  nexkeyctl --deactivate     [--tenant=ID] [--product-file=PATH]\n"
      "  nexkeyctl --status         [--tenant=ID] [--product-file=PATH]\n"
      "  nexkeyctl --sync           [--tenant=ID] [--product-file=PATH]\n"
      "  nexkeyctl --export-request      --out=PATH [--key=KEY] [--tenant=ID] [--product-file=PATH] [--variant=SLUG]\n"
      "  nexkeyctl --import              --response=PATH [--tenant=ID] [--product-file=PATH]\n"
      "  nexkeyctl --export-deactivation --out=PATH [--tenant=ID] [--product-file=PATH]\n"
      "  nexkeyctl --recovery-keygen     --out=PATH [--force]\n"
      "  nexkeyctl --recovery-issue      --req=PATH --key=PATH --edition=full|demo|trial|beta --out=PATH\n"
      "                                  [--expires-at=UNIX] [--tenant=ID] [--key-id=ID]\n"
      "  nexkeyctl --attest-inspect      --proof=TOKEN\n"
      "  nexkeyctl --attest-verify       --digest=HEX --proof=TOKEN [--tenant=ID] [--product-file=PATH]\n"
      "  nexkeyctl --updates        --current-version=X.Y.Z [--tenant=ID] [--artifact=ID]\n"
      "                             [--platform=macos|windows] [--architecture=arm64|x86_64]\n"
      "                             [--channel=stable|beta|nightly] [--base-url=URL]\n"
      "                             [--locale=L] [--host-name=N] [--host-version=X.Y.Z]\n"
      "                             [--timeout-ms=N] [--dismiss|--remind-later]\n\n"
      "  --tenant        Defaults to $NEXKEYRUNTIME_TENANT, then \"%s\".\n"
      "                  Whichever is used is printed on every command.\n"
      "  --product-file  ProductData blob issued by the backoffice.\n"
      "                  Defaults to $NEXKEYRUNTIME_PRODUCT_FILE, then sandbox/mcnexus-sandbox.nexkeydat\n"
      "                  when found inside the repository.\n"
      "  --variant       Entitlement to require (default: download:default).\n\n"
      "--status prints the receipt directory this process resolved. Compare it\n"
      "against the path the OFX plugin reports from inside the host: if they\n"
      "differ, the host is sandboxed and redirecting storage.\n\n"
      "--export-request writes a JSON file identifying this machine (tenant,\n"
      "machineBinding, entitlement, a prefix of --key if given) so someone else\n"
      "can issue an activation certificate for it without this machine reaching\n"
      "the network. --import takes what comes back (the certificate — a plain\n"
      "signed JSON envelope, not tied to any particular filename) via --response\n"
      "and loads it exactly as a normal sync would; the certificate is verified\n"
      "against the ProductData keyring like any other, on this call and on every\n"
      "load after it — this tool does not weaken that check.\n\n"
      "--export-deactivation gives up the licence on THIS machine and writes the\n"
      "proof of it. The local receipts are deleted first, so the machine stops\n"
      "rendering before the proof exists — that is what makes the file worth\n"
      "acting on without a signature. Send it to whoever administers the licence;\n"
      "they release the seat. Reactivating means a fresh --export-request.\n\n"
      "--recovery-keygen generates an Ed25519 recovery JWK (mode 0600 on POSIX)\n"
      "and prints only the public key x to upload to the tenant keyring.\n"
      "--recovery-issue signs an offline activation certificate (.resp) from an\n"
      "exported .req file and a recovery JWK without network or backend access.\n\n"
      "--updates is the OTHER handle, and shares nothing with the ones above: no\n"
      "ProductData, no receipt, no licence. It asks the gateway what release and\n"
      "what notices apply to the target you describe, and prints the answer. The\n"
      "target is described, not detected, so you can ask what a Windows client on\n"
      "an older version would be told without owning one — which is the only way\n"
      "to test an audience rule that excludes the machine you are sitting at.\n"
      "--dismiss and --remind-later act on the notice just printed, then print\n"
      "what is left; both are in-memory and do not survive the process.\n",
      nexkeyruntime_version(), NEXKEYCTL_DEFAULT_TENANT);
}

#if defined(_WIN32)
bool buildUtf8Argv(std::vector<std::string> &storage,
                   std::vector<char *> &ptrs) {
  int wargc = 0;
  LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (!wargv || wargc <= 0) {
    return false;
  }
  storage.clear();
  storage.reserve(static_cast<std::size_t>(wargc));
  for (int i = 0; i < wargc; ++i) {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0,
                                          nullptr, nullptr);
    if (bytes <= 0) {
      LocalFree(wargv);
      return false;
    }
    std::string utf8(static_cast<std::size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, &utf8[0], bytes, nullptr,
                            nullptr) <= 0) {
      LocalFree(wargv);
      return false;
    }
    if (!utf8.empty() && utf8.back() == '\0') {
      utf8.pop_back();
    }
    storage.push_back(std::move(utf8));
  }
  LocalFree(wargv);

  ptrs.clear();
  ptrs.reserve(storage.size() + 1);
  for (std::string &s : storage) {
    ptrs.push_back(&s[0]);
  }
  ptrs.push_back(nullptr);
  return true;
}
#endif

} // namespace

int main(int argc, char **argv) {
#if defined(_WIN32)
  std::vector<std::string> utf8ArgStorage;
  std::vector<char *> utf8ArgPtrs;
  if (buildUtf8Argv(utf8ArgStorage, utf8ArgPtrs)) {
    argc = static_cast<int>(utf8ArgStorage.size());
    argv = utf8ArgPtrs.data();
  }
#endif
  if (argc < 2 || hasFlag(argc, argv, "--help") || hasFlag(argc, argv, "-h")) {
    usage();
    return argc < 2 ? 2 : 0;
  }

  const std::string firstArg = argv[1];
  if (firstArg == "generate-asset-keys" || firstArg == "--generate-asset-keys") {
    return runGenerateAssetKeys(argc, argv);
  }
  if (firstArg == "package-dctl" || firstArg == "--package-dctl") {
    return runPackageDctl(argc, argv);
  }

  const bool activate = hasFlag(argc, argv, "--activate");
  const bool deactivate = hasFlag(argc, argv, "--deactivate");
  const bool status = hasFlag(argc, argv, "--status");
  const bool sync = hasFlag(argc, argv, "--sync");
  const bool exportRequest = hasFlag(argc, argv, "--export-request");
  const bool importResponse = hasFlag(argc, argv, "--import");
  const bool exportDeactivation = hasFlag(argc, argv, "--export-deactivation");
  const bool recoveryKeygen = hasFlag(argc, argv, "--recovery-keygen");
  const bool recoveryIssue = hasFlag(argc, argv, "--recovery-issue");
  const bool attestInspect = hasFlag(argc, argv, "--attest-inspect");
  const bool attestVerify = hasFlag(argc, argv, "--attest-verify");
  const bool updates = hasFlag(argc, argv, "--updates");
  if (activate + deactivate + status + sync + exportRequest + importResponse +
          exportDeactivation + recoveryKeygen + recoveryIssue + attestInspect +
          attestVerify + updates != 1) {
    std::fprintf(stderr,
                 "nexkeyctl: pick exactly one of --activate, --deactivate, --status, --sync, "
                 "--export-request, --import, --export-deactivation, --recovery-keygen, "
                 "--recovery-issue, --attest-inspect, --attest-verify, --updates\n");
    return 2;
  }

  if (recoveryKeygen) {
    return runRecoveryKeygenCli(argc, argv);
  }
  if (recoveryIssue) {
    return runRecoveryIssueCli(argc, argv);
  }
  if (attestInspect) {
    return nexkeyctl::runAttestInspectCli(getArgValue(argc, argv, "--proof"));
  }

  const char *tenant = getArgValue(argc, argv, "--tenant");
  const char *tenantSource = "--tenant";
  if (!tenant || tenant[0] == '\0') {
    tenant = std::getenv("NEXKEYRUNTIME_TENANT");
    tenantSource = "$NEXKEYRUNTIME_TENANT";
  }
  if (!tenant || tenant[0] == '\0') {
    tenant = NEXKEYCTL_DEFAULT_TENANT;
    tenantSource = "built-in default";
  }

  // Before --product-file is demanded: the update handle takes none, and
  // requiring one here would make the command impossible to run for a plugin
  // that ships updates without licensing — a combination the ABI explicitly
  // supports.
  if (updates) {
    return runUpdates(argc, argv, tenant, tenantSource);
  }

  std::string resolvedProductFile;
  const char *productFileSource = "--product-file";
  if (const char *flagProductFile = getArgValue(argc, argv, "--product-file")) {
    resolvedProductFile = flagProductFile;
  }
  if (resolvedProductFile.empty()) {
    const char *envProductFile = std::getenv("NEXKEYRUNTIME_PRODUCT_FILE");
    if (envProductFile && envProductFile[0] != '\0') {
      resolvedProductFile = envProductFile;
      productFileSource = "$NEXKEYRUNTIME_PRODUCT_FILE";
    }
  }
  if (resolvedProductFile.empty()) {
    resolvedProductFile = findRepoAsset(argv[0], "sandbox/mcnexus-sandbox.nexkeydat");
    if (!resolvedProductFile.empty()) {
      productFileSource = "auto-detected sandbox";
    }
  }
  if (resolvedProductFile.empty()) {
    std::fprintf(stderr,
                 "nexkeyctl: could not locate ProductData. Pass --product-file=PATH, set "
                 "$NEXKEYRUNTIME_PRODUCT_FILE, or run from the NexKeyRuntime repository "
                 "(sandbox/mcnexus-sandbox.nexkeydat).\n");
    return 2;
  }
  const std::string productData = readFileText(resolvedProductFile);
  if (productData.empty()) {
    std::fprintf(stderr, "nexkeyctl: could not read ProductData from %s\n",
                 resolvedProductFile.c_str());
    return 2;
  }

  if (attestVerify) {
    return nexkeyctl::runAttestVerifyCli(
        getArgValue(argc, argv, "--digest"),
        getArgValue(argc, argv, "--proof"),
        tenant, tenantSource, productData, &resultName);
  }

  const char *variant = getArgValue(argc, argv, "--variant");

  NexKeyRuntimeLicenseHandle *handle = nexkeyruntime_license_create();
  if (!handle) {
    std::fprintf(stderr, "nexkeyctl: could not create a license handle\n");
    return 1;
  }

  NexKeyRuntimeResult step = nexkeyruntime_license_set_product_data(handle, productData.c_str());
  if (step != NEXKEYRUNTIME_OK) {
    std::fprintf(stderr, "nexkeyctl: set_product_data failed (%s)\n", resultName(step));
    nexkeyruntime_license_destroy(handle);
    return 1;
  }
  nexkeyruntime_license_set_tenant_id(handle, tenant);
  if (variant) nexkeyruntime_license_set_variant(handle, variant);
  // nexkeyruntime_license_set_metadata(handle, "appVersion", "nexkeyctl/" NEXKEYRUNTIME_VERSION_STRING);
  nexkeyruntime_license_set_metadata(handle, "appVersion", "v1.0.5");
  // Identify ourselves for the same reason an integrator should: an activation
  // is shared by every program on the machine holding that entitlement, and
  // one that declares nothing is recorded as "unknown" — indistinguishable
  // from any other silent client.
  nexkeyruntime_license_set_metadata(handle, "product", "nexkeyctl");

  // No background poller: this is a one-shot command that exits immediately,
  // and a thread started here would be stopped microseconds later without
  // ever completing a sync. --sync does the work synchronously instead.
  nexkeyruntime_license_set_headless(handle, 1);

  NexKeyRuntimeResult result = NEXKEYRUNTIME_OK;
  std::string exportedRequestPath;
  if (activate) {
    const char *key = getArgValue(argc, argv, "--key");
    if (!key || key[0] == '\0') {
      std::fprintf(stderr, "nexkeyctl: --activate needs --key=KEY\n");
      nexkeyruntime_license_destroy(handle);
      return 2;
    }
    nexkeyruntime_license_set_license_key(handle, key);
    result = nexkeyruntime_license_activate(handle);
  } else if (deactivate) {
    result = nexkeyruntime_license_deactivate(handle);
  } else if (sync) {
    const char *key = getArgValue(argc, argv, "--key");
    if (key && key[0] != '\0') {
      nexkeyruntime_license_set_license_key(handle, key);
    }
    nexkeyruntime_license_load_local(handle);
    result = nexkeyruntime_license_request_sync(handle, 1);
  } else if (exportRequest) {
    const char *outPath = getArgValue(argc, argv, "--out");
    if (!outPath || outPath[0] == '\0') {
      std::fprintf(stderr, "nexkeyctl: --export-request needs --out=PATH\n");
      nexkeyruntime_license_destroy(handle);
      return 2;
    }
    // Optional here, unlike --activate: exporting a request for a machine
    // where no key has been entered yet is a real case (the operator asks
    // the customer for it separately), and an empty prefix is a valid,
    // honest answer, not an error.
    const char *key = getArgValue(argc, argv, "--key");
    if (key && key[0] != '\0') {
      nexkeyruntime_license_set_license_key(handle, key);
    }
    result = nexkeyruntime_license_export_activation_request(handle, outPath);
    if (result == NEXKEYRUNTIME_OK) {
      exportedRequestPath = outPath;
    }
  } else if (exportDeactivation) {
    const char *outPath = getArgValue(argc, argv, "--out");
    if (!outPath || outPath[0] == '\0') {
      std::fprintf(stderr, "nexkeyctl: --export-deactivation needs --out=PATH\n");
      nexkeyruntime_license_destroy(handle);
      return 2;
    }
    // Gives up the licence on THIS machine and writes the proof. Irreversible
    // locally: reactivating means a fresh --export-request round trip.
    result = nexkeyruntime_license_export_deactivation_proof(handle, outPath);
    if (result == NEXKEYRUNTIME_OK) {
      exportedRequestPath = outPath;
    }
  } else if (importResponse) {
    const char *responsePath = getArgValue(argc, argv, "--response");
    if (!responsePath || responsePath[0] == '\0') {
      std::fprintf(stderr, "nexkeyctl: --import needs --response=PATH\n");
      nexkeyruntime_license_destroy(handle);
      return 2;
    }
    const std::string response = readFileText(responsePath);
    if (response.empty()) {
      std::fprintf(stderr, "nexkeyctl: could not read a response from %s\n", responsePath);
      nexkeyruntime_license_destroy(handle);
      return 1;
    }
    // publish_receipt() verifies this against the ProductData keyring the
    // same way load_local() verifies anything else (§ its own doc comment
    // in nexkeyruntime.h) — an invalid or wrong-machine response is
    // rejected here, not silently accepted because it arrived via --import.
    result = nexkeyruntime_license_publish_receipt(handle, response.c_str());
  } else {
    result = nexkeyruntime_license_load_local(handle);
  }

  NexKeyRuntimeLicenseSnapshot snapshot{};
  snapshot.struct_size = sizeof(snapshot);
  const bool haveSnapshot =
      nexkeyruntime_license_get_snapshot(handle, &snapshot) == NEXKEYRUNTIME_OK;
  const NexKeyRuntimeRenderDecision decision =
      nexkeyruntime_license_render_decision(handle);

  std::printf("tenant          : %s  (%s)\n", tenant, tenantSource);
  std::printf("product file    : %s  (%s)\n", resolvedProductFile.c_str(), productFileSource);
  std::printf("call            : %s\n", resultName(result));
  std::printf("status          : %s\n", haveSnapshot ? statusName(snapshot.status) : "(none)");
  std::printf("render decision : %s\n",
              decision == NEXKEYRUNTIME_RENDER_ALLOW ? "ALLOW" : "DENY");
  if (haveSnapshot && snapshot.activation_id[0] != '\0') {
    std::printf("activation id   : %s\n", snapshot.activation_id);
    std::printf("edition         : %s\n", snapshot.edition);
    if (snapshot.max_activations > 0) {
      std::printf("activations     : %d/%d\n", snapshot.activations_used,
                  snapshot.max_activations);
    } else {
      // Seat counts come from the server, never from the receipt, so a
      // purely local read has no idea. Printing "0/0" would read as "zero
      // seats in use", which is alarming and wrong.
      std::printf("activations     : unknown (run --sync to refresh)\n");
    }
  }
  if (!exportedRequestPath.empty()) {
    std::printf("%-16s: %s\n", exportDeactivation ? "proof file" : "request file", exportedRequestPath.c_str());
  }
  // Printed on every command, not just --status, so it can be compared
  // against the path reported by a plugin inside the host.
  const std::string receipts = receiptsDirectory(tenant);
  std::printf("receipts dir    : %s\n", receipts.c_str());
  const int found = receiptCount(receipts);
  if (found < 0) {
    std::printf("receipts found  : directory unreadable\n");
  } else {
    std::printf("receipts found  : %d\n", found);
  }

  nexkeyruntime_license_destroy(handle);
  return result == NEXKEYRUNTIME_OK ? 0 : 1;
}
