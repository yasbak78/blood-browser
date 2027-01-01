# In-memory video

The page owns the response, clock and current RGBA picture. Neither this
package nor the page opens an audio device. Playback is silent. The page
painter and canvas read the same picture, with origin restrictions on canvas.

Colour conversion supports BT.601 and BT.709 in limited and full range.
AVC VUI fields take precedence over MP4 nclx/nclc, with WebM Colour used
for VP8. When unmarked, pictures below 720 lines use BT.601 and taller
pictures use BT.709, with limited range by default. Other matrices such
as BT.2020 are approximated with the same height rule. Matrix code zero
is treated as absent. HDR transfer functions and gamut mapping are outside
this conversion.

- WebM accepts finite, unlaced VP8 video. The decoder maintains last, golden
  and alternate references across frames. A seek restarts from a key frame.
  The intra-frame code derives from Anomaly's MIT-licensed image package
  v0.0.28. See LICENSE-vp8 and [RFC 6386](https://www.rfc-editor.org/rfc/rfc6386).
- MP4 accepts a single unfragmented avc1 video track, one media extent and
  progressive eight-bit 4:2:0 Baseline, Main or High streams with supported
  SPS settings. Sample tables stay in decode order. Composition timestamps
  supply the display timeline. Only a normal-rate initial offset edit is
  supported. Encrypted tracks and in-band parameter changes are rejected.
- The Windows application supplies a confined Media Foundation transform.
  Metadata alone opens no decoder. Pre-play seeks take effect on first play.
  A worker drops outstanding generations at the page boundary. The host
  declines checkpoints and history parking while a native decoder is live.

Inputs are capped at 32,000,000 bytes, 65,536 samples, 4,096 pixels per side
and 2,097,152 pixels per picture. A page reserves up to 128,000,000 bytes for
movie data and working storage. The native service independently checks
dimensions, coded padding, buffer sizes and output lengths. It allows four
decoder slots with at most 2,097,152 combined coded pixels on the page thread
and up to 24 submitted pictures awaiting output per decoder.

Run the package tests using the Blood test runner. The synthetic fixtures
and generation settings live beside their tests. The Windows integration
probe in packaging/windows/test/media-avc.cjs passes the actual demuxer's
output through the real page launcher and decoder. Follow media-avc.c and
media-proof.c for the disposable MSVC build. The probe requires no browser
profile, network capability, user-file grant or sound hardware.

## Compatibility and remaining work

A playable video track can be shown silently even when its audio codec
is unavailable. Track order does not matter. A codec list in canPlayType
is a claim about every listed codec, so a list containing AAC, Opus or
Vorbis returns an empty string. Bare video container types return "maybe"
when the platform has a supported video path. The browser has no audio
device. The estimates below cover decoding and tests only, in engineering
days, assuming suitable licensed dependencies are available.

| Input | Current result | Estimated work |
| --- | --- | --- |
| AVC MP4 with AAC | Silent picture on supported Windows systems | 4–8 days for AAC to PCM and timing |
| Fragmented MP4 | Rejected, no fragment index or streaming buffer | 5–10 days for bounded finite fragments, excluding live MSE |
| VP8 WebM with Opus or Vorbis | Silent picture | 3–6 days per audio codec for PCM and timing |
| VP9 WebM | Rejected | 2–4 weeks to integrate a bounded software decoder |
| AV1 WebM or MP4 | Rejected | 3–6 weeks for decoder and container support |
| MP3 | Rejected | 3–6 days for PCM, seeking and tests |

For the hidden Windows browser test, run
`node tests/media/play.mjs PATH_TO_WINDOWS_EXE` with ffmpeg on PATH.
It generates local fixtures, uses a disposable home, and treats a paused
process tree using 3% of a CPU core or more, or a post-close private byte
increase above 24 MiB relative to a warm baseline, as a failure. These
are regression thresholds, not measurements of the decoder.

## Isolated VP8 timing

Run `node tests/media/vp8-speed.mjs BLOOD_EXE` with ffmpeg on PATH.
The script builds just this package in release mode. It creates one second
of moving testsrc2 at 30 fps per resolution, with a single libvpx thread,
one key frame, no lookahead and target rates of 400 kbit/s and 2 Mbit/s.
One warm-up pass precedes two timed passes. Wall time includes decoding,
filtering, RGBA conversion and allocation, excluding demux and painting.

| Size | Timed frames | Mean ms | p50 ms | p95 ms | Max ms | Over 33.33 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 320×240 | 60 | 2.09 | 2.08 | 2.64 | 2.99 | 0 |
| 1280×720 | 60 | 22.76 | 22.73 | 29.75 | 32.26 | 0 |

This Windows x64 sample with Blood v0.0.28 sustained 30 fps in the decoder
at 720p. The mean corresponds to 43.94 fps. The slowest frame left about
1.07 ms for the rest of the page. More complex clips and browser work can
therefore miss the frame deadline even on this machine.
