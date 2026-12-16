// SPDX-License-Identifier: MIT
#include "crypto.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace lwv::crypto {
namespace {

template <typename T>
T rotr(T x, int n) { return static_cast<T>((x >> n) | (x << (sizeof(T) * 8 - n))); }

template <typename T>
T load_be(const uint8_t *p) {
    T v = 0;
    for (size_t i = 0; i < sizeof(T); ++i) v = static_cast<T>((v << 8) | p[i]);
    return v;
}

template <typename T>
void store_be(uint8_t *p, T v) {
    for (size_t i = sizeof(T); i-- > 0; v = static_cast<T>(v >> 8)) p[i] = static_cast<uint8_t>(v);
}

// SHA-2's constants: the first 64 bits of the fractional parts of the cube roots (K) and square roots (the
// initial state) of the first primes; SHA-256's are their upper halves.
constexpr int kPrimes[80] = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97, 101, 103,
                             107, 109, 113, 127, 131, 137, 139, 149, 151, 157, 163, 167, 173, 179, 181, 191, 193, 197, 199, 211, 223,
                             227, 229, 233, 239, 241, 251, 257, 263, 269, 271, 277, 281, 283, 293, 307, 311, 313, 317, 331, 337, 347,
                             349, 353, 359, 367, 373, 379, 383, 389, 397, 401, 409};

// Is x^power > p * 2^(64*power), for x = root scaled by 2^64 (below 2^68)? In 32-bit limbs.
using Big = std::array<uint32_t, 10>;
Big multiply(const Big &a, const Big &b) {
    Big r{};
    for (size_t i = 0; i < a.size(); ++i) {
        uint64_t carry = 0;
        for (size_t j = 0; i + j < r.size(); ++j) {
            const uint64_t t = static_cast<uint64_t>(a[i]) * b[j] + r[i + j] + carry;
            r[i + j] = static_cast<uint32_t>(t);
            carry = t >> 32;
        }
    }
    return r;
}

uint64_t root_fraction(int p, int power) {
    Big root{};  // root * 2^64, found bit by bit
    for (int bit = 68; bit-- > 0;) {
        Big t = root;
        t[static_cast<size_t>(bit / 32)] |= 1u << (bit % 32);
        Big x = t;
        for (int i = 1; i < power; ++i) x = multiply(x, t);
        Big limit{};
        limit[static_cast<size_t>(2 * power)] = static_cast<uint32_t>(p);
        if (!std::lexicographical_compare(limit.rbegin(), limit.rend(), x.rbegin(), x.rend())) root = t;
    }
    return static_cast<uint64_t>(root[1]) << 32 | root[0];
}

struct Sha2Constants {
    std::array<uint64_t, 80> k{};
    std::array<uint64_t, 16> h{};
    Sha2Constants() {
        for (size_t i = 0; i < 80; ++i) k[i] = root_fraction(kPrimes[i], 3);
        for (size_t i = 0; i < 16; ++i) h[i] = root_fraction(kPrimes[i], 2);
    }
};

const Sha2Constants &sha2() {
    static const Sha2Constants c;
    return c;
}

