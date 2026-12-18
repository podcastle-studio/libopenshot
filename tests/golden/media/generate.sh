#!/bin/bash
# Regenerates the deterministic test media used by the golden-frame suite.
# Only run this when you intend to re-baseline EVERY golden: a different ffmpeg build
# produces different (but equally valid) encodes, which changes the goldens.
set -euo pipefail
cd "$(dirname "$0")"
X264="-c:v libx264 -preset veryfast -crf 22 -pix_fmt yuv420p -g 30 -movflags +faststart -an"

# main clip: moving test pattern, 30 fps, 6 s, 640x360
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=640x360:rate=30" -t 6 $X264 clip_a_640x360_30.mp4
# second clip, different fps/size (frame mapping, speed, scale tests)
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc=size=854x480:rate=24" -t 6 $X264 clip_b_854x480_24.mp4
# larger source (pre-scale path), 1280x720 25 fps
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=1280x720:rate=25" -t 3 $X264 clip_c_1280x720_25.mp4
# green-screen clip: red square + white circle moving over pure green (chroma key)
ffmpeg -y -hide_banner -v error -f lavfi -i "color=c=0x00FF00:size=640x360:rate=30" -f lavfi -i "testsrc2=size=220x220:rate=30" -filter_complex "[0][1]overlay=x='60+t*60':y=70" -t 6 $X264 clip_green_640x360_30.mp4
# luminance matte: soft horizontal wipe moving left->right over 4 s (mask / transitions)
ffmpeg -y -hide_banner -v error -f lavfi -i "nullsrc=size=640x360:rate=30,geq=lum='clip(255*((X/W)-(T/4))*4+128,0,255)':cb=128:cr=128" -t 6 $X264 matte_wipe_640x360_30.mp4
# overlay clip (light-leak stand-in): drifting soft gradients on black (additive blend / displacement)
ffmpeg -y -hide_banner -v error -f lavfi -i "gradients=size=640x360:rate=30:speed=0.05:nb_colors=3:c0=0x000000:c1=0xFFB040:c2=0x000000" -t 6 $X264 overlay_gradients_640x360_30.mp4
# BT.709-tagged colour chart for unit.bt709_chart: eight flat 80 px bars from known sRGB values,
# 3 frames. accurate_rnd, or swscale's RGB->YUV alone costs 3 code values and the gate would be
# measuring the chart; qp 1, not 0, because qp 0 makes x264 emit High 4:4:4 Predictive, which
# NVDEC refuses. An exact BT.709 decode of this file is within 2 of the bars. Not in any golden.
CHART_IN=""; CHART_PADS=""; i=0
for c in 0xBFBFBF 0xBFBF00 0x00BFBF 0x00BF00 0xBF00BF 0xBF0000 0x0000BF 0xC89678; do
  CHART_IN="$CHART_IN -f lavfi -i color=c=$c:s=80x360:r=30"; CHART_PADS="$CHART_PADS[$i]"; i=$((i+1))
