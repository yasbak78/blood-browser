# In-memory video

The page owns the response, clock and current RGBA picture. Neither this
package nor the page opens an audio device. Playback is silent. The page
painter and canvas read the same picture, with origin restrictions on canvas.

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
