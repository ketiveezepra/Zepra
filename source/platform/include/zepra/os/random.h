// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Secure random bytes. Returns false when the system has no secure source
// (NeolyxOS until its random.get syscall exists): callers must fail closed
// (no TLS handshake, crypto.getRandomValues throws) and never fall back to
// rand() or the clock.

#pragma once

#include <cstddef>

namespace zepra::os {

bool randomBytes(void* out, size_t size);
/// True when randomBytes() can succeed on this system
bool hasSecureRandom();

} // namespace zepra::os
