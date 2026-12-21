// OpenSSL setup: contexts, self-signed silo certificates, fingerprints.
//
// Silos use a self-signed certificate generated on first start. Clients pin
// the certificate's SHA-256 fingerprint when a silo is added (trust on first
// use, like SSH known_hosts) and refuse to talk to a silo whose fingerprint
// changes.
#pragma once

#include <string>

typedef struct ssl_ctx_st SSL_CTX;
typedef struct x509_st X509;

std::string openssl_error_string();

// Creates an EC P-256 key + self-signed certificate valid for 20 years.
bool generate_self_signed_cert(const std::string& cert_path, const std::string& key_path,
                               const std::string& common_name, std::string* err);

SSL_CTX* tls_server_ctx(const std::string& cert_path, const std::string& key_path, std::string* err);
SSL_CTX* tls_client_ctx(std::string* err);

// "SHA256:<64 hex>" of the DER-encoded certificate.
std::string cert_fingerprint(X509* cert);
std::string cert_file_fingerprint(const std::string& cert_path);

// PBKDF2-HMAC-SHA256 password hashing for silo accounts.
std::string random_bytes(size_t n);
std::string pbkdf2_sha256(const std::string& password, const std::string& salt, int iterations);
bool constant_time_equal(const std::string& a, const std::string& b);
