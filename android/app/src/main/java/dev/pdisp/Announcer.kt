package dev.pdisp

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.os.Build
import android.util.Log
import java.net.ServerSocket
import java.net.Socket
import kotlin.concurrent.thread

/**
 * Lets a PC find this device and start a pairing or a connection from its side (docs/protocol.md 2.3b, docs/discovery.md). While it is running the device
 * listens on a TCP port and announces `_pdisp-device._tcp` (its name, the port and its key fingerprint) over mDNS. It runs only while the app is open on the
 * home screen and discovery is switched on in Settings: a locked device or a closed app is neither listening nor announcing.
 */
class Announcer(ctx: Context, private val identityDir: String, private val onConnection: (Socket) -> Unit) {
    private val nsd = ctx.applicationContext.getSystemService(Context.NSD_SERVICE) as NsdManager
    private var server: ServerSocket? = null
    private var registration: NsdManager.RegistrationListener? = null

    fun start() {
        if (server != null) return
        val s = try { ServerSocket(0) } catch (e: Exception) { Log.w("pdisp", "cannot listen for a PC: $e"); return }
        server = s
        thread(name = "pdisp-listen", isDaemon = true) {
            while (!s.isClosed) {
                try { onConnection(s.accept()) } catch (e: Exception) { if (!s.isClosed) Log.w("pdisp", "accept failed: $e") }
            }
        }
        val info = NsdServiceInfo().apply {
            serviceName = Build.MODEL
            serviceType = "_pdisp-device._tcp"
            port = s.localPort
            setAttribute("v", "1")
            val fp = PdispNative.nativeFingerprint(identityDir)
            if (fp.isNotEmpty()) setAttribute("fp", fp)
        }
        val l = object : NsdManager.RegistrationListener {
            override fun onServiceRegistered(i: NsdServiceInfo) { Log.i("pdisp", "announcing ${i.serviceName} on port ${s.localPort}") }
            override fun onRegistrationFailed(i: NsdServiceInfo, errorCode: Int) { Log.w("pdisp", "announcing failed: $errorCode") }
            override fun onServiceUnregistered(i: NsdServiceInfo) {}
            override fun onUnregistrationFailed(i: NsdServiceInfo, errorCode: Int) {}
        }
        registration = l
        try { nsd.registerService(info, NsdManager.PROTOCOL_DNS_SD, l) } catch (e: Exception) { Log.w("pdisp", "announcing failed: $e"); registration = null }
    }

    fun stop() {
        registration?.let { try { nsd.unregisterService(it) } catch (_: Exception) {} }
        registration = null
        server?.let { try { it.close() } catch (_: Exception) {} }
        server = null
    }
}
