// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file webcrypto_algorithms.cpp
 * @brief The Web Cryptography API's algorithms on OpenSSL (see webcrypto_algorithms.hpp)
 *
 * Needs OpenSSL 3.0 or later (keys are built and read through OSSL_PARAM).
 */

#include "scripting/webcrypto_algorithms.hpp"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/obj_mac.h>
#include <openssl/objects.h>
#include <openssl/param_build.h>
#include <openssl/params.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstring>

namespace Zepra::WebCore::WebCrypto {

namespace {

// ----------------------------------------------------------------------------
// Errors and OpenSSL handles
// ----------------------------------------------------------------------------

[[noreturn]] void fail(const char* name, const std::string& message) {
    ERR_clear_error();
    throw CryptoError{name, message};
}

[[noreturn]] void notSupported(const std::string& message) { fail("NotSupportedError", message); }
[[noreturn]] void invalidAccess(const std::string& message) { fail("InvalidAccessError", message); }
[[noreturn]] void dataError(const std::string& message) { fail("DataError", message); }
[[noreturn]] void operationError(const std::string& message) { fail("OperationError", message); }
[[noreturn]] void syntaxError(const std::string& message) { fail("SyntaxError", message); }

template <typename T, void (*Free)(T*)>
struct Releaser {
    void operator()(T* p) const { if (p) Free(p); }
};

using MdCtx = std::unique_ptr<EVP_MD_CTX, Releaser<EVP_MD_CTX, EVP_MD_CTX_free>>;
using CipherCtx = std::unique_ptr<EVP_CIPHER_CTX, Releaser<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free>>;
using PKeyCtx = std::unique_ptr<EVP_PKEY_CTX, Releaser<EVP_PKEY_CTX, EVP_PKEY_CTX_free>>;
using BigNum = std::unique_ptr<BIGNUM, Releaser<BIGNUM, BN_clear_free>>;
using EcdsaSig = std::unique_ptr<ECDSA_SIG, Releaser<ECDSA_SIG, ECDSA_SIG_free>>;
using ParamBuilder = std::unique_ptr<OSSL_PARAM_BLD, Releaser<OSSL_PARAM_BLD, OSSL_PARAM_BLD_free>>;
using ParamList = std::unique_ptr<OSSL_PARAM, Releaser<OSSL_PARAM, OSSL_PARAM_free>>;
using Pkcs8Info = std::unique_ptr<PKCS8_PRIV_KEY_INFO, Releaser<PKCS8_PRIV_KEY_INFO, PKCS8_PRIV_KEY_INFO_free>>;

using PKey = std::shared_ptr<EVP_PKEY>;

PKey adopt(EVP_PKEY* key) { return PKey(key, [](EVP_PKEY* k) { EVP_PKEY_free(k); }); }

/// A pointer OpenSSL accepts for `bytes`, also when it is empty
const unsigned char* ptr(const Bytes& bytes) {
    static const unsigned char none = 0;
    return bytes.empty() ? &none : bytes.data();
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// ----------------------------------------------------------------------------
// Tables
// ----------------------------------------------------------------------------

struct AlgorithmEntry {
    Algorithm algorithm;
    const char* name;
};

constexpr AlgorithmEntry kAlgorithms[] = {
    {Algorithm::Sha1, "SHA-1"},
    {Algorithm::Sha256, "SHA-256"},
    {Algorithm::Sha384, "SHA-384"},
    {Algorithm::Sha512, "SHA-512"},
    {Algorithm::Hmac, "HMAC"},
    {Algorithm::AesGcm, "AES-GCM"},
    {Algorithm::AesCbc, "AES-CBC"},
    {Algorithm::AesCtr, "AES-CTR"},
    {Algorithm::AesKw, "AES-KW"},
    {Algorithm::Pbkdf2, "PBKDF2"},
    {Algorithm::Hkdf, "HKDF"},
    {Algorithm::Ecdsa, "ECDSA"},
    {Algorithm::Ecdh, "ECDH"},
    {Algorithm::RsassaPkcs1, "RSASSA-PKCS1-v1_5"},
    {Algorithm::RsaPss, "RSA-PSS"},
    {Algorithm::RsaOaep, "RSA-OAEP"},
    {Algorithm::Ed25519, "Ed25519"},
    {Algorithm::X25519, "X25519"},
};

struct UsageEntry {
    uint32_t bit;
    const char* name;
};

constexpr UsageEntry kUsages[] = {
    {UsageEncrypt, "encrypt"},   {UsageDecrypt, "decrypt"},       {UsageSign, "sign"},
    {UsageVerify, "verify"},     {UsageDeriveKey, "deriveKey"},   {UsageDeriveBits, "deriveBits"},
    {UsageWrapKey, "wrapKey"},   {UsageUnwrapKey, "unwrapKey"},
};

const EVP_MD* md(Hash hash) {
    switch (hash) {
        case Hash::Sha1: return EVP_sha1();
        case Hash::Sha256: return EVP_sha256();
        case Hash::Sha384: return EVP_sha384();
        case Hash::Sha512: return EVP_sha512();
        case Hash::None: break;
    }
    notSupported("The hash algorithm is not supported");
}

size_t hashBytes(Hash hash) {
    switch (hash) {
        case Hash::Sha1: return 20;
        case Hash::Sha256: return 32;
        case Hash::Sha384: return 48;
        case Hash::Sha512: return 64;
        case Hash::None: break;
    }
    return 0;
}

/// The block size of the hash in bits: the default length of an HMAC key
uint32_t hashBlockBits(Hash hash) {
    return hash == Hash::Sha384 || hash == Hash::Sha512 ? 1024 : 512;
}

struct CurveInfo {
    int nid;
    const char* group;     // OpenSSL's name
    size_t fieldBytes;     // one coordinate, and one half of an ECDSA signature
    const char* jwsAlg;    // the JWK "alg" of an ECDSA key on this curve
};

CurveInfo curveInfo(Curve curve) {
    switch (curve) {
        case Curve::P256: return {NID_X9_62_prime256v1, "prime256v1", 32, "ES256"};
        case Curve::P384: return {NID_secp384r1, "secp384r1", 48, "ES384"};
        case Curve::P521: return {NID_secp521r1, "secp521r1", 66, "ES512"};
        case Curve::None: break;
    }
    notSupported("The named curve is not supported");
}

bool isAes(Algorithm a) {
    return a == Algorithm::AesGcm || a == Algorithm::AesCbc || a == Algorithm::AesCtr || a == Algorithm::AesKw;
}
bool isRsa(Algorithm a) {
    return a == Algorithm::RsassaPkcs1 || a == Algorithm::RsaPss || a == Algorithm::RsaOaep;
}
bool isEc(Algorithm a) { return a == Algorithm::Ecdsa || a == Algorithm::Ecdh; }
bool isOkp(Algorithm a) { return a == Algorithm::Ed25519 || a == Algorithm::X25519; }

/// The usages a secret key of the algorithm may have
uint32_t secretUsages(Algorithm a) {
    switch (a) {
        case Algorithm::Hmac: return UsageSign | UsageVerify;
        case Algorithm::AesGcm:
        case Algorithm::AesCbc:
        case Algorithm::AesCtr: return UsageEncrypt | UsageDecrypt | UsageWrapKey | UsageUnwrapKey;
        case Algorithm::AesKw: return UsageWrapKey | UsageUnwrapKey;
        case Algorithm::Pbkdf2:
        case Algorithm::Hkdf: return UsageDeriveKey | UsageDeriveBits;
        default: return 0;
    }
}

uint32_t publicUsages(Algorithm a) {
    switch (a) {
        case Algorithm::Ecdsa:
        case Algorithm::Ed25519:
        case Algorithm::RsassaPkcs1:
        case Algorithm::RsaPss: return UsageVerify;
        case Algorithm::RsaOaep: return UsageEncrypt | UsageWrapKey;
        default: return 0;   // ECDH, X25519
    }
}

uint32_t privateUsages(Algorithm a) {
    switch (a) {
        case Algorithm::Ecdsa:
        case Algorithm::Ed25519:
        case Algorithm::RsassaPkcs1:
        case Algorithm::RsaPss: return UsageSign;
        case Algorithm::RsaOaep: return UsageDecrypt | UsageUnwrapKey;
        case Algorithm::Ecdh:
        case Algorithm::X25519: return UsageDeriveKey | UsageDeriveBits;
        default: return 0;
    }
}

void requireUsagesWithin(uint32_t usages, uint32_t allowed) {
    if (usages & ~allowed) syntaxError("The key usages are not allowed for this algorithm or key type");
}

Bytes randomBytes(size_t count) {
    Bytes out(count);
    if (count && RAND_bytes(out.data(), static_cast<int>(count)) != 1) operationError("No random bytes available");
    return out;
}

// ----------------------------------------------------------------------------
// Hashes and HMAC
// ----------------------------------------------------------------------------

Bytes hmac(Hash hash, const Bytes& key, const Bytes& data) {
    Bytes out(EVP_MAX_MD_SIZE);
    unsigned int length = 0;
    if (key.size() > INT_MAX ||
        !HMAC(md(hash), ptr(key), static_cast<int>(key.size()), ptr(data), data.size(), out.data(), &length)) {
        operationError("HMAC failed");
    }
    out.resize(length);
    return out;
}

/// HKDF (RFC 5869): extract with `salt`, then expand with `info` to `length` bytes
Bytes hkdf(Hash hash, const Bytes& keyMaterial, const Bytes& salt, const Bytes& info, size_t length) {
    const size_t hashLength = hashBytes(hash);
    if (length > 255 * hashLength) operationError("The derived length is too long for HKDF");
    const Bytes pseudoRandomKey = hmac(hash, salt.empty() ? Bytes(hashLength, 0) : salt, keyMaterial);
    Bytes out;
    Bytes block;
    for (unsigned counter = 1; out.size() < length; ++counter) {
        Bytes input = block;
        input.insert(input.end(), info.begin(), info.end());
        input.push_back(static_cast<uint8_t>(counter));
        block = hmac(hash, pseudoRandomKey, input);
        out.insert(out.end(), block.begin(), block.end());
    }
    out.resize(length);
    return out;
}

// ----------------------------------------------------------------------------
// AES
// ----------------------------------------------------------------------------

const EVP_CIPHER* aesCipher(Algorithm algorithm, size_t keyBytes) {
    const int index = keyBytes == 16 ? 0 : keyBytes == 24 ? 1 : keyBytes == 32 ? 2 : -1;
    if (index < 0) operationError("The AES key has an invalid length");
    switch (algorithm) {
        case Algorithm::AesCbc:
            return index == 0 ? EVP_aes_128_cbc() : index == 1 ? EVP_aes_192_cbc() : EVP_aes_256_cbc();
        case Algorithm::AesCtr:
            return index == 0 ? EVP_aes_128_ctr() : index == 1 ? EVP_aes_192_ctr() : EVP_aes_256_ctr();
        case Algorithm::AesGcm:
            return index == 0 ? EVP_aes_128_gcm() : index == 1 ? EVP_aes_192_gcm() : EVP_aes_256_gcm();
        case Algorithm::AesKw:
            return index == 0 ? EVP_aes_128_wrap() : index == 1 ? EVP_aes_192_wrap() : EVP_aes_256_wrap();
        default: break;
    }
    notSupported("Not an AES algorithm");
}

void requireCipherSize(const Bytes& data) {
    if (data.size() > static_cast<size_t>(INT_MAX) - 64) operationError("The data is too long");
}

/// One pass of a cipher that needs no settings but key and iv (`iv` null: the cipher's default)
Bytes runCipher(const EVP_CIPHER* cipher, const Bytes& key, const unsigned char* iv, const unsigned char* in,
                size_t inLength, bool encrypting, bool keyWrap, const char* failure) {
    CipherCtx ctx(EVP_CIPHER_CTX_new());
    if (!ctx) operationError(failure);
    if (keyWrap) EVP_CIPHER_CTX_set_flags(ctx.get(), EVP_CIPHER_CTX_FLAG_WRAP_ALLOW);
    if (EVP_CipherInit_ex(ctx.get(), cipher, nullptr, key.data(), iv, encrypting ? 1 : 0) != 1) operationError(failure);
    Bytes out(inLength + 64);
    int first = 0, last = 0;
    if (EVP_CipherUpdate(ctx.get(), out.data(), &first, in, static_cast<int>(inLength)) != 1) operationError(failure);
    if (EVP_CipherFinal_ex(ctx.get(), out.data() + first, &last) != 1) operationError(failure);
    out.resize(static_cast<size_t>(first + last));
    return out;
}

Bytes aesCbc(const Params& params, const Key& key, const Bytes& data, bool encrypting) {
    if (params.iv.size() != 16) operationError("The AES-CBC iv must be 16 bytes");
    requireCipherSize(data);
    return runCipher(aesCipher(Algorithm::AesCbc, key.secret.size()), key.secret, params.iv.data(), ptr(data),
                     data.size(), encrypting, false,
                     encrypting ? "AES-CBC encryption failed" : "AES-CBC decryption failed");
}

uint64_t readBigEndian64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

/// AES-CTR where only the last `length` bits of the counter block count up
/// and wrap to zero; the other bits stay (the standard's counter block)
Bytes aesCtr(const Params& params, const Key& key, const Bytes& data) {
    if (params.iv.size() != 16) operationError("The AES-CTR counter must be 16 bytes");
    const uint32_t bits = params.length.value_or(0);
    if (bits == 0 || bits > 128) operationError("The AES-CTR counter length must be between 1 and 128");
    requireCipherSize(data);
    const EVP_CIPHER* cipher = aesCipher(Algorithm::AesCtr, key.secret.size());
    const uint64_t blocks = (static_cast<uint64_t>(data.size()) + 15) / 16;
    if (bits < 64 && blocks > (uint64_t{1} << bits)) operationError("The data is too long for the AES-CTR counter length");

    // How many blocks until the counting bits wrap; 0 when that is more than fits 64 bits
    uint64_t untilWrap = 0;
    if (bits < 128) {
        const uint64_t high = readBigEndian64(params.iv.data());
        const uint64_t low = readBigEndian64(params.iv.data() + 8);
        if (bits <= 64) {
            const uint64_t mask = bits == 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
            untilWrap = (mask - (low & mask)) + 1;
        } else {
            const uint64_t highMask = (uint64_t{1} << (bits - 64)) - 1;
            if ((high & highMask) == highMask) untilWrap = ~low + 1;
        }
    }
    if (untilWrap == 0 || blocks <= untilWrap) {
        return runCipher(cipher, key.secret, params.iv.data(), ptr(data), data.size(), true, false, "AES-CTR failed");
    }
    // The counter wraps inside the data: the second part starts again at zero
    const size_t firstLength = static_cast<size_t>(untilWrap) * 16;
    Bytes out = runCipher(cipher, key.secret, params.iv.data(), data.data(), firstLength, true, false, "AES-CTR failed");
    Bytes counter = params.iv;
    for (uint32_t bit = 0; bit < bits; ++bit) counter[15 - bit / 8] &= static_cast<uint8_t>(~(1u << (bit % 8)));
    Bytes rest = runCipher(cipher, key.secret, counter.data(), data.data() + firstLength, data.size() - firstLength,
                           true, false, "AES-CTR failed");
    out.insert(out.end(), rest.begin(), rest.end());
    return out;
}

size_t gcmTagBytes(const Params& params) {
    const uint32_t bits = params.tagLength.value_or(128);
    switch (bits) {
        case 32: case 64: case 96: case 104: case 112: case 120: case 128: return bits / 8;
        default: break;
    }
    operationError("The AES-GCM tag length is not valid");
}

Bytes aesGcmEncrypt(const Params& params, const Key& key, const Bytes& data) {
    const size_t tagBytes = gcmTagBytes(params);
    if (params.iv.empty() || params.iv.size() > INT_MAX) operationError("The AES-GCM iv is not valid");
    requireCipherSize(data);
    requireCipherSize(params.additionalData);
    const char* failure = "AES-GCM encryption failed";
    CipherCtx ctx(EVP_CIPHER_CTX_new());
    if (!ctx || EVP_EncryptInit_ex(ctx.get(), aesCipher(Algorithm::AesGcm, key.secret.size()), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(params.iv.size()), nullptr) != 1 ||
        EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key.secret.data(), params.iv.data()) != 1) {
        operationError(failure);
    }
    int n = 0;
    if (!params.additionalData.empty() &&
        EVP_EncryptUpdate(ctx.get(), nullptr, &n, params.additionalData.data(),
                          static_cast<int>(params.additionalData.size())) != 1) {
        operationError(failure);
    }
    Bytes out(data.size() + 32);
    int first = 0, last = 0;
    if (!data.empty() && EVP_EncryptUpdate(ctx.get(), out.data(), &first, data.data(), static_cast<int>(data.size())) != 1) {
        operationError(failure);
    }
    if (EVP_EncryptFinal_ex(ctx.get(), out.data() + first, &last) != 1) operationError(failure);
    unsigned char tag[16];
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, 16, tag) != 1) operationError(failure);
    out.resize(static_cast<size_t>(first + last));
    out.insert(out.end(), tag, tag + tagBytes);
    return out;
}

