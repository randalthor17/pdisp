package dev.pdisp

import android.view.Surface

/** The native session (src/main/cpp/session.c): handshake, loss-tolerant UDP receive and hardware decode onto a Surface. */
/** `codecs` in the start calls is a mask with bit PROTO_CODEC_* set for each video codec to offer the PC (see Codecs.mask). */
object PdispNative {
    init { System.loadLibrary("pdispnative") }

    external fun nativeStart(
        host: String, port: Int, surface: Surface,
        width: Int, height: Int, dpi: Int, refreshMhz: IntArray, name: String, identityDir: String, caps: Int, codecs: Int, purpose: Int,
    ): Long

    /** Same session over a USB accessory file descriptor (ownership passes to the native side). */
    external fun nativeStartUsb(
        fd: Int, surface: Surface,
        width: Int, height: Int, dpi: Int, refreshMhz: IntArray, name: String, identityDir: String, caps: Int, codecs: Int, purpose: Int,
    ): Long

    /** The display size changed (rotation): the session reports it to the PC. */
    external fun nativeDisplayChanged(handle: Long, width: Int, height: Int)

    /** One contact: kind 0 down, 1 move, 2 up, 3 cancel (for a pen: it left), 4 hover (pressure = distance); x, y in 0..65535 across the
     *  screen; tool 0 finger, 1 stylus, 2 eraser; buttons bit 0 barrel, bit 1 second; tilt in degrees; sizePx the contact's major axis;
     *  flags 1 = the system calls it a palm, 2 = the system cancelled it. */
    external fun nativeTouch(
        handle: Long, kind: Int, pointerId: Int, x: Int, y: Int, pressure: Int, tool: Int,
        buttons: Int, tiltX: Int, tiltY: Int, sizePx: Int, flags: Int,
    )

    /** Palm rejection on or off, and the contact size in pixels above which a contact is a palm. */
    external fun nativeSetPalmRejection(handle: Long, enabled: Boolean, palmSizePx: Int)

    /** Stops the session and tells the PC why: 0 on purpose, 1 the screen locked, 3 error. */
    /** A PC opened the connection (it found this device on the network): the accepted socket, and the same arguments as nativeStartUsb. */
    external fun nativeStartAccepted(
        fd: Int, surface: Surface,
        width: Int, height: Int, dpi: Int, refreshMhz: IntArray, name: String, identityDir: String, caps: Int, codecs: Int,
    ): Long

    /** This device's user answered a PC that asks: 1 accept, 2 refuse. */
    external fun nativeAnswer(handle: Long, answer: Int)

    /** What the PC wants, once it has said: "pair" or "connect", a tab, its name; empty before. */
    external fun nativeIntent(handle: Long): String

    /** This device's key fingerprint (created on first use), for the announcement. */
    external fun nativeFingerprint(dir: String): String

    /** The user forgot the PC this session is with: its key goes now, and the PC is told when the session ends. */
    external fun nativeForget(handle: Long)

    /** Removes a PC's key by its fingerprint (forgotten while no session ran). Returns how many were removed. */
    external fun nativeForgetKey(dir: String, fp: String): Int

    /** The fingerprint of the PC this session is with, once the handshake is done; empty before. */
    external fun nativePeerFingerprint(handle: Long): String

    external fun nativeStop(handle: Long, reason: Int)

    /** Why a finished session ended: 0 we stopped it, 1 the link failed (try again), 2 refused or impossible (do not retry). */
    external fun nativeEndKind(handle: Long): Int
    /** After the PC closed the session: how many seconds to keep trying (0 not at all, -1 as for a lost link). */
    external fun nativeRetrySecs(handle: Long): Int
    /** int[11]: stage (STAGE_*), the pairing code, then width, height, fps x 10, decoded, lost frames, IDR requests, touches sent, touches acknowledged, and the brightness the PC asked for (0..100, -1 for none). */
    external fun nativeInfo(handle: Long): IntArray
    external fun nativeStatus(handle: Long): String
    external fun nativeFinished(handle: Long): Boolean

    /** The decode-only benchmark (bench.c): feeds the recording at `path` (Annex B, one slice per picture) to the decoder for `seconds`
     *  and returns one line of results, or one starting with "error:". `codec` is PROTO_CODEC_HEVC (1) or PROTO_CODEC_H264 (4). */
    /** The per-codec decoder limits the session would send in HELLO (session.c probe_codec_limits), for `rates` in millihertz and a PROTO_CODEC_* mask. */
    /** The paced decode benchmark (bench.c): pictures on a clock, `idleFps` for `idleMs` then `busyFps` for `busyMs`, `rounds` times; latency per phase. */
    external fun nativeBenchPaced(path: String, codec: Int, width: Int, height: Int, operatingRate: Int, idleFps: Int, busyFps: Int, idleMs: Int, busyMs: Int, rounds: Int, surface: Surface): String

    external fun nativeProbeCodecs(width: Int, height: Int, rates: IntArray, codecs: Int): String

    external fun nativeBenchDecode(path: String, codec: Int, width: Int, height: Int, operatingRate: Int, seconds: Int, surface: Surface): String
}
