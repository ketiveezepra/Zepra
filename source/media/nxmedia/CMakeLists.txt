# NXMedia: Zepra's media engine (demuxers, decoders, player)
# Copyright (c) 2026 KetiveeAI

enable_language(C)   # the vendored stb_vorbis

add_library(nxmedia STATIC
    src/demux/demuxer.cpp
    src/demux/wav_demuxer.cpp
    src/demux/mpeg_audio_demuxer.cpp
    src/demux/flac_demuxer.cpp
    src/demux/ogg_demuxer.cpp
    src/demux/mp4_demuxer.cpp
    src/demux/matroska_demuxer.cpp
    src/codec/pcm_decoder.cpp
    src/codec/flac_decoder.cpp
    src/codec/avcodec_backend.cpp
    src/codec/decoder_factory.cpp
    src/codec/mp3_decoder.cpp
    src/codec/vorbis_decoder.cpp
    src/codec/stb_vorbis_impl.c
    src/stream_source.cpp
    src/player.cpp
    src/media_element.cpp
)
target_include_directories(nxmedia PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/source/media/nxaudio/include)
target_compile_features(nxmedia PUBLIC cxx_std_17)
# the vendored decoders are upstream code: don't drown the build in their warnings
set_source_files_properties(src/codec/stb_vorbis_impl.c src/codec/mp3_decoder.cpp PROPERTIES
    COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/w,-w>")
set_target_properties(nxmedia PROPERTIES POSITION_INDEPENDENT_CODE ON)

find_package(Threads REQUIRED)
target_link_libraries(nxmedia PUBLIC nxaudio_static Threads::Threads ${CMAKE_DL_LIBS})

# The system's FFmpeg libavcodec (if installed) is found at run time with
# dlopen/LoadLibrary: no FFmpeg headers or libraries are needed to build.
