#ifndef BK_UTILS_CRC_HPP
#define BK_UTILS_CRC_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace bk::utils {

/* ---- IEEE 802.3 CRC-32 (zlib polynomial 0xEDB88320) -------------------- */

inline constexpr uint32_t kCrc32Init = 0xFFFFFFFFu;
inline constexpr uint32_t kCrc32Polynomial = 0xEDB88320u;

/* Incremental CRC-32 update over an internal (pre-finalized) state.
 * Usage: crc = crc32_update(kCrc32Init, data, len); crc = crc32_finalize(crc); */
inline uint32_t crc32_update(uint32_t crc, const uint8_t* data,
                             size_t len) noexcept {
    if (data == nullptr) {
        return crc;
    }
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^
                  (kCrc32Polynomial & (0u - (crc & 1u)));
        }
    }
    return crc;
}

inline constexpr uint32_t crc32_finalize(uint32_t crc) noexcept {
    return crc ^ 0xFFFFFFFFu;
}

inline uint32_t crc32(const uint8_t* data, size_t len) noexcept {
    return crc32_finalize(crc32_update(kCrc32Init, data, len));
}

/* ---- FNV-1a 32-bit ------------------------------------------------------ */

inline constexpr uint32_t kFnv1aOffsetBasis = 0x811C9DC5u;
inline constexpr uint32_t kFnv1aPrime = 0x01000193u;

inline uint32_t fnv1a_32(const uint8_t* data, size_t len) noexcept {
    uint32_t h = kFnv1aOffsetBasis;
    if (data == nullptr) {
        return h;
    }
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint32_t>(data[i]);
        h *= kFnv1aPrime;
    }
    return h;
}

/* ---- SHA-256 (FIPS 180-4, compact self-contained implementation) -------- */

struct Sha256Ctx {
    uint32_t state[8];
    uint32_t w[16];
    uint64_t total_bits;
    uint8_t block[64];
    size_t block_len;
};

inline constexpr uint32_t kSha256K[64] = {
    0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u,
    0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
    0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u,
    0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
    0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu,
    0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
    0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u,
    0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
    0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u,
    0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
    0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u,
    0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
    0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u,
    0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
    0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u,
    0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u,
};

inline constexpr uint32_t kSha256H0[8] = {
    0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
    0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
};

inline uint32_t rotr32(uint32_t x, unsigned n) noexcept {
    return (x >> n) | (x << (32u - n));
}

inline void sha256_init(Sha256Ctx& ctx) noexcept {
    for (size_t i = 0; i < 8; ++i) {
        ctx.state[i] = kSha256H0[i];
    }
    for (size_t i = 0; i < 16; ++i) {
        ctx.w[i] = 0u;
    }
    ctx.total_bits = 0u;
    std::memset(ctx.block, 0, sizeof(ctx.block));
    ctx.block_len = 0u;
}

