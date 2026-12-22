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
 *   unicast payload starting with 0x01 = ping <seq:4>, 0x02 = pong <seq:4>,
 *     0x03 = file start <id:4><size:4><chunks:2><mime_len:1><mime><name>,
 *     0x04 = file chunk <id:4><index:2><data, at most FILE_CHUNK bytes>, anything else = UTF-8 text.
 *   A file is sent chunk after chunk, each waiting for its MAC ACK (stop-and-wait, 3 retries).
 * Text sent from the node's console (`send`, `bcast`) shows up as chat, so a phone can talk to a PC.
 */
const val ATTR_NAME = 1
const val ATTR_STATUS = 2
private const val PING: Byte = 1
private const val PONG: Byte = 2
private const val FILE_START: Byte = 3
private const val FILE_CHUNK: Byte = 4
const val FILE_CHUNK_BYTES = 1200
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
    val file: FileInfo? = null,
)

/** An image or file being sent or received, chunk by chunk. */
data class FileInfo(
    val name: String,
    val mime: String,
    val size: Int,
    val chunks: Int,
    val done: Int = 0,
    val startedNs: Long = SystemClock.elapsedRealtimeNanos(),
    val elapsedMs: Double? = null,
    val retries: Int = 0,
    val bitmap: android.graphics.Bitmap? = null,
    val path: String? = null,
)

