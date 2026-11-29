/* Copyright (c) 2026 KetiveeAI. Licensed under KPL-2.0.
 * Builds the vendored stb_vorbis (public domain / MIT, see
 * source/media/thirdparty/README.md): the push API only, no file I/O. */
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PULLDATA_API
#include "../../../thirdparty/stb_vorbis/stb_vorbis.c"