inline void sha256_transform(Sha256Ctx& ctx, const uint8_t block[64]) noexcept {
    for (size_t i = 0; i < 16; ++i) {
        const uint8_t* p = block + i * 4u;
        ctx.w[i] = (static_cast<uint32_t>(p[0]) << 24) |
                   (static_cast<uint32_t>(p[1]) << 16) |
                   (static_cast<uint32_t>(p[2]) << 8) |
                   static_cast<uint32_t>(p[3]);
    }

    uint32_t a = ctx.state[0];
    uint32_t b = ctx.state[1];
    uint32_t c = ctx.state[2];
    uint32_t d = ctx.state[3];
    uint32_t e = ctx.state[4];
    uint32_t f = ctx.state[5];
    uint32_t g = ctx.state[6];
    uint32_t h = ctx.state[7];

    for (size_t i = 0; i < 64; ++i) {
        if (i >= 16) {
            const uint32_t w15 = ctx.w[(i - 15u) & 15u];
            const uint32_t w2 = ctx.w[(i - 2u) & 15u];
            const uint32_t s0 =
                rotr32(w15, 7) ^ rotr32(w15, 18) ^ (w15 >> 3);
            const uint32_t s1 =
                rotr32(w2, 17) ^ rotr32(w2, 19) ^ (w2 >> 10);
            ctx.w[i & 15u] = ctx.w[i & 15u] + s0 + ctx.w[(i - 7u) & 15u] + s1;
        }
        const uint32_t wi = ctx.w[i & 15u];
        const uint32_t big_s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + big_s1 + ch + kSha256K[i] + wi;
        const uint32_t big_s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = big_s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx.state[0] += a;
    ctx.state[1] += b;
    ctx.state[2] += c;
    ctx.state[3] += d;
    ctx.state[4] += e;
    ctx.state[5] += f;
    ctx.state[6] += g;
    ctx.state[7] += h;
}

inline void sha256_update(Sha256Ctx& ctx, const uint8_t* data,
                          size_t len) noexcept {
    if (data == nullptr || len == 0u) {
        return;
    }
    ctx.total_bits += static_cast<uint64_t>(len) * 8u;
    while (len > 0u) {
        const size_t space = sizeof(ctx.block) - ctx.block_len;
        size_t take = (len < space) ? len : space;
        std::memcpy(ctx.block + ctx.block_len, data, take);
        ctx.block_len += take;
        data += take;
        len -= take;
        if (ctx.block_len == sizeof(ctx.block)) {
            sha256_transform(ctx, ctx.block);
            ctx.block_len = 0u;
        }
    }
}

inline void sha256_final(Sha256Ctx& ctx, uint8_t out[32]) noexcept {
    const uint64_t bits = ctx.total_bits;
    size_t i = ctx.block_len;
    ctx.block[i++] = 0x80u;
    if (i > 56u) {
        std::memset(ctx.block + i, 0, sizeof(ctx.block) - i);
        sha256_transform(ctx, ctx.block);
        i = 0u;
    }
    std::memset(ctx.block + i, 0, 56u - i);
    for (size_t j = 0; j < 8u; ++j) {
        ctx.block[56u + j] =
            static_cast<uint8_t>(bits >> (56u - 8u * j));
    }
    sha256_transform(ctx, ctx.block);
    for (size_t j = 0; j < 8u; ++j) {
        out[j * 4u + 0u] = static_cast<uint8_t>(ctx.state[j] >> 24);
        out[j * 4u + 1u] = static_cast<uint8_t>(ctx.state[j] >> 16);
        out[j * 4u + 2u] = static_cast<uint8_t>(ctx.state[j] >> 8);
        out[j * 4u + 3u] = static_cast<uint8_t>(ctx.state[j]);
    }
}

inline void sha256(const uint8_t* data, size_t len, uint8_t out[32]) noexcept {
    Sha256Ctx ctx;
    sha256_init(ctx);
    sha256_update(ctx, data, len);
    sha256_final(ctx, out);
}

/* ---- HMAC-SHA256 (RFC 2104) --------------------------------------------- */

/* Computes HMAC-SHA256(key, a || b). Either part may be empty/null. */
inline void hmac_sha256_parts(const uint8_t* key, size_t key_len,
                              const uint8_t* a, size_t alen,
                              const uint8_t* b, size_t blen,
                              uint8_t out[32]) noexcept {
    uint8_t kblock[64];
    uint8_t pad[64];
    uint8_t inner[32];
    Sha256Ctx ctx;

    std::memset(kblock, 0, sizeof(kblock));
    if (key != nullptr && key_len > sizeof(kblock)) {
        uint8_t hashed[32];
        sha256(key, key_len, hashed);
        std::memcpy(kblock, hashed, sizeof(hashed));
    } else if (key != nullptr && key_len > 0u) {
        std::memcpy(kblock, key, key_len);
    }

    for (size_t i = 0; i < sizeof(pad); ++i) {
        pad[i] = static_cast<uint8_t>(kblock[i] ^ 0x36u);
    }
    sha256_init(ctx);
    sha256_update(ctx, pad, sizeof(pad));
    if (a != nullptr && alen > 0u) {
        sha256_update(ctx, a, alen);
    }
    if (b != nullptr && blen > 0u) {
        sha256_update(ctx, b, blen);
    }
    sha256_final(ctx, inner);

    for (size_t i = 0; i < sizeof(pad); ++i) {
        pad[i] = static_cast<uint8_t>(kblock[i] ^ 0x5Cu);
    }
    sha256_init(ctx);
    sha256_update(ctx, pad, sizeof(pad));
    sha256_update(ctx, inner, sizeof(inner));
    sha256_final(ctx, out);
}

inline void hmac_sha256(const uint8_t* key, size_t key_len,
                        const uint8_t* msg, size_t msg_len,
                        uint8_t out[32]) noexcept {
    hmac_sha256_parts(key, key_len, msg, msg_len, nullptr, 0u, out);
}

}  // namespace bk::utils

#endif  // BK_UTILS_CRC_HPP
