#include "common/sha256.h"
#include "common/util.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <openssl/evp.h>

std::string Sha256::hex() const { return hex_encode(b, 32); }

bool Sha256::from_hex(const std::string& hex, Sha256* out)
{
    std::string raw;
    if (hex.size() != 64 || !hex_decode(hex, &raw)) return false;
    memcpy(out->b, raw.data(), 32);
    return true;
}

Sha256Hasher::Sha256Hasher()
{
    EVP_MD_CTX* c = EVP_MD_CTX_new();
    EVP_DigestInit_ex(c, EVP_sha256(), nullptr);
    ctx = c;
}

Sha256Hasher::~Sha256Hasher() { EVP_MD_CTX_free((EVP_MD_CTX*)ctx); }

void Sha256Hasher::update(const void* data, size_t len) { EVP_DigestUpdate((EVP_MD_CTX*)ctx, data, len); }

Sha256 Sha256Hasher::finish()
{
    Sha256 s;
    unsigned int len = 32;
    EVP_DigestFinal_ex((EVP_MD_CTX*)ctx, s.b, &len);
    EVP_DigestInit_ex((EVP_MD_CTX*)ctx, EVP_sha256(), nullptr);
    return s;
}

Sha256 sha256_bytes(const void* data, size_t len)
{
    Sha256Hasher h;
    h.update(data, len);
    return h.finish();
}

bool sha256_file(const std::string& path, Sha256* out, uint64_t* size_out, bool follow_symlinks)
{
    int flags = O_RDONLY | O_CLOEXEC | (follow_symlinks ? 0 : O_NOFOLLOW);
    int fd = open(path.c_str(), flags);
    if (fd < 0) return false;
    Sha256Hasher h;
    static thread_local char buf[1 << 18];
    uint64_t total = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            return false;
        }
        if (n == 0) break;
        h.update(buf, (size_t)n);
        total += (uint64_t)n;
    }
    close(fd);
    *out = h.finish();
    if (size_out) *size_out = total;
    return true;
}