Bytes aesGcmDecrypt(const Params& params, const Key& key, const Bytes& data) {
    const size_t tagBytes = gcmTagBytes(params);
    if (params.iv.empty() || params.iv.size() > INT_MAX) operationError("The AES-GCM iv is not valid");
    if (data.size() < tagBytes) operationError("The data is shorter than the AES-GCM tag");
    requireCipherSize(data);
    requireCipherSize(params.additionalData);
    const char* failure = "AES-GCM decryption failed";
    const size_t textLength = data.size() - tagBytes;
    Bytes tag(data.begin() + static_cast<std::ptrdiff_t>(textLength), data.end());
    CipherCtx ctx(EVP_CIPHER_CTX_new());
    if (!ctx || EVP_DecryptInit_ex(ctx.get(), aesCipher(Algorithm::AesGcm, key.secret.size()), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(params.iv.size()), nullptr) != 1 ||
        EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key.secret.data(), params.iv.data()) != 1) {
        operationError(failure);
    }
    int n = 0;
    if (!params.additionalData.empty() &&
        EVP_DecryptUpdate(ctx.get(), nullptr, &n, params.additionalData.data(),
                          static_cast<int>(params.additionalData.size())) != 1) {
        operationError(failure);
    }
    Bytes out(textLength + 32);
    int first = 0, last = 0;
    if (textLength && EVP_DecryptUpdate(ctx.get(), out.data(), &first, data.data(), static_cast<int>(textLength)) != 1) {
        operationError(failure);
    }
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(tagBytes), tag.data()) != 1) {
        operationError(failure);
    }
    // The tag is checked here: a wrong one gives no plaintext
    if (EVP_DecryptFinal_ex(ctx.get(), out.data() + first, &last) != 1) {
        OPENSSL_cleanse(out.data(), out.size());
        operationError(failure);
    }
    out.resize(static_cast<size_t>(first + last));
    return out;
}

/// AES key wrap (RFC 3394) with the default initial value
Bytes aesKw(const Key& key, const Bytes& data, bool wrapping) {
    if (wrapping) {
        if (data.size() < 16 || data.size() % 8 != 0) {
            operationError("AES-KW wraps data whose length is a multiple of 8 bytes and at least 16");
        }
    } else if (data.size() < 24 || data.size() % 8 != 0) {
        operationError("The AES-KW data has an invalid length");
    }
    requireCipherSize(data);
    return runCipher(aesCipher(Algorithm::AesKw, key.secret.size()), key.secret, nullptr, data.data(), data.size(),
                     wrapping, true, wrapping ? "AES-KW wrapping failed" : "AES-KW unwrapping failed");
}

// ----------------------------------------------------------------------------
// Asymmetric keys: building, reading, DER
// ----------------------------------------------------------------------------

Bytes bnBytes(const BIGNUM* bn) {
    Bytes out(static_cast<size_t>(BN_num_bytes(bn)));
    if (!out.empty()) BN_bn2bin(bn, out.data());
    return out;
}

