// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_webcrypto_tests.cpp - crypto.subtle (scripting/webcrypto_*.cpp):
 * the algorithms against published vectors (FIPS 180 "abc", RFC 4231,
 * RFC 6070, RFC 7914, RFC 5869, the GCM specification, SP 800-38A,
 * RFC 3394, RFC 8032, RFC 7748) and round trips for the rest, the checks
 * on usages and extractability, and SubtleCrypto and CryptoKey from script
 * in pages and workers.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/script_context.hpp"
#include "scripting/webcrypto_algorithms.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;
namespace WC = Zepra::WebCore::WebCrypto;

namespace {

WC::Bytes fromHex(const std::string& hex) {
    WC::Bytes out;
    auto digit = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<uint8_t>(digit(hex[i]) * 16 + digit(hex[i + 1])));
    }
    return out;
}

std::string toHex(const WC::Bytes& bytes) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    for (uint8_t b : bytes) {
        out += kDigits[b >> 4];
        out += kDigits[b & 15];
    }
    return out;
}

WC::Bytes text(const std::string& s) { return WC::Bytes(s.begin(), s.end()); }

WC::Params params(WC::Algorithm algorithm, WC::Hash hash = WC::Hash::None) {
    WC::Params p;
    p.algorithm = algorithm;
    p.hash = hash;
    return p;
}

WC::KeyPtr rawKey(const WC::Params& p, const WC::Bytes& bytes, uint32_t usages, bool extractable = false) {
    return WC::importKey(WC::KeyFormat::Raw, bytes, WC::Jwk{}, p, extractable, usages);
}

/// The name of the error `work` fails with; "none" when it does not fail
template <typename Work>
std::string errorOf(Work work) {
    try {
        work();
    } catch (const WC::CryptoError& error) {
        return error.name;
    }
    return "none";
}

// ---------------------------------------------------------------------------
// Published vectors
// ---------------------------------------------------------------------------

