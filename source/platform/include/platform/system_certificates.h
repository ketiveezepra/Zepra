// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#pragma once

namespace Zepra {
namespace Platform {

/// Makes OpenSSL trust the certificate authorities this computer trusts, where
/// it does not find them itself (macOS keeps them in the keychain). Sets an
/// environment variable: call it before the first thread and the first connection.
#if defined(__APPLE__)
void useSystemCertificates();
#else
inline void useSystemCertificates() {}
#endif

} // namespace Platform
} // namespace Zepra
