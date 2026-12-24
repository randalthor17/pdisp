# pdisp protocol, version 3 (draft 1)

Status: reviewed; the open questions at the end are settled (section 8). Implementation in progress: the wire codecs are in
`proto/` (M4). Still subject to change while the congestion control and the secure handshake (M6) are designed.
The design follows from the M0 spikes (`docs/spikes/`): Wi-Fi is the main transport, so loss and congestion must not
stall or corrupt the picture, and the encoder can recover from loss without a keyframe
(`encoder_invalidate_from`, bit-exact for up to 5 lost frames).

All integers are little-endian. "PC" is the daemon, "phone" is the Android app (also a tablet).

## 1. Layers and channels

| Channel | Transport | Direction | Carries |
|---|---|---|---|
| Control | TCP, one connection | both | handshake, setup, reconfiguration, cursor shapes, liveness, close |
| Media and feedback | UDP, one socket pair | both | video, cursor position, keepalive, feedback, input, time sync |

- The phone opens both: it connects the TCP control channel, then sends the first UDP packet. The PC learns the phone's
  UDP address from that packet (firewall and NAT friendly) and answers from the same socket.
- Control is low volume and reliable, so TCP head-of-line blocking does not matter. Video, input and feedback are
  loss-tolerant and latency-critical, so they never share a TCP stream.
- Over AOA (USB), both channels share the one reliable bulk pipe pair, as link frames `u32 length` (little-endian, bytes after
  this field), `u8 kind` (0 = control stream bytes, chunked as read; 1 = one datagram), payload (`proto/usbmux.c`). Each side
  turns them back into a stream socket and a datagram socket, so everything above the transport is unchanged. FEC, NACK and
  retransmission have nothing to repair there but keep working (the receiver still acknowledges frames). The first datagram
  from the phone (HELLO_UDP) and READY are sent as on Wi-Fi.
- Security wraps both channels (`docs/security.md`): a Noise XX handshake on the control channel, then authenticated encryption of
  every control frame and every datagram (section 3.4). `security = none` exists for development only.

## 2. Control channel (TCP)

### 2.1 Framing

    u32 length     bytes after this field (type + flags + payload), at most 1 MiB
    u16 type
    u16 flags      reserved, 0
    ... payload

Unknown message types are skipped by length. Receivers must never read past `length`.

### 2.2 Messages