Bytes bnPadded(const BIGNUM* bn, size_t length) {
    Bytes out(length);
    if (BN_bn2binpad(bn, out.data(), static_cast<int>(length)) < 0) operationError("A key number is out of range");
    return out;
}

BigNum bnParam(const EVP_PKEY* key, const char* name) {
    BIGNUM* bn = nullptr;
    if (EVP_PKEY_get_bn_param(key, name, &bn) != 1 || !bn) operationError("The key cannot be read");
    return BigNum(bn);
}

BigNum bnFrom(const Bytes& bytes) {
    BigNum bn(BN_bin2bn(ptr(bytes), static_cast<int>(bytes.size()), nullptr));
    if (!bn) operationError("Out of memory");
    return bn;
}

PKey generatePKey(int type, int curveNid, uint32_t rsaBits, const BIGNUM* rsaExponent) {
    PKeyCtx ctx(EVP_PKEY_CTX_new_id(type, nullptr));
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) <= 0) operationError("Key generation failed");
    if (type == EVP_PKEY_EC && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx.get(), curveNid) <= 0) {
        operationError("Key generation failed");
    }
    if (type == EVP_PKEY_RSA &&
        (EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), static_cast<int>(rsaBits)) <= 0 ||
         EVP_PKEY_CTX_set1_rsa_keygen_pubexp(ctx.get(), const_cast<BIGNUM*>(rsaExponent)) <= 0)) {
        operationError("Key generation failed");
    }
    EVP_PKEY* key = nullptr;
    if (EVP_PKEY_keygen(ctx.get(), &key) <= 0 || !key) operationError("Key generation failed");
    return adopt(key);
}

/// Builds a key of OpenSSL type `type` from the parameters pushed by `fill`
template <typename Fill>
PKey pkeyFromParams(const char* type, int selection, Fill fill) {
    ParamBuilder builder(OSSL_PARAM_BLD_new());
    if (!builder || !fill(builder.get())) dataError("The key data is not valid");
    ParamList params(OSSL_PARAM_BLD_to_param(builder.get()));
    PKeyCtx ctx(EVP_PKEY_CTX_new_from_name(nullptr, type, nullptr));
    EVP_PKEY* key = nullptr;
    if (!params || !ctx || EVP_PKEY_fromdata_init(ctx.get()) <= 0 ||
        EVP_PKEY_fromdata(ctx.get(), &key, selection, params.get()) <= 0 || !key) {
        dataError("The key data is not valid");
    }
    return adopt(key);
}

/// Whether the parts of the key belong together and lie on its curve
bool keyIsConsistent(const PKey& key, bool isPrivate) {
    PKeyCtx ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, key.get(), nullptr));
    if (!ctx) return false;
    const bool ok = (isPrivate ? EVP_PKEY_check(ctx.get()) : EVP_PKEY_public_check(ctx.get())) == 1;
    ERR_clear_error();
    return ok;
}

/// An EC key from the uncompressed point 04 || x || y and, for a private key, d
PKey ecKeyFromParts(Curve curve, const Bytes& point, const Bytes* d) {
    const CurveInfo info = curveInfo(curve);
    BigNum priv = d ? bnFrom(*d) : BigNum();
    PKey key = pkeyFromParams("EC", d ? EVP_PKEY_KEYPAIR : EVP_PKEY_PUBLIC_KEY, [&](OSSL_PARAM_BLD* b) {
        return OSSL_PARAM_BLD_push_utf8_string(b, OSSL_PKEY_PARAM_GROUP_NAME, info.group, 0) == 1 &&
               OSSL_PARAM_BLD_push_octet_string(b, OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()) == 1 &&
               (!priv || OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_PRIV_KEY, priv.get()) == 1);
    });
    if (!keyIsConsistent(key, d != nullptr)) dataError("The elliptic curve key is not valid");
    return key;
}

/// The public point of an EC key as 04 || x || y
Bytes ecPoint(const EVP_PKEY* key, Curve curve) {
    const size_t n = curveInfo(curve).fieldBytes;
    BigNum x = bnParam(key, OSSL_PKEY_PARAM_EC_PUB_X);
    BigNum y = bnParam(key, OSSL_PKEY_PARAM_EC_PUB_Y);
    Bytes out;
    out.push_back(0x04);
    const Bytes xb = bnPadded(x.get(), n), yb = bnPadded(y.get(), n);
    out.insert(out.end(), xb.begin(), xb.end());
    out.insert(out.end(), yb.begin(), yb.end());
    return out;
}

/// Whether an EC key is on `curve` (a key with explicit parameters is on none)
bool ecKeyIsOn(const EVP_PKEY* key, Curve curve) {
    char name[80];
    size_t length = 0;
    if (EVP_PKEY_get_utf8_string_param(key, OSSL_PKEY_PARAM_GROUP_NAME, name, sizeof(name), &length) != 1) {
        ERR_clear_error();
        return false;
    }
    return OBJ_txt2nid(name) == curveInfo(curve).nid;
}

PKey pkeyFromSpki(const Bytes& der) {
    const unsigned char* p = ptr(der);
    EVP_PKEY* key = der.size() > LONG_MAX ? nullptr : d2i_PUBKEY(nullptr, &p, static_cast<long>(der.size()));
    PKey out = adopt(key);
    if (!key || p != ptr(der) + der.size()) dataError("The SubjectPublicKeyInfo is not valid");
    return out;
}

PKey pkeyFromPkcs8(const Bytes& der) {
    const unsigned char* p = ptr(der);
    Pkcs8Info info(der.size() > LONG_MAX ? nullptr
                                         : d2i_PKCS8_PRIV_KEY_INFO(nullptr, &p, static_cast<long>(der.size())));
    if (!info || p != ptr(der) + der.size()) dataError("The PrivateKeyInfo is not valid");
    EVP_PKEY* key = EVP_PKCS82PKEY(info.get());
    if (!key) dataError("The PrivateKeyInfo is not valid");
    return adopt(key);
}

Bytes spkiOf(const EVP_PKEY* key) {
    const int length = i2d_PUBKEY(key, nullptr);
    if (length <= 0) operationError("The key cannot be exported");
    Bytes out(static_cast<size_t>(length));
    unsigned char* p = out.data();
    if (i2d_PUBKEY(key, &p) != length) operationError("The key cannot be exported");
    return out;
}

Bytes pkcs8Of(const EVP_PKEY* key) {
    Pkcs8Info info(EVP_PKEY2PKCS8(key));
    const int length = info ? i2d_PKCS8_PRIV_KEY_INFO(info.get(), nullptr) : 0;
    if (length <= 0) operationError("The key cannot be exported");
    Bytes out(static_cast<size_t>(length));
    unsigned char* p = out.data();
    if (i2d_PKCS8_PRIV_KEY_INFO(info.get(), &p) != length) operationError("The key cannot be exported");
    return out;
}

int okpType(Algorithm a) { return a == Algorithm::Ed25519 ? EVP_PKEY_ED25519 : EVP_PKEY_X25519; }
const char* okpName(Algorithm a) { return a == Algorithm::Ed25519 ? "ED25519" : "X25519"; }

Bytes okpPublic(const EVP_PKEY* key) {
    Bytes out(32);
    size_t length = out.size();
    if (EVP_PKEY_get_raw_public_key(key, out.data(), &length) != 1 || length != 32) operationError("The key cannot be read");
    return out;
}

Bytes okpPrivate(const EVP_PKEY* key) {
    Bytes out(32);
    size_t length = out.size();
    if (EVP_PKEY_get_raw_private_key(key, out.data(), &length) != 1 || length != 32) operationError("The key cannot be read");
    return out;
}

/// Fills in what the algorithm attribute of an RSA key shows
void readRsaAttributes(Key& key) {
    key.length = static_cast<uint32_t>(EVP_PKEY_get_bits(key.pkey.get()));
    key.publicExponent = bnBytes(bnParam(key.pkey.get(), OSSL_PKEY_PARAM_RSA_E).get());
}

// ----------------------------------------------------------------------------
// JSON Web Keys
// ----------------------------------------------------------------------------

Bytes jwkBytes(const Jwk& jwk, const char* member) {
    const std::string* text = jwk.find(member);
    Bytes out;
    if (!text || !base64UrlDecode(*text, out)) {
        dataError(std::string("The JWK member \"") + member + "\" is missing or not base64url");
    }
    return out;
}

/// The checks every JWK import makes on kty, use, key_ops and ext
void checkJwkCommon(const Jwk& jwk, const char* kty, const char* use, bool extractable, uint32_t usages) {
    const std::string* type = jwk.find("kty");
    if (!type || *type != kty) dataError(std::string("The JWK \"kty\" member must be \"") + kty + "\"");
    if (usages) {
        const std::string* jwkUse = jwk.find("use");
        if (jwkUse && *jwkUse != use) dataError(std::string("The JWK \"use\" member must be \"") + use + "\"");
    }
    if (jwk.keyOps) {
        uint32_t ops = 0;
        for (const std::string& op : *jwk.keyOps) {
            const uint32_t bit = usageByName(op);
            if (bit && (ops & bit)) dataError("The JWK \"key_ops\" member lists an operation twice");
            ops |= bit;
        }
        if (usages & ~ops) dataError("The JWK \"key_ops\" member does not allow the requested usages");
    }
    if (jwk.ext && !*jwk.ext && extractable) dataError("The JWK is not extractable");
}

void checkJwkAlg(const Jwk& jwk, const std::string& expected) {
    const std::string* alg = jwk.find("alg");
    if (alg && *alg != expected) dataError("The JWK \"alg\" member does not match the algorithm");
}

void finishJwk(Jwk& jwk, const Key& key) {
    jwk.keyOps = usageNames(key.usages);
    jwk.ext = key.extractable;
}

const char* hmacJwkAlg(Hash hash) {
    switch (hash) {
        case Hash::Sha1: return "HS1";
        case Hash::Sha256: return "HS256";
        case Hash::Sha384: return "HS384";
        case Hash::Sha512: return "HS512";
        case Hash::None: break;
    }
    return "";
}

