// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "site_info.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdio>
#include <ctime>
#include <memory>

namespace ZepraBrowser::SiteInfo {

namespace {

std::string nameToString(const X509_NAME* name) {
    if (!name) return "";
    BIO* bio = BIO_new(BIO_s_mem());
    X509_NAME_print_ex(bio, name, 0, XN_FLAG_RFC2253 & ~ASN1_STRFLGS_ESC_MSB);
    char* data = nullptr;
    long n = BIO_get_mem_data(bio, &data);
    std::string out(data ? data : "", n > 0 ? (size_t)n : 0);
    BIO_free(bio);
    return out;
}

std::string nameEntry(const X509_NAME* name, int nid) {
    if (!name) return "";
    int at = X509_NAME_get_index_by_NID(name, nid, -1);
    if (at < 0) return "";
    const ASN1_STRING* s = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(name, at));
    unsigned char* utf8 = nullptr;
    int n = ASN1_STRING_to_UTF8(&utf8, s);
    if (n < 0) return "";
    std::string out((const char*)utf8, (size_t)n);
    OPENSSL_free(utf8);
    return out;
}

std::string timeToDate(const ASN1_TIME* t) {
    struct tm tm{};
    if (!t || ASN1_TIME_to_tm(t, &tm) != 1) return "";
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

Certificate describe(X509* cert) {
    Certificate c;
    const X509_NAME* subject = X509_get_subject_name(cert);
    const X509_NAME* issuer = X509_get_issuer_name(cert);
    c.subject = nameToString(subject);
    c.commonName = nameEntry(subject, NID_commonName);
    c.issuer = nameToString(issuer);
    c.issuerName = nameEntry(issuer, NID_organizationName);
    if (c.issuerName.empty()) c.issuerName = nameEntry(issuer, NID_commonName);
    c.validFrom = timeToDate(X509_get0_notBefore(cert));
    c.validUntil = timeToDate(X509_get0_notAfter(cert));
    int days = 0, secs = 0;
    if (ASN1_TIME_diff(&days, &secs, nullptr, X509_get0_notAfter(cert))) c.daysLeft = days;

    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdLen = 0;
    if (X509_digest(cert, EVP_sha256(), md, &mdLen)) {
        static const char* hex = "0123456789ABCDEF";
        for (unsigned int i = 0; i < mdLen; i++) {
            if (i) c.sha256 += ':';
            c.sha256 += hex[md[i] >> 4];
            c.sha256 += hex[md[i] & 15];
        }
    }
    if (BIGNUM* bn = ASN1_INTEGER_to_BN(X509_get0_serialNumber(cert), nullptr)) {
        if (char* h = BN_bn2hex(bn)) {
            c.serial = h;
            OPENSSL_free(h);
        }
        BN_free(bn);
    }
    if (auto* names = (GENERAL_NAMES*)X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr)) {
        for (int i = 0; i < sk_GENERAL_NAME_num(names); i++) {
            const GENERAL_NAME* g = sk_GENERAL_NAME_value(names, i);
            if (g->type != GEN_DNS) continue;
            const unsigned char* d = ASN1_STRING_get0_data(g->d.dNSName);
            c.altNames.emplace_back((const char*)d, (size_t)ASN1_STRING_length(g->d.dNSName));
        }
        GENERAL_NAMES_free(names);
    }
    if (EVP_PKEY* key = X509_get0_pubkey(cert)) {
        int bits = EVP_PKEY_get_bits(key);
        int id = EVP_PKEY_get_base_id(key);
        std::string type = id == EVP_PKEY_RSA ? "RSA" : id == EVP_PKEY_EC ? "EC" : id == EVP_PKEY_ED25519 ? "Ed25519"
                                                                                                           : "Key";
        c.keyType = type + " " + std::to_string(bits);
    }
    return c;
}

}  // namespace

int portOf(const std::string& url) {
    size_t scheme = url.find("://");
    size_t hostStart = scheme == std::string::npos ? 0 : scheme + 3;
    size_t hostEnd = url.find_first_of("/?#", hostStart);
    std::string hostPort = url.substr(hostStart, hostEnd == std::string::npos ? std::string::npos : hostEnd - hostStart);
    size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos && hostPort.find(']') == std::string::npos) {
        try {
            return std::stoi(hostPort.substr(colon + 1));
        } catch (...) {
        }
    }
    return url.rfind("http://", 0) == 0 ? 80 : 443;
}

Report fetchCertificate(const std::string& host, int port, int timeoutMs) {
    Report report;
    std::unique_ptr<SSL_CTX, void (*)(SSL_CTX*)> ctx(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    if (!ctx) {
        report.problem = "TLS is not available";
        return report;
    }
    SSL_CTX_set_default_verify_paths(ctx.get());
    // Only reads the certificate for the Site Info panel (no page data goes
    // over it): verified below, so a bad chain is still shown
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);   // ci-security-grep: allow

    std::string target = host + ":" + std::to_string(port);
    std::unique_ptr<BIO, void (*)(BIO*)> bio(BIO_new_ssl_connect(ctx.get()), BIO_free_all);
    if (!bio) {
        report.problem = "TLS is not available";
        return report;
    }
    SSL* ssl = nullptr;
    BIO_get_ssl(bio.get(), &ssl);
    SSL_set_tlsext_host_name(ssl, host.c_str());
    SSL_set1_host(ssl, host.c_str());
    BIO_set_conn_hostname(bio.get(), target.c_str());
    BIO_set_nbio(bio.get(), 1);

    // Non-blocking connect and handshake, bounded by the timeout
    const time_t deadline = std::time(nullptr) + (timeoutMs + 999) / 1000;
    for (;;) {
        if (BIO_do_connect(bio.get()) > 0) break;
        if (!BIO_should_retry(bio.get())) {
            unsigned long err = ERR_get_error();
            char buf[256] = "Could not connect";
            if (err) ERR_error_string_n(err, buf, sizeof buf);
            report.problem = buf;
            return report;
        }
        if (std::time(nullptr) > deadline) {
            report.problem = "The site took too long to answer";
            return report;
        }
        int fd = -1;
        BIO_get_fd(bio.get(), &fd);
        if (fd >= 0) {
            BIO_wait(bio.get(), deadline, 100);
        }
    }
    report.connected = true;
    report.protocol = SSL_get_version(ssl);
    if (const SSL_CIPHER* c = SSL_get_current_cipher(ssl)) report.cipher = SSL_CIPHER_get_name(c);

    long verify = SSL_get_verify_result(ssl);
    report.trusted = verify == X509_V_OK;
    if (!report.trusted) report.problem = X509_verify_cert_error_string(verify);

    if (STACK_OF(X509)* chain = SSL_get_peer_cert_chain(ssl)) {
        for (int i = 0; i < sk_X509_num(chain); i++) report.chain.push_back(describe(sk_X509_value(chain, i)));
    }
    if (report.chain.empty()) {
        if (X509* cert = SSL_get1_peer_certificate(ssl)) {
            report.chain.push_back(describe(cert));
            X509_free(cert);
        }
    }
    if (report.chain.empty()) {
        report.trusted = false;
        report.problem = "The site sent no certificate";
    }
    return report;
}

}  // namespace ZepraBrowser::SiteInfo
