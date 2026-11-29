# Third-party decoders vendored into Zepra's media engine

These single-file decoders let MP3 and Ogg Vorbis play without FFmpeg.
They are unmodified copies of upstream; NXMedia wraps them in
`source/media/nxmedia/src/codec/mp3_decoder.cpp` and `vorbis_decoder.cpp`.
Everything else in NXMedia (demuxers, PCM and FLAC decoders, A/V sync) is
Zepra's own code; other compressed codecs use the system's FFmpeg
libavcodec when it is installed (loaded at run time, never bundled).

| Library | File | Upstream | Commit | Licence |
| :-- | :-- | :-- | :-- | :-- |
| minimp3 | `minimp3/minimp3.h` | https://github.com/lieff/minimp3 | `48e3a085f0e1a99446b34614e1e7f17f09dc2e82` | CC0 1.0 (public domain dedication), see the file's header |
| stb_vorbis v1.25 | `stb_vorbis/stb_vorbis.c` | https://github.com/nothings/stb | `6b5799bae8a1fe3792691ef4b72ae26434c3e799` | Public domain (Unlicense) or MIT, at your choice; see the end of the file |

To update, replace the file with the upstream version and record the new commit here.
