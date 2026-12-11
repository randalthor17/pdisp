# The Android app

Jetpack Compose with Material 3 (colours follow the wallpaper on Android 12 and newer, light and dark follow the system). The video is a `SurfaceView`
under the Compose screens; the native session (`android/app/src/main/cpp/session.c`) is unchanged apart from a structured status (`nativeInfo`: stage,
pairing code, live numbers).

## Screens
| Screen | What it does |
|---|---|
| Start | A USB card (what to do, or the USB state: waiting for the cable, charging-only advice, waiting for permission), the saved PCs (each says Paired or Not paired and has a **Pair** or a **Connect** button; the menu renames or removes one), "Pair over USB" and "Connect over USB" buttons on the USB card (shown while a PC is connected by cable), a "Found on your network" list (PCs announced over mDNS; one tap adds and connects), **Add a PC** (address, optional name, for a PC that is not found; the keyboard opens only in that dialog), a "No PC yet" guide with three steps, and the last problem in a card with what to try (`explain()` in `Session.kt` turns the native text into a title and a hint). Settings are behind the gear. |
| Connecting | Progress and what is happening (connecting, securing, waiting for the PC's monitor, starting the video, or "lost the PC, reconnecting (attempt N)"), Cancel. |
| Pairing | The code to compare with the PC's dialog, in large type. Cancel. Shown during the Pair step only. |
| Streaming | The picture, edge to edge, system bars hidden. Every touch and pen event goes to the PC. **Back** opens a small menu (connection, picture size and rate, statistics switch, Disconnect, Close); Back again closes it. An optional statistics line sits in a corner and lets touches through. |
| Settings | **Find PCs on the network** (off: the app does not browse; add a PC by its address) and **Use the USB cable** (off: the USB card says so and nothing touches the cable), then keep the screen on, full brightness while streaming (this app's window only; on by default), palm rejection, statistics, the highest refresh rate this device offers the PC (Auto or one of the display's rates), the video codecs it offers (an HEVC and an H.264 switch; one always stays on, and one without a hardware decoder is disabled), forget this device's pairing (deletes its key and trusted PCs), about. |

## Behaviour kept from before
**Pairing and connecting are two steps** (`docs/protocol.md` 2.3, `docs/security.md`). Pair is the one-time trust step: the PC's user accepts, comparing the code, and both sides store the other's key; no session starts. Connect starts a session with a paired PC, and the PC's user is asked to accept *every time* (the app waits, up to 30 s: "Waiting for the PC's user to accept this connection"). The app does not connect to a PC it has not paired. A PC that forgot this device answers "not paired", and the app then shows the PC as Not paired again.

**Forgetting.** A saved PC's menu has Forget the pairing (the PC stays in the list as Not paired) and Remove from the list (which also forgets the pairing); Settings has Forget this device's pairing for all, and the menu of a running session (Back) has Forget this PC and disconnect. If a session with that PC is running, it is ended and the PC is told to forget this device too (FORGET); a PC that forgot this device tells the app, which then shows it as Not paired.

Connecting survives a lost link (reconnect with backoff up to 5 s); leaving the app or locking the screen tells the PC why; an address chosen on purpose replaces
a USB session that nobody answers; stopping a session never blocks the UI thread (`docs/usb.md`); USB attach starts the app and shows the USB card, and nothing connects until you tap **Connect over USB** (or **Pair over USB** the first time);
rotation is reported to the PC.

## Checked on a Galaxy Tab S9 FE (Android 17)
Start, connecting, pairing (the code matched the PC's), streaming over Wi-Fi and over USB, the Back menu, Disconnect, the settings screen, the Add dialog,
rotation through `tests/m5_rotate_check.sh` (62 fps afterwards), touch reaching the virtual monitor at the exact position. The last-used label updates.

## Not done or not checked
- **The phone layout** (Pixel 8a) with this UI: no phone was attached while it was written. The screens are one centred column up to 640 dp, so they should fit.
- The light theme, TalkBack and large font sizes were not looked at.
- Discovery of PCs is automatic (mDNS, `docs/discovery.md`). Not covered there: IPv6, and Android 17's local-network permission.
- While streaming there is no way to open the menu except Back (a gesture-navigation back swipe works too); a three-finger gesture or an edge handle was not added
  because the PC's own gestures use touches.
- On a tablet with a floating keyboard the keyboard can cover the Add dialog's Pair button; the keyboard's own Go key still works.

## APKs from GitHub Actions, and signing
`.github/workflows/android.yml` builds `assembleRelease` on every push to `master` that touches the app, on pull requests, on a `v*` tag, and by hand
(Actions tab, "Run workflow"). The APK is an artifact of the run (`pdisp-apk`); a `v*` tag also makes a GitHub release with it attached.

**Why the signature matters.** Android installs an update only over an app with the *same signing key*. Sign every release with one key you keep, or
each new APK has to be installed after uninstalling the old one (losing its paired keys and saved PCs). The key is not in the repository.

**One-time setup (on your machine):**
```
keytool -genkeypair -v -keystore pdisp-release.jks -alias pdisp -keyalg RSA -keysize 4096 -validity 10000
base64 -w0 pdisp-release.jks | gh secret set PDISP_KEYSTORE_B64
gh secret set PDISP_KEYSTORE_PASSWORD     # the store password you chose
gh secret set PDISP_KEY_ALIAS             # pdisp
gh secret set PDISP_KEY_PASSWORD          # the key password (same as the store's if you pressed Enter)
```
Keep `pdisp-release.jks` and its passwords in a password manager as well: if the key is lost, nobody can update installed copies in place.
The secrets are only given to runs of this repository; pull requests from forks get none and build with the throwaway debug key instead
(the run's log shows the signer either way: `apksigner verify --print-certs`). Locally, `PDISP_KEYSTORE=... PDISP_KEYSTORE_PASSWORD=... PDISP_KEY_ALIAS=...
PDISP_KEY_PASSWORD=... android/build.sh assembleRelease` signs the same way; without them the release build uses the local debug key.
Releases to Google Play would use Play App Signing instead and are not set up.

## Decode benchmark
For measuring a device's decoder (`docs/quality.md`, "Decoder ceiling"): `tests/bench_decode.sh RECORDING hevc|h264 WIDTH HEIGHT [RATE...]` pushes an Annex B recording (one
slice per picture) to the app's files directory and starts `MainActivity` with `--es bench FILE --es codec hevc|h264 --ei width W --ei height H [--ei rate HZ] [--ei seconds S]`.
The app decodes the file in a loop for S seconds (default 10) without showing it, logs one result line (tag `pdisp`) and writes it to `bench-result.txt` beside the recording. Only
a file name is accepted, so nothing outside the app's own directory is read.
`--es bench probe` instead of a file name prints which of the display's refresh rates each codec's decoder holds (the limits the app sends in HELLO), for example
`probe 2304x1440 rates [90000, 60000, 30000]: HEVC 90 Hz, H.264 90 Hz`, in the log and in `bench-result.txt`. It needs no PC.

## Camera cutouts
While streaming, the picture stays out of the display cutout (camera hole, notch). The app reports the size of the usable area to the PC (the window's size minus the cutout's insets, rounded down to a multiple of 8, for the current rotation), so the PC's monitor for that device has exactly the pixels that are seen: a Pixel 7 reports 1080x2264, not 1080x2400. The SurfaceView is padded by the same insets, the cutout area is black, and touches are mapped against the view, so they still land where they should. A device without a cutout reports its full size. Checked on a Pixel 7 in portrait and landscape; the Tab S9 FE has no cutout.
