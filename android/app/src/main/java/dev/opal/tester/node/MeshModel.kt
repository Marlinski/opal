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
import dev.opal.tester.hci.HciEvent
import dev.opal.tester.hci.Info
import dev.opal.tester.hci.Op
import dev.opal.tester.hci.addrStr
import dev.opal.tester.hci.be32
import dev.opal.tester.hci.hex
import dev.opal.tester.hci.le32
import dev.opal.tester.hci.svcId
import dev.opal.tester.net.OpalIp
import dev.opal.tester.net.OpalStack
import dev.opal.tester.net.OpalVpnService
import dev.opal.tester.usb.CdcAcm
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet6Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.ByteBuffer
import kotlin.concurrent.thread

/*
 * The chat runs over IP, like opal-tui (tools/opal-tui), which speaks the same protocol:
 *   UDP 4242: 0x01 text to one neighbour, 0x04 text to everyone (UDP to ff02::1), 0x02 ping, 0x03 pong
 *             (ping/pong: seq u32, t_us u64)
 *   TCP 4243: a file: name_len u16, name, size u64, then the bytes (big-endian)
 * Names and status are link-layer service advertisements: "opal.name", "opal.status".
 */
private const val MSG_PORT = 4242
private const val FILE_PORT = 4243
private const val T_TEXT: Byte = 1
private const val T_PING: Byte = 2
private const val T_PONG: Byte = 3
private const val T_GROUP: Byte = 4
private const val SVC_NAME = "opal.name"
private const val SVC_STATUS = "opal.status"
private const val SVC_HOST = "opal.host"
const val PUBLIC = "public"

data class SelfInfo(
    val chip: String, val firmware: String, val name: String, val addr: String, val pub: String,
    val channel: Int, val privacy: Boolean, val features: List<String>, val partition: String, val ota: Boolean,
    val v6: String, val v4: String,
)

data class Nbr(
    val addr: String,
    val rssi: Int,
    val ageMs: Long,
    val v6: String = "",
    val name: String = "",
    val statusText: String = "",
    val host: String = "",
    val contact: String? = null,
    val awayChannel: Int? = null,
) {
    val displayName: String get() = name.ifEmpty { host.ifEmpty { contact ?: addr } }
}

enum class Delivery { SENDING, QUEUED, DELIVERED, NOT_ACKED, FAILED, RECEIVED }

data class Msg(
    val id: Long,
    val outgoing: Boolean,
    val peer: String,
    val text: String,
    val at: Long = System.currentTimeMillis(),
    val delivery: Delivery,
    val rssi: Int? = null,
    val error: String? = null,
    val from: String? = null,
    val file: FileInfo? = null,
)

/** A file sent or received over TCP. */
data class FileInfo(
    val name: String,
    val size: Long,
    val done: Long = 0,
    val startedNs: Long = SystemClock.elapsedRealtimeNanos(),
    val elapsedMs: Double? = null,
    val bitmap: android.graphics.Bitmap? = null,
    val path: String? = null,
)

data class LogLine(val at: Long, val text: String, val kind: Char) // '>' sent, '<' received, '!' app

class MeshModel(app: Application) : AndroidViewModel(app), OpalStack.Listener {
    private val usb = app.getSystemService(UsbManager::class.java)
    private var msgIds = 0L
    private var pingSeq = 0
    private val pingSent = HashMap<Int, Long>()

    var status by mutableStateOf("Not connected")
        private set
    var connected by mutableStateOf(false)
        private set
    var self by mutableStateOf<SelfInfo?>(null)
        private set
    var channelState by mutableStateOf("social")
        private set
    var vpn by mutableStateOf("off")
    var chatPeer by mutableStateOf(PUBLIC)
    private val prefs = app.getSharedPreferences("opal", android.content.Context.MODE_PRIVATE)
    var myName by mutableStateOf(prefs.getString("name", null) ?: Build.MODEL ?: "phone")
    var myStatus by mutableStateOf(prefs.getString("status", "") ?: "")
    val nbrs = mutableStateMapOf<String, Nbr>()
    val messages = mutableStateListOf<Msg>()
    val log = mutableStateListOf<LogLine>()
    val pings = mutableStateListOf<String>()
    var stats by mutableStateOf<List<Pair<String, String>>>(emptyList())
        private set
    var settings by mutableStateOf<List<dev.opal.tester.hci.Setting>>(emptyList())
        private set