done
ffmpeg -y -hide_banner -v error $CHART_IN -filter_complex "${CHART_PADS}hstack=inputs=8,scale=out_color_matrix=bt709:out_range=tv:flags=accurate_rnd+full_chroma_int,format=yuv420p" -frames:v 3 -c:v libx264 -preset veryfast -qp 1 -g 30 -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv -movflags +faststart -an chart_bt709_640x360_30.mp4
# PNG with alpha (image clip, premultiplication check): a transparent border, a 280x160
# blue box at 85% alpha and an opaque 200x80 yellow box inside it. Built with geq rather
# than drawbox because drawbox blends RGB only and never writes the alpha plane, so the
# drawbox version of this file was fully transparent -- every scenario using it rendered
# nothing but its background, which is how the clip shadow went untested until W14.
ffmpeg -y -hide_banner -v error -f lavfi -i "nullsrc=size=320x200,format=rgba,geq=\
r='if(between(X,60,259)*between(Y,60,139),255,if(between(X,20,299)*between(Y,20,179),48,0))':\
g='if(between(X,60,259)*between(Y,60,139),208,if(between(X,20,299)*between(Y,20,179),96,0))':\
b='if(between(X,60,259)*between(Y,60,139),64,if(between(X,20,299)*between(Y,20,179),255,0))':\
a='if(between(X,60,259)*between(Y,60,139),255,if(between(X,20,299)*between(Y,20,179),217,0))'" -frames:v 1 image_alpha_320x200.png
# ProRes 4444 with alpha, like the service's watermark (async_watermark.mov: prores_ks 4444,
# yuva444p12le, 400x300): NVDEC does not decode ProRes and GpuYuv does not convert 4:4:4, so this
# is the stream that stays in host memory with every GPU path on. A soft-edged moving disc.
ffmpeg -y -hide_banner -v error -f lavfi -i "nullsrc=size=160x120:rate=30,format=rgba,geq=\
r='128+100*sin(X/9+T*3)':g='96+80*cos(Y/7)':b='200':\
a='255*clip((40-hypot(X-80-30*sin(T*2),Y-60))/8,0,1)',format=yuva444p12le" -t 1 -c:v prores_ks -profile:v 4444 watermark_prores4444_160x120_30.mov
# The same moving pattern in the other codecs the service's uploads arrive in -- webm (VP9, VP8)
# and HEVC/AV1 -- 1 s each, for unit.nvdec_on_device: NVDEC must decode every one of them to the
# same bytes as software decode. 4:2:0 8-bit, what NVDEC keeps on the device as NV12.
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=640x360:rate=30" -t 1 -c:v libvpx-vp9 -b:v 800k -pix_fmt yuv420p -an clip_vp9_640x360_30.webm
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=640x360:rate=30" -t 1 -c:v libvpx -b:v 800k -pix_fmt yuv420p -an clip_vp8_640x360_30.webm
# WebM with alpha, for unit.webm_alpha: transparent left half, opaque right half. The alpha plane
# rides in Matroska's BlockAdditional (track tag alpha_mode=1) and only libvpx decodes it. The
# remuxed copy is what -c copy makes of it: the same stream, the tag written as ALPHA_MODE.
for vpx in "libvpx vp8" "libvpx-vp9 vp9"; do
  set -- $vpx
  ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=320x180:rate=30" -t 0.5 \
    -vf "format=yuva420p,geq=lum='lum(X,Y)':cb='cb(X,Y)':cr='cr(X,Y)':a='if(lt(X,W/2),0,255)'" \
    -c:v "$1" -b:v 400k -pix_fmt yuva420p -auto-alt-ref 0 -an "clip_${2}_alpha_320x180_30.webm"
done
# Widths that are not a multiple of 8, for unit.odd_width_edge: swscale's x86 yuv->rgb converters
# leave the last width % 8 pixels of every row unwritten in a tight stride when width % 16 is 2, 4
# or 6 (FFmpeg 6.1); 308 % 16 = 4, like the 1236 px overlay that showed it. The alpha
# clip is the WebM overlay case (opaque right half, so its right edge must come out opaque); the
# H.264 one is plain yuv420p through the same converter.
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=308x180:rate=30" -t 0.5 \
  -vf "format=yuva420p,geq=lum='lum(X,Y)':cb='cb(X,Y)':cr='cr(X,Y)':a='if(lt(X,W/2),0,255)'" \
  -c:v libvpx-vp9 -b:v 400k -pix_fmt yuva420p -auto-alt-ref 0 -an clip_vp9_alpha_308x180_30.webm
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=308x180:rate=30" -t 0.5 -c:v libx264 -crf 20 -pix_fmt yuv420p -an clip_h264_308x180_30.mp4
ffmpeg -y -hide_banner -v error -i clip_vp8_alpha_320x180_30.webm -c copy remux_tmp.webm
mv remux_tmp.webm clip_vp8_alpha_remuxed_320x180_30.webm
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=640x360:rate=30" -t 1 -c:v libx265 -x265-params log-level=error -crf 24 -pix_fmt yuv420p -tag:v hvc1 -an clip_hevc_640x360_30.mp4
ffmpeg -y -hide_banner -v error -f lavfi -i "testsrc2=size=640x360:rate=30" -t 1 -c:v libsvtav1 -crf 40 -pix_fmt yuv420p -an clip_av1_640x360_30.mp4
# opaque JPEG
ffmpeg -y -hide_banner -v error -f lavfi -i "rgbtestsrc=size=400x300" -frames:v 1 -q:v 2 image_rgb_400x300.jpg
# static luminance matte image
ffmpeg -y -hide_banner -v error -f lavfi -i "nullsrc=size=640x360,geq=lum='255*(1-hypot(X-320,Y-180)/220)':cb=128:cr=128,format=gray" -frames:v 1 matte_radial_640x360.png
# background image
ffmpeg -y -hide_banner -v error -f lavfi -i "gradients=size=960x540:c0=0x102040:c1=0x40A0C0:nb_colors=2:x0=0:y0=0:x1=960:y1=540" -frames:v 1 background_960x540.png
ls -la *.mp4 *.png *.jpg | awk '{print $5, $9}'
# Hand-authored, not generated: shape_arrow.svg, shape_dashed_line.svg (mimic the service's
# ShapeRenderer output), lut_example.cube (copy of examples/example-lut.cube), fonts/ (Noto Sans, OFL; NotoColorEmoji-COLRv1.ttf is noto-emoji v2.047, OFL,
# byte-identical to ../video-rendering-service/fonts/).
