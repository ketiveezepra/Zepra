// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// What the site panel shows about the open site's connection: its TLS
// certificate chain and whether this machine trusts it. The browser's HTTP
// client doesn't hand out the certificate it saw, so the panel makes its own
// short TLS handshake to the same host (with the system's trusted roots and
// hostname checking) when it opens.
#pragma once

#include <string>
#include <vector>

namespace ZepraBrowser::SiteInfo {

struct Certificate {
    std::string subject;       // "CN=www.example.com, O=Example Inc"
    std::string commonName;    // "www.example.com"
    std::string issuer;        // full issuer name
    std::string issuerName;    // its organisation, else its common name
    std::string validFrom;     // "2026-01-15"
    std::string validUntil;
    long daysLeft = 0;         // negative: expired
    std::string sha256;        // "AB:CD:…"
    std::string serial;
    std::vector<std::string> altNames;   // DNS names it covers
    std::string keyType;       // "RSA 2048", "EC 256"
};

struct Report {
    bool connected = false;    // the handshake finished
    bool trusted = false;      // the chain verifies to a trusted root and names the host
    std::string problem;       // why not trusted, or why the connection failed
    std::string protocol;      // "TLSv1.3"
    std::string cipher;
    std::vector<Certificate> chain;   // the site's first, then its issuers
};

/// Connects to host:port and reads its certificate (blocking, bounded by timeoutMs)
Report fetchCertificate(const std::string& host, int port = 443, int timeoutMs = 8000);

/// The port of an https URL (443 unless it names one)
int portOf(const std::string& url);

}  // namespace ZepraBrowser::SiteInfo