    // firmware update
    var bundled by mutableStateOf<FirmwareImage?>(null)
        private set
    var updating by mutableStateOf<String?>(null)
        private set
    var updateProgress by mutableStateOf(0)
        private set
    /** Set while the node restarts after an update, so the USB detach is expected. */
    var rebooting by mutableStateOf(false)
        private set

    private val udp = DatagramSocket(null).apply {
        reuseAddress = true
        bind(InetSocketAddress(InetAddress.getByName("::"), MSG_PORT))
    }

    init {
        OpalStack.listener = this
        thread(name = "opal-udp", isDaemon = true) {
            val buf = ByteArray(2048)
            while (true) {
                val p = DatagramPacket(buf, buf.size)
                runCatching { udp.receive(p) }.onFailure { return@thread }
                val d = p.data.copyOf(p.length)
                val src = p.address
                viewModelScope.launch(Dispatchers.Main) { onUdp(src, d, unicast = true) }
            }
        }
        thread(name = "opal-files", isDaemon = true) {
            val ss = runCatching {
                ServerSocket().apply { reuseAddress = true; bind(InetSocketAddress(InetAddress.getByName("::"), FILE_PORT)) }
            }.getOrNull() ?: return@thread
            while (true) {
                val s = runCatching { ss.accept() }.getOrNull() ?: continue
                thread(isDaemon = true) { receiveFile(s) }
            }
        }
    }

    fun devices(): List<UsbDevice> = usb.deviceList.values.filter { CdcAcm.isOpalNode(it) }

    fun hasPermission(d: UsbDevice) = usb.hasPermission(d)

    fun connect(d: UsbDevice) {
        if (connected) return
        status = "Connecting to ${d.productName ?: d.deviceName}..."
        viewModelScope.launch {
            try {
                val info = withContext(Dispatchers.IO) { OpalStack.attach(CdcAcm.open(usb, d)) }
                self = selfOf(info)
                bundled = FirmwareImage.bundled(getApplication(), info.chip)
                connected = true
                rebooting = false
                status = "Connected"
                addLog("${info.chip} rev ${info.rev}, firmware ${info.firmware} (${info.partition}), ${info.credits} data credits", '!')
                advertise(SVC_NAME, myName)
                if (myStatus.isNotEmpty()) advertise(SVC_STATUS, myStatus)
            } catch (t: Throwable) {
                OpalStack.detach()
                status = "Connection failed: ${t.message}"
                addLog(status, '!')
            }
        }
    }

    private fun selfOf(i: Info): SelfInfo {
        val feats = listOf("privacy", "rendezvous", "seen_filter").filterIndexed { k, _ -> (i.features shr k) and 1 == 1 }
        return SelfInfo(i.chip, i.firmware, i.name, addrStr(i.addr), i.pub.hex(), i.channel, i.privacy, feats,
            i.partition, i.ota, OpalIp.v6(i.pub).hostAddress ?: "", OpalIp.v4(i.pub).hostAddress ?: "")
    }

    fun disconnect() = disconnected("Disconnected")

    private fun disconnected(why: String) {
        OpalStack.detach()
        connected = false
        nbrs.clear()
        status = if (rebooting) "Node restarting with the new firmware…" else why
        addLog(why, '!')
    }

    override fun onCleared() {
        OpalStack.listener = null
        udp.close()
    }

    // -------------------------------------------------------------- link layer (OpalStack.Listener)

    override fun onClosed(why: String) {
        viewModelScope.launch(Dispatchers.Main) { disconnected(why) }
    }

    override fun onEvent(e: HciEvent) {
        viewModelScope.launch(Dispatchers.Main) { linkEvent(e) }
    }

