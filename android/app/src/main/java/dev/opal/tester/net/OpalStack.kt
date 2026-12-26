package dev.opal.tester.net

import dev.opal.tester.hci.Hci
import dev.opal.tester.hci.HciEvent
import dev.opal.tester.hci.Info
import dev.opal.tester.hci.Op
import dev.opal.tester.hci.PROTO_IPV4
import dev.opal.tester.hci.PROTO_IPV6
import dev.opal.tester.hci.be32
import dev.opal.tester.hci.hex
import dev.opal.tester.hci.le32
import dev.opal.tester.hci.sha256
import dev.opal.tester.usb.CdcAcm
import java.io.FileOutputStream
import java.net.Inet4Address
import java.net.Inet6Address
import java.net.InetAddress
import java.nio.ByteBuffer
import java.util.concurrent.ConcurrentHashMap

/** IP addresses of an OPAL node, derived from its public key (same as tools/opal-hci). */
object OpalIp {
    private val PREFIX = byteArrayOf(0xfd.toByte(), 0x4f, 0x50, 0x41, 0x4c, 0, 0, 0)
    private fun h(pub: ByteArray) = sha256("opal-ip".toByteArray(), pub)
    fun v6(pub: ByteArray): Inet6Address = Inet6Address.getByAddress(null, PREFIX + h(pub).copyOfRange(0, 8), null)
    fun ll(pub: ByteArray): Inet6Address =
        Inet6Address.getByAddress(null, byteArrayOf(0xfe.toByte(), 0x80.toByte(), 0, 0, 0, 0, 0, 0) + h(pub).copyOfRange(0, 8), null)
    fun v4(pub: ByteArray): Inet4Address {
        val x = h(pub)
        var b = x[8].toInt() and 0xff; val c = x[9].toInt() and 0xff; var d = x[10].toInt() and 0xff
        if (b == 0 && c == 0 && d == 0) d = 1
        if (b == 255 && c == 255 && d == 255) { b = 254; d = 254 }
        return InetAddress.getByAddress(byteArrayOf(10, b.toByte(), c.toByte(), d.toByte())) as Inet4Address
    }
    val ALL_NODES: Inet6Address = InetAddress.getByName("ff02::1") as Inet6Address
}

class Peer(val addr: ByteArray, val pub: ByteArray) {
    val v6 = OpalIp.v6(pub); val ll = OpalIp.ll(pub); val v4 = OpalIp.v4(pub)
}

/**
 * The phone's OPAL host stack: what opald does on Linux. It owns the USB link (HCI) and, once the VPN
 * service has a TUN, carries IP over OPAL: IP -> OPAL address from the neighbour table, unicast as
 * UNITDATA, multicast as public GROUP frames; a received packet whose source address does not derive from
 * the sending neighbour's key is dropped.
 *
 * Android does not route multicast through a VPN, so the group messages of the chat (UDP to ff02::1 port
 * [GROUP_PORT]) are built and taken apart here, and handed to [listener] directly.
 */
object OpalStack {
    const val GROUP_PORT = 4242
    const val MTU = 1440

    interface Listener {
        fun onEvent(e: HciEvent)
        fun onGroupUdp(src: InetAddress, payload: ByteArray)
        fun onClosed(why: String)
    }

    @Volatile var hci: Hci? = null; private set
    @Volatile var info: Info? = null; private set
    @Volatile var listener: Listener? = null
    @Volatile var tunOut: FileOutputStream? = null
    val peers = ConcurrentHashMap<String, Peer>()
    private val byIp = ConcurrentHashMap<InetAddress, Peer>()
    @Volatile var counters = LongArray(5); private set // tx unicast, tx group, rx, dropped no route, dropped spoofed

    val v6: Inet6Address? get() = info?.let { OpalIp.v6(it.pub) }
    val ll: Inet6Address? get() = info?.let { OpalIp.ll(it.pub) }
    val v4: Inet4Address? get() = info?.let { OpalIp.v4(it.pub) }

