# Render-Safe Archival (`mcnexus-attestation-v1`)

Render-Safe Archival allows a project graded with a **Full** (or **Beta**) license to keep rendering cleanly — without a watermark — on a **Demo** license or after downgrading to **Demo**, **as long as the plugin's effect parameters remain unchanged**. Any parameter edit produces a new recipe digest that does not match the embedded proof, immediately restoring the demo watermark. Without any active license key on the machine (`licenseAllowed == false`), the plugin stays in bypass with its controls hidden regardless of any embedded proof.

---

## Architecture & Packaging

Render-Safe Archival is built directly into **`libnexkeyruntime.a` / `nexkeyruntime.lib`** — there is **no separate static library** to link and no separate C ABI header. Because attestation shares `NexKeyRuntimeLicenseHandle`, the `ProductData` Ed25519 keyring, tenant storage paths, and the active receipt state machine, its C ABI lives in [`include/nexkeyruntime/nexkeyruntime.h`](../include/nexkeyruntime/nexkeyruntime.h) alongside the licensing functions:

| Layer | File | Role |
| --- | --- | --- |
| C ABI | `include/nexkeyruntime/nexkeyruntime.h` | `nexkeyruntime_attest_enqueue`, `_get`, `_verify`, `_queue_stats` + result codes `70..75` |
| C++ License Wrapper | `include/MCLicense.h` | `attestEnqueue`, `attestGet`, `attestVerify`, `attestQueueStats`, `scheduleAttest`, `flushPendingAttestNow`, `hasScheduledAttest` |
| C++ Recipe Helper | `include/MCArchival.h` | Header-only C++14 FIPS 180-4 SHA-256 & render helpers (`sha256Hex`, `appendQuantizedFloat`, `hashCanonicalPayload`, `resolveRenderDecision`) |
| CLI Tool | `tools/nexkeyctl` | `--attest-inspect` and `--attest-verify` |
| Wire Schema | `schemas/attestation-proof.schema.json` | Compact `mcn1.<payload>.<signature>` token specification |

---

## C ABI Reference

```c
// Enqueue a 64-char lowercase SHA-256 recipe digest for background attestation.
// Requires an active Full/Beta receipt; never blocks the caller.
NexKeyRuntimeResult nexkeyruntime_attest_enqueue(
    NexKeyRuntimeLicenseHandle *handle,
    const char *digest_hex,
    uint32_t recipe_version);

// Fetch a cached compact proof (`mcn1.<payload>.<signature>`) for `digest_hex`.
// Returns NEXKEYRUNTIME_OK or NEXKEYRUNTIME_ATTEST_NOT_FOUND. Zero network I/O.
NexKeyRuntimeResult nexkeyruntime_attest_get(
    const NexKeyRuntimeLicenseHandle *handle,
    const char *digest_hex,
    char *out_proof,
    size_t out_capacity,
    size_t *out_written);

// Verify `optional_proof` (or the local cache when NULL) against `digest_hex`,
// tenantId, and the ProductData Ed25519 keyring. Strictly offline
// (fast in-memory cache hit; local Ed25519 verification on cache miss).
NexKeyRuntimeResult nexkeyruntime_attest_verify(
    const NexKeyRuntimeLicenseHandle *handle,
    const char *digest_hex,
    const char *optional_proof);

// Inspect pending queue size and last background error (diagnostics only).
NexKeyRuntimeResult nexkeyruntime_attest_queue_stats(
    const NexKeyRuntimeLicenseHandle *handle,
    uint32_t *out_pending,
    NexKeyRuntimeResult *out_last_error);
```

Result codes (`NexKeyRuntimeResult`, `70..75`):

