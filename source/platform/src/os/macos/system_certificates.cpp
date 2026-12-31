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
#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

namespace {

enum class Trust {
    NoRecord,      // the domain has nothing about this certificate
    Unspecified,   // it has, but not about web sites
    Trusted,
    Distrusted,
    Unknown,       // it could not be read
};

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

// Whether a rule covers only some uses of the certificate: one program, host name or key usage
bool isLimited(CFDictionaryRef rule) {
    if (CFDictionaryContainsKey(rule, kSecTrustSettingsApplication) ||
        CFDictionaryContainsKey(rule, kSecTrustSettingsPolicyString)) {
        return true;
    }
    const void* number = CFDictionaryGetValue(rule, kSecTrustSettingsKeyUsage);
    if (!number) return false;
    // "Any" is 0xffffffff, which some write as -1
    SInt64 usage = 0;
    CFNumberGetValue(static_cast<CFNumberRef>(number), kCFNumberSInt64Type, &usage);
    return static_cast<uint32_t>(usage) != static_cast<uint32_t>(kSecTrustSettingsKeyUseAny);
}

Trust trustIn(SecTrustSettingsDomain domain, SecCertificateRef certificate) {
    CFArrayRef rules = nullptr;
    OSStatus status = SecTrustSettingsCopyTrustSettings(certificate, domain, &rules);
    if (status != errSecSuccess && status != errSecItemNotFound && status != errSecNoTrustSettings) {
        status = SecTrustSettingsCopyTrustSettings(certificate, domain, &rules);   // trustd may have been busy
    }
    if (status == errSecItemNotFound || status == errSecNoTrustSettings) return Trust::NoRecord;
    if (status != errSecSuccess || !rules) return Trust::Unknown;
    // No rules at all is "trust it for everything"
    Trust trust = CFArrayGetCount(rules) == 0 ? Trust::Trusted : Trust::Unspecified;
    for (CFIndex i = 0; i < CFArrayGetCount(rules) && trust == Trust::Unspecified; ++i) {
        const auto rule = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(rules, i));
        if (!isForWebSites(rule)) continue;
        // A rule without a result means "trust". A limited "deny" counts, a limited "trust" does not
        SInt32 result = kSecTrustSettingsResultTrustRoot;
        if (const void* number = CFDictionaryGetValue(rule, kSecTrustSettingsResult)) {
            CFNumberGetValue(static_cast<CFNumberRef>(number), kCFNumberSInt32Type, &result);
        }
        if (result == kSecTrustSettingsResultDeny) trust = Trust::Distrusted;
        else if (result == kSecTrustSettingsResultTrustRoot && !isLimited(rule)) trust = Trust::Trusted;
    }
    CFRelease(rules);
    return trust;
}

using Der = std::vector<unsigned char>;

struct Authorities {
    std::vector<Der> trusted, distrusted;
    bool complete = true;         // every domain could be read
    bool system = false;          // Apple's own are among them
};