struct Sha1 {
    static constexpr size_t kBlock = 64, kLength = 8;
    std::array<uint32_t, 5> h{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    void block(const uint8_t *p) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = load_be<uint32_t>(p + 4 * i);
        for (int i = 16; i < 80; ++i) w[i] = rotr(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 31);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            const uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
            const uint32_t k = i < 20 ? 0x5a827999 : i < 40 ? 0x6ed9eba1 : i < 60 ? 0x8f1bbcdc : 0xca62c1d6;
            const uint32_t t = rotr(a, 27) + f + e + k + w[i];
            e = d, d = c, c = rotr(b, 2), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
};

template <typename Word, int Rounds>
struct Sha2 {
    static constexpr size_t kBlock = 16 * sizeof(Word), kLength = 2 * sizeof(Word);
    std::array<Word, 8> h{};
    std::array<Word, Rounds> k{};
    explicit Sha2(bool sha384) {
        const Sha2Constants &c = sha2();
        for (size_t i = 0; i < h.size(); ++i) h[i] = static_cast<Word>(c.h[i + (sha384 ? 8 : 0)] >> (64 - 8 * sizeof(Word)));
        for (size_t i = 0; i < k.size(); ++i) k[i] = static_cast<Word>(c.k[i] >> (64 - 8 * sizeof(Word)));
    }
    void block(const uint8_t *p) {
        constexpr bool big = sizeof(Word) == 8;
        Word w[Rounds];
        for (int i = 0; i < 16; ++i) w[i] = load_be<Word>(p + sizeof(Word) * static_cast<size_t>(i));
        for (int i = 16; i < Rounds; ++i) {
            const Word x = w[i - 15], y = w[i - 2];
            const Word s0 = big ? rotr(x, 1) ^ rotr(x, 8) ^ (x >> 7) : rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3);
            const Word s1 = big ? rotr(y, 19) ^ rotr(y, 61 % (8 * sizeof(Word))) ^ (y >> 6) : rotr(y, 17) ^ rotr(y, 19) ^ (y >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::array<Word, 8> v = h;
        for (int i = 0; i < Rounds; ++i) {
            const Word e = v[4], a = v[0];
            const Word s1 = big ? rotr(e, 14) ^ rotr(e, 18) ^ rotr(e, 41 % (8 * sizeof(Word))) : rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const Word t1 = v[7] + s1 + ((e & v[5]) ^ (~e & v[6])) + k[static_cast<size_t>(i)] + w[i];
            const Word s0 = big ? rotr(a, 28) ^ rotr(a, 34 % (8 * sizeof(Word))) ^ rotr(a, 39 % (8 * sizeof(Word))) : rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const Word t2 = s0 + ((a & v[1]) ^ (a & v[2]) ^ (v[1] & v[2]));
            v = {static_cast<Word>(t1 + t2), v[0], v[1], v[2], static_cast<Word>(v[3] + t1), v[4], v[5], v[6]};
        }
        for (size_t i = 0; i < h.size(); ++i) h[i] += v[i];
    }
};

// Absorbs data in pieces; `before` is what the state has absorbed already (whole blocks).
template <typename S>
std::string finish(S state, const std::string &data, size_t size, size_t before = 0) {
    const auto *p = reinterpret_cast<const uint8_t *>(data.data());
    size_t n = data.size();
    for (; n >= S::kBlock; n -= S::kBlock, p += S::kBlock) state.block(p);
    uint8_t last[2 * 128] = {};
    if (n > 0) std::memcpy(last, p, n);
    last[n] = 0x80;
    const size_t total = n + 1 + S::kLength <= S::kBlock ? S::kBlock : 2 * S::kBlock;
    store_be<uint64_t>(last + total - 8, static_cast<uint64_t>(before + data.size()) * 8);
    for (size_t i = 0; i < total; i += S::kBlock) state.block(last + i);
    std::string out(sizeof(state.h), '\0');
    for (size_t i = 0; i < state.h.size(); ++i) store_be(reinterpret_cast<uint8_t *>(&out[i * sizeof(state.h[0])]), state.h[i]);
    out.resize(size);
    return out;
}

template <typename F>
auto with_state(Hash h, F f) {
    switch (h) {
        case Hash::Sha1: return f(Sha1{});
        case Hash::Sha256: return f(Sha2<uint32_t, 64>(false));
        default: return f(Sha2<uint64_t, 80>(h == Hash::Sha384));
    }
}

// HMAC with the key's two blocks absorbed once, for PBKDF2's many rounds.
template <typename S>
struct Hmac {
    S inner, outer;
    size_t size;
    Hmac(S start, Hash h, std::string key) : inner(start), outer(start), size(digest_size(h)) {
        if (key.size() > S::kBlock) key = digest(h, key);
        key.resize(S::kBlock, '\0');
        std::string i = key, o = key;
        for (char &c : i) c = static_cast<char>(c ^ 0x36);
        for (char &c : o) c = static_cast<char>(c ^ 0x5c);
        inner.block(reinterpret_cast<const uint8_t *>(i.data()));
        outer.block(reinterpret_cast<const uint8_t *>(o.data()));
    }
    std::string operator()(const std::string &data) const {
        return finish(outer, finish(inner, data, size, S::kBlock), size, S::kBlock);
    }
};

// --- AES ------------------------------------------------------------------------------------------

struct AesTables {
    uint8_t sbox[256], inverse[256];
    uint32_t enc[256], dec[256];  // the first table of each; the others are its rotations
    AesTables() {
        uint8_t p = 1, q = 1;
        do {  // p runs over the field (times 3), q over the inverses (divided by 3)
            p = static_cast<uint8_t>(p ^ (p << 1) ^ ((p & 0x80) != 0 ? 0x1b : 0));
            q = static_cast<uint8_t>(q ^ (q << 1));
            q = static_cast<uint8_t>(q ^ (q << 2));
            q = static_cast<uint8_t>(q ^ (q << 4));
            if ((q & 0x80) != 0) q ^= 0x09;
            const auto rot = [q](int n) { return static_cast<uint8_t>((q << n) | (q >> (8 - n))); };
            sbox[p] = static_cast<uint8_t>(q ^ rot(1) ^ rot(2) ^ rot(3) ^ rot(4) ^ 0x63);
        } while (p != 1);
        sbox[0] = 0x63;
        for (int i = 0; i < 256; ++i) inverse[sbox[i]] = static_cast<uint8_t>(i);
        for (int i = 0; i < 256; ++i) {
            const uint32_t s = sbox[i], d = inverse[i];
            enc[i] = times(s, 2) << 24 | s << 16 | s << 8 | times(s, 3);
            dec[i] = times(d, 14) << 24 | times(d, 9) << 16 | times(d, 13) << 8 | times(d, 11);
        }
    }
    static uint32_t times(uint32_t a, int b) {
        uint32_t r = 0;
        for (; b != 0; b >>= 1) {
            if ((b & 1) != 0) r ^= a;
            a = (a << 1) ^ ((a & 0x80) != 0 ? 0x11b : 0);
        }
        return r & 0xff;
    }
};

const AesTables &tables() {
    static const AesTables t;
    return t;
}

class Aes {
 public:
    explicit Aes(const std::string &key) : t_(tables()) {
        const size_t n = key.size() / 4;
        rounds_ = n + 6;
        for (size_t i = 0; i < n; ++i) enc_[i] = load_be<uint32_t>(reinterpret_cast<const uint8_t *>(key.data()) + 4 * i);
        uint32_t rcon = 1;
        for (size_t i = n; i < 4 * (rounds_ + 1); ++i) {
            uint32_t w = enc_[i - 1];
            if (i % n == 0) {
                w = sub(rotr(w, 24)) ^ (rcon << 24);
                rcon = AesTables::times(rcon, 2);
            } else if (n > 6 && i % n == 4) {
                w = sub(w);
            }
            enc_[i] = enc_[i - n] ^ w;
        }
        for (size_t r = 0; r <= rounds_; ++r) {
            for (size_t i = 0; i < 4; ++i) {
                uint32_t w = enc_[4 * (rounds_ - r) + i];
                if (r > 0 && r < rounds_) {
                    w = t_.dec[t_.sbox[w >> 24]] ^ rotr(t_.dec[t_.sbox[w >> 16 & 255]], 8) ^ rotr(t_.dec[t_.sbox[w >> 8 & 255]], 16) ^
                        rotr(t_.dec[t_.sbox[w & 255]], 24);
                }
                dec_[4 * r + i] = w;
            }
        }
    }
    void encrypt(const uint8_t *in, uint8_t *out) const { run(in, out, enc_, t_.enc, t_.sbox, 1); }
    void decrypt(const uint8_t *in, uint8_t *out) const { run(in, out, dec_, t_.dec, t_.inverse, 3); }