    override fun onGroupUdp(src: InetAddress, payload: ByteArray) {
        viewModelScope.launch(Dispatchers.Main) { onUdp(src, payload, unicast = false) }
    }

    private fun linkEvent(e: HciEvent) {
        when (e) {
            is HciEvent.Nbr -> {
                val a = addrStr(e.addr)
                val old = nbrs[a]
                when (e.event) {
                    HciEvent.LOST -> { nbrs.remove(a); addLog("${old?.displayName ?: a} lost", '<') }
                    else -> {
                        nbrs[a] = (old ?: Nbr(a, e.rssi, e.ageMs)).copy(
                            rssi = e.rssi, ageMs = e.ageMs, v6 = OpalIp.v6(e.pub).hostAddress ?: "",
                            contact = e.contactName.ifEmpty { null },
                            awayChannel = when (e.event) { HciEvent.AWAY -> e.awayCh; HciEvent.BACK -> null; else -> old?.awayChannel },
                        )
                        if (e.event == HciEvent.NEW) addLog("$a discovered, ${e.rssi} dBm", '<')
                    }
                }
            }
            is HciEvent.Svc -> {
                val a = addrStr(e.addr)
                fun get(n: String) = e.services[svcId(n)]?.let { String(it, Charsets.UTF_8) } ?: ""
                val n = nbrs[a] ?: Nbr(a, 0, 0)
                nbrs[a] = n.copy(name = get(SVC_NAME), statusText = get(SVC_STATUS), host = get(SVC_HOST))
                if (get(SVC_NAME).isNotEmpty() && get(SVC_NAME) != n.name) addLog("$a is “${get(SVC_NAME)}”", '<')
            }
            is HciEvent.Chan -> channelState = if (e.rendezvous) "rendezvous on ch ${e.channel} (${e.leaseMs / 1000} s)" else "social"
            is HciEvent.Contact -> addLog("${e.name} shared its recognition key", '!')
            else -> {}
        }
    }

    // -------------------------------------------------------------- application over IP

    private fun nbrByIp(ip: InetAddress): String? = OpalStack.peerByIp(ip)?.let { addrStr(it.addr) }

    private fun onUdp(src: InetAddress, d: ByteArray, unicast: Boolean) {
        if (d.isEmpty() || src == OpalStack.v6 || src == OpalStack.ll) return
        val from = nbrByIp(src) ?: return
        val rssi = nbrs[from]?.rssi
        when (d[0]) {
            T_TEXT, T_GROUP -> messages += Msg(++msgIds, false, if (d[0] == T_GROUP) PUBLIC else from,
                String(d, 1, d.size - 1, Charsets.UTF_8), delivery = Delivery.RECEIVED, rssi = rssi, from = from)
            T_PING -> if (d.size >= 13 && unicast) {
                d[0] = T_PONG
                udpSend(src, d)
            }
            T_PONG -> if (d.size >= 13) {
                val seq = ByteBuffer.wrap(d, 1, 4).int
                pingSent.remove(seq)?.let { t0 ->
                    val ms = (SystemClock.elapsedRealtimeNanos() - t0) / 1e6
                    pings.add(0, "%s  #%d  %.1f ms round trip over UDP".format(nbrs[from]?.displayName ?: from, seq, ms))
                }
            }
        }
    }

    private fun udpSend(dst: InetAddress, payload: ByteArray) {
        viewModelScope.launch(Dispatchers.IO) {
            runCatching { udp.send(DatagramPacket(payload, payload.size, dst, MSG_PORT)) }
                .onFailure { withContext(Dispatchers.Main) { addLog("UDP to $dst: ${it.message}", '!') } }
        }
    }

    private fun peerIp(peer: String): Inet6Address? = nbrs[peer]?.v6?.let { InetAddress.getByName(it) as? Inet6Address }