// As trustd does: what the administrator set about a certificate replaces what the user
// set about it, and both come before Apple's
Authorities readAuthorities() {
    Authorities found;
    std::set<Der> settled, setByAdministrator;
    for (SecTrustSettingsDomain domain :
         {kSecTrustSettingsDomainAdmin, kSecTrustSettingsDomainUser, kSecTrustSettingsDomainSystem}) {
        CFArrayRef certificates = nullptr;
        OSStatus status = SecTrustSettingsCopyCertificates(domain, &certificates);
        if (status != errSecSuccess && status != errSecNoTrustSettings) {
            status = SecTrustSettingsCopyCertificates(domain, &certificates);
        }
        if (status == errSecNoTrustSettings) continue;
        if (status != errSecSuccess || !certificates) {
            std::cerr << "[SSL] Trust settings " << static_cast<int>(domain) << " not read: " << status << std::endl;
            found.complete = false;
            continue;
        }
        for (CFIndex i = 0; i < CFArrayGetCount(certificates); ++i) {
            const auto certificate =
                static_cast<SecCertificateRef>(const_cast<void*>(CFArrayGetValueAtIndex(certificates, i)));
            CFDataRef data = SecCertificateCopyData(certificate);
            if (!data) continue;
            const Der der(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
            CFRelease(data);
            if (settled.count(der)) continue;
            if (domain == kSecTrustSettingsDomainUser && setByAdministrator.count(der)) continue;
            const Trust trust = trustIn(domain, certificate);
            if (trust == Trust::Unknown) found.complete = false;
            if (trust == Trust::Trusted || trust == Trust::Distrusted) {
                settled.insert(der);
                (trust == Trust::Trusted ? found.trusted : found.distrusted).push_back(der);
                if (domain == kSecTrustSettingsDomainSystem && trust == Trust::Trusted) found.system = true;
            } else if (domain == kSecTrustSettingsDomainAdmin && trust == Trust::Unspecified) {
                setByAdministrator.insert(der);
            }
        }
        CFRelease(certificates);
    }
    return found;
}

// In the user's own cache folder, which other users cannot open; "" without one
std::string authoritiesPath() {
    char folder[PATH_MAX];
    const size_t length = confstr(_CS_DARWIN_USER_CACHE_DIR, folder, sizeof(folder));
    if (length == 0 || length > sizeof(folder)) return "";
    return std::string(folder) + "zepra-authorities.pem";
}

// A distrusted one is written too, marked: left out, OpenSSL would still accept it as a
// link between a site and a trusted authority. (It does not look at the mark on the
// certificate of a site itself.)
bool writeAuthority(std::FILE* file, const Der& der, bool trusted) {
    const unsigned char* at = der.data();
    X509* certificate = d2i_X509(nullptr, &at, static_cast<long>(der.size()));
    if (!certificate) return false;
    const bool written = trusted ? PEM_write_X509(file, certificate) == 1
                                 : X509_add1_reject_object(certificate, OBJ_nid2obj(NID_server_auth)) == 1 &&
                                       PEM_write_X509_AUX(file, certificate) == 1;
    X509_free(certificate);
    return written;
}

bool writeAuthorities(const Authorities& authorities, const std::string& path) {
    // Another Zepra may be reading it: write a new file, then put it in its place
    std::string fresh = path + ".XXXXXX";
    const int fd = mkstemp(&fresh[0]);
    if (fd < 0) return false;
    std::FILE* file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(fresh.c_str());
        return false;
    }
    int written = 0;
    bool good = true;
    for (const Der& der : authorities.trusted) written += writeAuthority(file, der, true) ? 1 : 0;
    for (const Der& der : authorities.distrusted) good = writeAuthority(file, der, false) && good;
    good = good && written > 0 && std::ferror(file) == 0;
    if (std::fclose(file) != 0 || !good || std::rename(fresh.c_str(), path.c_str()) != 0) {
        unlink(fresh.c_str());
        return false;
    }
    return true;
}

} // namespace

namespace Zepra {
namespace Platform {

void useSystemCertificates() {
    const char* const variable = X509_get_default_cert_file_env();   // SSL_CERT_FILE
    if (std::getenv(variable)) return;
    const std::string path = authoritiesPath();
    const Authorities authorities = readAuthorities();
    std::string file;
    if (!authorities.complete && !path.empty() && access(path.c_str(), R_OK) == 0) {
        // What was read may lack a certificate that is not to be trusted: the last complete list
        std::cerr << "[SSL] Using the authorities of an earlier start" << std::endl;
        file = path;
    } else if (authorities.system && !path.empty() && writeAuthorities(authorities, path)) {
        std::cout << "[SSL] " << authorities.trusted.size() << " authorities from the keychain, "
                  << authorities.distrusted.size() << " not to be trusted" << std::endl;
        file = path;
    } else {
        std::cerr << "[SSL] Could not use the authorities this Mac trusts" << std::endl;
        if (access(X509_get_default_cert_file(), R_OK) == 0) return;
        file = "/etc/ssl/cert.pem";
        if (access(file.c_str(), R_OK) != 0) return;
    }
    setenv(variable, file.c_str(), 1);
}

} // namespace Platform
} // namespace Zepra
