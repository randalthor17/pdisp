# Picture quality (M10)

## Measuring: the text page
`pdisp-pattern -X` draws a static, text-like page on the virtual output and `pdisp-view -Q` reports, every 250 ms, how close the decoded picture is to the
exact page (PSNR and mean absolute error over R, G, B). `tests/m10_text_check.sh` runs both through the real pipeline (capture, VAAPI HEVC, pdispd,
UDP, libavcodec) and fails if the final picture is below 27 dB.

The page (`tools/pattern.h`, `textpage_pixel`) is glyph-like cells 8x14 px in a 10x20 cell with anti-aliased grey edges, in four bands: black on white,
white on dark, coloured on white, and light grey on white. The glyphs are hashed noise, not letters: **denser than real text**, so these numbers are a
lower bound on what real text gets. It is not a substitute for looking at a real page.

## Static refinement
Before: after the screen stopped changing the daemon sent nothing more, so the last picture stayed as the encoder left it, which at the starting rate
for dense content is poor (**13.5 dB**, visible smearing along strokes). Now, once the screen has not changed for 150 ms, the daemon encodes the same
screen again up to 40 times (50 ms apart), each a P-frame that improves on the last: minimum QP 4 instead of 10, a budget of 50% of the normal peak
rate, starting QP 22 (`encoder_set_refine`, `daemon/pdispd_session.c`). A new capture stops it at once and the next change starts a new round.

| Setting (text page, loopback) | PSNR after refinement |
|---|---|
| no refinement (`-F 0`) | 13.5 dB |
| 8 frames | 19-20 dB |
| 30 frames, normal budget | 23 dB |
| 60 frames at 16 ms, normal budget | 29 dB |
| 20 frames, 400% budget | 28 dB |
| 20 frames, 800% budget | breaks the stream (queue, keyframe loop) |
| **default: 40 frames, 50 ms apart, 50% budget** | **29.8 dB** (30.4 dB at the old 200% budget) |

Options: `pdispd -F N` sets the number of refinement pictures (0 = off). The rest are environment variables while the defaults prove themselves:
`PDISP_REFINE_FRAMES`, `PDISP_REFINE_MINQP` (4), `PDISP_REFINE_QP0` (22), `PDISP_REFINE_RATE_PCT` (50), `PDISP_REFINE_GAP_MS` (50),
`PDISP_REFINE_SETTLE_MS` (150).

## Two stream bugs found on the way
Both are triggered by a very large frame (the first keyframe of this page is about a megabyte at a starting rate of 12-15 Mbit/s: over half a second on
the wire) and caused a spiral of keyframes (idr 1 to 18, a send queue of 850 ms, a picture that never arrived):
1. The sender forced another keyframe because "too many frames are unresolved", but those frames were only queued in its own send queue. A keyframe
   behind them cannot arrive sooner. `vsend_must_idr` now returns false while the send queue is over 150 ms deep.
2. The receiver gave up on any frame 100 ms after its first packet. A megabyte frame needs longer than that even though its packets keep arriving, so it
   was reported lost, which asked for another megabyte keyframe. `vrecv` now gives up 100 ms after the frame's *last* packet (or ten times that after
   its first).

## Not done yet
- Real text and the phone or tablet are still open (above); the loopback cost of refinement is measured, see below.
- 10-bit and wide gamut are blocked by evdi (see the end of this file). The refresh-rate policy and a check on real text are still open.

## Latency of a change right after refinement (loopback)
`tests/m10_burst_latency.sh`: the text page stays static and only a pixel timestamp changes every 0.4 s (`pdisp-pattern -X -T -B 0.4`), so every
change lands inside a refinement burst (40 frames x 33 ms = 1.3 s). `pdisp-view -G` counts only the first picture carrying each stamp.

| | p50 | p90 |
|---|---|---|
| `-F 0` (no refinement), 4 runs | 8.0 ms | 9 to 38 ms |
| refinement, 200% budget, 4 runs | 7.1 to 7.5 ms | 10 to 40 ms |
| refinement, 100% budget (the default), 6 runs | 9.0 to 9.8 ms | 10 to 15 ms |

Refinement costs a change nothing measurable in steady state: a new capture is encoded at once and refinement stops. Findings:
- The first two or three stamps of every run take 400 to 800 ms with or without refinement. That is the opening keyframe of this page (about
  1 MB). The test ignores the first 3 s of stamps (`pdisp-view -g 3`) and checks p99 against 150 ms: six runs gave p50 7 to 9 ms, p90 8 to 10 ms,
  p99 12 to 86 ms, worst stamp 111 ms.
- With the 200% budget, 1 run in 4 had a loss episode in the middle (1900 repair packets, 27 NACKs) that delayed three changes by 140 to 520 ms; the
  `-F 0` runs and all six runs at 100% had none. The final quality is the same at 100% (30.35 dB against 30.37 dB), so 100% is the default. If a
  real Wi-Fi link shows the same, the budget or the frame size needs a cap tied to the measured link rate.

