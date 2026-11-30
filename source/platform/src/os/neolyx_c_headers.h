// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Includes the NeolyxOS SDK's C11 headers from C++.
//
// nx/sys.h, nx_ipc.h and nxwin_proto.h use the C11 keywords _Noreturn and
// _Static_assert, which C++ does not have. Until the SDK guards them for C++
// (NeolyxOS Phase 2 item N2), they are mapped to their C++ forms here and
// only for the length of these includes.

#pragma once

#if defined(__cplusplus)
#  pragma push_macro("_Noreturn")
#  pragma push_macro("_Static_assert")
#  undef _Noreturn
#  undef _Static_assert
#  define _Noreturn [[noreturn]]
#  define _Static_assert static_assert
#endif

#include <nx/sys.h>

#if defined(ZEPRA_NEOLYX_WITH_NXWINDOW)
#  include <nxwindow.h>
#endif

#if defined(__cplusplus)
#  pragma pop_macro("_Static_assert")
#  pragma pop_macro("_Noreturn")
#endif