 private:
    uint32_t sub(uint32_t w) const {
        return static_cast<uint32_t>(t_.sbox[w >> 24]) << 24 | static_cast<uint32_t>(t_.sbox[w >> 16 & 255]) << 16 |
               static_cast<uint32_t>(t_.sbox[w >> 8 & 255]) << 8 | t_.sbox[w & 255];
    }
    // step: which way the rows shift
    void run(const uint8_t *in, uint8_t *out, const uint32_t *k, const uint32_t *table, const uint8_t *box, size_t step) const {
        uint32_t s[4], n[4];
        for (size_t i = 0; i < 4; ++i) s[i] = load_be<uint32_t>(in + 4 * i) ^ *k++;
        for (size_t r = 1; r < rounds_; ++r) {
            for (size_t i = 0; i < 4; ++i) {
                n[i] = table[s[i] >> 24] ^ rotr(table[s[(i + step) & 3] >> 16 & 255], 8) ^ rotr(table[s[(i + 2) & 3] >> 8 & 255], 16) ^
                       rotr(table[s[(i + 3 * step) & 3] & 255], 24) ^ *k++;
            }
            std::memcpy(s, n, sizeof s);
        }
        for (size_t i = 0; i < 4; ++i) {
            const uint32_t w = static_cast<uint32_t>(box[s[i] >> 24]) << 24 | static_cast<uint32_t>(box[s[(i + step) & 3] >> 16 & 255]) << 16 |
                               static_cast<uint32_t>(box[s[(i + 2) & 3] >> 8 & 255]) << 8 | box[s[(i + 3 * step) & 3] & 255];
            store_be(out + 4 * i, w ^ *k++);
        }
    }
    const AesTables &t_;
    size_t rounds_;
    uint32_t enc_[60]{}, dec_[60]{};
};

const uint8_t *u8(const std::string &s) { return reinterpret_cast<const uint8_t *>(s.data()); }
uint8_t *u8(std::string &s) { return reinterpret_cast<uint8_t *>(&s[0]); }

// GHASH, four bits at a time.
class Ghash {
 public:
    explicit Ghash(const uint8_t *key) {
        uint64_t hi = load_be<uint64_t>(key), lo = load_be<uint64_t>(key + 8);
        for (int i = 8; i > 0; i >>= 1) {
            hi_[i] = hi, lo_[i] = lo;
            const bool out = (lo & 1) != 0;
            lo = hi << 63 | lo >> 1;
            hi = (hi >> 1) ^ (out ? 0xe100000000000000ull : 0);
        }
        for (int i = 2; i < 16; i <<= 1) {
            for (int j = 1; j < i; ++j) hi_[i + j] = hi_[i] ^ hi_[j], lo_[i + j] = lo_[i] ^ lo_[j];
        }
        for (uint32_t i = 0; i < 16; ++i) {  // what four bits shifted out put back
            uint32_t r = i;
            for (int b = 0; b < 4; ++b) r = (r >> 1) ^ ((r & 1) != 0 ? 0xe1000000u >> 12 : 0);
            rest_[i] = static_cast<uint64_t>(r) << 44;
        }
    }
    void add(const std::string &data) {
        for (size_t i = 0; i < data.size(); i += 16) {
            uint8_t b[16] = {};
            std::memcpy(b, data.data() + i, std::min<size_t>(16, data.size() - i));
            block(b);
        }
    }
    void block(const uint8_t *b) {
        const uint64_t xh = h_ ^ load_be<uint64_t>(b), xl = l_ ^ load_be<uint64_t>(b + 8);
        uint64_t zh = 0, zl = 0;
        for (int i = 0; i < 32; ++i) {
            const uint32_t nibble = static_cast<uint32_t>((i < 16 ? xl >> (4 * i) : xh >> (4 * (i - 16))) & 15);
            if (i > 0) {
                const uint32_t out = static_cast<uint32_t>(zl & 15);
                zl = zh << 60 | zl >> 4;
                zh = (zh >> 4) ^ rest_[out];
            }
            zh ^= hi_[nibble], zl ^= lo_[nibble];
        }
        h_ = zh, l_ = zl;
    }
    void result(uint8_t *out) const { store_be(out, h_), store_be(out + 8, l_); }