- `NEXKEYRUNTIME_ATTEST_QUEUED` (`70`): queued for asynchronous backend attestation.
- `NEXKEYRUNTIME_ATTEST_NOT_FOUND` (`71`): no cached proof exists yet for this digest.
- `NEXKEYRUNTIME_ATTEST_KEY_UNKNOWN` (`72`): proof `keyId` is not present in `ProductData`.
- `NEXKEYRUNTIME_ATTEST_LICENSE_REQUIRED` (`73`): active Full/Beta license required to attest.
- `NEXKEYRUNTIME_ATTEST_FEATURE_DISABLED` (`74`): attestation disabled for this tenant/plan.
- `NEXKEYRUNTIME_ATTEST_RATE_LIMITED` (`75`): backend rate limit hit; SDK retries with backoff.

---

## Step-by-Step OpenFX Integration

### 1. Copy the C++ Helpers

Copy [`include/MCLicense.h`](../include/MCLicense.h) and [`include/MCArchival.h`](../include/MCArchival.h) into your plugin source tree. `MCArchival.h` is C++14-compatible and has zero OpenFX or internal SDK dependencies.

### 2. Define a Canonical Recipe Digest

Serialize every visual/render-affecting parameter in a **fixed, deterministic order** with a **unique domain prefix** (`"<vendor>-<plugin>:r1:"`) so proofs from one plugin can never be replayed on another:

```cpp
#include "MCArchival.h"

static constexpr std::uint32_t kArchivalRecipeVersion = 1U;

std::string computeRecipeDigest(const MyParams &p) {
  std::string payload = "acme-filmlook:r1:";
  if (!mc::archival::appendQuantizedFloat(payload, p.exposure) ||
      !mc::archival::appendQuantizedFloat(payload, p.contrast)) {
    return {}; // fail closed on NaN, Inf, or out-of-range values
  }
  payload += p.preserveHighlights ? "1" : "0";
  return mc::archival::hashCanonicalPayload(payload);
}
```

Rules:
- Exclude non-visual UI controls (buttons, group headers, `archival_proof` itself, diagnostic strings).
- Quantize floating-point values (`appendQuantizedFloat`) so host serialization noise (`-0.0`, `1e-9` drift) does not invalidate proofs.
- Increment `kArchivalRecipeVersion` and the domain prefix (`:r2:`) whenever you change the serialized schema.

### 3. Declare Hidden Proof Parameter & Optional Support Controls

In `describeInContext`:

1. **Hidden persistent proof parameter** (always present):
   - Name: `"archival_proof"` (String, `eStringTypeSingleLine`, `setIsSecret(true)`, `setAnimates(false)`, `setEvaluateOnChange(false)`, `setIsPersistant(true)`).
   - **Parent it to an existing group** (e.g. `archivalProof->setParent(*supportGroup)`): leaving a secret parameter unparented between two groups causes DaVinci Resolve to render an empty top-level section with a duplicate horizontal divider line in the Inspector.
2. **Optional manual `Sync Archival` button** (recommended inside your `Support` group):
   - Visible for `Full`, `Beta`, and `Demo` editions.
   - Enabled **only** when the active edition is `Full` or `Beta`, the current recipe digest does **not** yet have a valid embedded `archival_proof`, and the button is not in its 10-second cooldown.
   - On click: call `license.flushPendingAttestNow()`, enqueue the current digest if needed, try `license.attestGet(...)` to embed immediately if already cached, and start the 10-second cooldown — **never block the UI thread**.
3. **Diagnostic status string** (optional, compile-time only):
   - Guard any `"archival_status"` parameter behind `#ifdef MC_NEXKEY_DIAGNOSTICS` so production builds keep the Inspector clean.

### 4. Wire Lifecycle Hooks

- **`changedParam` (on any visual parameter edit):**
  - If `license.allowed()` and edition is `Full` or `Beta`, compute the current digest and call `license.scheduleAttest(digest, kArchivalRecipeVersion)`.
  - `scheduleAttest()` coalesces rapid slider drags onto a single **1.5-second trailing-edge** enqueue on `MCLicense`'s background worker — preventing intermediate drag values from flooding the queue.