| Type | Name | Direction |
|---|---|---|
| 0x0001 | HELLO | phone to PC |
| 0x0002 | SETUP | PC to phone |
| 0x0003 | REJECT | PC to phone |
| 0x0004 | READY | phone to PC |
| 0x0005 | HANDSHAKE | both (one Noise message) |
| 0x0006 | PAIRING_REQUIRED | PC to phone |
| 0x0007 | PAIRED | PC to phone |
| 0x0008 | CONNECT_PENDING | PC to phone |
| 0x0009 | INTENT | PC to device (when the PC opened the connection) |
| 0x000a | ACCEPT | device to PC (a pairing the device's user accepted) |
| 0x000b | FORGET | either side |
| 0x0010 | RECONFIGURE | PC to phone |
| 0x0011 | RECONFIGURE_ACK | phone to PC |
| 0x0012 | DISPLAY_CHANGED | phone to PC |
| 0x0013 | BRIGHTNESS | PC to phone |
| 0x0020 | CURSOR_SHAPE | PC to phone |
| 0x0030 | PING | both |
| 0x0031 | PONG | both |
| 0x00ff | CLOSE | both |

Strings are `u16 length` + UTF-8. Lists are `u16 count` + elements. Every HELLO, SETUP and RECONFIGURE ends with
extension TLVs (`u16 type, u16 length, value`); unknown TLVs are skipped, which is how fields are added without a version bump.

**HELLO** (phone to PC, the first message after the secure handshake):

    u16 proto_min, u16 proto_max         supported protocol versions, this document is version 3
    string device_name
    u32 device_caps                      bit0 touch, bit1 stylus, bit2 hdr10, bit3 wide gamut, bit4 hlg
    u16 native_width, native_height      pixels, in the orientation the app will display
    u16 density_dpi                      used for the EDID physical size
    u8  orientation                      0 landscape, 1 portrait, 2 reverse landscape, 3 reverse portrait
    u16 inset_left, inset_top, inset_right, inset_bottom   safe-area insets in pixels
    list<u32> refresh_mhz                supported refresh rates in millihertz, e.g. 60000, 90000, 120000
    list<codec_offer> codecs             the video codecs the phone decodes in hardware (at least one): per entry `u8 codec` (1 = HEVC Main 8-bit, 4 = H.264 High; 2 = AV1, 3 = HEVC Main10 are reserved) and `u32 max_refresh_mhz`, the highest display rate in `refresh_mhz` that this codec's decoder holds on this phone (0: no limit known)
    u8  max_touch_points
    u16 max_udp_payload                  largest UDP payload the phone will accept and its path to the PC carries
                                         without fragmenting (from the route's MTU; 1472 when nothing limits it)
    string app_version
    u8  purpose                          0 connect (start a session; the key must be paired), 1 pair (only pair: no monitor is made); anything else is refused

**SETUP** (PC to phone, answer to HELLO):

    u16 proto_version                    chosen, within the phone's range
    u32 session_id                       random, identifies this session on UDP
    u16 udp_port
    u8  epoch                            starts at 0
    u8  security                         0 none (M4 only), 1 chacha20-poly1305 (M6)
    u16 width, height                    the size of the coded picture the phone decodes. Usually the mode of the virtual output (which may differ from the phone's native size); the PC may code it smaller (setting `coded_scale_percent`), and the phone then stretches it over its screen. Touch coordinates are fractions of the screen (0..65535), so they do not depend on it
    u32 refresh_mhz
    u8  codec                            the one the PC chose from the phone's list (see "Codec choice"): 1 = HEVC Main 8-bit, 4 = H.264 High
    u8  color_range, color_primaries, color_transfer, color_matrix    H.273 codes; v1: 0 (limited), 1, 13, 1
    u16 shard_size                       bytes of video payload per UDP packet: 1200, or max_udp_payload minus 64 when
                                         that is less (never below 512); the PC also counts its own route's MTU
    u8  fec_percent                      initial parity overhead
    u32 bitrate_kbps, min_bitrate_kbps, max_bitrate_kbps
    u8  dpb_frames                       references the encoder retains (7 in v1, so up to 5 lost frames recover without an IDR)
    bytes parameter_sets                 HEVC: VPS, SPS and PPS; H.264: SPS and PPS. Annex B (codec-specific data for MediaCodec; for H.264 the SPS goes in csd-0 and the PPS in csd-1)
    ... TLVs

**REJECT**: `u16 reason` (1 no common version, 2 not authorised, 3 busy, 4 unsupported display, 5 pairing denied, 6 pairing timed out, 7 not paired: pair first, 8 the PC's user refused the connection, 9 the PC's user did not answer in time), `string text`.
**PAIRED**: empty. Answer to a HELLO with purpose 1: the PC's user accepted and the PC stored the phone's key; the phone stores the PC's key too and the connection ends.
**INTENT**: `u8 purpose` (0 connect, 1 pair), `string name` (the PC's name, for the device's screen). Sent by the PC when **it** opened the connection (to a device it found on the network): see 2.3b. **ACCEPT**: empty, device to PC: the device's user accepted the pairing.
**FORGET**: empty. Either side, while a session is up: "I have forgotten your pairing". The receiver removes the sender's key from its list of paired devices and the session ends (the sender follows it with CLOSE reason 4). A side that forgets while the link is down cannot say so: the other side finds out at the next connection, when its CONNECT is answered REJECT 7 (not paired), and then shows the device or PC as not paired.
**CONNECT_PENDING**: empty. Answer to a HELLO with purpose 0 from a paired key: the PC is asking its user to accept this connection (so the phone can show "waiting for the PC"); SETUP or REJECT follows.
**READY**: empty. The phone has opened its UDP socket and configured its decoder; the PC then starts video with an IDR.

**RECONFIGURE** (PC to phone): the fields of SETUP from `epoch` on, with the `epoch` incremented, new parameter sets and
mode. The PC sends no video of the new epoch until it receives RECONFIGURE_ACK. The first video frame of an epoch is an IDR
and carries the `new_epoch` flag. Packets of an older epoch are discarded. A new epoch starts a new sender: **frame ids
and packet sequence numbers start again from 0**, and the receiver resets its state (and its delay baseline) with the epoch.
**DISPLAY_CHANGED** (phone to PC): the HELLO display fields again (rotation, new insets, window size). The PC decides whether
to change the virtual output (EDID reconnect or mode change) and replies with RECONFIGURE.

**BRIGHTNESS** (PC to phone): `u8 percent` (0..100). The host set the monitor brightness (over DDC/CI, see `docs/brightness.md`); the phone applies it to
the screen while it shows the picture. It is sent when the level changes and once after a connection if the host has set one earlier; a
phone that never receives it keeps its own setting. A value above 100 is ignored.

**CURSOR_SHAPE**: `u16 shape_id, i16 hot_x, i16 hot_y, u16 width, u16 height, bytes argb` (at most 128 x 128 x 4 bytes).
Cursor positions use shape ids (section 3.7).

**PING/PONG**: `u64 token` echoed back. Either side may send them (the phone every second, the PC every 2 s); a side that has seen
PONGs and then sees none for 6 to 8 s treats the control channel as dead. The UDP path has its own liveness (KEEPALIVE and feedback).
**CLOSE**: `u16 reason`, `string text`. Either side sends it when it ends the session. The reason tells the other side whether to try again, and
what the PC does with the virtual monitor (docs/lifecycle.md):

| reason | meaning | PC's monitor | the other side retries? |
|---|---|---|---|
| 0 normal | the phone left the foreground (Back, a system screen); it comes back by itself | removed at once | it is the phone that comes back |
| 1 screen lock | the phone's screen locked | removed at once | the phone reconnects when the screen is back |
| 2 replaced | another device took the session | removed at once | no |
| 3 error | the sender hit an error | kept for the grace period | as for a lost link |
| 4 user | the user ended it on purpose with Disconnect, on either side | removed at once | **no, nobody retries** |
| 5 going away | the PC is shutting down and may be back (a service restart; the daemon cannot tell a stop from a restart) | removed at once | retries for up to 60 s, then gives up |

A connection that just disappears keeps the monitor for the grace period (30 s by default) so the same phone can come back to it. A receiver applies
`proto_close_retry_secs(reason)`: 0 for 4 and 2, 60 for 5, and "as for a lost link" for everything else, including a reason it does not know, so a
newer PC never makes an older app give up or insist (reasons 4 and 5 are new in 0.5; an older daemon sends 0).

### 2.3 Pairing and connecting

Two separate steps, each asked of the PC's user every time (the phone's own button press is its consent; when the PC starts a connection, which comes with
discovery from the PC side, the phone's user is asked in the same way).

    PAIR (purpose 1)                                   CONNECT (purpose 0)
    HANDSHAKE x3, HELLO {purpose = 1}                  HANDSHAKE x3, HELLO {purpose = 0}
    key already paired: PAIRED                         key not paired: REJECT 7, the connection ends
    else PAIRING_REQUIRED, both screens show the       key paired: CONNECT_PENDING, the PC asks its user
    same six-digit code; the PC's user accepts:           accepted: the session starts (2.4 below)
    PAIRED (both sides store the key) or REJECT 5/6       refused: REJECT 8, no answer in time: REJECT 9
    the connection ends: no monitor was made

The phone also refuses to connect to a PC whose key it has not paired (it is told which key the handshake proved). `pdispd -P accept` is for
development: it pairs and accepts without asking, and logs a warning. `-P deny` refuses unknown devices.

### 2.3b When the PC starts the connection

A device that has discovery on announces itself over mDNS (`_pdisp-device._tcp`, with its key fingerprint) and listens on the announced TCP port while its app is open. The PC
finds it, and its user can start a pairing or a connection from the PC. Who opens the TCP connection decides the roles of the **handshake** (the PC is the initiator
here, the device the responder); the roles of the **video** do not change: the PC encodes and sends, the device decodes. Both users are asked every time: the one who
started it by starting it, the other by a dialog.

    PC starts a PAIR                                       PC starts a CONNECT
    TCP connect to the device, HANDSHAKE x3 (PC initiates)  same
    INTENT {pair, PC name}                                  INTENT {connect, PC name}
    device's screen: the code, Pair / Refuse                the device has this PC's key paired, else REJECT 7 (and the PC
    device's user accepts: ACCEPT (refuses: REJECT 5)       is told to pair first)
    PC's user confirms the same code (a dialog)             device's screen: Connect / Refuse; no answer in time: REJECT 9
    PAIRED (the PC stored the key); the device stores       device's user accepts: HELLO, and from here as in 2.3a: the PC
    the PC's key; the connection ends                       answers SETUP (no question to the PC's user: it started this)

The PC refuses to start a CONNECT to a key it has not paired (it does not ask the device). A device that already streams answers REJECT 3 (busy).
The device's answer comes from its user, so a locked device or one whose app is not open is not reachable: it is not listening, and it is not announcing.

### 2.3a Session establishment

    phone                                   PC
      TCP connect  ------------------------>
      HANDSHAKE x3 (Noise XX, plain frames) <->   both sides now hold keys and each other's static key
      (from here every control frame and datagram is encrypted)
      HELLO  ------------------------------>      the PC checks the phone's key against its authorised devices
      <---------------- PAIRING_REQUIRED          only for an unknown key, when the PC's user is being asked (compare the codes)
                                            creates or reconnects the virtual output from the HELLO display fields
      <------------------------------ SETUP   (or REJECT)
      opens UDP, configures the decoder
      UDP: HELLO_UDP {session_id} ---------->
      READY (TCP)  ------------------------->
      <---------------------- UDP: IDR video, KEEPALIVE
      <--------------------------> steady state

The virtual output (and its EDID, from the HELLO display fields and the paired device key) exists before SETUP is sent,
because SETUP carries the real mode; the compositor modeset takes about a second, so the phone shows "connecting".

### 2.4 Codec choice

The phone lists in HELLO the codecs it decodes in hardware (and that the user left on in its settings), each with the highest display rate its decoder
holds for that codec (found with throwaway decoders and the operating-rate ladder: a vendor refuses an operating rate it cannot reserve, and that can differ
between HEVC and H.264). The PC has its own setting of allowed codecs (`pdispd -c`, `pdisp set codecs`). **The PC chooses the codec and the rate
together**: for each codec in both lists the rate it reaches is the highest display rate within the user's cap, within what the device was found to
sustain, and within that codec's own limit; the codec that reaches the highest rate wins, and HEVC wins a tie (the same picture takes fewer bits). The
choice goes in SETUP (`codec` and the mode). It tries the next codec if the encoder for the first cannot be opened. The choice is made once per session: a
RECONFIGURE keeps it. If the two lists have nothing in common the PC answers REJECT (reason 4) with a text that names both sides, and creates no output.
A phone must not accept a SETUP whose codec it did not list.

H.264 here is High profile, progressive, CABAC and 8x8 transform, no B-frames, one reference picture per slice. It carries the same loss recovery as HEVC:

- `pic_order_cnt_type` 2 (decode order is output order; POC is twice `frame_num`), `max_num_ref_frames` 6, sliding-window marking: the decoder keeps the last six
  pictures, as the encoder does (`dpb_frames`).
- `gaps_in_frame_num_value_allowed_flag` 1: a picture the phone never received leaves a gap in `frame_num`, which the decoder fills with "non-existing"
  frames, so decoding goes on without an IDR.
- A P slice predicts from the previous picture by default. To predict from an older one (reference invalidation after a loss) the slice header carries a
  reference list modification (`abs_diff_pic_num_minus1`) that puts that picture first.
- The size is coded in whole macroblocks (16x16); a size that is not a multiple of 16 is cropped by the SPS.
- `frame_num` is 8 bits and counts the pictures since the last IDR; consecutive IDR pictures use different `idr_pic_id`.

## 3. Media channel (UDP)

### 3.1 Common packet header (16 bytes, then the payload, then the 16-byte AEAD tag when `security = 1`)

    u32 session_id
    u8  type
    u8  flags         bit0 retransmission or repair packet, others reserved
    u16 reserved      0
    u64 seq           per sender and per session, increments by one for every packet sent, never reused; used as the AEAD nonce

Datagrams with a wrong `session_id`, an unknown `type`, or a `seq` already seen (replay window of 1024) are dropped.
Maximum datagram size is `shard_size + 64`.

Example, a VIDEO packet header with session 0x11223344 and seq 1:
`44 33 22 11 01 00 00 00 01 00 00 00 00 00 00 00`.

| Type | Name | Direction |
|---|---|---|
| 0x00 | HELLO_UDP | phone to PC |
| 0x01 | VIDEO | PC to phone |
| 0x02 | CURSOR_POS | PC to phone |
| 0x03 | KEEPALIVE | PC to phone |
| 0x10 | FEEDBACK | phone to PC |
| 0x11 | INPUT | phone to PC |
| 0x12 | INPUT_ACK | PC to phone |
| 0x14 | TIME_REQ | phone to PC |
| 0x15 | TIME_RESP | PC to phone |

### 3.2 VIDEO packets

One encoded frame (one access unit, Annex B) is split into data shards of `shard_size` bytes (the last one padded with
zeros) and protected with Reed-Solomon parity shards over GF(2^8) (systematic, Cauchy matrix). A frame of at most 255
shards is one block; larger frames are split into blocks of at most 255 shards each (data plus parity). Any `data_shards`
of the `data_shards + parity_shards` shards of a block reconstruct it.

    u32 frame_id        0, 1, 2, ... within the session; every encoded frame consumes one id (skipped captures do not)
    u32 ref_frame_id    the frame this one predicts from, or 0xFFFFFFFF for an IDR
    u64 capture_us      sender clock, microseconds, when the frame was captured
    u32 send_us         low 32 bits of the sender clock when this packet left the pacer (delay measurement)
    u32 frame_bytes     length of the access unit without padding
    u8  epoch
    u8  block_index
    u8  block_count
    u8  shard_index     0 .. data_shards-1 are data; data_shards .. 254 are parity
    u8  data_shards
    u8  parity_shards   shards sent initially; repairs may use indices beyond this up to 254
    u8  vflags          bit0 IDR, bit1 new_epoch, bit2 refresh (a re-encode of an unchanged screen after a loss)
    u8  reserved
    ... shard bytes (shard_size)

Every packet carries all fields, so any single packet identifies its frame, block and the geometry needed to decode it.

Sender rules:

- Packets are paced across at most one frame interval (never sent as one burst) and parity follows the data immediately.
- `parity_shards = max(1, ceil(data_shards * fec_percent / 100))` when FEC is on. `fec_percent` adapts to the reported loss.
- The sender keeps the shards of the last 250 ms of frames to answer NACKs.
- Before encoding, if the previous frame's packets are still queued, the sender skips the capture and encodes the newest one
  later (section 5).

### 3.3 Receiver rules (frame gating)

The receiver reassembles blocks with the FEC decoder, then decides per completed frame:

1. If the frame is an IDR, or its `ref_frame_id` is in the set `held` of frames the decoder already accepted, submit it to the
   decoder, add `frame_id` to `held`, and show the result.
2. Otherwise do not decode it. The last good picture stays on screen (a short freeze, never garbage) and the frame is
   reported as not held.

`held` covers the last 64 frames. Frames older than the newest IDR minus one epoch are forgotten. A decoder error clears
`held` and sets the `need_idr` feedback flag.

This is what makes the design independent of how a given Android decoder conceals missing references; ffmpeg, for example,
rejects every frame after one lost reference (`docs/spikes/m0-loss-resilience.md`).

### 3.4 Authenticated encryption (M6, informative)

Each direction has its own key from the handshake, and each epoch its own keys derived from those (a new epoch restarts `seq` at
0). The AEAD is ChaCha20-Poly1305 with the 96-bit nonce formed from a direction byte and the 64-bit `seq`; the common header is the
associated data and stays readable, the payload is encrypted and a 16-byte tag follows. All datagrams of one sender, whatever their
type, share one `seq` space, so a (key, nonce) pair never repeats. The receiver keeps a 1024-packet replay window. The control channel
frames are sealed with a counter nonce. Full description: `docs/security.md`.

### 3.5 FEEDBACK (phone to PC)

Sent whenever a frame completes or is lost, and at least every 100 ms. At most 16 NACK entries; if there are more, the
oldest frames are given up.

    u8  flags           bit0 need_idr
    u32 newest_frame_id        highest frame id the phone has seen any packet of, or learned from a KEEPALIVE
    u32 held_base              the newest frame id such that every frame up to it is resolved: decoded, or given up
    u64 held_bitmap            bit i set: frame held_base - i was decoded; clear: it was given up (lost)
    u8  nack_count
    ... per NACK: u32 frame_id, u8 block_index, u8 need     shards still missing to reconstruct that block
    u16 loss_permille          packets lost since the last report, after FEC
    i32 queue_delay_us         queueing delay estimate: median recent one-way network delay (from each frame's first packet's `send_us`) minus its minimum over about 2 s (clock offset cancels)
    u32 recv_kbps              received rate over the report interval
    u32 jitter_us
    u16 decode_ms_x10          recent average decode time
    u32 presented              (optional) pictures the phone has put on the screen since the session began
    u32 dropped                (optional) decoded pictures it skipped to catch up with the display

The last two fields are optional: a phone from before them ends the message after `decode_ms_x10`, and the PC reads that as "not
reported" (every other truncation is an error). They are cumulative, so a lost report loses nothing; the PC logs their rates every 2 s
(`phone shows N pictures/s, skipped M/s`) and ignores a report older than the newest it has seen.

A frame is *resolved* when it was decoded or the phone gave up on it (it did not complete within about 100 ms, or its reference
was given up). The PC learns the fate of every frame from the 64-frame window ending at `held_base`; frames above
`held_base` are still in flight. `held_base` advances across a contiguous run of resolved frames only.

The PC answers a NACK by sending `need` new parity shards (indices beyond the initial parity) with the retransmission flag set.
`need = 255` means the phone saw nothing of that block, so it cannot say how many shards are missing. `block_index = 255`
together with `need = 255` means it saw nothing of the whole frame (it only knows the frame exists from a later frame or a
KEEPALIVE); the PC may resend the frame's data shards, or ignore the request and let the loss be handled by reference
invalidation. The PC then sends
`data_shards` shards of its choice for the block. A block has at most 200 data shards and shard indices run to 254, so for a
large block only the indices from `data_shards + parity_shards` up are free for new parity (117 for a 125-shard block with 13
parity): the answer must include original data shards, with repair parity making up the rest.

### 3.6 KEEPALIVE (PC to phone)

Sent every 100 ms in which no VIDEO packet was sent:

    u32 newest_frame_id
    u64 now_us          sender clock
    u32 input_acked     highest input event seq applied (see 3.8)

A phone that sees `newest_frame_id` above any frame it has data for knows a trailing frame was lost on a static screen and
reports it as a NACK. Missing KEEPALIVEs for 2 s means the link is lost.

### 3.7 CURSOR_POS (PC to phone)

    u16 shape_id        0 = hidden; otherwise a shape delivered by CURSOR_SHAPE
    u16 x, y            normalised over the virtual output, 0..65535
    u32 move_seq

Latest wins; loss is harmless. Positions are sent at the cursor event rate, at most one per millisecond.

### 3.8 INPUT and INPUT_ACK (phone to PC, and back)

Touch and stylus events are an ordered, reliable stream carried by redundancy, never by retransmission delay:

    u8  count           low 7 bits: number of events; bit 7: a lost_upto follows the events
    ... per event, oldest first:
        u32 event_seq       1, 2, 3, ... per session
        u8  kind            0 down, 1 move, 2 up, 3 cancel, 4 hover (stylus), 5 button (stylus)
        u8  pointer_id
        u8  tool            0 finger, 1 stylus, 2 eraser
        u8  buttons
        u16 x, y            normalised over the phone's display, 0..65535
        u16 pressure        0..65535
        i8  tilt_x, tilt_y  degrees
        u32 time_us         phone clock

    u32 lost_upto       only when bit 7 of count is set (see below)

Each INPUT packet repeats every event not yet acknowledged (up to 32). When the queue is full the sender first discards a move that
a later move of the same finger replaces, which leaves a harmless skip in the sequence numbers (the receiver applies what it gets and
counts the skipped numbers as delivered). Only if nothing like that can be discarded does it drop the oldest event, and then it sets
bit 7 and `lost_upto` in every packet until that event's number is acknowledged: a receiver that has not yet passed `lost_upto`
releases every finger it believes is down before applying the packet, because a finger-up may be among the lost events. The PC applies events in
`event_seq` order, ignores ones it has seen, and acknowledges with INPUT_ACK `{u32 input_acked}` (also carried in
KEEPALIVE). The phone stops repeating acknowledged events. A lost packet therefore never leaves a finger stuck down, and input
never queues behind video.

### 3.9 Time sync

TIME_REQ `{u64 t1}` (phone clock). TIME_RESP `{u64 t1, u64 t2, u64 t3}` where t2 is the PC receive time and t3 the PC send time.
The phone computes the offset and round trip as in NTP and keeps the sample with the lowest round trip over the last 10
seconds. Sent every second. Used to turn `capture_us` into glass-to-glass latency and to schedule presentation.

## 4. Handshake versioning and compatibility

- The phone states a range `[proto_min, proto_max]`; the PC picks the highest version it supports in the range or REJECTs.
- Unknown message types, TLVs and UDP packet types are skipped. Reserved fields are sent as 0 and ignored.
- A change that breaks parsing of existing messages needs a new major version in the range; adding messages or TLVs does not. Version 2 changed the HELLO codec list from `u8` entries to codec offers (above); a version 1 phone gets REJECT reason 1 instead of a misparsed HELLO.

## 5. Sender behaviour (informative)

- **Frame skipping**: the daemon asks the transport how many bytes are queued. If the previous frame is still being sent, it
  skips the new capture before encoding (an encoded frame cannot be dropped without breaking the reference chain).
- **Reference invalidation**: when a frame has not been acknowledged as held after about 1.5 round trips plus the repair
  attempts, the daemon calls `encoder_invalidate_frame(frame_id)` for each frame the phone reports as given up (the phone also gives up
  on every frame that depended on one, so the reported set is complete); the next frame predicts from the newest frame the
  phone holds. A frame sent after the loss that does not depend on it, such as a fresh IDR, stays valid.
  If none is left (more than 5 frames lost) it is an IDR. On a static screen the daemon re-encodes the current screen as a
  `refresh` frame; it is tiny because nothing changed.
- **Rate control**: loss, delay trend and received rate drive the target bitrate (loss-based decrease, delay-based back-off,
  gentle increase), applied through the encoder rate control, within `[min_bitrate, max_bitrate]`. Latency must not grow:
  when the queue is non-empty the bitrate is reduced, never buffered.
- **GPU stalls**: encode can stall for tens of milliseconds while hardware video decode runs on the same GPU; frame skipping
  and the rate controller absorb it.

## 6. Not covered by this draft

- The AOA accessory strings. Device discovery is not part of the protocol: it is mDNS (`docs/discovery.md`), with a manual host and port as the fallback.
- The congestion control algorithm beyond the wire fields above.
- Audio, clipboard, multiple phones (not in v1).
- HDR and 10-bit signalling beyond the reserved codec and capability values.

## 7. Verification plan

- A C reference library in `proto/` implements encode and decode of every message, the packetiser and the FEC. Unit tests,
  round trips, and a libFuzzer or AFL target on the parsers (control and UDP) with the size limits above.
- Golden test vectors in `proto/vectors/` (bytes plus decoded fields), produced by the C library and consumed by the Android
  tests, so both sides stay in sync even if the app reimplements parts.
- A network emulation harness (`netem` in an unprivileged user and network namespace): random and bursty loss, jitter,
  bandwidth caps, bufferbloat. Acceptance: under 2% bursty loss, 15 ms jitter and a 40 Mbit/s cap there is no persistent corruption, the
  picture recovers within a bounded time, and latency does not grow.
- The desktop test client enforces the frame-gating rule and logs held, skipped and recovered frames.

## 8. Decisions (settled in review)

1. **Packet overhead**: kept as specified (64 bytes per 1200-byte shard, 5.3%). Compaction can come later as a version-1 TLV-free change
   only if measurements show it matters.
2. **FEC defaults**: 10% parity initially, adaptive between 0 and 30% from `loss_permille`.
3. **Shard size**: 1200 bytes by default; smaller when the path carries less (a 1280-byte VPN MTU gives 1168 over IPv6), down to 512,
   so no video datagram is fragmented.
4. **Input**: the redundant ordered event stream (section 3.8), not state snapshots.
5. **Cursor**: drawn on the phone from CURSOR_POS and CURSOR_SHAPE.
6. **Library sharing**: one C library, used from Kotlin through JNI.
7. **Codecs**: HEVC Main 8-bit and H.264 High (0.4: both, negotiated, see "Codec choice"); AV1 and Main10 stay reserved in the codec list.
