package dev.opal.tester.node

import android.app.Application
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.SystemClock
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import dev.opal.tester.usb.CdcAcm
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject

/*
 * Application conventions on top of OPAL (this app only, not part of the protocol):
 *   attribute 1 = display name (UTF-8), attribute 2 = status text (UTF-8)
 *   unicast payload starting with 0x01 = ping <seq:4>, 0x02 = pong <seq:4>, anything else = UTF-8 text
 * Text sent from the node's console (`send`, `bcast`) shows up as chat, so a phone can talk to a PC.
 */
const val ATTR_NAME = 1
const val ATTR_STATUS = 2
private const val PING: Byte = 1
private const val PONG: Byte = 2
const val PUBLIC = "public"

data class SelfInfo(
    val chip: String, val firmware: String, val name: String, val addr: String, val pub: String,
    val channel: Int, val privacy: Boolean, val features: List<String>,
)

data class Nbr(
    val addr: String,
    val rssi: Int,
    val ageMs: Long,
    val attrs: Map<Int, String> = emptyMap(),
    val contact: String? = null,
    val awayChannel: Int? = null,
    val firstSeen: Long = SystemClock.elapsedRealtime(),
) {
    val displayName: String get() = attrs[ATTR_NAME] ?: contact ?: addr
}

enum class Delivery { SENDING, QUEUED, DELIVERED, NOT_ACKED, FAILED, RECEIVED }

data class Msg(
    val id: Long,
    val outgoing: Boolean,
    val peer: String,
    val text: String,
    val at: Long = System.currentTimeMillis(),
    val delivery: Delivery,
    val handle: Long = -1,
    val queuedUs: Long = 0,
    val ackMs: Double? = null,
    val rssi: Int? = null,
    val error: String? = null,
    val from: String? = null, // sender of a public group message
)

data class LogLine(val at: Long, val text: String, val kind: Char) // '>' sent, '<' received, '!' app

class MeshModel(app: Application) : AndroidViewModel(app) {
    private val usb = app.getSystemService(UsbManager::class.java)
    private var link: NodeLink? = null
    private var poller: Job? = null
    private var msgIds = 0L
    private var pingSeq = 0

    var status by mutableStateOf("Not connected")
        private set
    var connected by mutableStateOf(false)
        private set
    var self by mutableStateOf<SelfInfo?>(null)
        private set
    var channelState by mutableStateOf("social")
        private set
    var myName by mutableStateOf(Build.MODEL ?: "phone")
    var myStatus by mutableStateOf("")
    val nbrs = mutableStateMapOf<String, Nbr>()
    val messages = mutableStateListOf<Msg>()
    val log = mutableStateListOf<LogLine>()
    val pings = mutableStateListOf<String>()
    var stats by mutableStateOf<JSONObject?>(null)
        private set
    private val pingSent = HashMap<Int, Long>()

    fun devices(): List<UsbDevice> = usb.deviceList.values.filter { CdcAcm.isOpalNode(it) }

    fun hasPermission(d: UsbDevice) = usb.hasPermission(d)

    fun connect(d: UsbDevice) {
        if (connected) return
        status = "Connecting to ${d.productName ?: d.deviceName}..."
        viewModelScope.launch {
            try {
                val port = withContext(Dispatchers.IO) { CdcAcm.open(usb, d) }
                val l = NodeLink(
                    port,
                    onEvent = { e -> viewModelScope.launch(Dispatchers.Main) { onEvent(e) } },
                    onRawLine = { s -> viewModelScope.launch(Dispatchers.Main) { addLog(s, '<') } },
                    onClosed = { t -> viewModelScope.launch(Dispatchers.Main) { disconnected(t?.message ?: "USB link closed") } },
                )
                link = l
                val h = req("hello")
                self = parseSelf(h)
                req("time", (System.currentTimeMillis() / 1000).toString())
                publishName()
                if (myStatus.isNotEmpty()) publishStatus()
                connected = true
                status = "Connected"
                refreshNbrs()
                poller = viewModelScope.launch {
                    while (isActive) {
                        delay(2000)
                        runCatching { refreshNbrs() }
                    }
                }
            } catch (t: Throwable) {
                disconnected("Connection failed: ${t.message}")
            }
        }
    }