std::string aesJwkAlg(Algorithm algorithm, size_t keyBits) {
    const char* mode = algorithm == Algorithm::AesGcm ? "GCM" : algorithm == Algorithm::AesCbc ? "CBC" :
                       algorithm == Algorithm::AesCtr ? "CTR" : "KW";
    return "A" + std::to_string(keyBits) + mode;
}

/// The JWK "alg" of an RSA key
std::string rsaJwkAlg(Algorithm algorithm, Hash hash) {
    const char* bits = hash == Hash::Sha256 ? "256" : hash == Hash::Sha384 ? "384" : hash == Hash::Sha512 ? "512" : "1";
    if (algorithm == Algorithm::RsassaPkcs1) return std::string("RS") + bits;
    if (algorithm == Algorithm::RsaPss) return std::string("PS") + bits;
    return hash == Hash::Sha1 ? "RSA-OAEP" : std::string("RSA-OAEP-") + bits;
}

// ----------------------------------------------------------------------------
// importKey, by algorithm
// ----------------------------------------------------------------------------

void importHmac(Key& key, KeyFormat format, const Bytes& data, const Jwk& jwk, const Params& params,
                bool extractable, uint32_t usages) {
    requireUsagesWithin(usages, secretUsages(Algorithm::Hmac));
    if (params.hash == Hash::None) notSupported("HMAC needs a hash");
    if (format == KeyFormat::Raw) {
        key.secret = data;
    } else if (format == KeyFormat::Jwk) {
        checkJwkCommon(jwk, "oct", "sig", extractable, usages);
        key.secret = jwkBytes(jwk, "k");
        checkJwkAlg(jwk, hmacJwkAlg(params.hash));
    } else {
        notSupported("HMAC keys are imported as raw or jwk");
    }
    uint64_t bits = static_cast<uint64_t>(key.secret.size()) * 8;
    if (bits == 0) dataError("An HMAC key cannot be empty");
    if (params.length) {
        if (*params.length > bits || *params.length + 8 <= bits) dataError("The HMAC length does not fit the key data");
        bits = *params.length;
    }
    key.type = KeyType::Secret;
    key.hash = params.hash;
    key.length = static_cast<uint32_t>(bits);
}

void importAes(Key& key, KeyFormat format, const Bytes& data, const Jwk& jwk, const Params& params,
               bool extractable, uint32_t usages) {
    requireUsagesWithin(usages, secretUsages(params.algorithm));
    auto validSize = [](const Bytes& k) { return k.size() == 16 || k.size() == 24 || k.size() == 32; };
    if (format == KeyFormat::Raw) {
        if (!validSize(data)) dataError("An AES key is 128, 192 or 256 bits long");
        key.secret = data;
    } else if (format == KeyFormat::Jwk) {
        checkJwkCommon(jwk, "oct", "enc", extractable, usages);
        key.secret = jwkBytes(jwk, "k");
        if (!validSize(key.secret)) dataError("An AES key is 128, 192 or 256 bits long");
        checkJwkAlg(jwk, aesJwkAlg(params.algorithm, key.secret.size() * 8));
    } else {
        notSupported("AES keys are imported as raw or jwk");
    }
    key.type = KeyType::Secret;
    key.length = static_cast<uint32_t>(key.secret.size() * 8);
}

void importKdf(Key& key, KeyFormat format, const Bytes& data, const Params& params, bool extractable,
               uint32_t usages) {
    if (format != KeyFormat::Raw) notSupported("Key derivation keys are imported as raw");
    requireUsagesWithin(usages, secretUsages(params.algorithm));
    if (extractable) syntaxError("A key derivation key cannot be extractable");
    key.type = KeyType::Secret;
    key.secret = data;
}

/// Checks the usages against the key type a JWK or DER structure holds
KeyType typedUsages(Algorithm algorithm, bool isPrivate, uint32_t usages) {
    requireUsagesWithin(usages, isPrivate ? privateUsages(algorithm) : publicUsages(algorithm));
    return isPrivate ? KeyType::Private : KeyType::Public;
}

void importEc(Key& key, KeyFormat format, const Bytes& data, const Jwk& jwk, const Params& params,
              bool extractable, uint32_t usages) {
    const CurveInfo info = curveInfo(params.curve);
    switch (format) {
        case KeyFormat::Raw: {
            key.type = typedUsages(params.algorithm, false, usages);
            if (data.size() != 1 + 2 * info.fieldBytes || data[0] != 0x04) {
                dataError("The raw key is not an uncompressed point of the named curve");
            }
            key.pkey = ecKeyFromParts(params.curve, data, nullptr);
            break;
        }
        case KeyFormat::Spki:
        case KeyFormat::Pkcs8: {
            const bool isPrivate = format == KeyFormat::Pkcs8;
            key.type = typedUsages(params.algorithm, isPrivate, usages);
            key.pkey = isPrivate ? pkeyFromPkcs8(data) : pkeyFromSpki(data);
            if (EVP_PKEY_is_a(key.pkey.get(), "EC") != 1 || !ecKeyIsOn(key.pkey.get(), params.curve)) {
                dataError("The key is not an elliptic curve key on the named curve");
            }
            if (!keyIsConsistent(key.pkey, isPrivate)) dataError("The elliptic curve key is not valid");
            break;
        }
        case KeyFormat::Jwk: {
            const bool isPrivate = jwk.find("d") != nullptr;
            key.type = typedUsages(params.algorithm, isPrivate, usages);
            checkJwkCommon(jwk, "EC", params.algorithm == Algorithm::Ecdsa ? "sig" : "enc", extractable, usages);
            const std::string* crv = jwk.find("crv");
            if (!crv || *crv != curveName(params.curve)) dataError("The JWK \"crv\" member does not match the named curve");
            if (params.algorithm == Algorithm::Ecdsa) checkJwkAlg(jwk, info.jwsAlg);
            const Bytes x = jwkBytes(jwk, "x"), y = jwkBytes(jwk, "y");
            if (x.size() != info.fieldBytes || y.size() != info.fieldBytes) dataError("The JWK coordinates have the wrong length");
            Bytes point;
            point.push_back(0x04);
            point.insert(point.end(), x.begin(), x.end());
            point.insert(point.end(), y.begin(), y.end());
            if (isPrivate) {
                Bytes d = jwkBytes(jwk, "d");
                if (d.size() != info.fieldBytes) dataError("The JWK private value has the wrong length");
                key.pkey = ecKeyFromParts(params.curve, point, &d);
                OPENSSL_cleanse(d.data(), d.size());
            } else {
                key.pkey = ecKeyFromParts(params.curve, point, nullptr);
            }
            break;
        }
    }
    key.curve = params.curve;
}

void importRsa(Key& key, KeyFormat format, const Bytes& data, const Jwk& jwk, const Params& params,
               bool extractable, uint32_t usages) {
    if (params.hash == Hash::None) notSupported("The RSA algorithm needs a hash");
    switch (format) {
        case KeyFormat::Spki:
        case KeyFormat::Pkcs8: {
            const bool isPrivate = format == KeyFormat::Pkcs8;
            key.type = typedUsages(params.algorithm, isPrivate, usages);
            key.pkey = isPrivate ? pkeyFromPkcs8(data) : pkeyFromSpki(data);
            if (EVP_PKEY_is_a(key.pkey.get(), "RSA") != 1) dataError("The key is not an RSA key");
            break;
        }
        case KeyFormat::Jwk: {
            const bool isPrivate = jwk.find("d") != nullptr;
            key.type = typedUsages(params.algorithm, isPrivate, usages);
            checkJwkCommon(jwk, "RSA", params.algorithm == Algorithm::RsaOaep ? "enc" : "sig", extractable, usages);
            if (jwk.find("alg")) {
                const std::string expected = rsaJwkAlg(params.algorithm, params.hash);
                if (expected.empty() || *jwk.find("alg") != expected) {
                    dataError("The JWK \"alg\" member does not match the algorithm");
                }
            }
            BigNum n = bnFrom(jwkBytes(jwk, "n")), e = bnFrom(jwkBytes(jwk, "e"));
            if (BN_is_zero(n.get()) || BN_is_zero(e.get())) dataError("The RSA key is not valid");
            if (!isPrivate) {
                key.pkey = pkeyFromParams("RSA", EVP_PKEY_PUBLIC_KEY, [&](OSSL_PARAM_BLD* b) {
                    return OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_N, n.get()) == 1 &&
                           OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_E, e.get()) == 1;
                });
                break;
            }
            if (jwk.hasOth) notSupported("RSA keys with more than two primes are not supported");
            BigNum d = bnFrom(jwkBytes(jwk, "d")), p = bnFrom(jwkBytes(jwk, "p")), q = bnFrom(jwkBytes(jwk, "q"));
            BigNum dp = bnFrom(jwkBytes(jwk, "dp")), dq = bnFrom(jwkBytes(jwk, "dq")), qi = bnFrom(jwkBytes(jwk, "qi"));
            key.pkey = pkeyFromParams("RSA", EVP_PKEY_KEYPAIR, [&](OSSL_PARAM_BLD* b) {
                return OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_N, n.get()) == 1 &&
                       OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_E, e.get()) == 1 &&
                       OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_D, d.get()) == 1 &&
                       OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_FACTOR1, p.get()) == 1 &&
                       OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_FACTOR2, q.get()) == 1 &&
                       OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_EXPONENT1, dp.get()) == 1 &&
                       OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_EXPONENT2, dq.get()) == 1 &&
                       OSSL_PARAM_BLD_push_BN(b, OSSL_PKEY_PARAM_RSA_COEFFICIENT1, qi.get()) == 1;
            });
            if (!keyIsConsistent(key.pkey, true)) dataError("The RSA private key is not valid");
            break;
        }
        case KeyFormat::Raw:
            notSupported("RSA keys are imported as spki, pkcs8 or jwk");
    }
    key.hash = params.hash;
    readRsaAttributes(key);
}

