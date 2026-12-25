# The control socket

`pdispd` listens on a Unix socket so a GUI, a tray applet or a script can see what it is doing and ask it to do things. The pdisp GUI uses it, and
`pdisp` (the command `pdisp status`, `pdisp set` ...) is a small command-line client for it.

- **Where**: `$XDG_RUNTIME_DIR/pdisp/control.sock` (mode 0600 in a 0700 directory). `-C PATH` chooses another path, `-C none` turns it off. Only the
  same user may connect (`SO_PEERCRED`). If another daemon of that user is already listening on the path, a second daemon leaves it alone and runs without
  a control socket (so a test daemon cannot take over the real one).
- **Threading**: the server has its own thread. The streaming loop copies a snapshot into it about once a second and never waits for a client.
- **Format**: one JSON object per line, both ways. The commands are flat objects of strings, numbers and booleans.

## Events (daemon to client)
| event | when | fields |
|---|---|---|
| `hello` | on connect | `version` ("1") |
| `state` | on connect, on a change, otherwise at most 4 times a second while numbers move | `usb`, `net`, `port`, `usb_state` (`off`, `waiting`, `accessory`), `session` (null or `device`, `transport` (`usb`, `network`), `codec` (`hevc` or `h264`), `width`, `height` (the virtual output), `coded_width`, `coded_height` (the encoded picture), `refresh_hz`, `seconds`, `fps` (pictures sent per second, refinement included), `bitrate_mbps`, `queue_ms`, `phone_queue_ms`, `phone_decode_ms`, `frames_lost`, `idr_frames`, `repair_packets`), `monitor` (null or `connector`, `grace`: kept for a lost device), `sessions` (every device the daemon serves, one entry each: `id`, `connected`, the fields of `session` when connected, and its own `monitor`; `session` and `monitor` above are the first entry that has one, for clients that know of one device only; there is one entry while the daemon serves one device), `config` (`refresh_cap_hz`, `bitrate_kbps`, `max_bitrate_kbps`, `grace_secs`, `refine_frames`, `coded_scale_percent` (25 to 100), `max_devices` (how many devices the daemon serves at once, 0 to 8; set with `set max_devices N`, used from the next start), `codecs`: `hevc,h264`, `hevc` or `h264`, `discovery`: the PC announces itself on the network, `usb_enabled`: it looks for cables, `usb_capable`: it was started with `-u`), `initiate` (only while there is something to say: what the connection the PC started is doing, e.g. "waiting for SM-X510 to accept the connection", "SM-X510 refused: ...") |
| `pairing` | a device asks something of the user, every time, to clients that sent `subscribe` with `"pairing":true` | `id`, `kind` (`pair`: store its key, with a code; `connect`: a paired device wants a session now, no code), `name`, `fingerprint`, `code` (six digits for a pair: the device shows the same; `000000` for a connect) |
| `pairing_done` | the request was decided or timed out | `id`, `result` (`always`, `once`, `deny`, `timeout`) |

## Commands (client to daemon)
Every command may carry a `"req"` string, which comes back in the reply. A reply is `{"reply":"<cmd>","ok":true|false,"req":...,"error":"..."}` plus fields.

| command | effect |
|---|---|
| `{"cmd":"get_state"}` | reply, then a `state` event |
| `{"cmd":"subscribe","pairing":true}` | this client receives pairing requests; with a client subscribed the daemon asks the GUI and not the prompt command (`-A`) or the terminal. Without one it falls back to those. |
| `{"cmd":"pair_answer","id":7,"answer":"always"}` | `always`, `once` or `deny`; refused if the request is gone or already answered |
| `{"cmd":"set","key":"discovery","value":"off"}` (and `usb`) | the two switches, `on` or `off`, effective **at once** and saved (`discovery=` and `usb=` in the settings file). `discovery` stops or starts the mDNS announcement and does not end a running session; `usb` stops or starts looking for cables (refused with an error when the daemon was not started with `-u`, or, for `discovery`, with `-M`). A saved `usb=0` survives a restart: `-u` says the daemon *may* use USB, the switch says whether it does. |
| `{"cmd":"nearby"}` | reply with `nearby`: `[{"name","address":"host:port","fingerprint","paired"}]`, the devices that announced themselves (`_pdisp-device._tcp`) while discovery is on |
| `{"cmd":"pair_device","address":"host:port"}` | the PC opens a connection to the device and asks for a pairing (docs/protocol.md 2.3b): the device's user accepts, then a `pairing` event (kind `pair`) asks the PC's user to confirm the code. Refused while a device is connected or another connection is being set up. Progress is in the state's `initiate` text |
| `{"cmd":"connect_device","address":"host:port"}` | the same for a session with a paired device; the PC's user is not asked again (they started it) |
| `{"cmd":"disconnect"}` or `{"cmd":"disconnect","id":N}` | end the session and remove the virtual monitor now (also while it waits for a lost device); with `id`, only the entry of `sessions` with that id, otherwise every one |
| `{"cmd":"devices"}` | reply with `devices`: `[{"fingerprint":"xxxx-xxxx-xxxx-xxxx-xxxx","name":"..."}]` |
| `{"cmd":"remove_device","fingerprint":"..."}` | revoke by prefix (at least 4 characters); reply `removed` |
| `{"cmd":"set_config","key":"refresh_cap_hz","value":"90"}` | validated, applied from the next session, and saved in `pdispd.conf` next to the keys; keys as in `config` above. Every value is text; all are whole numbers (`refresh_cap_hz` 0 means auto, no cap) except `codecs` (`hevc`, `h264` or `hevc,h264`) |

The settings file `pdispd.conf` (`key=value` lines in the config directory) is read at start; an option given on the command line (`-R`, `-b`, `-B`, `-g`, `-F`, `-c`) wins.

## pdisp (the control commands)
`pdisp status | watch [N] | devices | remove FINGERPRINT | set KEY VALUE | disconnect [ID] | pairing [SECS] | answer ID always|once|deny` (`-s SOCKET` to choose the
socket). Exit status 0 if the daemon said ok. `tests/m11_control_check.sh` drives all of it against a real daemon with a viewer as the device.

## Not in it yet
Streaming the daemon's log, changing options that need a restart (USB on or off, the port, the pairing mode), and several devices at once (there is one at a time).
