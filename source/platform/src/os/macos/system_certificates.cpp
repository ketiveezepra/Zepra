// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file system_certificates.cpp
 * @brief The certificate authorities macOS trusts, in a file for OpenSSL
 *
 * OpenSSL reads its authorities from a file in the folder it was built with:
 * Homebrew's, missing on most Macs. macOS keeps them in the keychain, with
 * those that the user or their organization added or distrusted. (Its
 * /etc/ssl/cert.pem is a shorter list, without some newer authorities.)
 */

#include "platform/system_certificates.h"

#include <cstdio>
#include <cstdlib>
#include <climits>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <openssl/pem.h>
#include <openssl/x509.h>

namespace {

enum class Trust { Unspecified, Trusted, Distrusted };

// Whether a rule is about web sites: no policy (all uses), or the TLS one
bool isForWebSites(CFDictionaryRef rule) {
    const void* policy = CFDictionaryGetValue(rule, kSecTrustSettingsPolicy);
    if (!policy) return true;
    if (CFGetTypeID(policy) != SecPolicyGetTypeID()) return false;
    CFDictionaryRef properties = SecPolicyCopyProperties(static_cast<SecPolicyRef>(const_cast<void*>(policy)));
    if (!properties) return false;
    const void* kind = CFDictionaryGetValue(properties, kSecPolicyOid);
    const bool web = kind && CFEqual(kind, kSecPolicyAppleSSL);
    CFRelease(properties);
    return web;
}

Trust trustIn(SecTrustSettingsDomain domain, SecCertificateRef certificate) {
    CFArrayRef rules = nullptr;
    if (SecTrustSettingsCopyTrustSettings(certificate, domain, &rules) != errSecSuccess || !rules) {
        return Trust::Unspecified;
    }
    // No rules at all is "trust it for everything"
    Trust trust = CFArrayGetCount(rules) == 0 ? Trust::Trusted : Trust::Unspecified;
    for (CFIndex i = 0; i < CFArrayGetCount(rules) && trust == Trust::Unspecified; ++i) {
        const auto rule = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(rules, i));
        if (!isForWebSites(rule)) continue;
        // A rule without a result means "trust". A "deny" counts even when it is for one
        // program or host name only; a "trust" that is limited so does not
        SInt32 result = kSecTrustSettingsResultTrustRoot;
        if (const void* number = CFDictionaryGetValue(rule, kSecTrustSettingsResult)) {
            CFNumberGetValue(static_cast<CFNumberRef>(number), kCFNumberSInt32Type, &result);
        }
        const bool limited = CFDictionaryContainsKey(rule, kSecTrustSettingsApplication) ||
                             CFDictionaryContainsKey(rule, kSecTrustSettingsPolicyString);
        if (result == kSecTrustSettingsResultDeny) trust = Trust::Distrusted;
        else if (result == kSecTrustSettingsResultTrustRoot && !limited) trust = Trust::Trusted;
    }
    CFRelease(rules);
    return trust;
}

using Der = std::vector<unsigned char>;

// The user's choice comes before the administrator's, and that before Apple's
std::vector<Der> trustedAuthorities() {
    std::vector<Der> trusted;
    std::set<Der> settled;
    for (SecTrustSettingsDomain domain :
         {kSecTrustSettingsDomainUser, kSecTrustSettingsDomainAdmin, kSecTrustSettingsDomainSystem}) {
        CFArrayRef certificates = nullptr;
        // An error is also "this domain has no settings"
        if (SecTrustSettingsCopyCertificates(domain, &certificates) != errSecSuccess || !certificates) continue;
        for (CFIndex i = 0; i < CFArrayGetCount(certificates); ++i) {
            const auto certificate =
                static_cast<SecCertificateRef>(const_cast<void*>(CFArrayGetValueAtIndex(certificates, i)));
            const Trust trust = trustIn(domain, certificate);
            if (trust == Trust::Unspecified) continue;
            CFDataRef data = SecCertificateCopyData(certificate);
            if (!data) continue;
            const Der der(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
            CFRelease(data);
            if (settled.insert(der).second && trust == Trust::Trusted) trusted.push_back(der);
        }
        CFRelease(certificates);
    }
    return trusted;
}

// "" when it could not be written. In the user's own cache folder, which other users cannot open
std::string writeAuthorities(const std::vector<Der>& authorities) {
    char folder[PATH_MAX];
    const size_t length = confstr(_CS_DARWIN_USER_CACHE_DIR, folder, sizeof(folder));
    if (length == 0 || length > sizeof(folder)) return "";
    const std::string path = std::string(folder) + "zepra-authorities.pem";
    // Another Zepra may be reading it: write a new file, then put it in its place
    std::string fresh = path + ".XXXXXX";
    const int fd = mkstemp(&fresh[0]);
    if (fd < 0) return "";
    std::FILE* file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(fresh.c_str());
        return "";
    }
    int written = 0;
    for (const Der& der : authorities) {
        const unsigned char* at = der.data();
        X509* certificate = d2i_X509(nullptr, &at, static_cast<long>(der.size()));
        if (!certificate) continue;
        written += PEM_write_X509(file, certificate) == 1 ? 1 : 0;
        X509_free(certificate);
    }
    const bool good = std::ferror(file) == 0;
    if (std::fclose(file) != 0 || !good || written == 0 || std::rename(fresh.c_str(), path.c_str()) != 0) {
        unlink(fresh.c_str());
        return "";
    }
    return path;
}

} // namespace

namespace Zepra {
namespace Platform {

void useSystemCertificates() {
    const char* const variable = X509_get_default_cert_file_env();   // SSL_CERT_FILE
    if (std::getenv(variable)) return;
    const std::vector<Der> authorities = trustedAuthorities();
    std::string file = authorities.empty() ? "" : writeAuthorities(authorities);
    if (file.empty()) {
        std::cerr << "[SSL] Could not read the authorities this Mac trusts" << std::endl;
        if (access(X509_get_default_cert_file(), R_OK) == 0) return;
        file = "/etc/ssl/cert.pem";
        if (access(file.c_str(), R_OK) != 0) return;
    } else {
        std::cout << "[SSL] " << authorities.size() << " authorities from the keychain" << std::endl;
    }
    setenv(variable, file.c_str(), 1);
}

} // namespace Platform
} // namespace Zepra