void importOkp(Key& key, KeyFormat format, const Bytes& data, const Jwk& jwk, const Params& params,
               bool extractable, uint32_t usages) {
    const Algorithm algorithm = params.algorithm;
    switch (format) {
        case KeyFormat::Raw: {
            key.type = typedUsages(algorithm, false, usages);
            if (data.size() != 32) dataError("The raw key must be 32 bytes");
            key.pkey = adopt(EVP_PKEY_new_raw_public_key(okpType(algorithm), nullptr, data.data(), data.size()));
            if (!key.pkey) dataError("The key is not valid");
            break;
        }
        case KeyFormat::Spki:
        case KeyFormat::Pkcs8: {
            const bool isPrivate = format == KeyFormat::Pkcs8;
            key.type = typedUsages(algorithm, isPrivate, usages);
            key.pkey = isPrivate ? pkeyFromPkcs8(data) : pkeyFromSpki(data);
            if (EVP_PKEY_is_a(key.pkey.get(), okpName(algorithm)) != 1) {
                dataError(std::string("The key is not an ") + algorithmName(algorithm) + " key");
            }
            break;
        }
        case KeyFormat::Jwk: {
            const bool isPrivate = jwk.find("d") != nullptr;
            key.type = typedUsages(algorithm, isPrivate, usages);
            checkJwkCommon(jwk, "OKP", algorithm == Algorithm::Ed25519 ? "sig" : "enc", extractable, usages);
            const std::string* crv = jwk.find("crv");
            if (!crv || *crv != algorithmName(algorithm)) dataError("The JWK \"crv\" member does not match the algorithm");
            if (algorithm == Algorithm::Ed25519) {
                const std::string* alg = jwk.find("alg");
                if (alg && *alg != "Ed25519" && *alg != "EdDSA") dataError("The JWK \"alg\" member does not match the algorithm");
            }
            const Bytes x = jwkBytes(jwk, "x");
            if (x.size() != 32) dataError("The JWK public value must be 32 bytes");
            if (isPrivate) {
                Bytes d = jwkBytes(jwk, "d");
                if (d.size() != 32) dataError("The JWK private value must be 32 bytes");
                key.pkey = adopt(EVP_PKEY_new_raw_private_key(okpType(algorithm), nullptr, d.data(), d.size()));
                OPENSSL_cleanse(d.data(), d.size());
                if (!key.pkey || okpPublic(key.pkey.get()) != x) dataError("The JWK public and private values do not match");
            } else {
                key.pkey = adopt(EVP_PKEY_new_raw_public_key(okpType(algorithm), nullptr, x.data(), x.size()));
                if (!key.pkey) dataError("The key is not valid");
            }
            break;
        }
    }
}

// ----------------------------------------------------------------------------
// Signatures
// ----------------------------------------------------------------------------

/// RSA and Ed25519 signatures, and ECDSA in DER; `hash` None for Ed25519
Bytes pkeySign(const Key& key, Hash hash, bool pss, uint32_t saltLength, const Bytes& data) {
    MdCtx ctx(EVP_MD_CTX_new());
    EVP_PKEY_CTX* pctx = nullptr;
    const EVP_MD* digestType = hash == Hash::None ? nullptr : md(hash);
    if (!ctx || EVP_DigestSignInit(ctx.get(), &pctx, digestType, nullptr, key.pkey.get()) <= 0) {
        operationError("Signing failed");
    }
    if (pss && (saltLength > INT_MAX ||
                EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) <= 0 ||
                EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, static_cast<int>(saltLength)) <= 0 ||
                EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, digestType) <= 0)) {
        operationError("Signing failed");
    }
    size_t length = 0;
    if (EVP_DigestSign(ctx.get(), nullptr, &length, ptr(data), data.size()) <= 0) operationError("Signing failed");
    Bytes out(length);
    if (EVP_DigestSign(ctx.get(), out.data(), &length, ptr(data), data.size()) <= 0) operationError("Signing failed");
    out.resize(length);
    return out;
}

bool pkeyVerify(const Key& key, Hash hash, bool pss, uint32_t saltLength, const Bytes& signature, const Bytes& data) {
    MdCtx ctx(EVP_MD_CTX_new());
    EVP_PKEY_CTX* pctx = nullptr;
    const EVP_MD* digestType = hash == Hash::None ? nullptr : md(hash);
    if (!ctx || EVP_DigestVerifyInit(ctx.get(), &pctx, digestType, nullptr, key.pkey.get()) <= 0) {
        operationError("Verification failed");
    }
    if (pss && (saltLength > INT_MAX ||
                EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) <= 0 ||
                EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, static_cast<int>(saltLength)) <= 0 ||
                EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, digestType) <= 0)) {
        operationError("Verification failed");
    }
    const bool ok = EVP_DigestVerify(ctx.get(), ptr(signature), signature.size(), ptr(data), data.size()) == 1;
    ERR_clear_error();
    return ok;
}

/// A DER ECDSA signature as r || s, each `fieldBytes` long (what the standard returns)
Bytes ecdsaDerToRaw(const Bytes& der, size_t fieldBytes) {
    const unsigned char* p = der.data();
    EcdsaSig sig(d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der.size())));
    if (!sig) operationError("Signing failed");
    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(sig.get(), &r, &s);
    Bytes out = bnPadded(r, fieldBytes);
    const Bytes sb = bnPadded(s, fieldBytes);
    out.insert(out.end(), sb.begin(), sb.end());
    return out;
}

/// r || s as a DER ECDSA signature; false when the length is not that of the curve
bool ecdsaRawToDer(const Bytes& raw, size_t fieldBytes, Bytes& der) {
    if (raw.size() != 2 * fieldBytes) return false;
    EcdsaSig sig(ECDSA_SIG_new());
    BIGNUM* r = BN_bin2bn(raw.data(), static_cast<int>(fieldBytes), nullptr);
    BIGNUM* s = BN_bin2bn(raw.data() + fieldBytes, static_cast<int>(fieldBytes), nullptr);
    if (!sig || !r || !s || ECDSA_SIG_set0(sig.get(), r, s) != 1) {
        BN_free(r);
        BN_free(s);
        return false;
    }
    const int length = i2d_ECDSA_SIG(sig.get(), nullptr);
    if (length <= 0) return false;
    der.resize(static_cast<size_t>(length));
    unsigned char* p = der.data();
    return i2d_ECDSA_SIG(sig.get(), &p) == length;
}

// ----------------------------------------------------------------------------
// RSA-OAEP
// ----------------------------------------------------------------------------

Bytes rsaOaep(const Params& params, const Key& key, const Bytes& data, bool encrypting) {
    const char* failure = encrypting ? "RSA-OAEP encryption failed" : "RSA-OAEP decryption failed";
    PKeyCtx ctx(EVP_PKEY_CTX_new(key.pkey.get(), nullptr));
    if (!ctx || (encrypting ? EVP_PKEY_encrypt_init(ctx.get()) : EVP_PKEY_decrypt_init(ctx.get())) <= 0 ||
        EVP_PKEY_CTX_set_rsa_padding(ctx.get(), RSA_PKCS1_OAEP_PADDING) <= 0 ||
        EVP_PKEY_CTX_set_rsa_oaep_md(ctx.get(), md(key.hash)) <= 0 ||
        EVP_PKEY_CTX_set_rsa_mgf1_md(ctx.get(), md(key.hash)) <= 0) {
        operationError(failure);
    }
    if (!params.label.empty()) {
        if (params.label.size() > INT_MAX) operationError(failure);
        // The context takes over a copy made with OpenSSL's allocator
        void* label = OPENSSL_memdup(params.label.data(), params.label.size());
        if (!label || EVP_PKEY_CTX_set0_rsa_oaep_label(ctx.get(), label, static_cast<int>(params.label.size())) <= 0) {
            OPENSSL_free(label);
            operationError(failure);
        }
    }
    size_t length = 0;
    const int sized = encrypting ? EVP_PKEY_encrypt(ctx.get(), nullptr, &length, ptr(data), data.size())
                                 : EVP_PKEY_decrypt(ctx.get(), nullptr, &length, ptr(data), data.size());
    if (sized <= 0) operationError(failure);
    Bytes out(length);
    const int done = encrypting ? EVP_PKEY_encrypt(ctx.get(), out.data(), &length, ptr(data), data.size())
                                : EVP_PKEY_decrypt(ctx.get(), out.data(), &length, ptr(data), data.size());
    if (done <= 0) operationError(failure);
    out.resize(length);
    return out;
}

// ----------------------------------------------------------------------------
// Shared steps of encrypt/wrapKey and of deriveBits/deriveKey
// ----------------------------------------------------------------------------

void requireKeyFor(const Params& params, const Key& key, uint32_t usage) {
    if (key.algorithm != params.algorithm) invalidAccess("The key is not a key of the given algorithm");
    if (!(key.usages & usage)) invalidAccess("The key's usages do not allow this operation");
}

Bytes encryptWith(const Params& params, const Key& key, const Bytes& data, uint32_t usage) {
    switch (params.algorithm) {
        case Algorithm::AesCbc:
            requireKeyFor(params, key, usage);
            return aesCbc(params, key, data, true);
        case Algorithm::AesCtr:
            requireKeyFor(params, key, usage);
            return aesCtr(params, key, data);
        case Algorithm::AesGcm:
            requireKeyFor(params, key, usage);
            return aesGcmEncrypt(params, key, data);
        case Algorithm::RsaOaep:
            requireKeyFor(params, key, usage);
            if (key.type != KeyType::Public) invalidAccess("RSA-OAEP encrypts with a public key");
            return rsaOaep(params, key, data, true);
        default: break;
    }
    notSupported(std::string(algorithmName(params.algorithm)) + " does not encrypt");
}

Bytes decryptWith(const Params& params, const Key& key, const Bytes& data, uint32_t usage) {
    switch (params.algorithm) {
        case Algorithm::AesCbc:
            requireKeyFor(params, key, usage);
            return aesCbc(params, key, data, false);
        case Algorithm::AesCtr:
            requireKeyFor(params, key, usage);
            return aesCtr(params, key, data);
        case Algorithm::AesGcm:
            requireKeyFor(params, key, usage);
            return aesGcmDecrypt(params, key, data);
        case Algorithm::RsaOaep:
            requireKeyFor(params, key, usage);
            if (key.type != KeyType::Private) invalidAccess("RSA-OAEP decrypts with a private key");
            return rsaOaep(params, key, data, false);
        default: break;
    }
    notSupported(std::string(algorithmName(params.algorithm)) + " does not decrypt");
}

