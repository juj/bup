// SHA-256 helpers on top of OpenSSL's EVP interface.
#pragma once

#include <stdint.h>
#include <string.h>

#include <functional>
#include <string>

struct Sha256 {
    uint8_t b[32];
    bool operator==(const Sha256& o) const { return memcmp(b, o.b, 32) == 0; }
    bool operator!=(const Sha256& o) const { return !(*this == o); }
    std::string hex() const;
    static bool from_hex(const std::string& hex, Sha256* out);
};

struct Sha256Hasher {
    Sha256Hasher();
    ~Sha256Hasher();
    Sha256Hasher(const Sha256Hasher&) = delete;
    Sha256Hasher& operator=(const Sha256Hasher&) = delete;
    void update(const void* data, size_t len);
    Sha256 finish();

private:
    void* ctx;  // EVP_MD_CTX*
};

Sha256 sha256_bytes(const void* data, size_t len);

// Hashes a file's content. `size_out` receives the number of bytes hashed.
// `follow_symlinks` = false opens with O_NOFOLLOW. Returns false on I/O error.
bool sha256_file(const std::string& path, Sha256* out, uint64_t* size_out, bool follow_symlinks);

struct Sha256Hash {
    size_t operator()(const Sha256& s) const
    {
        size_t h;
        memcpy(&h, s.b, sizeof h);
        return h;
    }
};