 private:
    uint64_t hi_[16]{}, lo_[16]{}, rest_[16]{}, h_ = 0, l_ = 0;
};

// Encrypts and decrypts alike; the counter wraps within its last bits.
std::string counter_mode(const Aes &aes, const uint8_t *start, int bits, const std::string &data) {
    uint8_t counter[16], pad[16];
    std::memcpy(counter, start, 16);
    std::string out(data.size(), '\0');
    for (size_t i = 0; i < data.size(); i += 16) {
        aes.encrypt(counter, pad);
        for (size_t j = i; j < std::min(i + 16, data.size()); ++j) out[j] = static_cast<char>(u8(data)[j] ^ pad[j - i]);
        int left = bits;
        for (int at = 15; left > 0; --at, left -= 8) {
            const uint8_t mask = left >= 8 ? 0xff : static_cast<uint8_t>((1 << left) - 1);
            const auto next = static_cast<uint8_t>((counter[at] + 1) & mask);
            counter[at] = static_cast<uint8_t>((counter[at] & ~mask) | next);
            if (next != 0) break;
        }
    }
    return out;
}

struct Gcm {
    Aes aes;
    uint8_t key[16] = {}, first[16] = {};
    Gcm(const std::string &k, const std::string &iv) : aes(k) {
        const uint8_t zero[16] = {};
        aes.encrypt(zero, key);
        if (iv.size() == 12) {
            std::memcpy(first, iv.data(), 12);
            first[15] = 1;
        } else {
            Ghash g(key);
            g.add(iv);
            uint8_t sizes[16] = {};
            store_be<uint64_t>(sizes + 8, static_cast<uint64_t>(iv.size()) * 8);
            g.block(sizes);
            g.result(first);
        }
    }
    std::string crypt(const std::string &data) const {
        uint8_t second[16];
        std::memcpy(second, first, 16);
        store_be(second + 12, load_be<uint32_t>(second + 12) + 1);
        return counter_mode(aes, second, 32, data);
    }
    std::string tag(const std::string &aad, const std::string &sealed) const {
        Ghash g(key);
        g.add(aad);
        g.add(sealed);
        uint8_t sizes[16];
        store_be<uint64_t>(sizes, static_cast<uint64_t>(aad.size()) * 8);
        store_be<uint64_t>(sizes + 8, static_cast<uint64_t>(sealed.size()) * 8);
        g.block(sizes);
        std::string t(16, '\0');
        g.result(u8(t));
        uint8_t pad[16];
        aes.encrypt(first, pad);
        for (size_t i = 0; i < 16; ++i) t[i] = static_cast<char>(u8(t)[i] ^ pad[i]);
        return t;
    }
};

}  // namespace

size_t digest_size(Hash h) { return h == Hash::Sha1 ? 20 : h == Hash::Sha256 ? 32 : h == Hash::Sha384 ? 48 : 64; }

std::string digest(Hash h, const std::string &data) {
    return with_state(h, [&](auto s) { return finish(s, data, digest_size(h)); });
}

std::string hmac(Hash h, const std::string &key, const std::string &data) {
    return with_state(h, [&](auto s) { return Hmac<decltype(s)>(s, h, key)(data); });
}

std::string pbkdf2(Hash h, const std::string &password, const std::string &salt, uint32_t iterations, size_t bytes) {
    return with_state(h, [&](auto s) {
        const Hmac<decltype(s)> mac(s, h, password);
        std::string out;
        for (uint32_t i = 1; out.size() < bytes; ++i) {
            uint8_t n[4];
            store_be(n, i);
            std::string u = mac(salt + std::string(reinterpret_cast<char *>(n), 4)), t = u;
            for (uint32_t j = 1; j < iterations; ++j) {
                u = mac(u);
                for (size_t x = 0; x < t.size(); ++x) t[x] = static_cast<char>(t[x] ^ u[x]);
            }
            out += t;
        }
        out.resize(bytes);
        return out;
    });
}

std::string aes_cbc_encrypt(const std::string &key, const std::string &iv, const std::string &data) {
    const Aes aes(key);
    const size_t pad = 16 - data.size() % 16;
    std::string out = data + std::string(pad, static_cast<char>(pad));
    const uint8_t *previous = u8(iv);
    for (size_t i = 0; i < out.size(); i += 16) {
        uint8_t *b = u8(out) + i;
        for (size_t j = 0; j < 16; ++j) b[j] ^= previous[j];
        aes.encrypt(b, b);
        previous = b;
    }
    return out;
}

bool aes_cbc_decrypt(const std::string &key, const std::string &iv, const std::string &data, std::string *out) {
    if (data.empty() || data.size() % 16 != 0) return false;
    const Aes aes(key);
    out->assign(data.size(), '\0');
    const uint8_t *previous = u8(iv);
    for (size_t i = 0; i < data.size(); i += 16) {
        uint8_t *b = u8(*out) + i;
        aes.decrypt(u8(data) + i, b);
        for (size_t j = 0; j < 16; ++j) b[j] ^= previous[j];
        previous = u8(data) + i;
    }
    const size_t pad = u8(*out)[out->size() - 1];
    if (pad == 0 || pad > 16) return false;
    for (size_t i = 1; i <= pad; ++i)
        if (u8(*out)[out->size() - i] != pad) return false;
    out->resize(out->size() - pad);
    return true;
}

std::string aes_ctr(const std::string &key, const std::string &counter, int counter_bits, const std::string &data) {
    return counter_mode(Aes(key), u8(counter), counter_bits, data);
}

std::string aes_gcm_encrypt(const std::string &key, const std::string &iv, const std::string &aad, const std::string &data, size_t tag_bytes) {
    const Gcm gcm(key, iv);
    const std::string sealed = gcm.crypt(data);
    return sealed + gcm.tag(aad, sealed).substr(0, tag_bytes);
}

bool aes_gcm_decrypt(const std::string &key, const std::string &iv, const std::string &aad, const std::string &data, size_t tag_bytes, std::string *out) {
    if (data.size() < tag_bytes) return false;
    const Gcm gcm(key, iv);
    const std::string sealed = data.substr(0, data.size() - tag_bytes), tag = gcm.tag(aad, sealed);
    uint8_t differs = 0;
    for (size_t i = 0; i < tag_bytes; ++i) differs = static_cast<uint8_t>(differs | (tag[i] ^ data[sealed.size() + i]));
    if (differs != 0) return false;
    *out = gcm.crypt(sealed);
    return true;
}

namespace {

enum Function { F_DIGEST, F_HMAC, F_PBKDF2, F_AES };

JSValue call(JSContext *ctx, JSValueConst, int, JSValueConst *argv, int magic) {
    bool ok = true;
    auto bytes = [&](int i) {
        size_t n = 0;
        const uint8_t *p = JS_GetArrayBuffer(ctx, &n, argv[i]);
        if (p == nullptr && JS_HasException(ctx)) ok = false;
        return p != nullptr ? std::string(reinterpret_cast<const char *>(p), n) : std::string();
    };
    auto number = [&](int i) {
        int64_t v = 0;
        if (JS_ToInt64(ctx, &v, argv[i]) != 0) ok = false;
        return v;
    };
    // arguments: what to do, then buffers
    const int64_t what = number(0);
    const Hash h = static_cast<Hash>(std::clamp<int64_t>(what, 0, 3));
    std::string out;
    bool done = true;
    switch (magic) {
        case F_DIGEST: {
            const std::string data = bytes(1);
            if (ok) out = digest(h, data);
            break;
        }
        case F_HMAC: {
            const std::string key = bytes(1), data = bytes(2);
            if (ok) out = hmac(h, key, data);
            break;
        }
        case F_PBKDF2: {  // (hash, password, salt, iterations, bytes)
            const std::string password = bytes(1), salt = bytes(2);
            const int64_t iterations = number(3), size = number(4);
            if (ok) out = pbkdf2(h, password, salt, static_cast<uint32_t>(std::clamp<int64_t>(iterations, 1, UINT32_MAX)), static_cast<size_t>(std::clamp<int64_t>(size, 0, 1 << 20)));
            break;
        }
        case F_AES: {  // (0 CBC, 1 CTR, 2 GCM; +4 to decrypt, key, iv, data, counter bits or tag bytes, additional data)
            const std::string key = bytes(1), iv = bytes(2), data = bytes(3);
            const int64_t size = number(4);
            const std::string aad = bytes(5);
            if (!ok) break;
            const int mode = static_cast<int>(what & 3);
            if ((key.size() != 16 && key.size() != 24 && key.size() != 32) || (mode != 2 && iv.size() != 16) || (mode == 1 && (size < 1 || size > 128)) ||
                (mode == 2 && (size < 4 || size > 16)))
                return JS_ThrowTypeError(ctx, "aes: bad arguments");
            if (mode == 1) out = aes_ctr(key, iv, static_cast<int>(size), data);
            else if (mode == 0 && what < 4) out = aes_cbc_encrypt(key, iv, data);
            else if (mode == 0) done = aes_cbc_decrypt(key, iv, data, &out);
            else if (what < 4) out = aes_gcm_encrypt(key, iv, aad, data, static_cast<size_t>(size));
            else done = aes_gcm_decrypt(key, iv, aad, data, static_cast<size_t>(size), &out);
            break;
        }
        default: break;
    }
    if (!ok) return JS_EXCEPTION;
    if (!done) return JS_NULL;
    return JS_NewArrayBufferCopy(ctx, u8(out), out.size());
}

}  // namespace

void install(JSContext *ctx, JSValueConst native) {
    JS_SetPropertyStr(ctx, native, "digest", JS_NewCFunctionMagic(ctx, call, "digest", 2, JS_CFUNC_generic_magic, F_DIGEST));
    JS_SetPropertyStr(ctx, native, "hmac", JS_NewCFunctionMagic(ctx, call, "hmac", 3, JS_CFUNC_generic_magic, F_HMAC));
    JS_SetPropertyStr(ctx, native, "pbkdf2", JS_NewCFunctionMagic(ctx, call, "pbkdf2", 5, JS_CFUNC_generic_magic, F_PBKDF2));
    JS_SetPropertyStr(ctx, native, "aes", JS_NewCFunctionMagic(ctx, call, "aes", 6, JS_CFUNC_generic_magic, F_AES));
}

}  // namespace lwv::crypto