## Over Wi-Fi (Tab S9 FE, 2304x1440, Wi-Fi to the PC, text page with a changing stamp, 40 Mbit/s target)
Loopback hid a problem: bursts of refinement frames overload a real link.

| refinement | result over 50 s |
|---|---|
| off (`-F 0`) | clean: 1 keyframe, 4 frames lost at startup, no repair storm |
| 100% budget, 33 ms apart | 1330 repair packets within 2 s, then a loss episode: queue 500 ms, keyframes 1 to 22, 38 frames lost |
| 50% budget, 50 ms apart (the default now) | clean: 1 keyframe, 10 frames lost (all at startup), 109 repair packets |
| 50% / 50 ms, a change every 1.5 s for 60 s | clean: 1 keyframe, 4 frames lost, 96 repair packets |

Loopback quality of 50%/50 ms: 29.84 dB (30.37 dB at 100%/33 ms), so the cost is small. The rate control still does not react to this kind of
loss (the target stayed at 40 Mbit/s through the episode); a budget tied to the measured link rate would be the real fix.
The picture on the tablet was not judged by eye in these runs, and the phone does not report decode time yet. One tablet, one network, a few runs each.
The NixOS firewall blocks port 47110 after every reboot until a rule is added (`docs/spikes/m5-android.md`).

## Refresh rate over Wi-Fi (Tab S9 FE, full-motion pattern, 40 Mbit/s target)
| mode | frames | repair packets / NACKs | keyframes | queue | lost |
|---|---|---|---|---|---|
| 60 Hz (default cap), 60 s | 3534 (59 fps) | 395 / 34 | 1 | about 5 ms | 0 |
| 90 Hz (`-R 120`: the tablet offers 3 rates and the best the decoder accepts is 100, so 90 is chosen), 42 s | 3655 (87 fps) | 11064 / 754 | 7 | 5 to 31 ms | 0 |