    fun disconnect() = disconnected("Disconnected")

    private fun disconnected(why: String) {
        poller?.cancel()
        link?.let { l -> viewModelScope.launch(Dispatchers.IO) { runCatching { l.close() } } }
        link = null
        connected = false
        status = why
        addLog(why, '!')
    }

    override fun onCleared() {
        link?.close()
    }

    private suspend fun req(op: String, vararg args: String): JSONObject {
        val l = link ?: throw NodeError("not connected")
        addLog("j $op ${args.joinToString(" ") { if (it.length > 48) it.take(48) + "…" else it }}", '>')
        return withContext(Dispatchers.IO) { l.request(op, *args) }
    }

    private fun parseSelf(o: JSONObject): SelfInfo {
        val f = o.optJSONObject("features")
        val feats = listOf("privacy", "rendezvous", "seen_filter").filter { f?.optBoolean(it) == true }
        return SelfInfo(
            o.optString("chip"), o.optString("firmware"), o.optString("name"), o.optString("addr"),
            o.optString("pub"), o.optInt("channel"), o.optBoolean("privacy"), feats,
        )
    }

    private suspend fun refreshNbrs() {
        val r = req("nbrs")
        val arr = r.optJSONArray("nbrs") ?: return
        val seen = HashSet<String>()
        for (i in 0 until arr.length()) {
            val n = parseNbr(arr.getJSONObject(i))
            seen += n.addr
            nbrs[n.addr] = n.copy(firstSeen = nbrs[n.addr]?.firstSeen ?: n.firstSeen)
        }
        nbrs.keys.filter { it !in seen }.forEach { nbrs.remove(it) }
    }

    private fun parseNbr(o: JSONObject): Nbr {
        val attrs = HashMap<Int, String>()
        o.optJSONObject("attrs")?.let { a ->
            a.keys().forEach { k -> attrs[k.toInt()] = String(a.getString(k).unhex(), Charsets.UTF_8) }
        }
        return Nbr(
            addr = o.getString("addr"), rssi = o.optInt("rssi"), ageMs = o.optLong("age_ms"), attrs = attrs,
            contact = o.optString("contact").ifEmpty { null },
            awayChannel = if (o.has("away_ch")) o.getInt("away_ch") else null,
        )
    }

    private fun onEvent(e: JSONObject) {
        when (e.getString("ev")) {
            "nbr" -> {
                val n = parseNbr(e)
                when (e.optString("kind")) {
                    "lost" -> nbrs.remove(n.addr)
                    else -> nbrs[n.addr] = n.copy(attrs = nbrs[n.addr]?.attrs.orEmpty() + n.attrs,
                        firstSeen = nbrs[n.addr]?.firstSeen ?: n.firstSeen)
                }
            }
            "attr" -> {
                val src = e.getString("src")
                val v = String(e.getString("hex").unhex(), Charsets.UTF_8)
                nbrs[src]?.let { n ->
                    val t = e.getInt("type")
                    nbrs[src] = n.copy(attrs = if (v.isEmpty()) n.attrs - t else n.attrs + (t to v))
                }
            }
            "rx" -> onUnicast(e.getString("src"), e.getString("hex").unhex(), e.optInt("rssi"))
            "group" -> {
                val text = String(e.getString("hex").unhex(), Charsets.UTF_8)
                messages += Msg(++msgIds, false, PUBLIC, text, delivery = Delivery.RECEIVED,
                    rssi = e.optInt("rssi"), from = e.getString("src"))
            }
            "ack" -> {
                val h = e.getLong("h")
                val i = messages.indexOfLast { it.outgoing && it.handle == h }
                if (i >= 0) {
                    val m = messages[i]
                    messages[i] = m.copy(
                        delivery = if (e.optBoolean("delivered")) Delivery.DELIVERED else Delivery.NOT_ACKED,
                        ackMs = (e.getLong("t_us") - m.queuedUs) / 1000.0,
                    )
                }
            }
            "chan" -> channelState = if (e.optString("state") == "rendezvous")
                "rendezvous on ch ${e.optInt("channel")} (${e.optLong("lease_ms") / 1000} s)" else "social"
            "contact" -> addLog("${e.optString("name")} shared its recognition key", '!')
        }
    }