/// The shared secret of ECDH or X25519
Bytes agree(const Key& privateKey, const Key& publicKey) {
    PKeyCtx ctx(EVP_PKEY_CTX_new(privateKey.pkey.get(), nullptr));
    size_t length = 0;
    if (!ctx || EVP_PKEY_derive_init(ctx.get()) <= 0 ||
        EVP_PKEY_derive_set_peer(ctx.get(), publicKey.pkey.get()) <= 0 ||
        EVP_PKEY_derive(ctx.get(), nullptr, &length) <= 0) {
        operationError("The key agreement failed");
    }
    Bytes secret(length);
    if (EVP_PKEY_derive(ctx.get(), secret.data(), &length) <= 0) operationError("The key agreement failed");
    secret.resize(length);
    return secret;
}

Bytes deriveWith(const Params& params, const Key& key, std::optional<uint32_t> lengthBits, uint32_t usage) {
    switch (params.algorithm) {
        case Algorithm::Ecdh:
        case Algorithm::X25519: {
            requireKeyFor(params, key, usage);
            if (key.type != KeyType::Private) invalidAccess("The base key must be a private key");
            const KeyPtr& other = params.publicKey;
            if (!other || other->type != KeyType::Public) invalidAccess("The public member must be a public key");
            if (other->algorithm != key.algorithm) invalidAccess("The public key is a key of another algorithm");
            if (other->curve != key.curve) invalidAccess("The public key is on another curve");
            Bytes secret = agree(key, *other);
            if (params.algorithm == Algorithm::X25519 &&
                std::all_of(secret.begin(), secret.end(), [](uint8_t b) { return b == 0; })) {
                operationError("The X25519 shared secret is all zero");
            }
            if (!lengthBits) return secret;
            if (*lengthBits > secret.size() * 8) operationError("The requested length is longer than the shared secret");
            secret.resize((*lengthBits + 7) / 8);
            if (*lengthBits % 8) secret.back() &= static_cast<uint8_t>(0xFF << (8 - *lengthBits % 8));
            return secret;
        }
        case Algorithm::Hkdf: {
            requireKeyFor(params, key, usage);
            if (!lengthBits || *lengthBits % 8) operationError("The HKDF length must be a multiple of 8 bits");
            return hkdf(params.hash, key.secret, params.salt, params.info, *lengthBits / 8);
        }
        case Algorithm::Pbkdf2: {
            requireKeyFor(params, key, usage);
            if (!lengthBits || *lengthBits % 8) operationError("The PBKDF2 length must be a multiple of 8 bits");
            if (params.iterations == 0) operationError("PBKDF2 needs at least one iteration");
            if (params.iterations > INT_MAX || key.secret.size() > INT_MAX || params.salt.size() > INT_MAX) {
                operationError("The PBKDF2 parameters are out of range");
            }
            Bytes out(*lengthBits / 8);
            if (out.empty()) return out;
            if (PKCS5_PBKDF2_HMAC(reinterpret_cast<const char*>(ptr(key.secret)), static_cast<int>(key.secret.size()),
                                  ptr(params.salt), static_cast<int>(params.salt.size()),
                                  static_cast<int>(params.iterations), md(params.hash),
                                  static_cast<int>(out.size()), out.data()) != 1) {
                operationError("PBKDF2 failed");
            }
            return out;
        }
        default: break;
    }
    notSupported(std::string(algorithmName(params.algorithm)) + " does not derive bits");
}

std::string jsonString(const std::string& text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
            out += escaped;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

/// Reads the JSON text of a JWK: the members a JWK defines are kept, the rest is skipped
class JwkReader {
public:
    explicit JwkReader(const std::string& text) : text_(text) {}

    bool read(Jwk& out) {
        if (!take('{')) return false;
        if (!take('}')) {
            do {
                std::string name;
                if (!string(name) || !take(':') || !member(name, out)) return false;
            } while (take(','));
            if (!take('}')) return false;
        }
        space();
        return at_ == text_.size();
    }

private:
    static constexpr int kMaxDepth = 64;

    void space() {
        while (at_ < text_.size() &&
               (text_[at_] == ' ' || text_[at_] == '\t' || text_[at_] == '\n' || text_[at_] == '\r')) {
            ++at_;
        }
    }

    bool peek(char c) {
        space();
        return at_ < text_.size() && text_[at_] == c;
    }

    bool take(char c) {
        if (!peek(c)) return false;
        ++at_;
        return true;
    }

    bool word(const char* literal) {
        space();
        const size_t length = std::strlen(literal);
        if (text_.compare(at_, length, literal) != 0) return false;
        at_ += length;
        return true;
    }

    bool hex4(uint32_t& out) {
        if (at_ + 4 > text_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const unsigned char c = static_cast<unsigned char>(text_[at_++]);
            uint32_t digit;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else return false;
            out = (out << 4) | digit;
        }
        return true;
    }

    static void appendUtf8(std::string& out, uint32_t c) {
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }

    bool string(std::string& out) {
        out.clear();
        if (!take('"')) return false;
        while (at_ < text_.size()) {
            const unsigned char c = static_cast<unsigned char>(text_[at_++]);
            if (c == '"') return true;
            if (c < 0x20) return false;
            if (c != '\\') {
                out += static_cast<char>(c);
                continue;
            }
            if (at_ >= text_.size()) return false;
            switch (text_[at_++]) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t unit = 0;
                    if (!hex4(unit)) return false;
                    if (unit >= 0xD800 && unit <= 0xDBFF && text_.compare(at_, 2, "\\u") == 0) {
                        const size_t back = at_;
                        uint32_t low = 0;
                        at_ += 2;
                        if (hex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                            unit = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
                        } else {
                            at_ = back;
                        }
                    }
                    // A surrogate without its other half is U+FFFD
                    if (unit >= 0xD800 && unit <= 0xDFFF) unit = 0xFFFD;
                    appendUtf8(out, unit);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool skip(int depth) {
        if (depth > kMaxDepth) return false;
        space();
        if (at_ >= text_.size()) return false;
        const char c = text_[at_];
        if (c == '"') {
            std::string ignored;
            return string(ignored);
        }
        if (c == '{') {
            ++at_;
            if (take('}')) return true;
            do {
                std::string name;
                if (!string(name) || !take(':') || !skip(depth + 1)) return false;
            } while (take(','));
            return take('}');
        }
        if (c == '[') {
            ++at_;
            if (take(']')) return true;
            do {
                if (!skip(depth + 1)) return false;
            } while (take(','));
            return take(']');
        }
        if (c == 't') return word("true");
        if (c == 'f') return word("false");
        if (c == 'n') return word("null");
        const size_t start = at_;
        while (at_ < text_.size() && std::strchr("+-0123456789.eE", text_[at_])) ++at_;
        return at_ > start;
    }

    bool member(const std::string& name, Jwk& out) {
        const std::vector<std::string>& strings = jwkStringMembers();
        if (std::find(strings.begin(), strings.end(), name) != strings.end()) {
            std::string value;
            if (!string(value)) return false;
            out.set(name, value);
            return true;
        }
        if (name == "key_ops") {
            std::vector<std::string> ops;
            if (!take('[')) return false;
            if (!take(']')) {
                do {
                    std::string op;
                    if (!string(op)) return false;
                    ops.push_back(std::move(op));
                } while (take(','));
                if (!take(']')) return false;
            }
            out.keyOps = std::move(ops);
            return true;
        }
        if (name == "ext") {
            if (word("true")) out.ext = true;
            else if (word("false")) out.ext = false;
            else return false;
            return true;
        }
        if (name == "oth") out.hasOth = true;
        return skip(0);
    }

    const std::string& text_;
    size_t at_ = 0;
};

}  // namespace

// ----------------------------------------------------------------------------
// Names
// ----------------------------------------------------------------------------

Key::~Key() {
    if (!secret.empty()) OPENSSL_cleanse(secret.data(), secret.size());
}

Algorithm algorithmByName(const std::string& name) {
    const std::string wanted = lower(name);
    for (const AlgorithmEntry& entry : kAlgorithms) {
        if (lower(entry.name) == wanted) return entry.algorithm;
    }
    return Algorithm::None;
}

const char* algorithmName(Algorithm algorithm) {
    for (const AlgorithmEntry& entry : kAlgorithms) {
        if (entry.algorithm == algorithm) return entry.name;
    }
    return "";
}

Hash hashOf(Algorithm algorithm) {
    switch (algorithm) {
        case Algorithm::Sha1: return Hash::Sha1;
        case Algorithm::Sha256: return Hash::Sha256;
        case Algorithm::Sha384: return Hash::Sha384;
        case Algorithm::Sha512: return Hash::Sha512;
        default: return Hash::None;
    }
}

const char* hashName(Hash hash) {
    switch (hash) {
        case Hash::Sha1: return "SHA-1";
        case Hash::Sha256: return "SHA-256";
        case Hash::Sha384: return "SHA-384";
        case Hash::Sha512: return "SHA-512";
        case Hash::None: break;
    }
    return "";
}

Curve curveByName(const std::string& name) {
    if (name == "P-256") return Curve::P256;
    if (name == "P-384") return Curve::P384;
    if (name == "P-521") return Curve::P521;
    return Curve::None;
}

const char* curveName(Curve curve) {
    switch (curve) {
        case Curve::P256: return "P-256";
        case Curve::P384: return "P-384";
        case Curve::P521: return "P-521";
        case Curve::None: break;
    }
    return "";
}

uint32_t usageByName(const std::string& name) {
    for (const UsageEntry& entry : kUsages) {
        if (name == entry.name) return entry.bit;
    }
    return 0;
}

std::vector<std::string> usageNames(uint32_t usages) {
    std::vector<std::string> out;
    for (const UsageEntry& entry : kUsages) {
        if (usages & entry.bit) out.emplace_back(entry.name);
    }
    return out;
}

std::optional<KeyFormat> formatByName(const std::string& name) {
    if (name == "raw") return KeyFormat::Raw;
    if (name == "spki") return KeyFormat::Spki;
    if (name == "pkcs8") return KeyFormat::Pkcs8;
    if (name == "jwk") return KeyFormat::Jwk;
    return std::nullopt;
}

// ----------------------------------------------------------------------------
// JWK and base64url
// ----------------------------------------------------------------------------

const std::string* Jwk::find(const std::string& name) const {
    for (const auto& member : members) {
        if (member.first == name) return &member.second;
    }
    return nullptr;
}

void Jwk::set(const std::string& name, const std::string& value) {
    for (auto& member : members) {
        if (member.first == name) {
            member.second = value;
            return;
        }
    }
    members.emplace_back(name, value);
}

const std::vector<std::string>& jwkStringMembers() {
    static const std::vector<std::string> names = {"kty", "use", "alg", "crv", "x", "y", "d", "n", "e",
                                                   "p", "q", "dp", "dq", "qi", "k"};
    return names;
}

std::string jwkToJson(const Jwk& jwk) {
    std::string out = "{";
    bool first = true;
    auto comma = [&] {
        if (!first) out += ',';
        first = false;
    };
    for (const auto& member : jwk.members) {
        comma();
        out += jsonString(member.first) + ":" + jsonString(member.second);
    }
    if (jwk.keyOps) {
        comma();
        out += "\"key_ops\":[";
        for (size_t i = 0; i < jwk.keyOps->size(); ++i) {
            if (i) out += ',';
            out += jsonString((*jwk.keyOps)[i]);
        }
        out += ']';
    }
    if (jwk.ext) {
        comma();
        out += std::string("\"ext\":") + (*jwk.ext ? "true" : "false");
    }
    return out + "}";
}

bool jwkFromJson(const std::string& json, Jwk& out) {
    out = Jwk{};
    return JwkReader(json).read(out);
}

std::string base64UrlEncode(const Bytes& bytes) {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 3 <= bytes.size(); i += 3) {
        const uint32_t v = (uint32_t{bytes[i]} << 16) | (uint32_t{bytes[i + 1]} << 8) | bytes[i + 2];
        out += kAlphabet[v >> 18];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += kAlphabet[v & 63];
    }
    if (bytes.size() - i == 1) {
        const uint32_t v = uint32_t{bytes[i]} << 16;
        out += kAlphabet[v >> 18];
        out += kAlphabet[(v >> 12) & 63];
    } else if (bytes.size() - i == 2) {
        const uint32_t v = (uint32_t{bytes[i]} << 16) | (uint32_t{bytes[i + 1]} << 8);
        out += kAlphabet[v >> 18];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
    }
    return out;
}

bool base64UrlDecode(const std::string& text, Bytes& out) {
    out.clear();
    if (text.size() % 4 == 1) return false;
    uint32_t buffer = 0;
    int bits = 0;
    for (unsigned char c : text) {
        uint32_t v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '-') v = 62;
        else if (c == '_') v = 63;
        else return false;
        buffer = (buffer << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
        }
    }
    return true;
}