    fun send(peer: String, text: String) {
        if (text.isBlank()) return
        val bytes = text.toByteArray(Charsets.UTF_8)
        val m = Msg(++msgIds, true, peer, text, delivery = Delivery.SENDING)
        messages += m
        viewModelScope.launch(Dispatchers.IO) {
            val r = runCatching {
                if (peer == PUBLIC) OpalStack.sendGroupUdp(byteArrayOf(T_GROUP) + bytes)
                else {
                    if (vpn == "off") throw java.io.IOException("the OPAL VPN is off")
                    val ip = peerIp(peer) ?: throw java.io.IOException("no address for $peer")
                    udp.send(DatagramPacket(byteArrayOf(T_TEXT) + bytes, bytes.size + 1, ip, MSG_PORT))
                }
            }
            withContext(Dispatchers.Main) {
                update(m.id) { if (r.isSuccess) it.copy(delivery = Delivery.QUEUED) else it.copy(delivery = Delivery.FAILED, error = r.exceptionOrNull()?.message) }
            }
        }
    }

    fun ping(peer: String, count: Int = 10) {
        val ip = peerIp(peer) ?: return
        viewModelScope.launch {
            repeat(count) {
                val seq = ++pingSeq
                pingSent[seq] = SystemClock.elapsedRealtimeNanos()
                udpSend(ip, byteArrayOf(T_PING) + be32(seq) + ByteBuffer.allocate(8).putLong(System.nanoTime() / 1000).array())
                kotlinx.coroutines.delay(300)
            }
        }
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
                return@launch
            }
            sendFile(peer, "photo-${System.currentTimeMillis() / 1000}.jpg", bytes, bmp)
        }
    }

    private suspend fun sendFile(peer: String, name: String, data: ByteArray, bmp: android.graphics.Bitmap?) {
        val m = Msg(++msgIds, true, peer, name, delivery = Delivery.SENDING, file = FileInfo(name, data.size.toLong(), bitmap = bmp))
        messages += m
        val ip = peerIp(peer)
        val r = withContext(Dispatchers.IO) {
            runCatching {
                if (ip == null) throw java.io.IOException("no address for $peer")
                Socket().use { s ->
                    s.connect(InetSocketAddress(ip, FILE_PORT), 5000)
                    val out = DataOutputStream(s.getOutputStream())
                    val nb = name.toByteArray()
                    out.writeShort(nb.size); out.write(nb); out.writeLong(data.size.toLong())
                    var off = 0
                    var last = 0L
                    while (off < data.size) {
                        val n = minOf(16384, data.size - off)
                        out.write(data, off, n)
                        off += n
                        if (SystemClock.elapsedRealtime() - last > 150) {
                            last = SystemClock.elapsedRealtime()
                            val done = off.toLong()
                            withContext(Dispatchers.Main) { update(m.id) { it.copy(delivery = Delivery.QUEUED, file = it.file?.copy(done = done)) } }
                        }
                    }
                    out.flush()
                    s.shutdownOutput()
                    s.getInputStream().read() // the receiver closes once it has everything
                }
            }
        }
        update(m.id) {
            val fi = it.file!!
            if (r.isSuccess) it.copy(delivery = Delivery.DELIVERED, file = fi.copy(done = fi.size, elapsedMs = (SystemClock.elapsedRealtimeNanos() - fi.startedNs) / 1e6))
            else it.copy(delivery = Delivery.FAILED, error = r.exceptionOrNull()?.message)
        }
    }

    private fun receiveFile(s: Socket) {
        s.use {
            val from = nbrByIp(s.inetAddress) ?: return
            val inp = DataInputStream(s.getInputStream())
            val nb = ByteArray(inp.readUnsignedShort()); inp.readFully(nb)
            val name = String(nb, Charsets.UTF_8).replace('/', '_').replace('\\', '_').ifEmpty { "file" }
            val size = inp.readLong()
            if (size < 0 || size > 64L shl 20) return
            val id = ++msgIds
            viewModelScope.launch(Dispatchers.Main) {
                messages += Msg(id, false, from, name, delivery = Delivery.RECEIVED, rssi = nbrs[from]?.rssi, from = from, file = FileInfo(name, size))
            }
            val data = ByteArray(size.toInt())
            var off = 0
            var last = 0L
            while (off < data.size) {
                val n = inp.read(data, off, data.size - off)
                if (n < 0) break
                off += n
                if (SystemClock.elapsedRealtime() - last > 150) {
                    last = SystemClock.elapsedRealtime()
                    val done = off.toLong()
                    viewModelScope.launch(Dispatchers.Main) { update(id) { it.copy(file = it.file?.copy(done = done)) } }
                }
            }
            val dir = java.io.File(getApplication<Application>().getExternalFilesDir(null), "received").apply { mkdirs() }
            val f = java.io.File(dir, name)
            runCatching { f.writeBytes(data.copyOf(off)) }
            val bmp = if (off == data.size) runCatching { android.graphics.BitmapFactory.decodeByteArray(data, 0, off) }.getOrNull() else null
            viewModelScope.launch(Dispatchers.Main) {
                update(id) {
                    val fi = it.file!!
                    it.copy(file = fi.copy(done = off.toLong(), bitmap = bmp, path = f.path, elapsedMs = (SystemClock.elapsedRealtimeNanos() - fi.startedNs) / 1e6),
                        error = if (off < data.size) "connection closed at $off of ${data.size} bytes" else null)
                }
                addLog("received $name ($off B over TCP) → ${f.path}", '!')
            }
        }
    }

    private fun update(id: Long, f: (Msg) -> Msg) {
        val i = messages.indexOfFirst { it.id == id }
        if (i >= 0) messages[i] = f(messages[i])
    }

    // -------------------------------------------------------------- link-layer controls

    private fun addrBytes(a: String) = a.split(":").map { it.toInt(16).toByte() }.toByteArray()

    private suspend fun advertise(svc: String, value: String) = withContext(Dispatchers.IO) {
        val b = value.toByteArray(Charsets.UTF_8).let { if (it.size > 32) it.copyOf(32) else it }
        if (b.isEmpty()) OpalStack.cmd(Op.SVC_WITHDRAW, be32(svcId(svc))) else OpalStack.cmd(Op.SVC_REGISTER, be32(svcId(svc)) + b)
    }

    fun share(peer: String) = act("Recognition key sent") { OpalStack.cmd(Op.CONTACT_SHARE, addrBytes(peer)) }

    fun rendezvous(peer: String, channel: Int = 11, leaseS: Int = 10) =
        act("Rendezvous requested on channel $channel") { OpalStack.cmd(Op.CHAN_RENDEZVOUS, addrBytes(peer) + byteArrayOf(channel.toByte()) + le32(leaseS * 1000)) }

    fun publishName() = act(null) { prefs.edit().putString("name", myName).apply(); advertise(SVC_NAME, myName) }

    fun publishStatus() = act(null) { prefs.edit().putString("status", myStatus).apply(); advertise(SVC_STATUS, myStatus) }

    /** Privacy rotates the key, so the IP addresses change: the VPN is rebuilt with the new ones. */
    fun setPrivacy(on: Boolean, epochS: Int, restartVpn: () -> Unit) = act(if (on) "Privacy on" else "Privacy off") {
        OpalStack.cmd(Op.PRIV_SET, byteArrayOf(if (on) 1 else 0) + le32(if (on) epochS else 0))
        OpalStack.refreshInfo()?.let { i -> withContext(Dispatchers.Main) { self = selfOf(i) } }
        withContext(Dispatchers.Main) { restartVpn() }
    }

    fun refreshSettings() = act(null) {
        val l = dev.opal.tester.hci.Setting.list(OpalStack.cmd(Op.CONFIG_GET))
        withContext(Dispatchers.Main) { settings = l }
    }

    /** null: back to the build default. */
    fun setSetting(s: dev.opal.tester.hci.Setting, v: Int?) = act(null) {
        if (v == null) OpalStack.cmd(Op.CONFIG_RESET, byteArrayOf(s.id.toByte()))
        else OpalStack.cmd(Op.CONFIG_SET, byteArrayOf(s.id.toByte()) + le32(v))
        val l = dev.opal.tester.hci.Setting.list(OpalStack.cmd(Op.CONFIG_GET))
        withContext(Dispatchers.Main) {
            settings = l
            val n = l.first { it.id == s.id }
            addLog("${n.name} = ${n.value}" + if (n.afterReboot) " (after a reboot)" else "", '!')
        }
    }

    fun refreshStats() = act(null) {
        val b = OpalStack.cmd(Op.STATS)
        val names = listOf("tx beacon", "tx data", "tx group", "tx fail", "tx bytes", "rx beacon", "rx data", "rx group", "rx bad",
            "rx auth fail", "rx replay", "rx unknown", "rx foreign", "suppressed", "rotations")
        val bb = ByteBuffer.wrap(b).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        val c = OpalStack.counters
        val l = names.mapIndexedNotNull { i, n -> if (b.size >= 4 * (i + 1)) n to (bb.getInt(4 * i).toLong() and 0xffffffffL).toString() else null } +
            listOf("IP tx unicast" to "${c[0]}", "IP tx group" to "${c[1]}", "IP rx" to "${c[2]}", "IP no route" to "${c[3]}", "IP spoofed" to "${c[4]}")
        withContext(Dispatchers.Main) { stats = l }
    }

    /** Writes [img] to the node's other slot, checks it, and restarts the node on it. */
    fun updateFirmware(img: FirmwareImage) {
        val s = self ?: return
        if (img.chip != s.chip) {
            addLog("this image is for ${img.chip}, the node is ${s.chip}", '!')
            return
        }
        updating = "Updating to ${img.version}…"
        updateProgress = 0
        viewModelScope.launch {
            val t0 = SystemClock.elapsedRealtime()
            val r = withContext(Dispatchers.IO) {
                runCatching {
                    OpalStack.update(img.bytes) { p -> viewModelScope.launch(Dispatchers.Main) { updateProgress = p } }
                }
            }
            if (r.isSuccess) {
                rebooting = true
                val took = (SystemClock.elapsedRealtime() - t0) / 1000.0
                updating = "Written and checked in %.0f s; the node restarts".format(took)
                addLog("firmware ${img.version} written (${img.bytes.size} B), node restarting", '!')
                // Usually the USB link survives the reset: attach again on it. If it went away instead, the
                // USB attach broadcast reconnects (MainActivity).
                for (attempt in 1..10) {
                    kotlinx.coroutines.delay(1500)
                    if (!connected) break
                    val i = withContext(Dispatchers.IO) { runCatching { OpalStack.reattach() }.getOrNull() } ?: continue
                    nbrs.clear()
                    self = selfOf(i)
                    rebooting = false
                    updating = "Now running ${i.firmware} from ${i.partition} (written in %.0f s)".format(took)
                    addLog(updating!!, '!')
                    runCatching { advertise(SVC_NAME, myName); if (myStatus.isNotEmpty()) advertise(SVC_STATUS, myStatus) }
                    break
                }
            } else {
                updating = "Update failed: ${r.exceptionOrNull()?.message}"
                addLog(updating!!, '!')
            }
        }
    }

    fun updateFromFile(uri: android.net.Uri) {
        viewModelScope.launch {
            val b = withContext(Dispatchers.IO) { runCatching { getApplication<Application>().contentResolver.openInputStream(uri)!!.use { it.readBytes() } }.getOrNull() }
            val img = b?.let(FirmwareImage::parse)
            if (img == null) addLog("not an ESP32 application image", '!') else updateFirmware(img)
        }
    }

    fun vpnChanged() {
        vpn = OpalVpnService.current ?: "off"
    }

    private fun act(done: String?, f: suspend () -> Unit) {
        viewModelScope.launch {
            try {
                withContext(Dispatchers.IO) { f() }
                done?.let { addLog(it, '!') }
            } catch (t: Throwable) {
                addLog("error: ${t.message}", '!')
            }
        }
    }

    fun addLog(s: String, kind: Char) {
        log += LogLine(System.currentTimeMillis(), s, kind)
        if (log.size > 800) log.removeRange(0, log.size - 800)
    }
}
