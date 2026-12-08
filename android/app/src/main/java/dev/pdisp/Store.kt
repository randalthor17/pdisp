package dev.pdisp

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.util.UUID

/** A PC the user connects to over the network. [paired]: this device and the PC have exchanged keys (the Pair step); only then does Connect work. */
data class Pc(val id: String, val name: String, val host: String, val lastUsed: Long, val paired: Boolean = false, val fp: String = "")

data class Settings(
    val keepScreenOn: Boolean = true,
    /** Full panel brightness while the picture is showing (this app's window only; the system setting is untouched). */
    val fullBrightness: Boolean = true,
    val palmRejection: Boolean = true,
    val showStats: Boolean = false,
    /** Highest refresh rate (Hz) this device offers the PC; 0 = everything the display and decoder can do. */
    val maxRefreshHz: Int = 0,
    /** The video codecs to offer the PC (it uses HEVC when both are on and it has it: smaller pictures). At least one stays on; see Codecs.mask. */
    val hevc: Boolean = true,
    val h264: Boolean = true,
    /** Look for PCs that announce themselves on the network (and, when PCs can start a connection to this device, announce this device). Off: add a PC by its address. */
    val discovery: Boolean = true,
    /** Use the USB cable at all. Off: the USB card is hidden and nothing touches the cable. */
    val usb: Boolean = true,
)

/** The saved PCs and settings (SharedPreferences), and the device's pairing files. */
class Store(private val ctx: Context) {
    private val prefs = ctx.getSharedPreferences("pdisp", Context.MODE_PRIVATE)

    init { // the single address the first versions remembered
        val old = ctx.getSharedPreferences("MainActivity", Context.MODE_PRIVATE).getString("host", null)
        if (old != null && !prefs.contains("pcs")) {
            if (old.isNotBlank()) upsert(old.trim(), null)
            ctx.getSharedPreferences("MainActivity", Context.MODE_PRIVATE).edit().remove("host").apply()
        }
    }

    fun pcs(): List<Pc> {
        val arr = try { JSONArray(prefs.getString("pcs", "[]")) } catch (e: Exception) { JSONArray() }
        val list = (0 until arr.length()).mapNotNull {
            val o = arr.optJSONObject(it) ?: return@mapNotNull null
            Pc(o.optString("id"), o.optString("name"), o.optString("host"), o.optLong("lastUsed"), o.optBoolean("paired", false), o.optString("fp"))
        }.filter { it.id.isNotEmpty() && it.host.isNotEmpty() }
        return list.sortedByDescending { it.lastUsed }
    }

    private fun save(list: List<Pc>) {
        val arr = JSONArray()
        for (p in list) arr.put(JSONObject().put("id", p.id).put("name", p.name).put("host", p.host).put("lastUsed", p.lastUsed).put("paired", p.paired).put("fp", p.fp))
        prefs.edit().putString("pcs", arr.toString()).apply()
    }

    /** Adds the PC, or updates the one with the same address. Returns it. */
    fun upsert(host: String, name: String?): Pc {
        val list = pcs().toMutableList()
        val i = list.indexOfFirst { it.host.equals(host, ignoreCase = true) }
        val pc = if (i >= 0) list[i].copy(name = if (name.isNullOrBlank()) list[i].name else name)
        else Pc(UUID.randomUUID().toString(), if (name.isNullOrBlank()) host else name.trim(), host, 0)
        if (i >= 0) list[i] = pc else list.add(pc)
        save(list)
        return pc
    }

    /** The key fingerprint of the PC at this entry, so forgetting the PC can remove its key. */
    fun setFingerprint(id: String, fp: String) = save(pcs().map { if (it.id == id && fp.isNotEmpty() && it.fp != fp) it.copy(fp = fp) else it })
    fun markPaired(id: String, paired: Boolean) = save(pcs().map { if (it.id == id) it.copy(paired = paired) else it })
    fun used(id: String) = save(pcs().map { if (it.id == id) it.copy(lastUsed = System.currentTimeMillis()) else it })
    fun rename(id: String, name: String) = save(pcs().map { if (it.id == id && name.isNotBlank()) it.copy(name = name.trim()) else it })
    fun remove(id: String) = save(pcs().filter { it.id != id })

    var settings: Settings
        get() = Settings(
            prefs.getBoolean("keepScreenOn", true), prefs.getBoolean("fullBrightness", true), prefs.getBoolean("palmRejection", true),
            prefs.getBoolean("showStats", false), prefs.getInt("maxRefreshHz", 0), prefs.getBoolean("codecHevc", true), prefs.getBoolean("codecH264", true),
            prefs.getBoolean("discovery", true), prefs.getBoolean("usbEnabled", true),
        )
        set(v) {
            prefs.edit().putBoolean("keepScreenOn", v.keepScreenOn).putBoolean("fullBrightness", v.fullBrightness).putBoolean("palmRejection", v.palmRejection)
                .putBoolean("showStats", v.showStats).putInt("maxRefreshHz", v.maxRefreshHz).putBoolean("codecHevc", v.hevc).putBoolean("codecH264", v.h264)
                .putBoolean("discovery", v.discovery).putBoolean("usbEnabled", v.usb).apply()
        }

    /** Forgets this device's key and every PC it trusted: the next connection pairs again (the PC may also have to forget this device: pdisp keys). */
    fun forgetPairing() {
        for (name in listOf("identity", "known_pcs")) File(ctx.filesDir, name).delete()
        save(pcs().map { it.copy(paired = false, fp = "") })
    }
}