TEST(WebCryptoVectors, DigestsOfAbc) {
    const WC::Bytes abc = text("abc");
    EXPECT_EQ(toHex(WC::digest(WC::Hash::Sha1, abc)), "a9993e364706816aba3e25717850c26c9cd0d89d");
    EXPECT_EQ(toHex(WC::digest(WC::Hash::Sha256, abc)),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(toHex(WC::digest(WC::Hash::Sha384, abc)),
              "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
              "8086072ba1e7cc2358baeca134c825a7");
    EXPECT_EQ(toHex(WC::digest(WC::Hash::Sha512, abc)),
              "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
              "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    EXPECT_EQ(toHex(WC::digest(WC::Hash::Sha256, {})),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(WebCryptoVectors, HmacRfc4231) {
    const WC::Params sha256 = params(WC::Algorithm::Hmac, WC::Hash::Sha256);
    // Test case 1
    WC::KeyPtr key = rawKey(sha256, WC::Bytes(20, 0x0b), WC::UsageSign | WC::UsageVerify);
    EXPECT_EQ(key->length, 160u);
    const WC::Bytes mac = WC::sign(sha256, *key, text("Hi There"));
    EXPECT_EQ(toHex(mac), "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    EXPECT_TRUE(WC::verify(sha256, *key, mac, text("Hi There")));
    EXPECT_FALSE(WC::verify(sha256, *key, mac, text("Hi there")));
    WC::Bytes shorter(mac.begin(), mac.end() - 1);
    EXPECT_FALSE(WC::verify(sha256, *key, shorter, text("Hi There")));
    // Test case 2
    key = rawKey(sha256, text("Jefe"), WC::UsageSign);
    EXPECT_EQ(toHex(WC::sign(sha256, *key, text("what do ya want for nothing?"))),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    // Test case 1, SHA-512
    const WC::Params sha512 = params(WC::Algorithm::Hmac, WC::Hash::Sha512);
    key = rawKey(sha512, WC::Bytes(20, 0x0b), WC::UsageSign);
    EXPECT_EQ(toHex(WC::sign(sha512, *key, text("Hi There"))),
              "87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cde"
              "daa833b7d6b8a702038b274eaea3f4e4be9d914eeb61f1702e696c203a126854");
}

TEST(WebCryptoVectors, Pbkdf2Rfc6070AndRfc7914) {
    WC::KeyPtr password = rawKey(params(WC::Algorithm::Pbkdf2), text("password"), WC::UsageDeriveBits);
    WC::Params p = params(WC::Algorithm::Pbkdf2, WC::Hash::Sha1);
    p.salt = text("salt");
    p.iterations = 1;
    EXPECT_EQ(toHex(WC::deriveBits(p, *password, 160)), "0c60c80f961f0e71f3a9b524af6012062fe037a6");
    p.iterations = 2;
    EXPECT_EQ(toHex(WC::deriveBits(p, *password, 160)), "ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957");
    p.iterations = 4096;
    EXPECT_EQ(toHex(WC::deriveBits(p, *password, 160)), "4b007901b765489abead49d926f721d065a429c1");

    // RFC 7914 section 11
    WC::KeyPtr passwd = rawKey(params(WC::Algorithm::Pbkdf2), text("passwd"), WC::UsageDeriveBits);
    p.hash = WC::Hash::Sha256;
    p.iterations = 1;
    EXPECT_EQ(toHex(WC::deriveBits(p, *passwd, 512)),
              "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
              "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");

    EXPECT_EQ(errorOf([&] { WC::deriveBits(p, *passwd, std::nullopt); }), "OperationError");
    EXPECT_EQ(errorOf([&] { WC::deriveBits(p, *passwd, 12); }), "OperationError");
    p.iterations = 0;
    EXPECT_EQ(errorOf([&] { WC::deriveBits(p, *passwd, 128); }), "OperationError");
}

TEST(WebCryptoVectors, HkdfRfc5869) {
    WC::KeyPtr ikm = rawKey(params(WC::Algorithm::Hkdf), WC::Bytes(22, 0x0b), WC::UsageDeriveBits);
    // Test case 1
    WC::Params p = params(WC::Algorithm::Hkdf, WC::Hash::Sha256);
    p.salt = fromHex("000102030405060708090a0b0c");
    p.info = fromHex("f0f1f2f3f4f5f6f7f8f9");
    EXPECT_EQ(toHex(WC::deriveBits(p, *ikm, 336)),
              "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865");
    // Test case 3: no salt, no info
    p.salt.clear();
    p.info.clear();
    EXPECT_EQ(toHex(WC::deriveBits(p, *ikm, 336)),
              "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8");
    EXPECT_EQ(errorOf([&] { WC::deriveBits(p, *ikm, 255 * 32 * 8 + 8); }), "OperationError");
}

TEST(WebCryptoVectors, AesGcmSpecificationTestCases1And2) {
    WC::Params p = params(WC::Algorithm::AesGcm);
    p.iv = WC::Bytes(12, 0);
    WC::KeyPtr key = rawKey(p, WC::Bytes(16, 0), WC::UsageEncrypt | WC::UsageDecrypt);
    EXPECT_EQ(key->length, 128u);
    // Test case 1: nothing to encrypt, the output is the tag
    EXPECT_EQ(toHex(WC::encrypt(p, *key, {})), "58e2fccefa7e3061367f1d57a4e7455a");
    // Test case 2: ciphertext, then the tag
    const WC::Bytes sealed = WC::encrypt(p, *key, WC::Bytes(16, 0));
    EXPECT_EQ(toHex(sealed), "0388dace60b6a392f328c2b971b2fe78ab6e47d42cec13bdf53a67b21257bddf");
    EXPECT_EQ(WC::decrypt(p, *key, sealed), WC::Bytes(16, 0));

    WC::Bytes tampered = sealed;
    tampered[3] ^= 1;
    EXPECT_EQ(errorOf([&] { WC::decrypt(p, *key, tampered); }), "OperationError");
    // Additional data is authenticated
    WC::Params withData = p;
    withData.additionalData = text("header");
    const WC::Bytes bound = WC::encrypt(withData, *key, text("body"));
    EXPECT_EQ(WC::decrypt(withData, *key, bound), text("body"));
    EXPECT_EQ(errorOf([&] { WC::decrypt(p, *key, bound); }), "OperationError");
    // A shorter tag
    WC::Params shortTag = p;
    shortTag.tagLength = 96;
    const WC::Bytes shortSealed = WC::encrypt(shortTag, *key, WC::Bytes(16, 0));
    EXPECT_EQ(toHex(shortSealed), "0388dace60b6a392f328c2b971b2fe78ab6e47d42cec13bdf53a67b2");
    EXPECT_EQ(WC::decrypt(shortTag, *key, shortSealed), WC::Bytes(16, 0));
    shortTag.tagLength = 100;
    EXPECT_EQ(errorOf([&] { WC::encrypt(shortTag, *key, {}); }), "OperationError");
}

TEST(WebCryptoVectors, AesCbcAndCtrSp80038a) {
    const WC::Bytes keyBytes = fromHex("2b7e151628aed2a6abf7158809cf4f3c");
    const WC::Bytes block = fromHex("6bc1bee22e409f96e93d7e117393172a");

    // F.2.1 CBC-AES128.Encrypt, block 1; the output also has the padding block
    WC::Params cbc = params(WC::Algorithm::AesCbc);
    cbc.iv = fromHex("000102030405060708090a0b0c0d0e0f");
    WC::KeyPtr cbcKey = rawKey(cbc, keyBytes, WC::UsageEncrypt | WC::UsageDecrypt);
    const WC::Bytes cbcOut = WC::encrypt(cbc, *cbcKey, block);
    ASSERT_EQ(cbcOut.size(), 32u);
    EXPECT_EQ(toHex(WC::Bytes(cbcOut.begin(), cbcOut.begin() + 16)), "7649abac8119b246cee98e9b12e9197d");
    EXPECT_EQ(WC::decrypt(cbc, *cbcKey, cbcOut), block);
    EXPECT_EQ(errorOf([&] { WC::decrypt(cbc, *cbcKey, WC::Bytes(cbcOut.begin(), cbcOut.begin() + 16)); }),
              "OperationError");
    cbc.iv.pop_back();
    EXPECT_EQ(errorOf([&] { WC::encrypt(cbc, *cbcKey, block); }), "OperationError");

    // F.5.1 CTR-AES128.Encrypt, block 1
    WC::Params ctr = params(WC::Algorithm::AesCtr);
    ctr.iv = fromHex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    ctr.length = 64;
    WC::KeyPtr ctrKey = rawKey(ctr, keyBytes, WC::UsageEncrypt | WC::UsageDecrypt);
    const WC::Bytes ctrOut = WC::encrypt(ctr, *ctrKey, block);
    EXPECT_EQ(toHex(ctrOut), "874d6191b620e3261bef6864990db6ce");
    EXPECT_EQ(WC::decrypt(ctr, *ctrKey, ctrOut), block);
}

TEST(WebCryptoVectors, AesCtrCountsOnlyInItsLowBits) {
    WC::Params ctr = params(WC::Algorithm::AesCtr);
    ctr.iv = fromHex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    ctr.length = 4;
    WC::KeyPtr key = rawKey(ctr, fromHex("2b7e151628aed2a6abf7158809cf4f3c"), WC::UsageEncrypt);
    WC::Bytes two(32, 0);
    const WC::Bytes out = WC::encrypt(ctr, *key, two);
    ASSERT_EQ(out.size(), 32u);
    // The second block's counter: the four low bits wrapped to zero, the rest untouched
    WC::Params second = ctr;
    second.iv = fromHex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfef0");
    const WC::Bytes expected = WC::encrypt(second, *key, WC::Bytes(16, 0));
    EXPECT_EQ(toHex(WC::Bytes(out.begin() + 16, out.end())), toHex(expected));
    // More blocks than the counter has values
    EXPECT_EQ(errorOf([&] { WC::encrypt(ctr, *key, WC::Bytes(17 * 16, 0)); }), "OperationError");
    ctr.length = 0;
    EXPECT_EQ(errorOf([&] { WC::encrypt(ctr, *key, two); }), "OperationError");
}

TEST(WebCryptoVectors, AesKwRfc3394) {
    const WC::Params kw = params(WC::Algorithm::AesKw);
    WC::KeyPtr kek = rawKey(kw, fromHex("000102030405060708090a0b0c0d0e0f"), WC::UsageWrapKey | WC::UsageUnwrapKey);
    const WC::Bytes keyData = fromHex("00112233445566778899aabbccddeeff");
    const WC::Bytes wrapped = WC::wrapBytes(kw, *kek, keyData);
    EXPECT_EQ(toHex(wrapped), "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5");
    EXPECT_EQ(WC::unwrapBytes(kw, *kek, wrapped), keyData);
    WC::Bytes damaged = wrapped;
    damaged[0] ^= 1;
    EXPECT_EQ(errorOf([&] { WC::unwrapBytes(kw, *kek, damaged); }), "OperationError");
    EXPECT_EQ(errorOf([&] { WC::wrapBytes(kw, *kek, WC::Bytes(12, 0)); }), "OperationError");
    // AES-KW keys do not encrypt
    EXPECT_EQ(errorOf([&] { rawKey(kw, WC::Bytes(16, 0), WC::UsageEncrypt); }), "SyntaxError");
}

TEST(WebCryptoVectors, Ed25519Rfc8032Test1) {
    const WC::Bytes secret = fromHex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60");
    const WC::Bytes pub = fromHex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    const WC::Params ed = params(WC::Algorithm::Ed25519);
    WC::Jwk jwk;
    jwk.set("kty", "OKP");
    jwk.set("crv", "Ed25519");
    jwk.set("x", WC::base64UrlEncode(pub));
    jwk.set("d", WC::base64UrlEncode(secret));
    WC::KeyPtr signer = WC::importKey(WC::KeyFormat::Jwk, {}, jwk, ed, true, WC::UsageSign);
    EXPECT_EQ(signer->type, WC::KeyType::Private);
    const WC::Bytes signature = WC::sign(ed, *signer, {});
    EXPECT_EQ(toHex(signature),
              "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
              "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    WC::KeyPtr verifier = rawKey(ed, pub, WC::UsageVerify, true);
    EXPECT_EQ(verifier->type, WC::KeyType::Public);
    EXPECT_TRUE(WC::verify(ed, *verifier, signature, {}));
    EXPECT_FALSE(WC::verify(ed, *verifier, signature, text("x")));
    EXPECT_EQ(WC::exportKey(WC::KeyFormat::Raw, *verifier).bytes, pub);

    // The exported JWK holds the same key
    const WC::ExportedKey exported = WC::exportKey(WC::KeyFormat::Jwk, *signer);
    ASSERT_TRUE(exported.isJwk);
    ASSERT_NE(exported.jwk.find("d"), nullptr);
    EXPECT_EQ(*exported.jwk.find("d"), WC::base64UrlEncode(secret));
    EXPECT_EQ(*exported.jwk.find("x"), WC::base64UrlEncode(pub));
    // A public value that does not belong to the private one
    jwk.set("x", WC::base64UrlEncode(WC::Bytes(32, 1)));
    EXPECT_EQ(errorOf([&] { WC::importKey(WC::KeyFormat::Jwk, {}, jwk, ed, true, WC::UsageSign); }), "DataError");
}

TEST(WebCryptoVectors, X25519Rfc7748) {
    const WC::Params x = params(WC::Algorithm::X25519);
    WC::Jwk alice;
    alice.set("kty", "OKP");
    alice.set("crv", "X25519");
    alice.set("x", WC::base64UrlEncode(fromHex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a")));
    alice.set("d", WC::base64UrlEncode(fromHex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a")));
    WC::KeyPtr alicePrivate = WC::importKey(WC::KeyFormat::Jwk, {}, alice, x, false, WC::UsageDeriveBits);
    WC::KeyPtr bobPublic =
        rawKey(x, fromHex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"), 0, true);
    WC::Params derive = x;
    derive.publicKey = bobPublic;
    EXPECT_EQ(toHex(WC::deriveBits(derive, *alicePrivate, 256)),
              "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    EXPECT_EQ(toHex(WC::deriveBits(derive, *alicePrivate, std::nullopt)),
              "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    EXPECT_EQ(toHex(WC::deriveBits(derive, *alicePrivate, 12)), "4a50");
    EXPECT_EQ(errorOf([&] { WC::deriveBits(derive, *alicePrivate, 264); }), "OperationError");
    // The other party's key must be a public key of the same algorithm
    derive.publicKey = alicePrivate;
    EXPECT_EQ(errorOf([&] { WC::deriveBits(derive, *alicePrivate, 256); }), "InvalidAccessError");
}

// ---------------------------------------------------------------------------
// Round trips
// ---------------------------------------------------------------------------

TEST(WebCryptoKeys, EcdsaSignsAndVerifiesOnEachCurve) {
    struct Case { WC::Curve curve; size_t signatureBytes; };
    for (const Case& c : {Case{WC::Curve::P256, 64}, Case{WC::Curve::P384, 96}, Case{WC::Curve::P521, 132}}) {
        WC::Params generate = params(WC::Algorithm::Ecdsa);
        generate.curve = c.curve;
        const WC::GeneratedKey pair = WC::generateKey(generate, false, WC::UsageSign | WC::UsageVerify);
        ASSERT_TRUE(pair.publicKey && pair.privateKey);
        EXPECT_EQ(pair.publicKey->usages, static_cast<uint32_t>(WC::UsageVerify));
        EXPECT_EQ(pair.privateKey->usages, static_cast<uint32_t>(WC::UsageSign));
        EXPECT_TRUE(pair.publicKey->extractable);
        EXPECT_FALSE(pair.privateKey->extractable);

        const WC::Params sha = params(WC::Algorithm::Ecdsa, WC::Hash::Sha256);
        const WC::Bytes signature = WC::sign(sha, *pair.privateKey, text("message"));
        EXPECT_EQ(signature.size(), c.signatureBytes);
        EXPECT_TRUE(WC::verify(sha, *pair.publicKey, signature, text("message")));
        EXPECT_FALSE(WC::verify(sha, *pair.publicKey, signature, text("massage")));
        EXPECT_FALSE(WC::verify(sha, *pair.publicKey, WC::Bytes(signature.begin(), signature.end() - 1), text("message")));
        EXPECT_FALSE(WC::verify(params(WC::Algorithm::Ecdsa, WC::Hash::Sha384), *pair.publicKey, signature, text("message")));

        // The public key signs nothing, the private key verifies nothing, and stays inside
        EXPECT_EQ(errorOf([&] { WC::sign(sha, *pair.publicKey, text("m")); }), "InvalidAccessError");
        EXPECT_EQ(errorOf([&] { WC::verify(sha, *pair.privateKey, signature, text("m")); }), "InvalidAccessError");
        EXPECT_EQ(errorOf([&] { WC::exportKey(WC::KeyFormat::Pkcs8, *pair.privateKey); }), "InvalidAccessError");

        // The public key through raw, spki and jwk
        const WC::Bytes raw = WC::exportKey(WC::KeyFormat::Raw, *pair.publicKey).bytes;
        EXPECT_EQ(raw.size(), 1 + c.signatureBytes);
        EXPECT_EQ(raw[0], 0x04);
        WC::KeyPtr fromRaw = rawKey(generate, raw, WC::UsageVerify, true);
        EXPECT_TRUE(WC::verify(sha, *fromRaw, signature, text("message")));
        const WC::Bytes spki = WC::exportKey(WC::KeyFormat::Spki, *pair.publicKey).bytes;
        WC::KeyPtr fromSpki = WC::importKey(WC::KeyFormat::Spki, spki, WC::Jwk{}, generate, true, WC::UsageVerify);
        EXPECT_TRUE(WC::verify(sha, *fromSpki, signature, text("message")));
        const WC::ExportedKey jwk = WC::exportKey(WC::KeyFormat::Jwk, *pair.publicKey);
        WC::KeyPtr fromJwk = WC::importKey(WC::KeyFormat::Jwk, {}, jwk.jwk, generate, true, WC::UsageVerify);
        EXPECT_TRUE(WC::verify(sha, *fromJwk, signature, text("message")));
    }
    // A point that is not on the curve
    WC::Params p256 = params(WC::Algorithm::Ecdsa);
    p256.curve = WC::Curve::P256;
    WC::Bytes bad(65, 1);
    bad[0] = 0x04;
    EXPECT_EQ(errorOf([&] { rawKey(p256, bad, WC::UsageVerify, true); }), "DataError");
    // A key of one curve imported as another
    WC::Params p384 = p256;
    p384.curve = WC::Curve::P384;
    const WC::GeneratedKey pair = WC::generateKey(p256, true, WC::UsageSign);
    const WC::Bytes pkcs8 = WC::exportKey(WC::KeyFormat::Pkcs8, *pair.privateKey).bytes;
    EXPECT_EQ(errorOf([&] { WC::importKey(WC::KeyFormat::Pkcs8, pkcs8, WC::Jwk{}, p384, true, WC::UsageSign); }),
              "DataError");
    WC::KeyPtr again = WC::importKey(WC::KeyFormat::Pkcs8, pkcs8, WC::Jwk{}, p256, true, WC::UsageSign);
    EXPECT_EQ(again->type, WC::KeyType::Private);
}

TEST(WebCryptoKeys, EcdhAgreesAndDerivesKeys) {
    WC::Params ecdh = params(WC::Algorithm::Ecdh);
    ecdh.curve = WC::Curve::P384;
    const WC::GeneratedKey a = WC::generateKey(ecdh, false, WC::UsageDeriveBits | WC::UsageDeriveKey);
    const WC::GeneratedKey b = WC::generateKey(ecdh, false, WC::UsageDeriveBits | WC::UsageDeriveKey);
    EXPECT_EQ(a.publicKey->usages, 0u);
    WC::Params withB = ecdh, withA = ecdh;
    withB.publicKey = b.publicKey;
    withA.publicKey = a.publicKey;
    const WC::Bytes ab = WC::deriveBits(withB, *a.privateKey, 384);
    EXPECT_EQ(ab.size(), 48u);
    EXPECT_EQ(ab, WC::deriveBits(withA, *b.privateKey, 384));
    EXPECT_EQ(errorOf([&] { WC::deriveBits(withB, *a.privateKey, 392); }), "OperationError");

    // Both sides derive the same AES key
    WC::Params aes = params(WC::Algorithm::AesGcm);
    aes.length = 256;
    WC::KeyPtr ka = WC::deriveKey(withB, *a.privateKey, aes, true, WC::UsageEncrypt | WC::UsageDecrypt);
    WC::KeyPtr kb = WC::deriveKey(withA, *b.privateKey, aes, true, WC::UsageEncrypt | WC::UsageDecrypt);
    EXPECT_EQ(ka->length, 256u);
    EXPECT_EQ(WC::exportKey(WC::KeyFormat::Raw, *ka).bytes, WC::exportKey(WC::KeyFormat::Raw, *kb).bytes);

    // A key of another curve is refused
    WC::Params p256 = params(WC::Algorithm::Ecdh);
    p256.curve = WC::Curve::P256;
    const WC::GeneratedKey other = WC::generateKey(p256, false, WC::UsageDeriveBits);
    WC::Params mixed = ecdh;
    mixed.publicKey = other.publicKey;
    EXPECT_EQ(errorOf([&] { WC::deriveBits(mixed, *a.privateKey, 256); }), "InvalidAccessError");
}

TEST(WebCryptoKeys, RsaSignsEncryptsAndRoundTripsItsKeys) {
    const WC::Bytes exponent = fromHex("010001");
    auto generate = [&](WC::Algorithm algorithm, uint32_t usages) {
        WC::Params p = params(algorithm, WC::Hash::Sha256);
        p.modulusLength = 2048;
        p.publicExponent = exponent;
        return WC::generateKey(p, true, usages);
    };

    // RSASSA-PKCS1-v1_5
    const WC::Params pkcs1 = params(WC::Algorithm::RsassaPkcs1, WC::Hash::Sha256);
    const WC::GeneratedKey signing = generate(WC::Algorithm::RsassaPkcs1, WC::UsageSign | WC::UsageVerify);
    EXPECT_EQ(signing.publicKey->length, 2048u);
    EXPECT_EQ(signing.publicKey->publicExponent, exponent);
    WC::Bytes signature = WC::sign(pkcs1, *signing.privateKey, text("message"));
    EXPECT_EQ(signature.size(), 256u);
    EXPECT_TRUE(WC::verify(pkcs1, *signing.publicKey, signature, text("message")));
    EXPECT_FALSE(WC::verify(pkcs1, *signing.publicKey, signature, text("other")));

    // The key pair through spki, pkcs8 and jwk
    const WC::Bytes spki = WC::exportKey(WC::KeyFormat::Spki, *signing.publicKey).bytes;
    const WC::Bytes pkcs8 = WC::exportKey(WC::KeyFormat::Pkcs8, *signing.privateKey).bytes;
    WC::KeyPtr pub = WC::importKey(WC::KeyFormat::Spki, spki, WC::Jwk{}, pkcs1, true, WC::UsageVerify);
    WC::KeyPtr priv = WC::importKey(WC::KeyFormat::Pkcs8, pkcs8, WC::Jwk{}, pkcs1, false, WC::UsageSign);
    EXPECT_TRUE(WC::verify(pkcs1, *pub, WC::sign(pkcs1, *priv, text("again")), text("again")));
    const WC::ExportedKey jwk = WC::exportKey(WC::KeyFormat::Jwk, *signing.privateKey);
    ASSERT_TRUE(jwk.isJwk);
    EXPECT_EQ(*jwk.jwk.find("kty"), "RSA");
    EXPECT_EQ(*jwk.jwk.find("alg"), "RS256");
    EXPECT_EQ(*jwk.jwk.find("e"), "AQAB");
    WC::KeyPtr fromJwk = WC::importKey(WC::KeyFormat::Jwk, {}, jwk.jwk, pkcs1, false, WC::UsageSign);
    EXPECT_TRUE(WC::verify(pkcs1, *signing.publicKey, WC::sign(pkcs1, *fromJwk, text("jwk")), text("jwk")));
    // The JWK names its hash: it is no SHA-384 key
    EXPECT_EQ(errorOf([&] {
                  WC::importKey(WC::KeyFormat::Jwk, {}, jwk.jwk, params(WC::Algorithm::RsassaPkcs1, WC::Hash::Sha384),
                                false, WC::UsageSign);
              }),
              "DataError");
    // A raw RSA key does not exist; a private key is no spki
    EXPECT_EQ(errorOf([&] { WC::exportKey(WC::KeyFormat::Raw, *signing.publicKey); }), "NotSupportedError");
    EXPECT_EQ(errorOf([&] { WC::exportKey(WC::KeyFormat::Spki, *signing.privateKey); }), "InvalidAccessError");

    // RSA-PSS
    WC::Params pss = params(WC::Algorithm::RsaPss, WC::Hash::Sha256);
    pss.saltLength = 32;
    const WC::GeneratedKey pssPair = generate(WC::Algorithm::RsaPss, WC::UsageSign | WC::UsageVerify);
    signature = WC::sign(pss, *pssPair.privateKey, text("message"));
    EXPECT_TRUE(WC::verify(pss, *pssPair.publicKey, signature, text("message")));
    EXPECT_FALSE(WC::verify(pss, *pssPair.publicKey, signature, text("other")));
    // A key of one RSA algorithm is not a key of another
    EXPECT_EQ(errorOf([&] { WC::sign(pkcs1, *pssPair.privateKey, text("m")); }), "InvalidAccessError");

    // The JWK algorithm of RSA-PSS names the hash: "PS256", and "PS1" for SHA-1
    const WC::ExportedKey pssJwk = WC::exportKey(WC::KeyFormat::Jwk, *pssPair.publicKey);
    ASSERT_NE(pssJwk.jwk.find("alg"), nullptr);
    EXPECT_EQ(*pssJwk.jwk.find("alg"), "PS256");
    const WC::Params pssSha1 = params(WC::Algorithm::RsaPss, WC::Hash::Sha1);
    EXPECT_EQ(errorOf([&] { WC::importKey(WC::KeyFormat::Jwk, {}, pssJwk.jwk, pssSha1, true, WC::UsageVerify); }),
              "DataError");
    WC::Jwk ps1 = pssJwk.jwk;
    ps1.set("alg", "PS1");
    WC::KeyPtr sha1Key = WC::importKey(WC::KeyFormat::Jwk, {}, ps1, pssSha1, true, WC::UsageVerify);
    EXPECT_EQ(sha1Key->hash, WC::Hash::Sha1);
    const WC::ExportedKey sha1Jwk = WC::exportKey(WC::KeyFormat::Jwk, *sha1Key);
    ASSERT_NE(sha1Jwk.jwk.find("alg"), nullptr);
    EXPECT_EQ(*sha1Jwk.jwk.find("alg"), "PS1");

    // RSA-OAEP
    WC::Params oaep = params(WC::Algorithm::RsaOaep, WC::Hash::Sha256);
    oaep.label = text("label");
    const WC::GeneratedKey oaepPair = generate(WC::Algorithm::RsaOaep, WC::UsageEncrypt | WC::UsageDecrypt);
    const WC::Bytes sealed = WC::encrypt(oaep, *oaepPair.publicKey, text("secret"));
    EXPECT_EQ(sealed.size(), 256u);
    EXPECT_EQ(WC::decrypt(oaep, *oaepPair.privateKey, sealed), text("secret"));
    WC::Params otherLabel = oaep;
    otherLabel.label = text("other");
    EXPECT_EQ(errorOf([&] { WC::decrypt(otherLabel, *oaepPair.privateKey, sealed); }), "OperationError");
    EXPECT_EQ(errorOf([&] { WC::encrypt(oaep, *oaepPair.privateKey, text("s")); }), "InvalidAccessError");
    // More than the modulus holds
    EXPECT_EQ(errorOf([&] { WC::encrypt(oaep, *oaepPair.publicKey, WC::Bytes(300, 0)); }), "OperationError");

    // The public exponent must be 3 or 65537; the usages must fit
    WC::Params bad = params(WC::Algorithm::RsaPss, WC::Hash::Sha256);
    bad.modulusLength = 2048;
    bad.publicExponent = fromHex("05");
    EXPECT_EQ(errorOf([&] { WC::generateKey(bad, true, WC::UsageSign); }), "OperationError");
    bad.publicExponent = exponent;
    EXPECT_EQ(errorOf([&] { WC::generateKey(bad, true, WC::UsageEncrypt); }), "SyntaxError");
    EXPECT_EQ(errorOf([&] { WC::generateKey(bad, true, WC::UsageVerify); }), "SyntaxError");
}

TEST(WebCryptoKeys, UsagesAndExtractabilityAreEnforced) {
    WC::Params gcm = params(WC::Algorithm::AesGcm);
    gcm.iv = WC::Bytes(12, 7);
    // Not extractable: no format gives the bytes
    WC::KeyPtr locked = rawKey(gcm, WC::Bytes(32, 1), WC::UsageEncrypt);
    EXPECT_EQ(errorOf([&] { WC::exportKey(WC::KeyFormat::Raw, *locked); }), "InvalidAccessError");
    EXPECT_EQ(errorOf([&] { WC::exportKey(WC::KeyFormat::Jwk, *locked); }), "InvalidAccessError");
    // Encrypt only: it does not decrypt, and it wraps nothing
    const WC::Bytes sealed = WC::encrypt(gcm, *locked, text("x"));
    EXPECT_EQ(errorOf([&] { WC::decrypt(gcm, *locked, sealed); }), "InvalidAccessError");
    EXPECT_EQ(errorOf([&] { WC::wrapBytes(gcm, *locked, text("0123456789abcdef")); }), "InvalidAccessError");
    // A key of another algorithm
    WC::Params cbc = params(WC::Algorithm::AesCbc);
    cbc.iv = WC::Bytes(16, 0);
    EXPECT_EQ(errorOf([&] { WC::encrypt(cbc, *locked, text("x")); }), "InvalidAccessError");
    // Usages the algorithm does not have, and none at all
    EXPECT_EQ(errorOf([&] { rawKey(gcm, WC::Bytes(16, 1), WC::UsageSign); }), "SyntaxError");
    EXPECT_EQ(errorOf([&] { rawKey(gcm, WC::Bytes(16, 1), 0); }), "SyntaxError");
    EXPECT_EQ(errorOf([&] { rawKey(gcm, WC::Bytes(5, 1), WC::UsageEncrypt); }), "DataError");
    WC::Params generate = gcm;
    generate.length = 128;
    EXPECT_EQ(errorOf([&] { WC::generateKey(generate, true, 0); }), "SyntaxError");
    generate.length = 100;
    EXPECT_EQ(errorOf([&] { WC::generateKey(generate, true, WC::UsageEncrypt); }), "OperationError");

    // Key derivation keys are never extractable and never exported
    const WC::Params hkdf = params(WC::Algorithm::Hkdf);
    EXPECT_EQ(errorOf([&] { rawKey(hkdf, text("secret"), WC::UsageDeriveBits, true); }), "SyntaxError");
    WC::KeyPtr base = rawKey(hkdf, text("secret"), WC::UsageDeriveKey);
    EXPECT_EQ(errorOf([&] { WC::exportKey(WC::KeyFormat::Raw, *base); }), "NotSupportedError");
    // deriveKey alone does not allow deriveBits
    WC::Params derive = params(WC::Algorithm::Hkdf, WC::Hash::Sha256);
    EXPECT_EQ(errorOf([&] { WC::deriveBits(derive, *base, 128); }), "InvalidAccessError");
    WC::Params hmac = params(WC::Algorithm::Hmac, WC::Hash::Sha256);
    WC::KeyPtr derived = WC::deriveKey(derive, *base, hmac, true, WC::UsageSign);
    EXPECT_EQ(derived->length, 512u);   // the block size of SHA-256
    EXPECT_EQ(WC::exportKey(WC::KeyFormat::Raw, *derived).bytes.size(), 64u);

    // HMAC: an empty key, and a length that does not fit the data
    EXPECT_EQ(errorOf([&] { rawKey(hmac, {}, WC::UsageSign); }), "DataError");
    hmac.length = 8;
    EXPECT_EQ(errorOf([&] { rawKey(hmac, WC::Bytes(4, 1), WC::UsageSign); }), "DataError");
}

TEST(WebCryptoKeys, WrapKeyAndUnwrapKey) {
    WC::Params gcm = params(WC::Algorithm::AesGcm);
    gcm.iv = WC::Bytes(12, 3);
    WC::KeyPtr wrapper = rawKey(gcm, WC::Bytes(32, 9), WC::UsageWrapKey | WC::UsageUnwrapKey);
    const WC::Params hmac = params(WC::Algorithm::Hmac, WC::Hash::Sha256);
    WC::KeyPtr secret = rawKey(hmac, text("a secret hmac key"), WC::UsageSign | WC::UsageVerify, true);
    const WC::Bytes mac = WC::sign(hmac, *secret, text("data"));

    for (WC::KeyFormat format : {WC::KeyFormat::Raw, WC::KeyFormat::Jwk}) {
        const WC::Bytes wrapped = WC::wrapKey(format, *secret, gcm, *wrapper);
        WC::KeyPtr back = WC::unwrapKey(format, wrapped, gcm, *wrapper, hmac, false, WC::UsageSign);
        EXPECT_FALSE(back->extractable);
        EXPECT_EQ(WC::sign(hmac, *back, text("data")), mac);
        WC::Bytes damaged = wrapped;
        damaged.back() ^= 1;
        EXPECT_EQ(errorOf([&] { WC::unwrapKey(format, damaged, gcm, *wrapper, hmac, false, WC::UsageSign); }),
                  "OperationError");
    }
    // A key that is not extractable is not wrapped; a key without wrapKey wraps nothing
    WC::KeyPtr locked = rawKey(hmac, text("k"), WC::UsageSign, false);
    EXPECT_EQ(errorOf([&] { WC::wrapKey(WC::KeyFormat::Raw, *locked, gcm, *wrapper); }), "InvalidAccessError");
    WC::KeyPtr encryptOnly = rawKey(gcm, WC::Bytes(32, 9), WC::UsageEncrypt);
    EXPECT_EQ(errorOf([&] { WC::wrapKey(WC::KeyFormat::Raw, *secret, gcm, *encryptOnly); }), "InvalidAccessError");

    // AES-KW around an AES key
    const WC::Params kw = params(WC::Algorithm::AesKw);
    WC::KeyPtr kek = rawKey(kw, WC::Bytes(16, 5), WC::UsageWrapKey | WC::UsageUnwrapKey);
    WC::KeyPtr aes = rawKey(gcm, fromHex("00112233445566778899aabbccddeeff"), WC::UsageEncrypt, true);
    const WC::Bytes wrapped = WC::wrapKey(WC::KeyFormat::Raw, *aes, kw, *kek);
    EXPECT_EQ(wrapped.size(), 24u);
    WC::KeyPtr back = WC::unwrapKey(WC::KeyFormat::Raw, wrapped, kw, *kek, gcm, true, WC::UsageEncrypt);
    EXPECT_EQ(toHex(WC::exportKey(WC::KeyFormat::Raw, *back).bytes), "00112233445566778899aabbccddeeff");
}

TEST(WebCryptoKeys, JsonWebKeys) {
    // RFC 7515 appendix C: base64url without padding
    EXPECT_EQ(WC::base64UrlEncode(fromHex("03ecffe0c1")), "A-z_4ME");
    WC::Bytes decoded;
    EXPECT_TRUE(WC::base64UrlDecode("A-z_4ME", decoded));
    EXPECT_EQ(toHex(decoded), "03ecffe0c1");
    EXPECT_FALSE(WC::base64UrlDecode("A+z/4ME", decoded));
    EXPECT_FALSE(WC::base64UrlDecode("A-z_4ME=", decoded));
    EXPECT_FALSE(WC::base64UrlDecode("A", decoded));

    WC::Jwk jwk;
    ASSERT_TRUE(WC::jwkFromJson(
        " { \"kty\" : \"oct\", \"k\":\"AQID\", \"alg\":\"A\\u0031\", \"key_ops\":[\"sign\",\"verify\"],"
        " \"ext\":false, \"other\":{\"a\":[1,2,{\"b\":null}],\"c\":-1.5e3}, \"n\":\"x\\\"y\" } ",
        jwk));
    EXPECT_EQ(*jwk.find("kty"), "oct");
    EXPECT_EQ(*jwk.find("k"), "AQID");
    EXPECT_EQ(*jwk.find("alg"), "A1");
    EXPECT_EQ(*jwk.find("n"), "x\"y");
    ASSERT_TRUE(jwk.keyOps.has_value());
    EXPECT_EQ(jwk.keyOps->size(), 2u);
    ASSERT_TRUE(jwk.ext.has_value());
    EXPECT_FALSE(*jwk.ext);
    EXPECT_FALSE(jwk.hasOth);
    EXPECT_EQ(jwk.find("other"), nullptr);
    EXPECT_TRUE(WC::jwkFromJson("{}", jwk));
    EXPECT_TRUE(WC::jwkFromJson("{\"oth\":[]}", jwk));
    EXPECT_TRUE(jwk.hasOth);
    for (const char* bad : {"", "[]", "\"kty\"", "{\"kty\":1}", "{\"kty\":\"oct\"", "{\"kty\":\"oct\",}",
                            "{\"kty\":\"oct\"} x", "{\"key_ops\":[1]}", "{\"ext\":1}", "{\"k\":\"a\nb\"}"}) {
        EXPECT_FALSE(WC::jwkFromJson(bad, jwk)) << bad;
    }

    // An HMAC key as a JWK, and what its members must agree with
    const WC::Params hmac = params(WC::Algorithm::Hmac, WC::Hash::Sha256);
    WC::KeyPtr key = rawKey(hmac, text("Jefe"), WC::UsageSign | WC::UsageVerify, true);
    const WC::ExportedKey exported = WC::exportKey(WC::KeyFormat::Jwk, *key);
    ASSERT_TRUE(exported.isJwk);
    EXPECT_EQ(WC::jwkToJson(exported.jwk),
              "{\"kty\":\"oct\",\"k\":\"SmVmZQ\",\"alg\":\"HS256\",\"key_ops\":[\"sign\",\"verify\"],\"ext\":true}");
    WC::Jwk copy = exported.jwk;
    WC::KeyPtr again = WC::importKey(WC::KeyFormat::Jwk, {}, copy, hmac, true, WC::UsageSign);
    EXPECT_EQ(toHex(WC::sign(hmac, *again, text("what do ya want for nothing?"))),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    copy.set("alg", "HS512");
    EXPECT_EQ(errorOf([&] { WC::importKey(WC::KeyFormat::Jwk, {}, copy, hmac, true, WC::UsageSign); }), "DataError");
    copy = exported.jwk;
    copy.keyOps = std::vector<std::string>{"verify"};
    EXPECT_EQ(errorOf([&] { WC::importKey(WC::KeyFormat::Jwk, {}, copy, hmac, true, WC::UsageSign); }), "DataError");
    copy = exported.jwk;
    copy.ext = false;
    EXPECT_EQ(errorOf([&] { WC::importKey(WC::KeyFormat::Jwk, {}, copy, hmac, true, WC::UsageSign); }), "DataError");
    EXPECT_EQ(WC::importKey(WC::KeyFormat::Jwk, {}, copy, hmac, false, WC::UsageSign)->extractable, false);
    copy = exported.jwk;
    copy.set("kty", "RSA");
    EXPECT_EQ(errorOf([&] { WC::importKey(WC::KeyFormat::Jwk, {}, copy, hmac, true, WC::UsageSign); }), "DataError");
}

TEST(WebCryptoKeys, Names) {
    EXPECT_EQ(WC::algorithmByName("aes-gcm"), WC::Algorithm::AesGcm);
    EXPECT_EQ(WC::algorithmByName("rsassa-pkcs1-V1_5"), WC::Algorithm::RsassaPkcs1);
    EXPECT_EQ(WC::algorithmByName("ED25519"), WC::Algorithm::Ed25519);
    EXPECT_EQ(WC::algorithmByName("AES"), WC::Algorithm::None);
    EXPECT_STREQ(WC::algorithmName(WC::Algorithm::RsassaPkcs1), "RSASSA-PKCS1-v1_5");
    EXPECT_EQ(WC::curveByName("P-256"), WC::Curve::P256);
    EXPECT_EQ(WC::curveByName("p-256"), WC::Curve::None);
    EXPECT_EQ(WC::usageByName("deriveBits"), static_cast<uint32_t>(WC::UsageDeriveBits));
    EXPECT_EQ(WC::usageByName("derivebits"), 0u);
    const std::vector<std::string> names = WC::usageNames(WC::UsageVerify | WC::UsageEncrypt | WC::UsageUnwrapKey);
    ASSERT_EQ(names.size(), 3u);
    EXPECT_EQ(names[0], "encrypt");
    EXPECT_EQ(names[1], "verify");
    EXPECT_EQ(names[2], "unwrapKey");
}

// ---------------------------------------------------------------------------
// From script
// ---------------------------------------------------------------------------

const char* const kPrelude = R"JS(
    function hex(b) {
        var v = new Uint8Array(b), s = '';
        for (var i = 0; i < v.length; i++) s += (v[i] < 16 ? '0' : '') + v[i].toString(16);
        return s;
    }
    function bytes(h) {
        var v = new Uint8Array(h.length / 2);
        for (var i = 0; i < v.length; i++) v[i] = parseInt(h.substr(2 * i, 2), 16);
        return v;
    }
    function ascii(s) {
        var v = new Uint8Array(s.length);
        for (var i = 0; i < s.length; i++) v[i] = s.charCodeAt(i);
        return v;
    }
    var results = {};
    // Settles `promise` into results[name]: 'ok:<value>' or the error's name
    function settle(name, promise) {
        results[name] = 'pending';
        promise.then(function (v) { results[name] = 'ok:' + v; },
                     function (e) { results[name] = e && e.name ? e.name : 'rejected:' + e; });
    }
    'ready')JS";

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    std::map<std::string, std::string> files;   // path -> worker script body

    explicit Page(const std::string& url = "https://example.test/app/index.html") {
        HTMLParser parser;
        doc = parser.parse("<html><head></head><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->initialize(doc.get());
        script->setPageUrl(url);
        const std::string origin = url.substr(0, url.find('/', url.find("//") + 2));
        script->setScriptFetcher([this, origin](const std::string& target, ScriptFetchDone done) {
            ScriptFetchResult result;
            auto file = target.compare(0, origin.size(), origin) == 0 ? files.find(target.substr(origin.size())) : files.end();
            result.ok = file != files.end();
            if (result.ok) result.body = file->second;
            else result.error = "HTTP 404";
            done(std::move(result));
        });
        EXPECT_EQ(eval(kPrelude), "ready");
    }

    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }

    bool is(const std::string& condition) {
        ScriptResult r = script->evaluate(condition, "cond.js");
        return r.success && r.value == "true";
    }

    /// Runs the event loop until results[name] is settled, and returns it
    std::string result(const std::string& name, int timeoutMs = 5000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        const std::string settled = "results['" + name + "'] !== undefined && results['" + name + "'] !== 'pending'";
        while (std::chrono::steady_clock::now() < end) {
            script->processTimers();
            if (is(settled)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return eval("String(results['" + name + "'])");
    }
};

TEST(WebCryptoScript, Interfaces) {
    Page page;
    EXPECT_EQ(page.eval(R"JS(
        [typeof crypto.subtle, typeof SubtleCrypto, typeof CryptoKey, crypto.subtle instanceof SubtleCrypto,
         crypto.subtle === crypto.subtle, Object.prototype.toString.call(crypto.subtle),
         typeof crypto.getRandomValues, typeof crypto.randomUUID, typeof __zepraWebCrypto].join())JS"),
              "object,function,function,true,true,[object SubtleCrypto],function,function,undefined");
    EXPECT_EQ(page.eval(R"JS(
        ['digest', 'generateKey', 'importKey', 'exportKey', 'sign', 'verify', 'encrypt', 'decrypt', 'deriveBits',
         'deriveKey', 'wrapKey', 'unwrapKey'].filter(function (m) {
            return typeof crypto.subtle[m] === 'function' && crypto.subtle[m] === SubtleCrypto.prototype[m]; }).length)JS"),
              "12");
    EXPECT_EQ(page.eval("var e1 = ''; try { new SubtleCrypto(); } catch (e) { e1 = e.name; } e1"), "TypeError");
    EXPECT_EQ(page.eval("var e2 = ''; try { new CryptoKey(); } catch (e) { e2 = e.name; } e2"), "TypeError");
    EXPECT_EQ(page.eval("var e3 = ''; try { CryptoKey.prototype.type; } catch (e) { e3 = e.name; } e3"), "TypeError");
    // Every method answers with a promise, also when the call is wrong
    EXPECT_EQ(page.eval("crypto.subtle.digest() instanceof Promise"), "true");
    page.eval("settle('few', crypto.subtle.digest('SHA-256'))");
    EXPECT_EQ(page.result("few"), "TypeError");
    page.eval("settle('receiver', crypto.subtle.digest.call({}, 'SHA-256', ascii('abc')))");
    EXPECT_EQ(page.result("receiver"), "TypeError");
}

TEST(WebCryptoScript, OnlyInSecureContexts) {
    Page plain("http://example.test/index.html");
    EXPECT_EQ(plain.eval("typeof crypto.subtle + ',' + typeof crypto.getRandomValues"), "undefined,function");
    Page local("http://localhost:8080/index.html");
    EXPECT_EQ(local.eval("typeof crypto.subtle"), "object");
    Page file("file:///home/user/page.html");
    EXPECT_EQ(file.eval("typeof crypto.subtle"), "object");
}

TEST(WebCryptoScript, Digest) {
    Page page;
    page.eval(R"JS(
        settle('sha256', crypto.subtle.digest('SHA-256', ascii('abc')).then(function (b) {
            return (b instanceof ArrayBuffer) + ':' + hex(b); }));
        settle('sha1', crypto.subtle.digest({ name: 'sha-1' }, ascii('abc').buffer).then(hex));
        settle('view', crypto.subtle.digest('SHA-256', new DataView(ascii('xabcx').buffer, 1, 3)).then(hex));
        settle('unknown', crypto.subtle.digest('MD5', ascii('abc')));
        settle('notHash', crypto.subtle.digest('AES-GCM', ascii('abc')));
        settle('noData', crypto.subtle.digest('SHA-256', 'abc'));
        settle('noName', crypto.subtle.digest({}, ascii('abc')));
        settle('number', crypto.subtle.digest(5, ascii('abc')));
        // The data is copied during the call: a later change is not seen
        var changing = ascii('abc');
        settle('copied', crypto.subtle.digest('SHA-256', changing).then(hex));
        changing[0] = 0;)JS");
    EXPECT_EQ(page.result("sha256"), "ok:true:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(page.result("sha1"), "ok:a9993e364706816aba3e25717850c26c9cd0d89d");
    EXPECT_EQ(page.result("view"), "ok:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(page.result("unknown"), "NotSupportedError");
    EXPECT_EQ(page.result("notHash"), "NotSupportedError");
    EXPECT_EQ(page.result("noData"), "TypeError");
    EXPECT_EQ(page.result("noName"), "TypeError");
    EXPECT_EQ(page.result("number"), "TypeError");
    EXPECT_EQ(page.result("copied"), "ok:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(WebCryptoScript, WhatThePagePutsOnObjectPrototypeIsNotRead) {
    Page page;
    // None of these is a member of the dictionaries the calls below pass
    page.eval(R"JS(
        var names = ['public', 'iv', 'hash', 'salt', 'error', 'job', 'jwk'];
        Object.prototype.public = {};
        Object.prototype.iv = 'not a buffer';
        Object.prototype.hash = 'no such hash';
        Object.prototype.salt = 5;
        Object.prototype.error = 'SyntaxError';
        Object.prototype.job = 7;
        Object.prototype.jwk = {};
        try {
            settle('digest', crypto.subtle.digest('SHA-256', ascii('abc')).then(hex));
            settle('generate', crypto.subtle.generateKey({ name: 'AES-CBC', length: 128 }, true, ['encrypt'])
                .then(function (k) { return k.algorithm.name + ':' + k.algorithm.length; }));
        } finally {
            for (var i = 0; i < names.length; i++) delete Object.prototype[names[i]];
        })JS");
    EXPECT_EQ(page.result("digest"), "ok:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(page.result("generate"), "ok:AES-CBC:128");
}

TEST(WebCryptoScript, HmacKeyAndItsAttributes) {
    Page page;
    page.eval(R"JS(
        var hmacKey;
        settle('import', crypto.subtle.importKey('raw', ascii('Jefe'), { name: 'HMAC', hash: 'SHA-256' }, false,
                                                 ['verify', 'sign', 'sign']).then(function (k) {
            hmacKey = k;
            return [k instanceof CryptoKey, Object.prototype.toString.call(k), k.type, k.extractable, k.algorithm.name,
                    k.algorithm.hash.name, k.algorithm.length, k.usages.join('+'), k.algorithm === k.algorithm,
                    k.usages === k.usages, Object.keys(k).length].join();
        }));)JS");
    EXPECT_EQ(page.result("import"), "ok:true,[object CryptoKey],secret,false,HMAC,SHA-256,32,sign+verify,true,true,0");
    page.eval(R"JS(
        var mac;
        settle('sign', crypto.subtle.sign('HMAC', hmacKey, ascii('what do ya want for nothing?')).then(function (b) {
            mac = b;
            return hex(b);
        }));)JS");
    EXPECT_EQ(page.result("sign"), "ok:5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    page.eval(R"JS(
        settle('verify', crypto.subtle.verify({ name: 'hmac' }, hmacKey, mac, ascii('what do ya want for nothing?')));
        settle('verifyOther', crypto.subtle.verify('HMAC', hmacKey, mac, ascii('something else')));
        settle('export', crypto.subtle.exportKey('raw', hmacKey));
        settle('wrongAlgorithm', crypto.subtle.sign({ name: 'ECDSA', hash: 'SHA-256' }, hmacKey, ascii('x')));
        settle('notAKey', crypto.subtle.sign('HMAC', { type: 'secret' }, ascii('x')));
        settle('badFormat', crypto.subtle.exportKey('der', hmacKey));
        settle('badUsage', crypto.subtle.importKey('raw', ascii('k'), { name: 'HMAC', hash: 'SHA-256' }, false, ['mac']));
        settle('wrongUsage', crypto.subtle.importKey('raw', ascii('k'), { name: 'HMAC', hash: 'SHA-256' }, false, ['encrypt']));
        settle('noUsage', crypto.subtle.importKey('raw', ascii('k'), { name: 'HMAC', hash: 'SHA-256' }, false, []));
        settle('noHash', crypto.subtle.importKey('raw', ascii('k'), 'HMAC', false, ['sign']));
        settle('jwkAsRaw', crypto.subtle.importKey('raw', { kty: 'oct', k: 'SmVmZQ' }, { name: 'HMAC', hash: 'SHA-256' }, false, ['sign']));
        settle('jwk', crypto.subtle.importKey('jwk', { kty: 'oct', k: 'SmVmZQ', alg: 'HS256' }, { name: 'HMAC', hash: 'SHA-256' }, true, ['sign'])
            .then(function (k) { return crypto.subtle.exportKey('jwk', k); })
            .then(function (j) { return [j.kty, j.k, j.alg, j.ext, j.key_ops.join('+'), Array.isArray(j.key_ops)].join(); }));)JS");
    EXPECT_EQ(page.result("verify"), "ok:true");
    EXPECT_EQ(page.result("verifyOther"), "ok:false");
    EXPECT_EQ(page.result("export"), "InvalidAccessError");
    EXPECT_EQ(page.result("wrongAlgorithm"), "InvalidAccessError");
    EXPECT_EQ(page.result("notAKey"), "TypeError");
    EXPECT_EQ(page.result("badFormat"), "TypeError");
    EXPECT_EQ(page.result("badUsage"), "TypeError");
    EXPECT_EQ(page.result("wrongUsage"), "SyntaxError");
    EXPECT_EQ(page.result("noUsage"), "SyntaxError");
    EXPECT_EQ(page.result("noHash"), "TypeError");
    EXPECT_EQ(page.result("jwkAsRaw"), "TypeError");
    EXPECT_EQ(page.result("jwk"), "ok:oct,SmVmZQ,HS256,true,sign,true");
}

TEST(WebCryptoScript, AesGcmEncryptsAndDecrypts) {
    Page page;
    page.eval(R"JS(
        var zeros = new Uint8Array(16), iv = new Uint8Array(12), gcmKey, sealed;
        settle('encrypt', crypto.subtle.importKey('raw', zeros, 'AES-GCM', true, ['encrypt', 'decrypt']).then(function (k) {
            gcmKey = k;
            return crypto.subtle.encrypt({ name: 'AES-GCM', iv: iv }, k, zeros);
        }).then(function (b) { sealed = b; return gcmKey.algorithm.length + ':' + hex(b); }));)JS");
    EXPECT_EQ(page.result("encrypt"), "ok:128:0388dace60b6a392f328c2b971b2fe78ab6e47d42cec13bdf53a67b21257bddf");
    page.eval(R"JS(
        settle('decrypt', crypto.subtle.decrypt({ name: 'AES-GCM', iv: iv, tagLength: 128 }, gcmKey, sealed).then(hex));
        var damaged = new Uint8Array(sealed.slice(0));
        damaged[0] ^= 1;
        settle('damaged', crypto.subtle.decrypt({ name: 'AES-GCM', iv: iv }, gcmKey, damaged));
        settle('noIv', crypto.subtle.encrypt({ name: 'AES-GCM' }, gcmKey, zeros));
        settle('ivNotBuffer', crypto.subtle.encrypt({ name: 'AES-GCM', iv: 'abc' }, gcmKey, zeros));
        settle('tagRange', crypto.subtle.encrypt({ name: 'AES-GCM', iv: iv, tagLength: 300 }, gcmKey, zeros));
        settle('tagValue', crypto.subtle.encrypt({ name: 'AES-GCM', iv: iv, tagLength: 100 }, gcmKey, zeros));
        settle('signWithIt', crypto.subtle.sign('HMAC', gcmKey, zeros));
        settle('raw', crypto.subtle.exportKey('raw', gcmKey).then(hex));
        settle('generate', crypto.subtle.generateKey({ name: 'AES-GCM', length: 256 }, false, ['encrypt']).then(function (k) {
            return [k.type, k.extractable, k.algorithm.name, k.algorithm.length, k.usages.join('+')].join(); }));
        settle('generateLength', crypto.subtle.generateKey({ name: 'AES-GCM', length: 100 }, false, ['encrypt']));
        settle('generateNoUsage', crypto.subtle.generateKey({ name: 'AES-GCM', length: 128 }, false, []));
        settle('generateNoLength', crypto.subtle.generateKey('AES-GCM', false, ['encrypt']));)JS");
    EXPECT_EQ(page.result("decrypt"), "ok:00000000000000000000000000000000");
    EXPECT_EQ(page.result("damaged"), "OperationError");
    EXPECT_EQ(page.result("noIv"), "TypeError");
    EXPECT_EQ(page.result("ivNotBuffer"), "TypeError");
    EXPECT_EQ(page.result("tagRange"), "TypeError");
    EXPECT_EQ(page.result("tagValue"), "OperationError");
    EXPECT_EQ(page.result("signWithIt"), "InvalidAccessError");
    EXPECT_EQ(page.result("raw"), "ok:00000000000000000000000000000000");
    EXPECT_EQ(page.result("generate"), "ok:secret,false,AES-GCM,256,encrypt");
    EXPECT_EQ(page.result("generateLength"), "OperationError");
    EXPECT_EQ(page.result("generateNoUsage"), "SyntaxError");
    EXPECT_EQ(page.result("generateNoLength"), "TypeError");
}

TEST(WebCryptoScript, Pbkdf2RunsOffThreadAndSettlesLater) {
    Page page;
    page.eval(R"JS(
        var params = { name: 'PBKDF2', hash: 'SHA-1', salt: ascii('salt'), iterations: 4096 };
        var afterCall = '';
        settle('bits', crypto.subtle.importKey('raw', ascii('password'), 'PBKDF2', false, ['deriveBits', 'deriveKey'])
            .then(function (k) {
                var p = crypto.subtle.deriveBits(params, k, 160);
                afterCall = String(results.bits);
                return p;
            }).then(hex));
        settle('extractable', crypto.subtle.importKey('raw', ascii('password'), 'PBKDF2', true, ['deriveBits']));
        settle('key', crypto.subtle.importKey('raw', ascii('password'), 'PBKDF2', false, ['deriveKey']).then(function (k) {
            return crypto.subtle.deriveKey(params, k, { name: 'AES-CBC', length: 128 }, true, ['encrypt']);
        }).then(function (k) {
            return crypto.subtle.exportKey('raw', k).then(function (b) { return k.algorithm.name + ':' + hex(b); });
        }));
        settle('noIterations', crypto.subtle.importKey('raw', ascii('password'), 'PBKDF2', false, ['deriveBits'])
            .then(function (k) { return crypto.subtle.deriveBits({ name: 'PBKDF2', hash: 'SHA-1', salt: ascii('salt') }, k, 160); }));
        settle('nullLength', crypto.subtle.importKey('raw', ascii('password'), 'PBKDF2', false, ['deriveBits'])
            .then(function (k) { return crypto.subtle.deriveBits(params, k, null); }));)JS");
    // RFC 6070, 4096 iterations; the AES key is its first 16 bytes
    EXPECT_EQ(page.result("bits", 20000), "ok:4b007901b765489abead49d926f721d065a429c1");
    EXPECT_EQ(page.eval("afterCall"), "pending");
    EXPECT_EQ(page.result("extractable"), "SyntaxError");
    EXPECT_EQ(page.result("key", 20000), "ok:AES-CBC:4b007901b765489abead49d926f721d0");
    EXPECT_EQ(page.result("noIterations"), "TypeError");
    EXPECT_EQ(page.result("nullLength", 20000), "OperationError");
}

TEST(WebCryptoScript, HkdfVector) {
    Page page;
    page.eval(R"JS(
        var ikm = new Uint8Array(22);
        for (var i = 0; i < ikm.length; i++) ikm[i] = 0x0b;
        settle('hkdf', crypto.subtle.importKey('raw', ikm, 'HKDF', false, ['deriveBits']).then(function (k) {
            return crypto.subtle.deriveBits({ name: 'HKDF', hash: 'SHA-256', salt: bytes('000102030405060708090a0b0c'),
                                              info: bytes('f0f1f2f3f4f5f6f7f8f9') }, k, 336);
        }).then(hex));)JS");
    EXPECT_EQ(page.result("hkdf"),
              "ok:3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865");
}

TEST(WebCryptoScript, RsaKeyPairIsGeneratedOffThread) {
    Page page;
    page.eval(R"JS(
        var rsa = { name: 'RSASSA-PKCS1-v1_5', modulusLength: 2048, publicExponent: new Uint8Array([1, 0, 1]), hash: 'SHA-256' };
        var pair;
        settle('pair', crypto.subtle.generateKey(rsa, false, ['sign', 'verify']).then(function (p) {
            pair = p;
            var e = p.publicKey.algorithm.publicExponent;
            return [p.publicKey.type, p.publicKey.extractable, p.publicKey.usages.join('+'), p.privateKey.type,
                    p.privateKey.extractable, p.privateKey.usages.join('+'), p.publicKey.algorithm.modulusLength,
                    e instanceof Uint8Array, hex(e), p.publicKey.algorithm.hash.name, Object.keys(p).join('+')].join();
        }));
        settle('badExponent', crypto.subtle.generateKey({ name: 'RSA-PSS', modulusLength: 2048,
            publicExponent: new Uint8Array([5]), hash: 'SHA-256' }, false, ['sign']));
        settle('noPrivateUsage', crypto.subtle.generateKey(rsa, false, ['verify']));)JS");
    EXPECT_EQ(page.result("pair", 60000),
              "ok:public,true,verify,private,false,sign,2048,true,010001,SHA-256,publicKey+privateKey");
    EXPECT_EQ(page.result("badExponent", 60000), "OperationError");
    EXPECT_EQ(page.result("noPrivateUsage", 60000), "SyntaxError");
    page.eval(R"JS(
        settle('roundTrip', crypto.subtle.sign('RSASSA-PKCS1-v1_5', pair.privateKey, ascii('message')).then(function (s) {
            return crypto.subtle.verify('RSASSA-PKCS1-v1_5', pair.publicKey, s, ascii('message')).then(function (ok) {
                return s.byteLength + ':' + ok; });
        }));
        settle('privateStaysInside', crypto.subtle.exportKey('pkcs8', pair.privateKey));
        settle('publicLeaves', crypto.subtle.exportKey('spki', pair.publicKey).then(function (b) {
            return crypto.subtle.importKey('spki', b, { name: 'RSASSA-PKCS1-v1_5', hash: 'SHA-256' }, true, ['verify']);
        }).then(function (k) { return k.type + ':' + k.algorithm.modulusLength; }));)JS");
    EXPECT_EQ(page.result("roundTrip"), "ok:256:true");
    EXPECT_EQ(page.result("privateStaysInside"), "InvalidAccessError");
    EXPECT_EQ(page.result("publicLeaves"), "ok:public:2048");
}

TEST(WebCryptoScript, EcdhDeriveKeyAndWrapKey) {
    Page page;
    page.eval(R"JS(
        var ec = { name: 'ECDH', namedCurve: 'P-256' };
        var aes = { name: 'AES-GCM', length: 256 };
        var iv = new Uint8Array(12);
        settle('agree', Promise.all([crypto.subtle.generateKey(ec, false, ['deriveKey']),
                                     crypto.subtle.generateKey(ec, false, ['deriveKey'])]).then(function (pairs) {
            return Promise.all([
                crypto.subtle.deriveKey({ name: 'ECDH', public: pairs[1].publicKey }, pairs[0].privateKey, aes, false, ['encrypt']),
                crypto.subtle.deriveKey({ name: 'ECDH', public: pairs[0].publicKey }, pairs[1].privateKey, aes, false, ['decrypt'])]);
        }).then(function (keys) {
            return crypto.subtle.encrypt({ name: 'AES-GCM', iv: iv }, keys[0], ascii('hello'))
                .then(function (sealed) { return crypto.subtle.decrypt({ name: 'AES-GCM', iv: iv }, keys[1], sealed); });
        }).then(hex));
        settle('noPublic', crypto.subtle.generateKey(ec, false, ['deriveBits']).then(function (p) {
            return crypto.subtle.deriveBits({ name: 'ECDH' }, p.privateKey, 256); }));
        settle('publicNotKey', crypto.subtle.generateKey(ec, false, ['deriveBits']).then(function (p) {
            return crypto.subtle.deriveBits({ name: 'ECDH', public: {} }, p.privateKey, 256); }));
        settle('badCurve', crypto.subtle.generateKey({ name: 'ECDH', namedCurve: 'P-123' }, false, ['deriveBits']));
        settle('ecdsa', crypto.subtle.generateKey({ name: 'ECDSA', namedCurve: 'P-384' }, true, ['sign', 'verify']).then(function (p) {
            return crypto.subtle.sign({ name: 'ECDSA', hash: 'SHA-384' }, p.privateKey, ascii('m')).then(function (s) {
                return crypto.subtle.verify({ name: 'ECDSA', hash: 'SHA-384' }, p.publicKey, s, ascii('m')).then(function (ok) {
                    return p.publicKey.algorithm.namedCurve + ':' + s.byteLength + ':' + ok; });
            });
        }));
        // RFC 3394: the wrapped key is the vector's; unwrapped, it is not extractable but works
        settle('wrap', Promise.all([
            crypto.subtle.importKey('raw', bytes('000102030405060708090a0b0c0d0e0f'), 'AES-KW', false, ['wrapKey', 'unwrapKey']),
            crypto.subtle.importKey('raw', bytes('00112233445566778899aabbccddeeff'), 'AES-CBC', true, ['encrypt'])]).then(function (k) {
            return crypto.subtle.wrapKey('raw', k[1], k[0], 'AES-KW').then(function (wrapped) {
                return crypto.subtle.unwrapKey('raw', wrapped, k[0], 'AES-KW', 'AES-CBC', false, ['encrypt']).then(function (back) {
                    return hex(wrapped) + ':' + back.extractable + ':' + back.algorithm.length; });
            });
        }));)JS");
    EXPECT_EQ(page.result("agree"), "ok:68656c6c6f");
    EXPECT_EQ(page.result("noPublic"), "TypeError");
    EXPECT_EQ(page.result("publicNotKey"), "TypeError");
    EXPECT_EQ(page.result("badCurve"), "NotSupportedError");
    EXPECT_EQ(page.result("ecdsa"), "ok:P-384:96:true");
    EXPECT_EQ(page.result("wrap"), "ok:1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5:false:128");
}

TEST(WebCryptoScript, APageThatClosesWithWorkPendingIsHarmless) {
    {
        Page page;
        page.eval(R"JS(
            crypto.subtle.importKey('raw', ascii('password'), 'PBKDF2', false, ['deriveBits']).then(function (k) {
                for (var i = 0; i < 4; i++) {
                    crypto.subtle.deriveBits({ name: 'PBKDF2', hash: 'SHA-512', salt: ascii('salt'), iterations: 200000 }, k, 512);
                }
            }); 1)JS");
        page.script->processTimers();
    }
    // The work threads still serve the next page
    Page next;
    next.eval(R"JS(
        settle('bits', crypto.subtle.importKey('raw', ascii('password'), 'PBKDF2', false, ['deriveBits']).then(function (k) {
            return crypto.subtle.deriveBits({ name: 'PBKDF2', hash: 'SHA-1', salt: ascii('salt'), iterations: 1 }, k, 160);
        }).then(hex));)JS");
    EXPECT_EQ(next.result("bits", 60000), "ok:0c60c80f961f0e71f3a9b524af6012062fe037a6");
}

TEST(WebCryptoScript, InAWorker) {
    Page page;
    page.files["/app/w.js"] =
        "var info = [typeof crypto.subtle, typeof SubtleCrypto, typeof CryptoKey].join();"
        "crypto.subtle.digest('SHA-256', new Uint8Array([97, 98, 99])).then(function (b) {"
        "  var v = new Uint8Array(b), s = '';"
        "  for (var i = 0; i < v.length; i++) s += (v[i] < 16 ? '0' : '') + v[i].toString(16);"
        "  return crypto.subtle.importKey('raw', new Uint8Array([1, 2, 3]), 'PBKDF2', false, ['deriveBits']).then(function (k) {"
        "    return crypto.subtle.deriveBits({ name: 'PBKDF2', hash: 'SHA-256', salt: new Uint8Array(4), iterations: 10 }, k, 64);"
        "  }).then(function (bits) { postMessage(info + ':' + s + ':' + bits.byteLength); });"
        "}, function (e) { postMessage('failed:' + e); });";
    page.eval(R"JS(
        var out = [];
        var w = new Worker('w.js');
        w.onmessage = function (e) { out.push(e.data); };)JS");
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < end && !page.is("out.length === 1")) {
        page.script->processTimers();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_EQ(page.eval("String(out[0])"),
              "object,function,function:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad:8");
}

}  // namespace