    private fun onUnicast(src: String, d: ByteArray, rssi: Int) {
        if (d.size == 5 && d[0] == PING) {
            viewModelScope.launch { runCatching { req("send", src, (byteArrayOf(PONG) + d.copyOfRange(1, 5)).hex()) } }
            return
        }
        if (d.size == 5 && d[0] == PONG) {
            val seq = ((d[1].toInt() and 0xff) shl 24) or ((d[2].toInt() and 0xff) shl 16) or
                ((d[3].toInt() and 0xff) shl 8) or (d[4].toInt() and 0xff)
            pingSent.remove(seq)?.let { t0 ->
                val ms = (SystemClock.elapsedRealtimeNanos() - t0) / 1e6
                pings.add(0, "%s  #%d  %.1f ms round trip (phone → node → air → node → phone, and back)".format(
                    nbrs[src]?.displayName ?: src, seq, ms))
            }
            return
        }
        messages += Msg(++msgIds, false, src, String(d, Charsets.UTF_8), delivery = Delivery.RECEIVED, rssi = rssi)
    }

    fun send(peer: String, text: String) {
        if (text.isBlank()) return
        val bytes = text.toByteArray(Charsets.UTF_8)
        val m = Msg(++msgIds, true, peer, text, delivery = Delivery.SENDING)
        messages += m
        viewModelScope.launch {
            try {
                if (peer == PUBLIC) {
                    req("bcast", bytes.hex())
                    update(m.id) { it.copy(delivery = Delivery.QUEUED) }
                } else {
                    val r = req("send", peer, bytes.hex())
                    update(m.id) { it.copy(delivery = Delivery.QUEUED, handle = r.getLong("h"), queuedUs = r.getLong("t_us")) }
                }
            } catch (t: Throwable) {
                update(m.id) { it.copy(delivery = Delivery.FAILED, error = t.message) }
            }
        }
    }

    private fun update(id: Long, f: (Msg) -> Msg) {
        val i = messages.indexOfFirst { it.id == id }
        if (i >= 0) messages[i] = f(messages[i])
    }

    fun ping(peer: String, count: Int = 10) {
        viewModelScope.launch {
            repeat(count) {
                val seq = ++pingSeq
                val p = byteArrayOf(PING, (seq ushr 24).toByte(), (seq ushr 16).toByte(), (seq ushr 8).toByte(), seq.toByte())
                pingSent[seq] = SystemClock.elapsedRealtimeNanos()
                runCatching { req("send", peer, p.hex()) }.onFailure { pings.add(0, "#$seq failed: ${it.message}") }
                delay(300)
            }
        }
    }

    fun share(peer: String) = act("Recognition key sent") { req("share", peer) }

    fun rendezvous(peer: String, channel: Int = 11, leaseS: Int = 10) =
        act("Rendezvous requested on channel $channel") { req("rdv", peer, channel.toString(), leaseS.toString()) }

    fun publishName() = act(null) { req("attr", ATTR_NAME.toString(), myName.take(32).toByteArray().hex()) }

    fun publishStatus() = act(null) {
        if (myStatus.isEmpty()) req("attr", ATTR_STATUS.toString())
        else req("attr", ATTR_STATUS.toString(), myStatus.toByteArray().copyOf(minOf(32, myStatus.toByteArray().size)).hex())
    }

    fun setPrivacy(on: Boolean, epochS: Int) = act(if (on) "Privacy on" else "Privacy off") {
        if (on) req("privacy", "on", epochS.toString()) else req("privacy", "off")
        self = parseSelf(req("hello"))
    }

    fun refreshStats() = act(null) { stats = req("stats") }

    private fun act(done: String?, f: suspend () -> Unit) {
        viewModelScope.launch {
            try {
                f()
                done?.let { addLog(it, '!') }
            } catch (t: Throwable) {
                addLog("error: ${t.message}", '!')
            }
        }
    }

    private fun addLog(s: String, kind: Char) {
        log += LogLine(System.currentTimeMillis(), s, kind)
        if (log.size > 800) log.removeRange(0, log.size - 800)
    }
}