// ----------------------------------------------------------------------------
// digest
// ----------------------------------------------------------------------------

void initialize() {
    OPENSSL_init_crypto(0, nullptr);
}

Bytes digest(Hash hash, const Bytes& data) {
    Bytes out(EVP_MAX_MD_SIZE);
    unsigned int length = 0;
    if (EVP_Digest(ptr(data), data.size(), out.data(), &length, md(hash), nullptr) != 1) {
        operationError("The digest failed");
    }
    out.resize(length);
    return out;
}

// ----------------------------------------------------------------------------
// generateKey
// ----------------------------------------------------------------------------

GeneratedKey generateKey(const Params& params, bool extractable, uint32_t usages) {
    const Algorithm algorithm = params.algorithm;
    GeneratedKey out;

    if (algorithm == Algorithm::Hmac || isAes(algorithm)) {
        requireUsagesWithin(usages, secretUsages(algorithm));
        auto key = std::make_shared<Key>();
        key->algorithm = algorithm;
        key->type = KeyType::Secret;
        key->extractable = extractable;
        key->usages = usages;
        if (algorithm == Algorithm::Hmac) {
            if (params.hash == Hash::None) notSupported("HMAC needs a hash");
            const uint32_t bits = params.length ? *params.length : hashBlockBits(params.hash);
            if (bits == 0) operationError("An HMAC key cannot be empty");
            key->hash = params.hash;
            key->length = bits;
            key->secret = randomBytes((static_cast<size_t>(bits) + 7) / 8);
            if (bits % 8) key->secret.back() &= static_cast<uint8_t>(0xFF << (8 - bits % 8));
        } else {
            const uint32_t bits = params.length.value_or(0);
            if (bits != 128 && bits != 192 && bits != 256) operationError("An AES key is 128, 192 or 256 bits long");
            key->length = bits;
            key->secret = randomBytes(bits / 8);
        }
        if (usages == 0) syntaxError("A secret key needs at least one usage");
        out.key = key;
        return out;
    }

    if (!isEc(algorithm) && !isRsa(algorithm) && !isOkp(algorithm)) {
        notSupported(std::string(algorithmName(algorithm)) + " does not generate keys");
    }
    requireUsagesWithin(usages, publicUsages(algorithm) | privateUsages(algorithm));
    // Checked before the work of making the pair: the outcome is the same
    if ((usages & privateUsages(algorithm)) == 0) syntaxError("The private key needs at least one usage");

    auto publicKey = std::make_shared<Key>();
    publicKey->algorithm = algorithm;
    publicKey->type = KeyType::Public;
    publicKey->extractable = true;
    publicKey->usages = usages & publicUsages(algorithm);
    if (isEc(algorithm)) {
        publicKey->curve = params.curve;
        publicKey->pkey = generatePKey(EVP_PKEY_EC, curveInfo(params.curve).nid, 0, nullptr);
    } else if (isRsa(algorithm)) {
        if (params.hash == Hash::None) notSupported("The RSA algorithm needs a hash");
        BigNum exponent = bnFrom(params.publicExponent);
        if (!BN_is_word(exponent.get(), 3) && !BN_is_word(exponent.get(), 65537)) {
            operationError("The RSA public exponent must be 3 or 65537");
        }
        if (params.modulusLength < 512 || params.modulusLength > 16384) {
            operationError("The RSA modulus length must be between 512 and 16384 bits");
        }
        publicKey->hash = params.hash;
        publicKey->pkey = generatePKey(EVP_PKEY_RSA, 0, params.modulusLength, exponent.get());
        readRsaAttributes(*publicKey);
    } else {
        publicKey->pkey = generatePKey(okpType(algorithm), 0, 0, nullptr);
    }
    auto privateKey = std::make_shared<Key>(*publicKey);
    privateKey->type = KeyType::Private;
    privateKey->extractable = extractable;
    privateKey->usages = usages & privateUsages(algorithm);
    out.publicKey = publicKey;
    out.privateKey = privateKey;
    return out;
}

// ----------------------------------------------------------------------------
// importKey
// ----------------------------------------------------------------------------

KeyPtr importKey(KeyFormat format, const Bytes& data, const Jwk& jwk, const Params& params,
                 bool extractable, uint32_t usages) {
    const Algorithm algorithm = params.algorithm;
    auto key = std::make_shared<Key>();
    key->algorithm = algorithm;
    if (algorithm == Algorithm::Hmac) importHmac(*key, format, data, jwk, params, extractable, usages);
    else if (isAes(algorithm)) importAes(*key, format, data, jwk, params, extractable, usages);
    else if (algorithm == Algorithm::Pbkdf2 || algorithm == Algorithm::Hkdf) importKdf(*key, format, data, params, extractable, usages);
    else if (isEc(algorithm)) importEc(*key, format, data, jwk, params, extractable, usages);
    else if (isRsa(algorithm)) importRsa(*key, format, data, jwk, params, extractable, usages);
    else if (isOkp(algorithm)) importOkp(*key, format, data, jwk, params, extractable, usages);
    else notSupported(std::string(algorithmName(algorithm)) + " does not import keys");

    if (key->type != KeyType::Public && usages == 0) syntaxError("A secret or private key needs at least one usage");
    key->extractable = extractable;
    key->usages = usages;
    return key;
}

// ----------------------------------------------------------------------------
// exportKey
// ----------------------------------------------------------------------------