- **`endEdit` / `syncPrivateData` (user releases slider or saves project `Cmd+S` / `Ctrl+S`):**
  - Call `license.flushPendingAttestNow()`.
  - Call `license.attestGet(digest.c_str(), proof)`: if a proof is ready and differs from `archival_proof`, write it into the hidden `archival_proof` parameter (guarded by a re-entrancy flag such as `publishing_ = true`) so the host persists it inside the project file.
- **UI refresh hooks (`updateArchivalControls` / `syncLicenseGateIfChanged`):**
  - When `archival_proof` does not yet hold a valid proof for the current digest, check `license.attestGet(digest.c_str(), cachedProof)` + `license.attestVerify(...)` (in-memory, zero network I/O) and auto-embed `cachedProof` into `archival_proof` (guarded by `publishing_ = true`) as soon as the background worker delivers it. This keeps the optional `Sync Archival` button disabled once synced without requiring a second click after the 10-second cooldown or waiting for `syncPrivateData`.
- **`render` (hot path — zero network I/O, zero disk writes):**
  - Check `const bool licenseAllowed = license.allowed();` and `const bool demoChart = license.demoChart();`.
  - When `!licenseAllowed`, bypass immediately (`renderEffect = false`, zero hashing/verification).
  - Only compute `digest` and call `license.attestVerify(digest.c_str(), proof.c_str())` when `licenseAllowed && demoChart` and `!proof.empty()`.
  - Combine with `const auto decision = mc::archival::resolveRenderDecision(licenseAllowed, demoChart, archivalOk);` (`renderEffect`, `showDemoChart`) to render clean output, apply the demo watermark/chart, or pass through when unlicensed.

---

## Auto-Sync Timeline

| Event | Timing |
| --- | --- |
| Continuous slider drag | Coalesced in memory; **0** requests sent while dragging |
| Stop dragging (`scheduleAttest` trailing edge) | Enqueued after **1.5 s** of inactivity |
| `endEdit` / `Cmd+S` (`syncPrivateData`) / `Sync Archival` click | Flushed immediately (`0 ms` wait) |
| Online backend attestation | Background batch request; proof cached locally and embedded on next `syncPrivateData` / UI sync |
| Offline / transient network error | Persisted locally and retried automatically with exponential backoff |

---

## Offline Mode Behavior

1. **Grading offline with an active Full/Beta license:**
   - The plugin renders normally via the local offline license receipt.
   - `scheduleAttest` / `flushPendingAttestNow` persists the digest to the local pending queue.
   - Once the machine regains connectivity, the SDK's background worker drains the queue automatically and caches the signed proofs locally. Saving the project (`Cmd+S`) embeds the proof into `archival_proof`.
2. **Opening an archived project offline (Demo edition):**
   - Verification (`nexkeyruntime_attest_verify`) is **100% offline** using the Ed25519 public keyring embedded in `ProductData`.
   - No network connection is required to render an already-attested project cleanly on an active `Demo` license (machines with no active license remain in bypass).

---

## OpenFX 1.4 Scope Boundary

OpenFX 1.4 does not expose a stable, unique project identifier to plugins. An attestation proof binds a **plugin's parameter recipe** (via its domain-prefixed SHA-256 digest), not a host project UUID. Consequently, if a user copies a node with an embedded `archival_proof` from one project into another (for example via DaVinci Resolve Dynamic Project Switching) without modifying any parameter, the copied node retains the same digest and proof. Any parameter adjustment immediately invalidates the proof.

---

## CLI Inspection & Verification

Use `nexkeyctl` to inspect or verify any embedded `archival_proof` token offline:

```bash
# Decode and inspect token metadata (no ProductData required):
./build/bin/nexkeyctl --attest-inspect --proof="mcn1.<payload>.<signature>"

# Verify Ed25519 signature, tenantId, and digest against ProductData:
./build/bin/nexkeyctl --attest-verify \
  --digest="<64-char-sha256-hex>" \
  --proof="mcn1.<payload>.<signature>" \
  --tenant=mcnexus-sandbox \
  --product-file=sandbox/mcnexus-sandbox.nexkeydat
```
