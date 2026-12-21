#include "common/tls.h"
#include "common/util.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

std::string openssl_error_string()
{
    std::string out;
    unsigned long e;
    while ((e = ERR_get_error()) != 0) {
        char buf[256];
        ERR_error_string_n(e, buf, sizeof buf);
        if (!out.empty()) out += "; ";
        out += buf;
    }
    return out.empty() ? "unknown TLS error" : out;
}

static std::string bio_text(BIO* b)
{
    char* p = nullptr;
    long n = BIO_get_mem_data(b, &p);
    return n > 0 ? std::string(p, (size_t)n) : std::string();
}

bool generate_self_signed_cert(const std::string& cert_path, const std::string& key_path,
                               const std::string& common_name, std::string* err)
{
    EVP_PKEY* pkey = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
    if (!pkey) {
        *err = "key generation failed: " + openssl_error_string();
        return false;
    }
    X509* x = X509_new();
    X509_set_version(x, 2);
    std::string serial = random_bytes(16);
    serial[0] &= 0x7f;
    BIGNUM* bn = BN_bin2bn((const unsigned char*)serial.data(), (int)serial.size(), nullptr);
    BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(x));
    BN_free(bn);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 20L * 365 * 24 * 3600);
    X509_set_pubkey(x, pkey);
    X509_NAME* name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, (const unsigned char*)"bup silo", -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*)common_name.c_str(), -1, -1, 0);
    X509_set_issuer_name(x, name);
    bool ok = X509_sign(x, pkey, EVP_sha256()) > 0;
    if (!ok) *err = "certificate signing failed: " + openssl_error_string();

    if (ok) {
        BIO* b = BIO_new(BIO_s_mem());
        ok = PEM_write_bio_PrivateKey(b, pkey, nullptr, nullptr, 0, nullptr, nullptr) == 1 &&
             write_file_atomic(key_path, bio_text(b), 0600);
        BIO_free(b);
        if (!ok) *err = "cannot write " + native_path(key_path);
    }
    if (ok) {
        BIO* b = BIO_new(BIO_s_mem());
        ok = PEM_write_bio_X509(b, x) == 1 && write_file_atomic(cert_path, bio_text(b), 0644);
        BIO_free(b);
        if (!ok) *err = "cannot write " + native_path(cert_path);
    }
    X509_free(x);
    EVP_PKEY_free(pkey);
    return ok;
}

static void common_ctx_setup(SSL_CTX* ctx)
{
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
}

SSL_CTX* tls_server_ctx(const std::string& cert_path, const std::string& key_path, std::string* err)
{
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) {
        *err = openssl_error_string();
        return nullptr;
    }
    common_ctx_setup(ctx);
    if (SSL_CTX_use_certificate_file(ctx, cert_path.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key_path.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1) {
        *err = "cannot load certificate/key: " + openssl_error_string();
        SSL_CTX_free(ctx);
        return nullptr;
    }
    return ctx;
}

SSL_CTX* tls_client_ctx(std::string* err)
{
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) {
        *err = openssl_error_string();
        return nullptr;
    }
    common_ctx_setup(ctx);
    // Silo certificates are self-signed; authenticity is established by
    // comparing the pinned fingerprint after the handshake (see net.cpp).
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    return ctx;
}

std::string cert_fingerprint(X509* cert)
{
    if (!cert) return "";
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (X509_digest(cert, EVP_sha256(), md, &len) != 1) return "";
    return "SHA256:" + hex_encode(md, len);
}

std::string cert_file_fingerprint(const std::string& cert_path)
{
    std::string pem;
    if (!read_whole_file(cert_path, &pem)) return "";
    BIO* b = BIO_new_mem_buf(pem.data(), (int)pem.size());
    X509* x = PEM_read_bio_X509(b, nullptr, nullptr, nullptr);
    BIO_free(b);
    std::string fp = cert_fingerprint(x);
    X509_free(x);
    return fp;
}

std::string random_bytes(size_t n)
{
    std::string s(n, '\0');
    RAND_bytes((unsigned char*)&s[0], (int)n);
    return s;
}

std::string pbkdf2_sha256(const std::string& password, const std::string& salt, int iterations)
{
    unsigned char out[32];
    PKCS5_PBKDF2_HMAC(password.data(), (int)password.size(), (const unsigned char*)salt.data(), (int)salt.size(),
                      iterations, EVP_sha256(), sizeof out, out);
    return std::string((const char*)out, sizeof out);
}

bool constant_time_equal(const std::string& a, const std::string& b)
{
    if (a.size() != b.size()) return false;
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}
