# Security

Security.framework, GSS.framework (also under Kerberos.framework's names),
CommonCrypto and CryptoKit's host core.

- **Covers:** SecCertificate, SecPolicy and SecTrust over `host::crypto`
  (Windows chain engine on win32; OpenSSL 3 on linux); SecKey over
  `host::crypto` (CNG on win32; OpenSSL 3 on linux); SecItem keychain items in
  a protected file (`host::crypto::protect`/`unprotect`: DPAPI on win32,
  AES-256-GCM with Secret Service `libsecret` key on linux; passwords, keys and
  certificates; identities are a stored certificate with its stored private
  key, and identity preferences are records of the same file; nothing goes to
  the host certificate store; a non-extractable key never gives up its bytes);
  legacy item access control (SecAccess, SecACL, SecTrustedApplication),
  recorded with the item and reported, never enforced and never prompting;
  SecureTransport (SSLContext) over `host::crypto` TLS (SChannel on win32;
  OpenSSL 3 on linux); SecRandomCopyBytes;
  CommonCrypto digests, HMAC, random bytes and CCCryptor; MD4; the GSS-API C
  bindings, under GSS.framework and Kerberos.framework (its MIT-style gss_OID
  name-type variables); CryptoKit's SHA-2, HMAC, HKDF, ChaCha20-Poly1305 and P-521
  (crypto_core.cpp, behind the CryptoKit Swift overlay).
- **Host dependencies:** `host::crypto` (`crypt32`/`ncrypt`/`secur32`/`bcrypt`/DPAPI
  on win32; OpenSSL 3 and runtime-loaded `libsecret` on linux).
- **Unsupported, failing explicitly:** GSS mechanisms (Kerberos, NTLM and
  SPNEGO answer GSS_S_UNAVAILABLE); a PKCS#12 identity cannot be stored
  (the host holds its key without export rights) and a keychain identity
  cannot serve TLS yet (SecureTransport needs a host identity); Secure
  Enclave keys; code signing, Authorization and
  SecTransform answer honestly that nothing is signed or authorized.
- **Registration:** `install_security` (install.cpp, one row in
  src/alchemy/gui/install.cpp): Security.framework, then GSS. Security's own CF types answer
  CFGetTypeID through `CoreFoundation::extend`, domain "Security and
  networking CF types" (see ../corefoundation/README.md); CoreFoundation
  keeps the export.
- **Tests:** `tests/` (alchemy_gui_security, alchemy_gui_gss,
  alchemy_gui_security_crypto).

## Moved from darwin/identities/

* `cssm_and_tasks.cpp`: CSSM OIDs and unimplemented calls, SecTask (unsigned, no entitlements), SecAccessControl values, the keychain search list and callbacks (fill-only, kit/fwgaps; ctest `alchemy_gui_security_cssm_and_tasks`).