private class Incoming(val msgId: Long, val size: Int, val chunks: Int, val name: String, val mime: String) {
    val data = ByteArray(size)
    val have = BooleanArray(chunks)
    var count = 0
}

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
    /** Conversation open in the Chat tab; a picture shared from another app goes there. */
    var chatPeer by mutableStateOf(PUBLIC)
    private val prefs = app.getSharedPreferences("opal", android.content.Context.MODE_PRIVATE)
    var myName by mutableStateOf(prefs.getString("name", null) ?: Build.MODEL ?: "phone")
    var myStatus by mutableStateOf(prefs.getString("status", "") ?: "")
    val nbrs = mutableStateMapOf<String, Nbr>()
    val messages = mutableStateListOf<Msg>()
    val log = mutableStateListOf<LogLine>()
    val pings = mutableStateListOf<String>()
    var stats by mutableStateOf<JSONObject?>(null)
        private set
    private val pingSent = HashMap<Int, Long>()
    private val ackWait = HashMap<Long, kotlinx.coroutines.CompletableDeferred<Boolean>>()
    private val ackEarly = HashMap<Long, Boolean>()
    private val incoming = HashMap<String, Incoming>() // key "src/id"
    private var fileIds = (System.nanoTime() and 0x7fffffff).toInt()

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
                val ok = e.optBoolean("delivered")
                ackWait.remove(h)?.complete(ok) ?: run { ackEarly[h] = ok; if (ackEarly.size > 256) ackEarly.clear() }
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
        if (d.size >= 12 && d[0] == FILE_START) {
            val id = be32(d, 1)
            val size = be32(d, 5)
            val chunks = ((d[9].toInt() and 0xff) shl 8) or (d[10].toInt() and 0xff)
            val ml = d[11].toInt() and 0xff
            if (size <= 0 || size > 4_000_000 || d.size < 12 + ml) return
            val mime = String(d, 12, ml, Charsets.UTF_8)
            val name = String(d, 12 + ml, d.size - 12 - ml, Charsets.UTF_8)
            val m = Msg(++msgIds, false, src, name, delivery = Delivery.RECEIVED, rssi = rssi,
                file = FileInfo(name, mime, size, chunks))
            messages += m
            incoming["$src/$id"] = Incoming(m.id, size, chunks, name, mime)
            return
        }
        if (d.size >= 7 && d[0] == FILE_CHUNK) {
            val id = be32(d, 1)
            val idx = ((d[5].toInt() and 0xff) shl 8) or (d[6].toInt() and 0xff)
            val inc = incoming["$src/$id"] ?: return
            if (idx >= inc.chunks || inc.have[idx]) return
            val off = idx * FILE_CHUNK_BYTES
            val n = minOf(d.size - 7, inc.size - off)
            if (n <= 0) return
            System.arraycopy(d, 7, inc.data, off, n)
            inc.have[idx] = true
            inc.count++
            update(inc.msgId) { it.copy(file = it.file?.copy(done = inc.count)) }
            if (inc.count == inc.chunks) {
                incoming.remove("$src/$id")
                viewModelScope.launch(Dispatchers.Default) {
                    val dir = java.io.File(getApplication<Application>().getExternalFilesDir(null), "received").apply { mkdirs() }
                    val f = java.io.File(dir, inc.name.replace('/', '_'))
                    runCatching { f.writeBytes(inc.data) }
                    val bmp = if (inc.mime.startsWith("image/"))
                        android.graphics.BitmapFactory.decodeByteArray(inc.data, 0, inc.size) else null
                    withContext(Dispatchers.Main) {
                        update(inc.msgId) {
                            val fi = it.file!!
                            it.copy(file = fi.copy(bitmap = bmp, path = f.path,
                                elapsedMs = (SystemClock.elapsedRealtimeNanos() - fi.startedNs) / 1e6))
                        }
                        addLog("received ${inc.name} (${inc.size} B) → ${f.path}", '!')
                    }
                }
            }
            return
        }
        messages += Msg(++msgIds, false, src, String(d, Charsets.UTF_8), delivery = Delivery.RECEIVED, rssi = rssi)
    }

    private fun be32(d: ByteArray, o: Int) = ((d[o].toInt() and 0xff) shl 24) or ((d[o + 1].toInt() and 0xff) shl 16) or
        ((d[o + 2].toInt() and 0xff) shl 8) or (d[o + 3].toInt() and 0xff)

    private fun put32(v: Int) = byteArrayOf((v ushr 24).toByte(), (v ushr 16).toByte(), (v ushr 8).toByte(), v.toByte())

    /** Unicast that waits for the MAC ACK; retries up to 3 times. Returns the number of retries used. */
    private suspend fun sendAcked(peer: String, payload: ByteArray): Int {
        repeat(4) { attempt ->
            val r = req("send", peer, payload.hex())
            val h = r.getLong("h")
            val early = ackEarly.remove(h)
            val ok = early ?: run {
                val w = kotlinx.coroutines.CompletableDeferred<Boolean>()
                ackWait[h] = w
                kotlinx.coroutines.withTimeoutOrNull(3000) { w.await() } ?: false.also { ackWait.remove(h) }
            }
            if (ok) return attempt
        }
        throw NodeError("not acknowledged after 4 attempts")
    }

    fun shareImage(uri: android.net.Uri) {
        if (chatPeer == PUBLIC) addLog("shared picture ignored: open a neighbour's chat first", '!')
        else sendImage(chatPeer, uri)
    }

    /** Sends a picked image: shrunk to 800 px JPEG first, so a phone photo stays around 50-80 KB. */
    fun sendImage(peer: String, uri: android.net.Uri) {
        if (peer == PUBLIC) return
        viewModelScope.launch {
            val app = getApplication<Application>()
            val (bytes, bmp) = try {
                withContext(Dispatchers.Default) {
                val src = app.contentResolver.openInputStream(uri)!!.use { android.graphics.BitmapFactory.decodeStream(it) }
                val k = 800.0 / maxOf(src.width, src.height)
                val b = if (k < 1) android.graphics.Bitmap.createScaledBitmap(src, (src.width * k).toInt(), (src.height * k).toInt(), true) else src
                val out = java.io.ByteArrayOutputStream()
                b.compress(android.graphics.Bitmap.CompressFormat.JPEG, 75, out)
                out.toByteArray() to b
                }
            } catch (t: Throwable) {
                addLog("cannot read the picture: ${t.message}", '!')
                android.util.Log.w("OpalTester", "cannot read $uri", t)
                return@launch
            }
            val name = "photo-${System.currentTimeMillis() / 1000}.jpg"
            sendFile(peer, name, "image/jpeg", bytes, bmp)
        }
    }

    private suspend fun sendFile(peer: String, name: String, mime: String, data: ByteArray, bmp: android.graphics.Bitmap?) {
        val chunks = (data.size + FILE_CHUNK_BYTES - 1) / FILE_CHUNK_BYTES
        val id = ++fileIds
        val m = Msg(++msgIds, true, peer, name, delivery = Delivery.SENDING,
            file = FileInfo(name, mime, data.size, chunks, bitmap = bmp))
        messages += m
        try {
            val mb = mime.toByteArray()
            var retries = sendAcked(peer, byteArrayOf(FILE_START) + put32(id) + put32(data.size) +
                byteArrayOf((chunks ushr 8).toByte(), chunks.toByte(), mb.size.toByte()) + mb + name.toByteArray())
            for (i in 0 until chunks) {
                val part = data.copyOfRange(i * FILE_CHUNK_BYTES, minOf(data.size, (i + 1) * FILE_CHUNK_BYTES))
                retries += sendAcked(peer, byteArrayOf(FILE_CHUNK) + put32(id) + byteArrayOf((i ushr 8).toByte(), i.toByte()) + part)
                update(m.id) { it.copy(delivery = Delivery.QUEUED, file = it.file?.copy(done = i + 1, retries = retries)) }
            }
            update(m.id) {
                val fi = it.file!!
                it.copy(delivery = Delivery.DELIVERED, file = fi.copy(elapsedMs = (SystemClock.elapsedRealtimeNanos() - fi.startedNs) / 1e6))
            }
        } catch (t: Throwable) {
            update(m.id) { it.copy(delivery = Delivery.FAILED, error = t.message) }
        }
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

    fun publishName() = act(null) {
        prefs.edit().putString("name", myName).apply()
        req("attr", ATTR_NAME.toString(), myName.take(32).toByteArray().hex()) }

    fun publishStatus() = act(null) {
        prefs.edit().putString("status", myStatus).apply()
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