ExportedKey exportKey(KeyFormat format, const Key& key) {
    const Algorithm algorithm = key.algorithm;
    if (algorithm == Algorithm::Pbkdf2 || algorithm == Algorithm::Hkdf) {
        notSupported("Key derivation keys cannot be exported");
    }
    if (!key.extractable) invalidAccess("The key is not extractable");
    ExportedKey out;

    if (key.type == KeyType::Secret) {
        if (format == KeyFormat::Raw) {
            out.bytes = key.secret;
        } else if (format == KeyFormat::Jwk) {
            out.isJwk = true;
            out.jwk.set("kty", "oct");
            out.jwk.set("k", base64UrlEncode(key.secret));
            out.jwk.set("alg", algorithm == Algorithm::Hmac ? std::string(hmacJwkAlg(key.hash))
                                                            : aesJwkAlg(algorithm, key.length));
            finishJwk(out.jwk, key);
        } else {
            notSupported("Secret keys are exported as raw or jwk");
        }
        return out;
    }

    const EVP_PKEY* pkey = key.pkey.get();
    const bool isPrivate = key.type == KeyType::Private;
    switch (format) {
        case KeyFormat::Spki:
            if (isPrivate) invalidAccess("Only public keys are exported as spki");
            out.bytes = spkiOf(pkey);
            return out;
        case KeyFormat::Pkcs8:
            if (!isPrivate) invalidAccess("Only private keys are exported as pkcs8");
            out.bytes = pkcs8Of(pkey);
            return out;
        case KeyFormat::Raw:
            if (isRsa(algorithm)) notSupported("RSA keys are not exported as raw");
            if (isPrivate) invalidAccess("Only public keys are exported as raw");
            out.bytes = isEc(algorithm) ? ecPoint(pkey, key.curve) : okpPublic(pkey);
            return out;
        case KeyFormat::Jwk:
            break;
    }

    out.isJwk = true;
    Jwk& jwk = out.jwk;
    if (isEc(algorithm)) {
        const size_t n = curveInfo(key.curve).fieldBytes;
        const Bytes point = ecPoint(pkey, key.curve);
        jwk.set("kty", "EC");
        jwk.set("crv", curveName(key.curve));
        jwk.set("x", base64UrlEncode(Bytes(point.begin() + 1, point.begin() + 1 + static_cast<std::ptrdiff_t>(n))));
        jwk.set("y", base64UrlEncode(Bytes(point.begin() + 1 + static_cast<std::ptrdiff_t>(n), point.end())));
        if (isPrivate) {
            Bytes d = bnPadded(bnParam(pkey, OSSL_PKEY_PARAM_PRIV_KEY).get(), n);
            jwk.set("d", base64UrlEncode(d));
            OPENSSL_cleanse(d.data(), d.size());
        }
    } else if (isRsa(algorithm)) {
        jwk.set("kty", "RSA");
        const std::string alg = rsaJwkAlg(algorithm, key.hash);
        if (!alg.empty()) jwk.set("alg", alg);
        auto number = [&](const char* member, const char* param) {
            Bytes bytes = bnBytes(bnParam(pkey, param).get());
            jwk.set(member, base64UrlEncode(bytes));
            OPENSSL_cleanse(bytes.data(), bytes.size());
        };
        number("n", OSSL_PKEY_PARAM_RSA_N);
        number("e", OSSL_PKEY_PARAM_RSA_E);
        if (isPrivate) {
            number("d", OSSL_PKEY_PARAM_RSA_D);
            number("p", OSSL_PKEY_PARAM_RSA_FACTOR1);
            number("q", OSSL_PKEY_PARAM_RSA_FACTOR2);
            number("dp", OSSL_PKEY_PARAM_RSA_EXPONENT1);
            number("dq", OSSL_PKEY_PARAM_RSA_EXPONENT2);
            number("qi", OSSL_PKEY_PARAM_RSA_COEFFICIENT1);
        }
    } else {
        jwk.set("kty", "OKP");
        if (algorithm == Algorithm::Ed25519) jwk.set("alg", "Ed25519");
        jwk.set("crv", algorithmName(algorithm));
        jwk.set("x", base64UrlEncode(okpPublic(pkey)));
        if (isPrivate) {
            Bytes d = okpPrivate(pkey);
            jwk.set("d", base64UrlEncode(d));
            OPENSSL_cleanse(d.data(), d.size());
        }
    }
    finishJwk(jwk, key);
    return out;
}

// ----------------------------------------------------------------------------
// sign, verify
// ----------------------------------------------------------------------------

Bytes sign(const Params& params, const Key& key, const Bytes& data) {
    switch (params.algorithm) {
        case Algorithm::Hmac:
            requireKeyFor(params, key, UsageSign);
            return hmac(key.hash, key.secret, data);
        case Algorithm::RsassaPkcs1:
        case Algorithm::RsaPss:
        case Algorithm::Ecdsa:
        case Algorithm::Ed25519: {
            requireKeyFor(params, key, UsageSign);
            if (key.type != KeyType::Private) invalidAccess("Signing needs a private key");
            if (params.algorithm == Algorithm::Ecdsa) {
                if (params.hash == Hash::None) notSupported("ECDSA needs a hash");
                return ecdsaDerToRaw(pkeySign(key, params.hash, false, 0, data), curveInfo(key.curve).fieldBytes);
            }
            if (params.algorithm == Algorithm::Ed25519) return pkeySign(key, Hash::None, false, 0, data);
            return pkeySign(key, key.hash, params.algorithm == Algorithm::RsaPss, params.saltLength, data);
        }
        default: break;
    }
    notSupported(std::string(algorithmName(params.algorithm)) + " does not sign");
}

bool verify(const Params& params, const Key& key, const Bytes& signature, const Bytes& data) {
    switch (params.algorithm) {
        case Algorithm::Hmac: {
            requireKeyFor(params, key, UsageVerify);
            const Bytes expected = hmac(key.hash, key.secret, data);
            return expected.size() == signature.size() &&
                   CRYPTO_memcmp(expected.data(), signature.data(), expected.size()) == 0;
        }
        case Algorithm::RsassaPkcs1:
        case Algorithm::RsaPss:
        case Algorithm::Ecdsa:
        case Algorithm::Ed25519: {
            requireKeyFor(params, key, UsageVerify);
            if (key.type != KeyType::Public) invalidAccess("Verifying needs a public key");
            if (params.algorithm == Algorithm::Ecdsa) {
                if (params.hash == Hash::None) notSupported("ECDSA needs a hash");
                Bytes der;
                if (!ecdsaRawToDer(signature, curveInfo(key.curve).fieldBytes, der)) {
                    ERR_clear_error();
                    return false;
                }
                return pkeyVerify(key, params.hash, false, 0, der, data);
            }
            if (params.algorithm == Algorithm::Ed25519) return pkeyVerify(key, Hash::None, false, 0, signature, data);
            return pkeyVerify(key, key.hash, params.algorithm == Algorithm::RsaPss, params.saltLength, signature, data);
        }
        default: break;
    }
    notSupported(std::string(algorithmName(params.algorithm)) + " does not verify");
}

// ----------------------------------------------------------------------------
// encrypt, decrypt, wrap, unwrap
// ----------------------------------------------------------------------------

Bytes encrypt(const Params& params, const Key& key, const Bytes& data) {
    return encryptWith(params, key, data, UsageEncrypt);
}

Bytes decrypt(const Params& params, const Key& key, const Bytes& data) {
    return decryptWith(params, key, data, UsageDecrypt);
}

Bytes wrapBytes(const Params& params, const Key& wrappingKey, const Bytes& keyBytes) {
    if (params.algorithm == Algorithm::AesKw) {
        requireKeyFor(params, wrappingKey, UsageWrapKey);
        return aesKw(wrappingKey, keyBytes, true);
    }
    return encryptWith(params, wrappingKey, keyBytes, UsageWrapKey);
}

Bytes unwrapBytes(const Params& params, const Key& unwrappingKey, const Bytes& wrapped) {
    if (params.algorithm == Algorithm::AesKw) {
        requireKeyFor(params, unwrappingKey, UsageUnwrapKey);
        return aesKw(unwrappingKey, wrapped, false);
    }
    return decryptWith(params, unwrappingKey, wrapped, UsageUnwrapKey);
}

Bytes wrapKey(KeyFormat format, const Key& key, const Params& params, const Key& wrappingKey) {
    requireKeyFor(params, wrappingKey, UsageWrapKey);
    ExportedKey exported = exportKey(format, key);
    if (exported.isJwk) {
        const std::string json = jwkToJson(exported.jwk);
        exported.bytes.assign(json.begin(), json.end());
    }
    Bytes wrapped;
    try {
        wrapped = wrapBytes(params, wrappingKey, exported.bytes);
    } catch (...) {
        if (!exported.bytes.empty()) OPENSSL_cleanse(exported.bytes.data(), exported.bytes.size());
        throw;
    }
    if (!exported.bytes.empty()) OPENSSL_cleanse(exported.bytes.data(), exported.bytes.size());
    return wrapped;
}

KeyPtr unwrapKey(KeyFormat format, const Bytes& wrapped, const Params& params, const Key& unwrappingKey,
                 const Params& keyParams, bool extractable, uint32_t usages) {
    requireKeyFor(params, unwrappingKey, UsageUnwrapKey);
    Bytes bytes = unwrapBytes(params, unwrappingKey, wrapped);
    KeyPtr key;
    try {
        Jwk jwk;
        if (format == KeyFormat::Jwk &&
            !jwkFromJson(std::string(bytes.begin(), bytes.end()), jwk)) {
            dataError("The unwrapped key is not a JSON Web Key");
        }
        key = importKey(format, bytes, jwk, keyParams, extractable, usages);
    } catch (...) {
        if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size());
        throw;
    }
    if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size());
    return key;
}

// ----------------------------------------------------------------------------
// deriveBits, deriveKey
// ----------------------------------------------------------------------------

Bytes deriveBits(const Params& params, const Key& baseKey, std::optional<uint32_t> lengthBits) {
    return deriveWith(params, baseKey, lengthBits, UsageDeriveBits);
}

std::optional<uint32_t> derivedKeyLength(const Params& derivedKeyType) {
    const Algorithm algorithm = derivedKeyType.algorithm;
    if (isAes(algorithm)) {
        const uint32_t bits = derivedKeyType.length.value_or(0);
        if (bits != 128 && bits != 192 && bits != 256) operationError("An AES key is 128, 192 or 256 bits long");
        return bits;
    }
    if (algorithm == Algorithm::Hmac) {
        if (derivedKeyType.hash == Hash::None) notSupported("HMAC needs a hash");
        if (!derivedKeyType.length) return hashBlockBits(derivedKeyType.hash);
        if (*derivedKeyType.length == 0) fail("TypeError", "An HMAC key cannot be empty");
        return *derivedKeyType.length;
    }
    if (algorithm == Algorithm::Hkdf || algorithm == Algorithm::Pbkdf2) return std::nullopt;
    notSupported(std::string(algorithmName(algorithm)) + " keys cannot be derived");
}

KeyPtr deriveKey(const Params& params, const Key& baseKey, const Params& derivedKeyType, bool extractable,
                 uint32_t usages) {
    const std::optional<uint32_t> length = derivedKeyLength(derivedKeyType);
    Bytes secret = deriveWith(params, baseKey, length, UsageDeriveKey);
    KeyPtr key;
    try {
        key = importKey(KeyFormat::Raw, secret, Jwk{}, derivedKeyType, extractable, usages);
    } catch (...) {
        OPENSSL_cleanse(secret.data(), secret.size());
        throw;
    }
    if (!secret.empty()) OPENSSL_cleanse(secret.data(), secret.size());
    return key;
}

}  // namespace Zepra::WebCore::WebCrypto
