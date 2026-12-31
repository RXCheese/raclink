#include "lvp/security_identity.hpp"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <vector>

namespace lvp {
namespace {

std::string hexFingerprint(const unsigned char* digest, unsigned int len) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(static_cast<size_t>(len) * 3);
    for (unsigned int i = 0; i < len; ++i) {
        if (i > 0) out.push_back(':');
        out.push_back(kHex[(digest[i] >> 4) & 0x0f]);
        out.push_back(kHex[digest[i] & 0x0f]);
    }
    return out;
}

}  // namespace

Result<CertificateIdentity> certificateIdentityFromPem(const std::string& pem) {
    if (pem.empty()) {
        return makeError(ErrorCode::InvalidArgument, "empty certificate PEM");
    }
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!bio) {
        return makeError(ErrorCode::Internal, "BIO_new_mem_buf failed");
    }
    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (!cert) {
        return makeError(ErrorCode::InvalidArgument, "cannot parse X509 certificate PEM");
    }
    const int der_len = i2d_X509(cert, nullptr);
    if (der_len <= 0) {
        X509_free(cert);
        return makeError(ErrorCode::InvalidArgument, "cannot encode X509 certificate");
    }
    std::vector<unsigned char> der(static_cast<size_t>(der_len));
    unsigned char* p = der.data();
    if (i2d_X509(cert, &p) != der_len) {
        X509_free(cert);
        return makeError(ErrorCode::Internal, "X509 DER encode mismatch");
    }
    X509_free(cert);

    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    if (EVP_Digest(der.data(), der.size(), md, &md_len, EVP_sha256(), nullptr) != 1) {
        return makeError(ErrorCode::Internal, "SHA-256 digest failed");
    }
    CertificateIdentity identity{};
    identity.pem = pem;
    identity.fingerprint_sha256 = hexFingerprint(md, md_len);
    return identity;
}

Result<CertificateIdentity> loadCertificateIdentityFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return makeError(ErrorCode::InvalidArgument, "cannot read certificate file: " + path);
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string pem = ss.str();
    if (pem.find("PRIVATE KEY") == std::string::npos) {
        return makeError(ErrorCode::InvalidArgument,
                         "certificate file must contain X509 certificate and private key PEM");
    }
    return certificateIdentityFromPem(pem);
}

std::string normalizeFingerprint(const std::string& fingerprint) {
    std::string out;
    out.reserve(fingerprint.size());
    for (char ch : fingerprint) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (std::isxdigit(c)) {
            out.push_back(static_cast<char>(std::toupper(c)));
        }
    }
    return out;
}

bool fingerprintMatches(const std::string& expected, const std::string& actual) {
    const std::string e = normalizeFingerprint(expected);
    const std::string a = normalizeFingerprint(actual);
    return !e.empty() && !a.empty() && e == a;
}

}  // namespace lvp
