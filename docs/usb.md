# USB: access, modes and reconnecting

pdisp reaches a phone over USB with Android's accessory protocol (AOA): the PC asks the phone to switch to accessory mode, the phone's app
opens the accessory, and both ends then exchange bulk transfers. No USB debugging, no developer options, no adb, no root on the phone.
(`docs/spikes/m7-usb.md` has the measurements; `docs/lifecycle.md` what happens to the virtual monitor when the cable goes.)

## 1. The PC needs a udev rule (required)
Opening a USB device needs permission. A desktop session gets it for devices its rules know. With **USB debugging on**, systemd's built-in
Android rules happened to grant it (so every early test worked), but a normal phone has debugging off and then shows up as
`18d1:2d00` (accessory only) or with no rule at all, and `pdispd -u` fails with *Permission denied*. We measured exactly that on a Pixel 8a.

`contrib/udev/70-pdisp.rules` grants the logged-in user access (`uaccess`, no group needed) to
- the accessory ids `18d1:2d00` to `2d05` (accessory, with or without adb, audio, ...), and
- the common Android vendors in their normal mode (Samsung, Google, Xiaomi, Motorola, Huawei, OnePlus, Oppo, Vivo, Sony), because the
  switch request is sent to the device before it changes mode. A vendor not on the list needs a line added.

Install: see `docs/install.md` (the NixOS module does it itself): copy to `/etc/udev/rules.d/`, `udevadm control --reload`, replug. The packaged install (M11)
must do this itself. For a test without installing: `pkexec` copy it to `/run/udev/rules.d/` (gone at reboot).

## 2. Modes a phone can be in, and what we measured
Android resets its USB mode on every unplug (to charging only by default), and the user can pick another in the USB notification.

| Phone state when the PC asks | Seen as | Result |
|---|---|---|
| charging only, USB debugging **off** (the normal case) | accessory ids only after the switch | the switch is accepted; reconnect worked by itself every time (8 s after the replug) |
| charging only, debugging **on** (`18d1:4ee7`) | adb interface visible | accepted; 4 of 4 reconnects automatic |
| file transfer / MTP (`18d1:4ee2`) | | accepted |
| already in accessory mode (`2d00`/`2d01`) | | used directly; the app must be running to open it |
| a phone that hides itself completely until the user allows data | not tested | the app says "cable connected, but USB is charging only: choose File transfer"; the daemon logs the same advice after three unanswered requests |

Not tested: other vendors, RNDIS/tethering and MIDI modes, USB hubs and docks, Android versions other than 17.

## 3. Things that go wrong, and what we found
- **The device stays open after a pull.** The app's thread blocked in the accessory driver's read kept `/dev/usb_accessory` open, and
  Android's USB service then logged `could not open /dev/usb_accessory` and ignored every later request to switch, whatever mode the user
  picked. Fixed: the app closes the descriptor and interrupts the blocked read (a signal; `proto/usbmux.c`).
- **The USB switch.** `pdisp set usb off` (or the GUI's Settings) stops the daemon looking for cables and switching devices at once, and `usb on` starts again; a running session goes on. It is saved, so an off survives a restart even though `-u` is still on the command line (`-u` says the daemon may use USB, the switch says whether it does).
- **Repeated switch requests.** The switch takes about a second; each new request restarts it, so polling every half second never
  finished. The daemon now waits 5 s between requests.
- **Leaving the app ends the session on purpose.** Opening a system screen on top of the app (the USB mode chooser) stops the app's
  surface, so the session is closed "on purpose" and the monitor is removed at once (lifecycle design). It reconnects when the app is back.
- **The cable never connects by itself.** Plugging in (the PC switching the device to accessory mode) starts the app, which shows a USB card; a session over the
  cable starts only when the user taps **Connect over USB**, and the PC's user is asked to accept it every time. The first time, **Pair over USB** is the one-time
  trust step. So a Disconnect, from either side, is never undone by the cable or by opening the app. A session that was lost (the cable jiggled) is retried, as
  always: that is the user's wish still standing, not a new connection. The app hears plug-ins and unplugs through `ACTION_USB_ACCESSORY_DETACHED` and on resume.
- `PDISP_USB_DEBUG=1` makes the daemon print what it does to each USB device.

## The app freezing ("pdisp isn't responding") with an unanswered USB session
A phone left in accessory mode, with a PC that listens on Wi-Fi only, connects over USB and waits 10 s for a handshake nobody answers. Typing an
address and pressing Go during that wait stopped the session on the UI thread, which joined the session thread, which sat in the handshake read (up to
10 s) or in a write to an accessory the host never reads: Android showed the ANR dialog after 5 s. Fixes:
- `nativeStop` shuts down the control socket first, which wakes a blocked handshake at once.
- `usbmux_stop` interrupts the write thread with SIGUSR2 as it already did the read thread, waits at most 0.5 s, and detaches it if it is still stuck.
- An address typed and confirmed on purpose replaces a USB session (`MainActivity`).
Cancelling while the app is still connecting to an address that does not answer (the same freeze) is fixed too: the connect runs in 100 ms steps and ends when the user cancels (`net_tcp_connect_cancellable`, 10 s limit). Still blocking: resolving a host name (an IP address is not affected).

## Moving between the cable and Wi-Fi
With `pdispd -u -W` (the NixOS module's `usb = true`) both ways are open at once, and a session moves between them:

- **Cable plugged in during a Wi-Fi session:** the daemon notices an Android device it could use (`usblink_nudge`, every 3 s, only while a network session runs and no
  device is in accessory mode) and asks it to switch to accessory mode. Android starts the app with the accessory, and the app leaves Wi-Fi the way a lost link
  is left (CLOSE reason 3: the PC keeps the monitor for the grace period) and connects over the cable. The same device gets the same monitor back; if the
  stable rate learned for USB differs from the one on Wi-Fi, the monitor is reconfigured once.
- **Cable unplugged during a USB session:** the app falls back to the PC it used last (if it has one) within a moment.
- **Wi-Fi lost while the cable is in:** the app tries the cable first, then alternates, two tries each, so a dead way is not insisted on.
- A "busy" answer while reconnecting is retried (up to 7 times): the PC may not have noticed yet that the old link is dead.

Not covered: a device that is plugged in but whose USB mode is "charging only" does not accept the switch (the daemon logs it once); several tablets at once.
