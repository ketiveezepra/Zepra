// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file tls_loopback.hpp
 * @brief The server's side of TLS 1.3 over a loopback_server.hpp connection,
 *        with a certificate for localhost that this program then trusts, and
 *        servers that send records without data for as long as they can
 */

#pragma once

#include "loopback_server.hpp"

#include "ssl_context.hpp"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace LoopbackServer {

/// How long it may take until nothing more fits between a client and a server
/// that reads nothing: the system holds megabytes, which small records fill
/// slowly on a busy machine under the sanitizers
inline constexpr int kFillSeconds = 60;

/// Made and trusted once per program
class TestCertificate {
public:
    static TestCertificate& get() {
        static TestCertificate made;
        return made;
    }
    EVP_PKEY* key = nullptr;
    X509* cert = nullptr;

private:
    TestCertificate() {
        key = EVP_RSA_gen(2048);
        cert = X509_new();
        X509_set_version(cert, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
        X509_gmtime_adj(X509_getm_notAfter(cert), 86400);
        X509_set_pubkey(cert, key);
        X509_NAME* name = X509_NAME_new();   // (the certificate's own is const in newer OpenSSL)
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
        X509_set_subject_name(cert, name);
        X509_set_issuer_name(cert, name);
        X509_NAME_free(name);
        X509V3_CTX about;
        X509V3_set_ctx_nodb(&about);
        X509V3_set_ctx(&about, cert, cert, nullptr, nullptr, 0);
        for (const auto& [id, value] : {std::pair<int, const char*>{NID_subject_alt_name, "DNS:localhost"},
                                        {NID_basic_constraints, "critical,CA:TRUE"}}) {
            X509_EXTENSION* extension = X509V3_EXT_conf_nid(nullptr, &about, id, value);
            X509_add_ext(cert, extension, -1);
            X509_EXTENSION_free(extension);
        }
        X509_sign(cert, key, EVP_sha256());
        BIO* pem = BIO_new(BIO_s_mem());
        PEM_write_bio_X509(pem, cert);
        char* data = nullptr;
        const long size = BIO_get_mem_data(pem, &data);
        Zepra::Networking::getSSLContext().loadCertificateData(std::vector<uint8_t>(data, data + size));
        BIO_free(pem);
    }
};

class TlsPeer {
public:
    explicit TlsPeer(Peer& peer) : peer_(peer) {
        context_ = SSL_CTX_new(TLS_server_method());
        SSL_CTX_set_min_proto_version(context_, TLS1_3_VERSION);
        SSL_CTX_use_certificate(context_, TestCertificate::get().cert);
        SSL_CTX_use_PrivateKey(context_, TestCertificate::get().key);
        ssl_ = SSL_new(context_);
        SSL_set_bio(ssl_, BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem()));   // (the SSL's own from here on)
        SSL_set_accept_state(ssl_);
    }
    ~TlsPeer() {
        SSL_free(ssl_);
        SSL_CTX_free(context_);
    }
    TlsPeer(const TlsPeer&) = delete;
    TlsPeer& operator=(const TlsPeer&) = delete;

    /// The TLS handshake and the head of the request, into peer.head
    bool readHead() {
        while (peer_.head.find("\r\n\r\n") == std::string::npos) {
            char text[4096];
            const int n = SSL_read(ssl_, text, sizeof(text));
            if (n > 0) peer_.head.append(text, static_cast<size_t>(n));
            flush();
            if (n > 0) continue;
            if (SSL_get_error(ssl_, n) != SSL_ERROR_WANT_READ) return false;
            const long long got = socketRecv(peer_.fd(), text, sizeof(text));
            if (got <= 0) return false;
            BIO_write(SSL_get_rbio(ssl_), text, static_cast<int>(got));
        }
        return true;
    }

    void send(const std::string& text) {
        SSL_write(ssl_, text.data(), static_cast<int>(text.size()));
        flush();
    }

    /// Records without data, each of which the client has to answer, until it
    /// leaves or the test gives up. `reads` false: nobody takes the answers.
    void sendKeyUpdates(bool reads) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(kFillSeconds);
        while (std::chrono::steady_clock::now() < end) {
            for (int i = 0; i < 200; ++i) {
                SSL_key_update(ssl_, SSL_KEY_UPDATE_REQUESTED);
                SSL_do_handshake(ssl_);
            }
            if (!flush()) return;
            char dropped[16384];
            while (reads && waitReadable(peer_.fd(), 0) != 0) {
                if (socketRecv(peer_.fd(), dropped, sizeof(dropped)) <= 0) return;
            }
        }
    }

private:
    bool flush() {
        char* data = nullptr;
        const long size = BIO_get_mem_data(SSL_get_wbio(ssl_), &data);
        const bool sent = size <= 0 || peer_.sendRaw(std::string(data, static_cast<size_t>(size)));
        (void)BIO_reset(SSL_get_wbio(ssl_));
        return sent;
    }

    Peer& peer_;
    SSL_CTX* context_ = nullptr;
    SSL* ssl_ = nullptr;
};

} // namespace LoopbackServer