    fun attach(port: CdcAcm): Info {
        detach()
        val h = Hci(port, ::onEvent) { t -> detached(t?.message ?: "USB link closed") }
        hci = h
        return setup(h)
    }

    /**
     * After a reboot on the same USB link (the USB-Serial-JTAG of the S3 and C6 stays enumerated across a
     * software reset, so the phone sees no detach): attach again to the fresh controller.
     */
    fun reattach(): Info {
        val h = hci ?: throw java.io.IOException("not connected")
        peers.clear()
        byIp.clear()
        return setup(h)
    }

    private fun setup(h: Hci): Info {
        val i = h.info()
        info = i
        h.cmd(Op.ATTACH)
        h.cmd(Op.TIME_SET, ByteBuffer.allocate(8).order(java.nio.ByteOrder.LITTLE_ENDIAN).putLong(System.currentTimeMillis() / 1000).array())
        h.cmd(Op.SVC_SUBSCRIBE, be32(-1))
        h.cmd(Op.NBR_LIST)
        return i
    }

    /** Re-reads INFO: after privacy is switched, the key and so the addresses change. */
    fun refreshInfo(): Info? = hci?.info()?.also { info = it }

    fun detach() {
        hci?.let { runCatching { it.close() } }
        hci = null
        info = null
        peers.clear()
        byIp.clear()
    }

    private fun detached(why: String) {
        hci = null
        listener?.onClosed(why)
    }

    private fun onEvent(e: HciEvent) {
        when (e) {
            is HciEvent.Nbr -> {
                val k = e.addr.hex()
                when (e.event) {
                    HciEvent.LOST -> peers.remove(k)?.let { p -> byIp.remove(p.v6); byIp.remove(p.ll); byIp.remove(p.v4) }
                    HciEvent.AWAY, HciEvent.BACK -> {}
                    else -> if (peers[k]?.pub?.contentEquals(e.pub) != true) {
                        peers.remove(k)?.let { p -> byIp.remove(p.v6); byIp.remove(p.ll); byIp.remove(p.v4) }
                        val p = Peer(e.addr, e.pub)
                        peers[k] = p
                        byIp[p.v6] = p; byIp[p.ll] = p; byIp[p.v4] = p
                    }
                }
                listener?.onEvent(e)
            }
            is HciEvent.UnitData -> if (e.proto == PROTO_IPV6 || e.proto == PROTO_IPV4) deliver(e.src, e.proto, e.sdu) else listener?.onEvent(e)
            is HciEvent.Group -> if (e.proto == PROTO_IPV6 || e.proto == PROTO_IPV4) deliver(e.src, e.proto, e.sdu) else listener?.onEvent(e)
            else -> listener?.onEvent(e)
        }
    }

    private fun deliver(src: ByteArray, proto: Int, p: ByteArray) {
        val peer = peers[src.hex()]
        val ok = peer != null && when (proto) {
            PROTO_IPV6 -> p.size >= 40 && (p[0].toInt() shr 4) == 6 &&
                (p.copyOfRange(8, 24).contentEquals(peer.v6.address) || p.copyOfRange(8, 24).contentEquals(peer.ll.address))
            else -> p.size >= 20 && (p[0].toInt() shr 4) == 4 && p.copyOfRange(12, 16).contentEquals(peer.v4.address)
        }
        if (!ok) { counters[4]++; return }
        counters[2]++
        // the chat's group messages: UDP to ff02::1, port GROUP_PORT
        if (proto == PROTO_IPV6 && p.size >= 48 && p[6].toInt() == 17 &&
            p.copyOfRange(24, 40).contentEquals(OpalIp.ALL_NODES.address) &&
            ((p[42].toInt() and 0xff) shl 8 or (p[43].toInt() and 0xff)) == GROUP_PORT) {
            val len = ((p[44].toInt() and 0xff) shl 8) or (p[45].toInt() and 0xff)
            if (len >= 8 && 40 + len <= p.size) {
                listener?.onGroupUdp(Inet6Address.getByAddress(null, p.copyOfRange(8, 24), null), p.copyOfRange(48, 40 + len))
            }
            return
        }
        runCatching { tunOut?.write(p) }
    }

