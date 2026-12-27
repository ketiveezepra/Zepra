// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file webcrypto_algorithms.hpp
 * @brief The Web Cryptography API's algorithms over plain bytes (no script
 *        objects): digests, key generation, import, export, signatures,
 *        encryption, key derivation and key wrapping, on top of OpenSSL.
 *
 * Every function follows the operation of the same name in the W3C Web
 * Cryptography API for the algorithm it is given, including the checks on
 * key usages, key types and parameters, and fails by throwing a CryptoError
 * that carries the error name the standard asks for. scripting/
 * webcrypto_bindings.cpp turns script values into these types and back.
 *
 * The functions keep no state and may run on any thread.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

typedef struct evp_pkey_st EVP_PKEY;

namespace Zepra::WebCore::WebCrypto {

using Bytes = std::vector<uint8_t>;

/// What an operation fails with: `name` is the DOMException name the
/// standard gives (NotSupportedError, InvalidAccessError, DataError,
/// OperationError, SyntaxError) or "TypeError"
struct CryptoError {
    std::string name;
    std::string message;
};

enum class Algorithm : uint8_t {
    None,
    Sha1, Sha256, Sha384, Sha512,
    Hmac,
    AesGcm, AesCbc, AesCtr, AesKw,
    Pbkdf2, Hkdf,
    Ecdsa, Ecdh,
    RsassaPkcs1, RsaPss, RsaOaep,
    Ed25519, X25519,
};

enum class Hash : uint8_t { None, Sha1, Sha256, Sha384, Sha512 };
enum class Curve : uint8_t { None, P256, P384, P521 };
enum class KeyType : uint8_t { Secret, Public, Private };
enum class KeyFormat : uint8_t { Raw, Spki, Pkcs8, Jwk };

/// Key usages as bits, in the order CryptoKey.usages lists them
enum Usage : uint32_t {
    UsageEncrypt = 1u << 0,
    UsageDecrypt = 1u << 1,
    UsageSign = 1u << 2,
    UsageVerify = 1u << 3,
    UsageDeriveKey = 1u << 4,
    UsageDeriveBits = 1u << 5,
    UsageWrapKey = 1u << 6,
    UsageUnwrapKey = 1u << 7,
};

/// The algorithm a name registers (names compare case-insensitively); None when unknown
Algorithm algorithmByName(const std::string& name);
/// The name as the standard spells it ("AES-GCM", "RSASSA-PKCS1-v1_5", ...)
const char* algorithmName(Algorithm algorithm);
/// The digest a hash algorithm stands for; Hash::None for anything else
Hash hashOf(Algorithm algorithm);
const char* hashName(Hash hash);
/// The curve named "P-256", "P-384" or "P-521" (case-sensitive, as the standard compares)
Curve curveByName(const std::string& name);
const char* curveName(Curve curve);
/// The usage bit of "encrypt", "sign", ...; 0 when the name is not a key usage
uint32_t usageByName(const std::string& name);
/// The names of the usages set in `usages`, in the standard's order
std::vector<std::string> usageNames(uint32_t usages);
/// "raw", "spki", "pkcs8" or "jwk"
std::optional<KeyFormat> formatByName(const std::string& name);

/**
 * @brief A key: what a CryptoKey object holds
 *
 * A secret key keeps its bytes in `secret`; a public or private key keeps
 * an OpenSSL key in `pkey` (a public CryptoKey of a generated pair shares
 * the pair's key, and `type` decides what may be read from it).
 */
struct Key {
    Algorithm algorithm = Algorithm::None;
    KeyType type = KeyType::Secret;
    bool extractable = false;
    uint32_t usages = 0;
    Hash hash = Hash::None;       // HMAC and the RSA algorithms
    Curve curve = Curve::None;    // ECDSA, ECDH
    uint32_t length = 0;          // bits: HMAC and AES keys, the RSA modulus
    Bytes publicExponent;         // RSA, big-endian without leading zeros
    Bytes secret;
    std::shared_ptr<EVP_PKEY> pkey;