90 Hz is delivered, but Wi-Fi needs about 30 times the repairs and the receiver asked for 6 extra keyframes ("9 frames unresolved ... sending an
IDR"). Nothing was lost in the end. Whether it looks smooth was not judged by eye. 60 Hz stays the default. The phone's decode time is still not
reported, so the PC cannot tell whether the phone or the network is the limit.

## Pixel 8a over USB (accessory mode, full motion and text page)
| test | result |
|---|---|
| 60 Hz full motion, 50 s | 60 fps (3000 frames), 0 lost, 1 keyframe, queue 0 ms, 58 repair packets |
| 120 Hz (`-R 120`), before the fix | about 120 fps, but 116 keyframes in 44 s ("9 frames unresolved ... sending an IDR") with next to no loss |
| 120 Hz, after the fix | about 118 fps, 2 keyframes in 44 s. The target dips to 17 to 26 Mbit/s at times and the phone's queue reaches 40 ms: the phone is near its limit |
| text page, changes every 1.5 s, refinement on | 3 lost frames and 40 Mbit/s, or (see below) a bad start |

- **120 Hz keyframe storm.** `vsend_must_idr` assumed 60 Hz: a floor of 8 unresolved frames and a 16.7 ms frame interval. The feedback arrives at a
  fixed pace, so at 120 Hz twice as many frames are normally in flight and the floor was hit constantly. The limit now scales with the refresh rate
  (`vsend_config.frame_interval_us`).
- **Bad start with the text page.** The first keyframe of this page (about 1 MB) sometimes leaves the target at 2 to 3 Mbit/s with a queue of 0.5 to 1.3 s
  (3 of 5 runs, with refinement on or off). In one run the refinement frames at a 5.7 Mbit/s target were then lost all the time (272 frames lost
  in 44 s) and kept the rate down. Refinement now waits while the send queue is over 20 ms or the target is under 12 Mbit/s. Three runs afterwards:
  the rate recovers to 40 Mbit/s within 30 s every time (13 to 16 frames lost at startup, none later). Why the start rate falls to 2 Mbit/s over a
  cable is not understood.
- The phone's decode time still is not reported.

## Pixel 8a at 120 Hz over USB, with the phone set to 120 Hz (40 s of full motion, `-R 120`)
The panel ran its 120 Hz mode (`vsyncRate=120`, the stream's `setFrameRate` request is honoured), the PC streamed at 124 fps with about 5 keyframes
and 30 frames lost over 40 s. In the last 10 s the target fell from 40 to 6.6 Mbit/s after a burst of loss while the phone's queue was at 46 ms: at 120 Hz
the phone is at its limit and the rate control reacts to that as if it were the network. The phone reporting its decode time (not done) is what would let
the PC tell the two apart. A 60 Hz stream is the default for that reason. Also seen: after the daemon had been restarted the app did not start by itself
for the accessory (no "open pdisp?" answer), the daemon saw it and timed out every 10 s until the app was opened by hand.

## The phone reports its decode time
The app measures, per picture, the time from queuing the input buffer to the picture coming out of `MediaCodec` (it includes the decoder's own pipeline
depth) and sends the slowest of the last ~100 ms in every feedback packet (`decode_ms_x10`, `vrecv_set_decode_x10`). The daemon prints it in its stats
line ("phone: ... decode N ms", the maximum of the interval).

Pixel 8a over USB, slowest decode per 2 s: 16 to 28 ms at 60 Hz, 16 to 32 ms at 120 Hz (a 120 Hz stream has two to four frames in the decoder).
Rule (`vsend.c`, `adapt`): at 50 ms or more the phone counts as slow. A slow phone's late receive thread reads as queueing delay and what it drops reads as
loss, so the sender then ignores both for the rate cut and does not raise the rate either: it holds. Without this a phone that is behind made the rate fall
(40 to 6.6 Mbit/s at 120 Hz) although the network was fine. `tests/test_stream.c` (`test_phone_slow`): the same 80 ms queue cuts the rate to
1500 kbit/s with a decode of 10 ms and leaves it at 20000 kbit/s with 80 ms.
Not done: the PC does not lower the frame rate or the picture size when the phone is slow, and the 50 ms threshold comes from these two measurement
series only. The 6.6 Mbit/s collapse itself did not happen again in the runs after this change, so it is not shown that the rule prevents it.

## 10-bit and wide gamut: not possible on this path (decision: skipped)
- **The source is 8-bit.** The evdi 1.15.1 module only has the formats XRGB8888 and ARGB8888 (no `XR30`/`AR30` string or constant in the module), so the
  compositor's picture on the virtual output is 8-bit before it reaches the encoder. A real 10-bit or HDR stream cannot start there.
- **Wide gamut** would also need the compositor to render the output in another colour space (niri outputs are sRGB) and an EDID that claims it; evdi gives
  the compositor no way to take 10-bit anyway.
- What does work: the PC's VAAPI encoder supports HEVC Main10 (`VAProfileHEVCMain10`, encode entry point, render formats 4:2:0 8 and 10 bit). Encoding the
  8-bit source as Main10 would only reduce banding from compression in smooth gradients. A test with libx265 on a synthetic gradient (30 frames) did not
  show a useful difference (the content was too easy for the rate to matter), so that gain is unproven and was not built.
- Reopen if evdi gets a 10-bit format, or if the capture path moves away from evdi (for example a compositor-side virtual output). Then the change is: P010
  surfaces and VPP in `daemon/encoder.c`, Main10 in the VPS/SPS, the colour tags (BT.709/BT.2020, range, transfer) in the VUI, a matching EDID
  (colour characteristics, HDR static metadata block) and the phone checking `MediaCodecInfo` for Main10 and the panel's colour modes.

## Refresh-rate policy
1. **The PC picks the highest rate the phone offers that is at or below its cap `-R`, default 60.** The default stays 60 because that is the only rate that
   was clean on every link measured: tablet over Wi-Fi 60 Hz clean, 90 Hz about 30 times the repairs and 6 extra keyframes; Pixel over USB 120 Hz works
   but the phone is at its limit (see above and the decode-time rule). `-R 90` or `-R 120` is the user's call.
2. **The phone says what each codec's decoder can hold, and the PC picks the codec and the rate together** (`probe_codec_limits` in `session.c`, `codec_choose` in
   `daemon/codecs.c`; step 4 of the high-refresh work). Before HELLO the phone tries every display rate as the decoder's operating rate with a throwaway
   decoder, once for HEVC and once for H.264, and reports the highest rate each holds (the lowest always counts). A vendor refuses an operating rate it
   cannot reserve (the Tab S9 FE refuses 110 and 120 although its panel runs 120), and that can differ between the codecs. The PC takes, for each codec both
   sides allow, the highest display rate within the cap, within what the device sustains and within that codec's limit, and uses the codec that reaches the
   highest one, HEVC on a tie. On the Tab S9 FE and the Pixel 8a today the two codecs have the same limit, so HEVC stays the choice; the logic matters for
   a device where H.264 holds a rate HEVC does not. The tests: `tests/test_codecs.c` (the rule) and a loopback where the viewer says its HEVC holds 30 Hz and
   its H.264 60 (`viewer -M`): the daemon picks H.264 at 60. Checked on the Tab S9 FE with a test build (`--es bench probe`, no PC needed): HEVC 90 Hz and H.264 90 Hz, the top of its panel (90, 60 and 30 Hz modes), so
   it cannot show a difference between the codecs; the Pixel 8a was not probed. Not checked: that the operating-rate refusal really means the decoder cannot
   sustain the rate (the decode benchmark above suggests it often could).
3. **The phone shows the panel in the mode that matches the stream** (`RefreshPolicy`, `Session.applyPanelMode`; step 2 of the high-refresh work). Before, the
   app asked the window for 60 Hz whatever the stream was, which fought the native `ANativeWindow_setFrameRate`. Now, once the PC has chosen a rate (and again
   after a rate change), the window asks for the display mode with that rate (`preferredDisplayModeId`): the stream's own rate if the panel has it; else the lowest
   whole multiple (60 on a 120 Hz panel); else the lowest rate above it; else the fastest. Checked on the Tab S9 FE (modes 90, 60 and 30 Hz) over Wi-Fi
   with a test build: a 90 Hz stream moved the panel from mode 2 (60) to mode 1 (90), and a 60 Hz stream put it back on mode 2; unit tests in
   `android/app/src/test`. Samsung's *Motion smoothness* setting (Standard against Adaptive) can cap what a window is allowed to request, so a tablet
   left on Standard may stay at 60 Hz whatever the app asks: switch it to Adaptive for 90 or 120 Hz. That cap was not tested here.
4. Not done: choosing the rate by itself from the link quality (starting at 60 and trying higher), and a per-transport default.

## Real text (loopback)
`tests/m10_real_text_check.sh` (opt-in, `PDISP_TEST_WINDOWS=1`: it opens a kitty window and moves it fullscreen to the virtual output) shows `daemon/pdispd_session.c`
in a terminal (font size 11, cursor blink off) at 2304x1440 and compares the viewer's decoded snapshot with the screen as the daemon captured it. The
daemon writes that reference when `PDISP_DUMP_FRAME=<file.ppm>` is set (a debug aid: the exact frame the encoder was given; the compositor's own screenshot
was not used because it also overwrites the clipboard).

| | PSNR of decoded vs captured |
|---|---|
| refinement on (default), 3 runs | 40.4, 40.4, 40.4 dB |
| refinement off (`-F 0`), 2 runs | 40.4, 37.3 dB |

Real code is far sparser than the synthetic glyph-noise page (30.4 dB there), so it already decodes well without refinement when the rate has settled;
refinement makes the result stable (the 37.3 dB run was a screen that settled while the rate was still ramping up). Looked at by eye in a crop of the
decoded snapshot: crisp, no visible ringing around glyphs. A 2304x1440 picture of text on a dark background is the only content tried; light backgrounds,
syntax-coloured themes and small fonts were not.

## Wi-Fi checks repeated on the tablet with the final build (Tab S9 FE, 2304x1440 portrait 1440x2304, Wi-Fi, 40 Mbit/s target)
Same app build as the Pixel (decode-time report, rate filter, stop fix). The adb cable was attached for control only; the stream ran over Wi-Fi.

| test | result |
|---|---|
| text page, a change every 1.5 s, refinement default (50 s) | clean: 1 keyframe, 0 lost, 0 repair packets, 40 Mbit/s throughout; phone decode 19 to 21 ms |
| full motion, 60 Hz (40 s) | 60 fps (480 frames per 8 s), 1 keyframe, 0 lost, 230 repair packets and 14 NACKs in 51 s; decode 20 to 22 ms |
| full motion, `-R 120` (40 s) | 90 Hz (the tablet's panel tops out at 90, so the three rates it offers are 90 and below); about 90 fps, 3 keyframes, 0 lost, 2472 repair packets, 225 NACKs; once the target fell to 7 Mbit/s and recovered to 40 within 8 s; decode 16 to 44 ms |

- Refinement at 50% / 50 ms is clean on this link again (3 of 3 runs in total across the two sessions), and the decode report shows the tablet at about 20 ms
  at 60 Hz, well below the 50 ms limit.
- 90 Hz over Wi-Fi still costs about ten times the repairs of 60 Hz and an occasional rate dip, but with fewer keyframes than the first measurement (3 against 7).
- The rate filter did not remove anything on this tablet (its panel stops at 90 and the decoder holds 100), so it is untested where it matters: a phone whose
  display runs faster than its decoder. The Pixel and this tablet both pass everything their panels offer.

## 90 Hz over Wi-Fi, found and fixed (Tab S9 FE, 2026-11-23)
The tablet could not hold 90 Hz in daily use: sessions started at 90 and fell to 60 within 10 to 20 seconds, and the PC then remembered 60. Measured with the build's own daemon in place of
the service, over Wi-Fi, with full motion (`pdisp-pattern -a` on the virtual output at scale 1: about 90 new pictures a second) and the status sampled every 2 s. Two causes, both on the PC:

1. **Keyframes forced by late feedback, not by loss** (`vsend_must_idr`). A frame the phone has not resolved holds the "oldest unresolved" mark back, and the phone gives up on a stuck frame after
   100 ms. The limit was 133 ms, which is 12 frames at 90 Hz (8 at 60 Hz): one slow retransmit or a decoder stall crossed it ("13 frames unresolved, rtt 13 ms: sending an IDR", with `lost 0`).
   The keyframe is a large burst, which slowed the decoder (decode 17 ms to 56-92 ms), delayed the next feedback and brought another keyframe: five in two seconds, then the rate controller cut the target
   to 2 Mbit/s, which the governor reads as trouble. Seen over Wi-Fi (idle desktop, right after the start) and over USB (full motion). The budget is now 300 ms (`PDISP_IDR_LIMIT_MS` overrides it).
2. **The governor counted repair packets as trouble.** At 90 Hz over this Wi-Fi about 11% of the packets are repairs (FEC and retransmits), which crossed the 12% line, although no frame was lost and the
   queues stayed under 25 ms ("repairs heavy" was the whole reason for the step down). Repairs now count only together with a queue over 40 ms (`docs/lifecycle.md`).

| run (Wi-Fi, 90 Hz, 12 to 40 Mbit/s, full motion) | rate | delivered | keyframes forced | lost | decode / send queue / phone queue |
|---|---|---|---|---|---|
| before, 133 ms budget | stepped to 60 Hz after 9 to 18 s, every time (4 sessions) | | 2 to 5 in the first seconds | 0 | decode up to 56-92 ms |
| 300 ms budget only | 90 Hz for 8 s, then stepped down on "repairs heavy" | 78-79 fps | 0 | 0 | 21-29 / 13-21 / 11-20 ms |
| 300 ms and repairs only with a queue | **90 Hz for all of 47 s** | 77-83 fps | 0 | 0 | 18-32 / 4-23 / 0-11 ms |
| the same, default build, 36 s | **90 Hz** | 77-80 fps | 1 (after 5 lost frames, recovered) | 5 | 12-30 / 11-20 / 7-16 ms |

Open: about 10% of the pictures of a 90 Hz source are not delivered (77 to 83 of 90 fps; the daemon counts them as skipped). That is the PC's own pipeline (capture, upload, encode about 7 ms a picture on this GPU)
or the receive side; the per-stage timing at 90 Hz is the next measurement. Moving the mouse produces updates at the full 90 a second, and was the user's way of making the old build drop.

## Decoder ceiling (decode-only benchmark, Galaxy Tab S9 FE, 2026-11-30)

`tests/bench_decode.sh` feeds a recorded stream to the phone's hardware decoder as fast as it takes it (`android/app/src/main/cpp/bench.c`: no
network, no pacing, pictures released without rendering) and prints pictures per second, megapixels per second and the time from queueing a picture
to its output. The app is told what to do by `am start ... --es bench FILE` (`docs/app.md`); a build made with `PDISP_APP_ID_SUFFIX=.test`
installs beside the release app. Stop `pdispd` and the real app first: the decoder is a limited resource (a second decoder is refused with
status 1100, insufficient resources), and the daemon's USB mode switches an attached phone to accessory mode, which drops adb.

2304x1440, 10 s per run, every number a single run:

| recording | codec | operating rate | pictures/s | MP/s | queue to output ms (p50 / p99) |
|---|---|---|---|---|---|
| real content, about 40 KB a picture | HEVC | none / 90 / 100 | 343 / 341 / 342 | 1136 / 1132 / 1134 | 13.2 / 17.3 |
| real content, about 40 KB a picture | H.264 | none | 316 | 1047 | 13.8 / 19.1 |
| real content, about 40 KB a picture | H.264 | 90 | 295 | 980 | 14.3 / 31.6 |
| real content, about 40 KB a picture | H.264 | 100 | 211 | 701 | 20.6 / 37.0 |
| synthetic scroll (`enc_synth -m`), about 12 KB a picture | HEVC | none / 90 / 100 | 278 / 278 / 277 | 921 / 921 / 920 | 15.4 / 24 |
| synthetic scroll, about 3 KB a picture | H.264 | none / 90 / 100 | 187 / 205 / 205 | 622 / 679 / 679 | 21.4 / 23 |

- **Operating rates 110 and 120 are refused** by this decoder (the run falls back to no rate), 90 and 100 are accepted: the same as the session's
  ladder found earlier.
- **The decoder is not what limits 90 or 120 Hz here.** A stream at 100 Hz needs about 330 MP/s; the decoder delivers about 1100 MP/s of HEVC
  and about 1000 of H.264 on real content, three times as much. The limit is therefore somewhere else: presenting pictures on the display
  (`releaseOutputBufferAtTime` and the panel's refresh mode), the network, or the PC. Step 2 and the later steps start there.
- H.264 with operating rate 100 was slower than with none (211 against 316 pictures/s) in this one run; not repeated, and HEVC does not show it.
- Caveats: one device, one run each, content that is easier than the worst case (a full-screen change at a high bitrate decodes slower), and
  nothing here includes drawing the pictures.

### Pixel 8a (Android 17, same method, real content at about 30 to 40 KB a picture)

| size | codec | operating rate | pictures/s | MP/s | queue to output ms (p50 / p99) |
|---|---|---|---|---|---|
| 2400x1080 (its panel) | HEVC | none | 466 | 1207 | 9.4 / 19.7 |
| 2400x1080 | HEVC | 90 | 292 | 756 | 14.1 / 37.9 |
| 2400x1080 | HEVC | 120 | 276 | 715 | 15.2 / 46.4 |
| 2400x1080 | H.264 | none | 385 | 998 | 11.0 / 28.7 |
| 2400x1080 | H.264 | 90 | 255 | 660 | 16.6 / 30.8 |
| 2400x1080 | H.264 | 120 | 298 | 772 | 13.9 / 33.5 |
| 2304x1440 | HEVC | none / 90 / 120 | 340 / 257 / 291 | 1127 / 853 / 966 | 12.6 / 34.1 (none) |
| 2304x1440 | H.264 | none / 90 / 120 | 343 / 272 / 258 | 1138 / 904 / 855 | 12.7 / 21.6 (none) |

- It accepts every operating rate up to 120 and delivers 2 to 4 times the 120 Hz need (a 120 Hz stream of 2400x1080 needs about 311 MP/s) in the worst row, so
  the decoder does not limit 120 Hz on this phone either.
- Asking for an operating rate made it slower in every row (about 260 to 300 pictures/s against 340 to 466 with none): the rate lets the decoder clock
  itself down to what it was told it needs. Throughput stays well above the need, so it only matters for latency (p50 14 to 17 ms with a rate, 9 to 13 without).
  Whether the lower clock costs latency in the live session is not measured here.

## Coded picture size (step 3 of the high-refresh work)

The virtual output keeps the phone's native size, but the picture that is encoded and sent can be smaller: `pdispd -s PERCENT` (25 to 100, default 100) or
`pdisp set coded_scale_percent N` (used from the next session). The encoder's colour conversion (VAAPI VPP, high-quality scaling) scales the capture to
the coded size, and the phone stretches the decoded picture over its screen, so nothing else changes: touch coordinates are fractions of the screen, and the
SETUP and RECONFIGURE messages already carry the stream size apart from the display size. 83% of 2304x1440 is 1912x1192, 50% is 1152x720; each side is a
multiple of 8 and at least 64 (`daemon/codedsize.c`).

- **Why it is a setting and not picked automatically.** The decoder ceilings above (about 1.1 GP/s on both devices, a 100 Hz stream of 2304x1440 needs
  0.33) leave no reason to reduce the size for the decoder, so the default stays native. A smaller picture saves encode time and bitrate when the link or
  the PC is the limit (text is the first thing to soften).
- **Checked:** `tests/test_codedsize.c` (the sizes), and the loopback through the real pipeline at 50% (meson test "m4 loopback ... coded picture at 50
  percent"): the viewer decodes 1152x720 at 58 fps with one keyframe, and the picture is the whole desktop at half size. The pixel-exact pattern and stamp
  checks of the normal loopback cannot hold after scaling and are skipped in that variant. Not done: the tray app has no control for it yet, and the
  picture quality and encode time at 90 or 120 Hz were not measured on a phone.

## Auto refresh rate, and the pointer-wiggle case (Tab S9 FE over Wi-Fi, real session, 2026-11-30)

Step 5 of the high-refresh work: the default cap is now auto (the device's best rate, 90 Hz on this tablet), with the governor stepping down and a slow
upward probe (`docs/lifecycle.md`). A real session with a test build (own config directory, a throwaway daemon, the live niri session) showed three things.

1. **The target bitrate collapsed whenever the pointer moved on a still screen, and the governor then called 90 Hz a failure.** The pointer makes a stream of tiny
   pictures at the full 90 a second. Wi-Fi delay rose (the phone reported 70 to 200 ms), the controller counted that as congestion and cut the target by up to
   40% every 100 ms, and capped it at 85% of the phone's receive rate, which for tiny pictures is 0.6 Mbit/s: 40 fell to the 2 Mbit/s floor within two seconds
   while the daemon was sending about 1. `low_rate` (target under 6 Mbit/s) then marked the ticks bad and 90 Hz was dropped to 60.
   Fixed in `proto/vsend.c`: the sender measures what it really puts on the link (`vsend_sent_kbps`, shown in the daemon log as "sending N"), and a cut for delay
   or loss needs that to be at least a third of the target and to have lasted 3 seconds (the first seconds of a load are a wake-up: keyframes and late frames).
   Tested in `tests/test_stream.c`. After the fix the target stayed at 40 Mbit/s through the whole wiggle.
2. **The governor excuses the wake-up.** The first three busy ticks after a nearly still stretch (under 35% of the frames the rate would give), after the
   session starts and after a reconfiguration prove nothing and are skipped (`ratestep_tick`, tested). Decisions take up to 6 s longer after those events.
3. **What is left is real: 90 Hz with the pointer moving does not hold on this tablet over this Wi-Fi.** In the run after the fixes, 14 s of wiggling gave 223 lost
   frames, 24 keyframes, the phone's one-way delay at 115 to 217 ms and decode up to 65 ms while the daemon sent 2 to 15 Mbit/s; the governor then stepped down
   to 60 Hz, where the same wiggling was clean (0 lost, 3 ms). The full-motion pattern at 90 Hz is clean on the same link (35 Mbit/s of steady traffic, see
   above), so the link can carry the rate; what differs is sparse traffic at 90 pictures a second. Suspects, not tested: the tablet's Wi-Fi radio or CPU
   dropping into idle states between sparse packets, and the keyframes that follow the first losses adding bursts. Not tried: the same wiggle over USB, or with
   a steady filler stream to keep the radio busy.

### The 90 Hz pointer case: what was ruled out (same session series, 2026-12-01)

The fixes above stopped the bitrate collapse and made the step-down fast (about 3 s after the pointer starts moving, instead of 15 s), but 90 Hz with the pointer
moving after a still stretch still fails on this tablet over this Wi-Fi. Measured so far, all with real sessions and the pointer wiggled by hand after about
25 s of a still screen:

| tried | result |
|---|---|
| the tablet's decoder alone (paced decode benchmark: trickle then 90 pictures/s, both codecs, with and without the operating rate) | latency 10 to 16 ms; one run in about nine showed a 50 to 180 ms stall that did not repeat. Not a systematic cause |
| the phone's receive loop (new `SOCKWAIT` and `SLOWEST PASS` log lines: kernel receive timestamps, time per pass split by section) | before the step-down the loop's slowest pass was under 60 ms and datagrams waited under 30 ms in the socket buffer. The 250 to 310 ms passes in the logs are the step-down itself (`RECONFIGURE` reopens the decoder) |
| static refinement (`-F 0`) | fails the same way |
| a keepalive every 5 ms while the screen is still (`PDISP_KEEPALIVE_MS=5`) | fails the same way |
| 60 Hz from a cold start | the same wake-up glitch (24 frames lost, 80 ms delay) but it stays short: no keyframe storm, no step-down, clean in about 6 s |

What the logs show at the start of the wiggle at 90 Hz: the PC sends 12 to 17 Mbit/s for the first 2 s (the still screen was at 0.3), the phone's one-way
delay goes to 60 to 100 ms and then 200 to 360 ms, 25 to 55 frames are lost per 2 s, and the PC forces keyframes (254 KB each; 7 of 9 forced by its own
"too many unresolved frames" rule, none asked for by the phone), which makes it worse. Steady full-motion traffic at 90 Hz on the same link is clean, and so is a
steady wiggle after the fall back to 60 Hz. The leading explanation, not proven: the Wi-Fi link (or the tablet's radio) copes badly with a sudden jump in
load after being idle, and 90 Hz puts enough frames in flight during that delay to turn a short glitch into a cascade. Not tried: the same case over USB (no
radio), a ramping pacer that spreads the first burst, smaller keyframes (VBV), and the test with a different access point or band.

The phone's diagnostics stay in the app: `SOCKWAIT`, `SLOWEST PASS` and its `where:` line are in the 5-second log (tag `pdisp`); the daemon logs the cause of each
keyframe, the largest picture per interval and the rate it really sends. `tests/bench_decode.sh` and the `--es bench` extras (`docs/app.md`) reproduce the decoder
runs.

### The 90 Hz pointer case over USB, and what it showed (2026-12-01)

The same wiggle after a still stretch fails over the USB cable too, so it is not the Wi-Fi. That moved the search to the tablet. Findings, each from a real
run with the pointer wiggled by hand:

- **The phone's receive thread stalls at the onset.** Over USB the slowest pass of the loop was 196 to 203 ms, with 178 to 185 ms of it inside `decode_cb`
  handling 36 to 39 frames at once, about 5 ms a frame. The split of a slow pass (105 ms, 17 frames): `queueInputBuffer` 36 ms, asking for a buffer 10 ms, copying
  7 ms, `drain_output` 46 ms, the decoder never busy. Each call into the codec is IPC to the codec service and costs about 5 ms a frame right after the tablet
  has been idle (0.3 ms is normal), even in calm passes at 60 Hz `queueInputBuffer` costs 2 to 5 ms. At 90 Hz that is half of the thread's time before
  anything goes wrong. Frames that wait past the 100 ms give-up time are counted lost.
- **The PC made it worse with keyframes.** A keyframe is 254 KB and took the tablet 60 to 80 ms to decode (six frames at 90 Hz). The PC forced one when more than
  about 27 frames were unresolved, which is what lateness looks like, so lateness was answered with the one picture that adds the most (idr 1 to 15 within 8 s).
  `vsend_must_idr` now asks only when the receiver has stopped resolving frames for 250 ms (`resolve_progress_us`; `tests/test_stream.c`,
  "late frames are not answered with a keyframe"). Over USB the keyframes forced by unresolved frames dropped from 9 to 0 in a 12 s run.
- **Changes made on the phone.** `decode_cb` no longer waits for a decoder input buffer: it returns `VRECV_DECODE_BUSY` and the receiver keeps the frame, in
  order, and offers it again on its next tick (`proto/vrecv.c`, tested with a decoder that takes one frame per 6 ms, also with 2% loss). The receive thread runs
  at nice -8 and has an ADPF performance hint session. Together they removed the stall from the first 2 s of the wiggle (lost 0 and a delay of 10 to 20 ms in
  the first ticks, where it was 19 lost and 266 ms).
- **Still failing.** After those first ticks the stream falls behind again (lost 33 to 69 per 2 s, the phone's delay about 125 ms, 52 to 66 pictures a second
  presented with about 30 a second dropped "to catch up"), and the daemon steps down to 60 Hz about 3 to 6 s after the pointer starts moving.
- **Ruled out in this round:** the panel (SurfaceFlinger's active mode stayed at 90 Hz for the whole wiggle and changed to 60 only after the step-down), the radio
  (same failure over USB), refinement, keepalive traffic, the decoder's throughput.

So 90 Hz holds under sustained motion and with a steady pointer, and falls back to 60 Hz within seconds when the pointer starts moving after a still screen on this
tablet. The remaining suspect is the phone's per-frame cost of feeding the codec (about 5 ms) on a thread that is also receiving and acknowledging; the next step
would be to move the codec feeding and draining to its own thread so that receiving and feedback never wait on codec IPC. Not done.

## Where the delay of a pointer movement went, and what fixed it (Tab S9 FE, USB and Wi-Fi, 2026-12-06)
Wiggling the pointer after a still screen at 90 Hz. The phone's `LATENCY` line (capture to the screen) is the figure that matches what a hand feels.

| | capture to screen p50 / p95 |
|---|---|
| before | about 80 / 170 to 200 ms |
| after the two sender fixes, USB | 38 / 59 ms |
| after the two sender fixes, Wi-Fi | 35 / 41 to 59 ms (still screen: 27 ms) |

Both causes were in the PC's sending, not in the link or the phone:
- The pacer's catch-up credit was a fixed 2 ms. The daemon loop spends about 7.5 ms of each 11 ms frame encoding and sends once a frame, so each pass
  sent about 12 packets (11 Mbit/s of a 60 Mbit/s pace). A queue of 1000 packets built up and the first packet of a picture left 100 to 450 ms after it was
  handed over. The credit is now half a frame interval (a whole interval made bursts the controller read as delay). `test_pacer_with_a_busy_loop`
  reproduces it: the queue reached 1.35 MB with the old cap.
- With several display updates waiting, the loop encoded all of them before it sent anything, so the first picture waited for the encodes of the
  others (15 to 25 ms). Each picture's packets now go out right after its encode (`send_due`).

What is left of the 38 ms: encode about 7.5 ms, sender wait about 8, link 1 to 4, decoder 12 to 17 ms and the wait for the next screen refresh (up to 11 ms at 90 Hz).

Decoder, measured on the tablet (no change worth keeping, step 6 of the high-refresh work):
- Decode latency barely follows the picture size (14.1 ms at 100%, 12.5 ms at 75%): most of it is the decoder's own pipeline depth.
- Vendor keys the decoder lists (`display-delay`, `dpb-num`, `extra-buffer-num`, `reorder-timestamp`, `decode-order`), each tried alone in the paced decode benchmark:
  no difference from the baseline (about 13 ms against 13 ms, run to run spread of 1 to 3 ms). They are vendor-specific, so none is used.
- A stream with 2 reference pictures instead of 7: no difference either.
- H.264 against HEVC, still screen: decode 7.8 against 10.8 ms at the median but a worse tail (p95 16.9 against 13.7 ms); not clearly better.

### One new picture per frame interval (Wi-Fi, same session type, 2026-12-06)
The virtual output ran at 90.001 Hz, yet the compositor delivered about 124 display updates a second while the pointer moved, and every one was encoded.
The phone can show only one a frame interval, so it skipped about 11 pictures a second (mean over a wiggle run) and the encoder ran at 93% load.
The daemon now holds a new capture that comes more than a tenth of an interval early and encodes the newest screen at the next slot
(`frames_coalesced`, logged in `pictures this interval`). Over Wi-Fi: 80 new captures a second, 0.08 skipped a second at the phone, capture to
screen 27 to 29 ms at p50 and 31 to 41 ms at p95 (35 and 41 to 59 ms before). The stream stayed at 90 Hz.

### Time-based backlog on the phone (step 7, Wi-Fi wiggle, 2026-12-06)
Pictures out of the decoder each get the next slot on the presentation grid; when the grid is more than a budget behind, the oldest are dropped. The budget was
1.5 frame intervals, which is 12.5 ms at 120 Hz and so shorter than the 20 to 35 ms spread of arrival times seen on Wi-Fi. It is now a time:
1.5 intervals plus twice the measured spread of the gaps between pictures, at most 40 ms (`android/app/src/main/cpp/jitter.h`, `tests/test_jitter.c`).
The budget only matters after a burst, never in steady state, so it costs no latency when the link is calm. Measured at 90 Hz over Wi-Fi it changes nothing
(0.06 pictures a second skipped, capture to screen 28 ms at p50 and 36 ms or less at p95); the case it is for, 120 Hz on Wi-Fi, is not measured yet.

### 120 Hz on the Pixel 8a over USB (2026-12-06)
The probe finds HEVC and H.264 both holding 120 Hz; the session ran at 1080x2400@120 without a step-down during a pointer wiggle. Capture to screen:
18 to 19 ms at p50, 25 ms or less at p95 (still screen 18 ms). The daemon cost 5% of a core. Finding: the first version of the one-picture-per-interval limit held
early captures but woke the loop only at the next display update or after a rounded-up millisecond, so the phone showed 92 pictures a second of 120 and then
108. The loop now waits with `ppoll` to the microsecond for the due time of a held capture or a packet (`refresh_due_us`, the pacer's due time): the phone shows 118 a second.
