#!/bin/sh
# Regenerates the small media files the nxmedia tests read (needs ffmpeg).
# Audio: 1 s of a 440 Hz sine at 8 kHz (stereo: 440 Hz left, 880 Hz right).
# Video: 64x48, 10 fps, 1 s: red for 0.5 s, then blue.
set -e
cd "$(dirname "$0")"
F="ffmpeg -hide_banner -loglevel error -y"
SINE="sine=frequency=440:sample_rate=8000:duration=1"
ST="-filter_complex sine=f=440:r=8000:d=1[l];sine=f=880:r=8000:d=1[r];[l][r]join=inputs=2:channel_layout=stereo"
$F -f lavfi -i "$SINE" -c:a pcm_s16le sine.wav
$F -f lavfi -i "$SINE" -c:a flac sine.flac
$F $ST -c:a flac stereo.flac
$F -f lavfi -i "$SINE" -c:a libmp3lame -b:a 32k sine.mp3 2>/dev/null || $F -f lavfi -i "$SINE" -c:a mp3 -b:a 32k sine.mp3
$F -f lavfi -i "$SINE" -c:a aac -b:a 24k sine.m4a
$F -f lavfi -i "$SINE" -c:a aac -b:a 24k -f adts sine.aac
$F -f lavfi -i "$SINE" -c:a libvorbis -q:a 0 sine.ogg 2>/dev/null || $F -f lavfi -i "$SINE" -c:a vorbis -strict -2 -ac 2 sine.ogg
$F -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=1" -c:a libopus -b:a 16k sine.opus
$F -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=1" -c:a libopus -b:a 16k sine_opus.webm
$F -f lavfi -i "sine=frequency=440:sample_rate=8000:duration=1" -c:a libvorbis -q:a 0 sine_vorbis.webm
VID="color=c=red:s=64x48:r=10:d=0.5[a];color=c=blue:s=64x48:r=10:d=0.5[b];[a][b]concat=n=2:v=1:a=0"
$F -f lavfi -i "sine=frequency=440:sample_rate=8000:duration=1" -filter_complex "$VID" \
   -c:v libx264 -profile:v high -pix_fmt yuv420p -g 5 -bf 2 -c:a aac -b:a 16k -shortest -movflags +faststart video_h264.mp4
$F -filter_complex "$VID" -c:v libx264 -pix_fmt yuv420p -g 5 -f mp4 -movflags +frag_keyframe+empty_moov video_frag.mp4
$F -filter_complex "$VID" -c:v libvpx-vp9 -b:v 50k -g 5 -deadline realtime video_vp9.webm
ls -l
