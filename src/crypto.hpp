// SPDX-License-Identifier: MIT
// The hashes and ciphers of the page's crypto.subtle (and the WebSocket handshake's SHA-1).
#pragma once

#include <quickjs.h>

#include <cstdint>
#include <string>

namespace lwv::crypto {

enum class Hash { Sha1, Sha256, Sha384, Sha512 };

size_t digest_size(Hash h);
std::string digest(Hash h, const std::string &data);
std::string hmac(Hash h, const std::string &key, const std::string &data);
std::string pbkdf2(Hash h, const std::string &password, const std::string &salt, uint32_t iterations, size_t bytes);

// key: 16, 24 or 32 bytes; iv: 16 bytes (CTR: the counter block, of which the last counter_bits count).
std::string aes_cbc_encrypt(const std::string &key, const std::string &iv, const std::string &data);
bool aes_cbc_decrypt(const std::string &key, const std::string &iv, const std::string &data, std::string *out);
std::string aes_ctr(const std::string &key, const std::string &counter, int counter_bits, const std::string &data);
// The tag (tag_bytes) follows the data, as Web Cryptography has it.
std::string aes_gcm_encrypt(const std::string &key, const std::string &iv, const std::string &aad, const std::string &data, size_t tag_bytes);
bool aes_gcm_decrypt(const std::string &key, const std::string &iv, const std::string &aad, const std::string &data, size_t tag_bytes, std::string *out);

// native.digest, hmac, pbkdf2, aes: over ArrayBuffers; the checks on arguments are the prelude's.
void install(JSContext *ctx, JSValueConst native);

}  // namespace lwv::crypto
