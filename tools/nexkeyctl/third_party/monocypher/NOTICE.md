# Monocypher — third-party notice

Vendored verbatim from https://github.com/LoupVaillant/Monocypher, tag `4.0.3`.

- Files: `monocypher.h`, `monocypher.c`, `monocypher-ed25519.h`, `monocypher-ed25519.c`
- License: dual BSD-2-Clause OR CC0-1.0 (see header of each file)
- Not modified. Do not hand-edit; re-vendor from upstream on update.

## Which file does what — read this before touching Ed25519 code

`monocypher.c`/`.h` is the **core** library. Its `crypto_eddsa_*` functions
implement EdDSA over curve25519 using **BLAKE2b** as the hash, not SHA-512.
This is a deliberate Monocypher design choice (documented in their own header
as `// EdDSA with curve25519 + BLAKE2b`) to avoid vendoring a second hash
primitive — but it means `crypto_eddsa_*` is **not standard Ed25519** and is
**not interoperable** with RFC 8032 implementations: not Node.js `crypto`,
not OpenSSL, not libsodium, not any other conforming library.

**Found the hard way on 2026-08-16:** a fixture
signed by Node's native Ed25519 failed to verify against `crypto_eddsa_check`
100% of the time. Cross-checking against the official RFC 8032 §7.1 test
vectors confirmed `crypto_eddsa_*` rejects them too — proving the
incompatibility wasn't a wiring bug, it was the wrong primitive.

`monocypher-ed25519.c`/`.h` is Monocypher's **optional** module — standard,
SHA-512-based EdDSA, fully RFC 8032 compliant (it bundles its own
`crypto_sha512_*`, also in this file). **This is the module the SDK
actually uses.** The functions are `crypto_ed25519_key_pair`,
`crypto_ed25519_sign`, `crypto_ed25519_check` — note `ed25519`, not `eddsa`,
in the symbol names. Verified against the official RFC 8032 §7.1 TEST 1
vector and against real Node.js-signed fixtures before being wired in.

**If this ever gets re-vendored:** keep both the core and the `-ed25519`
optional module, and keep using the `crypto_ed25519_*` symbols. Do not
"simplify" by dropping the optional module in favor of the smaller core
`crypto_eddsa_*` API — that regresses this exact bug.
