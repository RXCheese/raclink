#pragma once

#include <string>

#include "lvp/result.hpp"

namespace lvp {

struct CertificateIdentity {
    std::string pem;
    std::string fingerprint_sha256;  // uppercase colon-separated hex
    bool valid() const { return !fingerprint_sha256.empty(); }
};

// Parse a combined X509 certificate + private key PEM and compute the SHA-256
// fingerprint over the DER certificate (same value as
// `openssl x509 -noout -fingerprint -sha256`).
Result<CertificateIdentity> certificateIdentityFromPem(const std::string& pem);
Result<CertificateIdentity> loadCertificateIdentityFile(const std::string& path);

// Normalize fingerprints for comparison (strip separators, case-insensitive).
std::string normalizeFingerprint(const std::string& fingerprint);

bool fingerprintMatches(const std::string& expected, const std::string& actual);

}  // namespace lvp