    Key() = default;
    Key(const Key&) = default;
    Key& operator=(const Key&) = default;
    /// Wipes the secret bytes
    ~Key();
};

using KeyPtr = std::shared_ptr<const Key>;

/// A normalized algorithm: its identifier and the members of its
/// dictionary that the operation at hand reads
struct Params {
    Algorithm algorithm = Algorithm::None;
    Hash hash = Hash::None;
    Curve curve = Curve::None;
    std::optional<uint32_t> length;      // HMAC/AES key length; AES-CTR counter bits
    Bytes iv;                            // AES-CBC and AES-GCM iv, AES-CTR counter
    Bytes additionalData;                // AES-GCM
    std::optional<uint32_t> tagLength;   // AES-GCM, bits
    Bytes salt;                          // PBKDF2, HKDF
    Bytes info;                          // HKDF
    Bytes label;                         // RSA-OAEP
    uint32_t iterations = 0;             // PBKDF2
    uint32_t saltLength = 0;             // RSA-PSS, bytes
    uint32_t modulusLength = 0;          // RSA key generation
    Bytes publicExponent;                // RSA key generation, big-endian
    KeyPtr publicKey;                    // ECDH, X25519: the other party's key
};

/// A JSON Web Key (RFC 7517): its string members in order, key_ops and ext
struct Jwk {
    std::vector<std::pair<std::string, std::string>> members;
    std::optional<std::vector<std::string>> keyOps;
    std::optional<bool> ext;
    bool hasOth = false;   // an RSA key with more than two primes (not supported)

    const std::string* find(const std::string& name) const;
    void set(const std::string& name, const std::string& value);
};

/// The names of the string members a JWK may carry (what the bindings read from a script object)
const std::vector<std::string>& jwkStringMembers();
/// The JWK as JSON text (what wrapKey encrypts)
std::string jwkToJson(const Jwk& jwk);
/// The JWK that JSON text holds (what unwrapKey decrypts); false when the
/// text is not a JSON object or a member a JWK defines has the wrong type
bool jwkFromJson(const std::string& json, Jwk& out);

/// base64url without padding (RFC 7515)
std::string base64UrlEncode(const Bytes& bytes);
/// False when `text` is not base64url
bool base64UrlDecode(const std::string& text, Bytes& out);

/// What generateKey makes: `key` for a secret key, else the pair
struct GeneratedKey {
    KeyPtr key;
    KeyPtr publicKey;
    KeyPtr privateKey;
};

/// What exportKey makes: bytes for raw, spki and pkcs8; a JWK for jwk
struct ExportedKey {
    bool isJwk = false;
    Bytes bytes;
    Jwk jwk;
};

/// Starts OpenSSL, so that it is shut down after everything that calls in here
void initialize();

Bytes digest(Hash hash, const Bytes& data);

GeneratedKey generateKey(const Params& params, bool extractable, uint32_t usages);

/// `data` is read for raw, spki and pkcs8, `jwk` for jwk
KeyPtr importKey(KeyFormat format, const Bytes& data, const Jwk& jwk, const Params& params,
                 bool extractable, uint32_t usages);

ExportedKey exportKey(KeyFormat format, const Key& key);

Bytes sign(const Params& params, const Key& key, const Bytes& data);
bool verify(const Params& params, const Key& key, const Bytes& signature, const Bytes& data);

Bytes encrypt(const Params& params, const Key& key, const Bytes& data);
Bytes decrypt(const Params& params, const Key& key, const Bytes& data);

/// `lengthBits` empty is the standard's null length
Bytes deriveBits(const Params& params, const Key& baseKey, std::optional<uint32_t> lengthBits);

/// "Get key length" of a derived key's algorithm: bits for AES and HMAC,
/// empty (null) for HKDF and PBKDF2
std::optional<uint32_t> derivedKeyLength(const Params& derivedKeyType);

/// deriveKey: the bits of deriveBits imported as a raw key of `derivedKeyType`
KeyPtr deriveKey(const Params& params, const Key& baseKey, const Params& derivedKeyType,
                 bool extractable, uint32_t usages);

/// The wrap step of wrapKey: AES-KW, or the algorithm's encrypt operation
Bytes wrapBytes(const Params& params, const Key& wrappingKey, const Bytes& keyBytes);
/// The unwrap step of unwrapKey: AES-KW, or the algorithm's decrypt operation
Bytes unwrapBytes(const Params& params, const Key& unwrappingKey, const Bytes& wrapped);

/// wrapKey: `key` exported as `format` (a JWK as its JSON text), then wrapped
Bytes wrapKey(KeyFormat format, const Key& key, const Params& params, const Key& wrappingKey);

/// unwrapKey: `wrapped` unwrapped, then imported as `format` under `keyParams`
KeyPtr unwrapKey(KeyFormat format, const Bytes& wrapped, const Params& params, const Key& unwrappingKey,
                 const Params& keyParams, bool extractable, uint32_t usages);

}  // namespace Zepra::WebCore::WebCrypto