    /** A packet the phone's IP stack sent on the OPAL VPN. */
    fun routeOut(p: ByteArray, n: Int) {
        val h = hci ?: return
        if (n < 20 || n > MTU) return
        val pkt = p.copyOf(n)
        val (proto, dst) = when (pkt[0].toInt() shr 4) {
            6 -> if (n >= 40) PROTO_IPV6 to InetAddress.getByAddress(pkt.copyOfRange(24, 40)) else return
            4 -> PROTO_IPV4 to InetAddress.getByAddress(pkt.copyOfRange(16, 20))
            else -> return
        }
        if (proto == PROTO_IPV6 && (pkt[6].toInt() == 0 || (pkt[6].toInt() == 58 && n > 40 && (pkt[40].toInt() and 0xff) == 133))) return
        if (dst.isMulticastAddress || dst.hostAddress == "10.255.255.255") {
            counters[1]++
            runCatching { h.group(true, proto, pkt) }
            return
        }
        val peer = byIp[dst] ?: run { counters[3]++; return }
        counters[0]++
        runCatching { h.unitData(peer.addr, proto, pkt) }
    }

    /** UDP from this node's address to ff02::1 port GROUP_PORT, as one public group frame. */
    fun sendGroupUdp(payload: ByteArray) {
        val h = hci ?: throw java.io.IOException("not connected")
        val src = v6 ?: return
        val udpLen = 8 + payload.size
        val pkt = ByteBuffer.allocate(40 + udpLen)
        pkt.putInt(0x60000000).putShort(udpLen.toShort()).put(17).put(1)
        pkt.put(src.address).put(OpalIp.ALL_NODES.address)
        pkt.putShort(GROUP_PORT.toShort()).putShort(GROUP_PORT.toShort()).putShort(udpLen.toShort()).putShort(0).put(payload)
        val b = pkt.array()
        // checksum over the pseudo-header and the UDP datagram
        var sum = 0L
        fun add(a: ByteArray, from: Int, to: Int) {
            var i = from
            while (i < to) { sum += ((a[i].toInt() and 0xff) shl 8) or (if (i + 1 < to) a[i + 1].toInt() and 0xff else 0); i += 2 }
        }
        add(b, 8, 40)
        sum += udpLen.toLong() + 17
        add(b, 40, b.size)
        while (sum shr 16 != 0L) sum = (sum and 0xffff) + (sum shr 16)
        var c = sum.inv().toInt() and 0xffff
        if (c == 0) c = 0xffff
        b[46] = (c shr 8).toByte(); b[47] = c.toByte()
        counters[1]++
        h.group(true, PROTO_IPV6, b)
    }

    fun peerByIp(ip: InetAddress): Peer? = byIp[ip]

    fun cmd(op: Int, params: ByteArray = ByteArray(0), timeoutMs: Long = 3000): ByteArray =
        (hci ?: throw java.io.IOException("not connected")).cmd(op, params, timeoutMs)

    /** Firmware update over the HCI: erase, write in 1 KB steps, check the SHA-256, reboot. */
    fun update(image: ByteArray, progress: (Int) -> Unit) {
        val sha = sha256(image)
        cmd(Op.OTA_BEGIN, le32(image.size), 30000)
        var off = 0
        var last = -1
        while (off < image.size) {
            val end = minOf(off + 1024, image.size)
            val r = cmd(Op.OTA_DATA, le32(off) + image.copyOfRange(off, end), 5000)
            off = ByteBuffer.wrap(r, 0, 4).order(java.nio.ByteOrder.LITTLE_ENDIAN).int
            val pct = (off.toLong() * 100 / image.size).toInt()
            if (pct != last) { last = pct; progress(pct) }
        }
        cmd(Op.OTA_END, sha, 30000)
        runCatching { cmd(Op.REBOOT, timeoutMs = 2000) }
    }
}
