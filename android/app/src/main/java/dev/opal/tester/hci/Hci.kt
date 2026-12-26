package dev.opal.tester.hci

import dev.opal.tester.usb.CdcAcm
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import kotlin.concurrent.thread

/*
 * OPAL HCI, host side (docs/hci.md): binary packets on the node's USB port, framed as 0x00 COBS(packet) 0x00.
 * Same protocol as tools/opal-hci (Rust) and tools/opal_hci.py.
 */

const val PROTO_IPV4 = 0x0800
const val PROTO_IPV6 = 0x86DD

object Op {
    const val INFO = 0x01; const val ATTACH = 0x02; const val NBR_LIST = 0x03
    const val SVC_REGISTER = 0x04; const val SVC_WITHDRAW = 0x05; const val SVC_SUBSCRIBE = 0x06
    const val CHAN_RENDEZVOUS = 0x09; const val PRIV_SET = 0x0B; const val TIME_SET = 0x0C
    const val CONTACT_SHARE = 0x0D; const val STATS = 0x0F; const val RADIO = 0x10
    const val OTA_BEGIN = 0x30; const val OTA_DATA = 0x31; const val OTA_END = 0x32; const val OTA_ABORT = 0x33
    const val REBOOT = 0x34
    const val CONFIG_GET = 0x12
    const val CONFIG_SET = 0x13
    const val CONFIG_RESET = 0x14
}

fun statusText(st: Int) = when (st) {
    0 -> "ok"; -1 -> "bad argument"; -2 -> "no such neighbour"; -3 -> "neighbour away"; -4 -> "busy"
    -5 -> "no memory or budget exceeded"; -6 -> "radio"; -7 -> "wrong state"; -8 -> "crypto"; -9 -> "time not set"
    -10 -> "feature not built"; -20 -> "unknown command"; -21 -> "malformed packet"
    -22 -> "unknown setting"; -23 -> "value out of range"; -24 -> "setting could not be applied"
    -30 -> "no OTA partition: flash this node over USB once"; -31 -> "image rejected (wrong chip?)"
    -32 -> "SHA-256 mismatch"; -33 -> "unexpected offset"; -34 -> "flash error"
    else -> "error $st"
}

/** A runtime setting of the controller (CONFIG.GET / CONFIG.SET, docs/hci.md). */
data class Setting(val id: Int, val value: Int, val min: Int, val max: Int, val default: Int, val afterReboot: Boolean, val name: String) {
    companion object {
        fun list(b: ByteArray): List<Setting> {
            val r = Rd(b)
            return List(r.u8()) { Setting(r.u8(), r.u32().toInt(), r.u32().toInt(), r.u32().toInt(), r.u32().toInt(), r.u8() and 1 != 0, r.str()) }
        }
    }
}

class HciError(val status: Int, what: String) : IOException("$what: ${statusText(status)}")

fun sha256(vararg parts: ByteArray): ByteArray = MessageDigest.getInstance("SHA-256").run { parts.forEach { update(it) }; digest() }

/** Service identifier: the first 4 bytes of SHA-256(name), big-endian. */
fun svcId(name: String): Int = ByteBuffer.wrap(sha256(name.toByteArray())).int

fun ByteArray.hex(): String = joinToString("") { "%02x".format(it) }

fun addrStr(a: ByteArray) = a.joinToString(":") { "%02x".format(it) }

object Cobs {
    fun encode(src: ByteArray): ByteArray {
        val out = ByteArrayOutputStream(src.size + src.size / 254 + 2)
        var block = ByteArrayOutputStream()
        for (b in src) {
            if (b.toInt() == 0) {
                out.write(block.size() + 1); block.writeTo(out); block = ByteArrayOutputStream()
            } else {
                block.write(b.toInt())
                if (block.size() == 254) { out.write(0xFF); block.writeTo(out); block = ByteArrayOutputStream() }
            }
        }
        out.write(block.size() + 1); block.writeTo(out)
        return out.toByteArray()
    }

    fun decode(src: ByteArray, n: Int): ByteArray? {
        val out = ByteArrayOutputStream(n)
        var i = 0
        while (i < n) {
            val c = src[i].toInt() and 0xFF
            if (c == 0) return null
            i++
            val end = i + c - 1
            if (end > n) return null
            out.write(src, i, end - i)
            i = end
            if (c != 0xFF && i < n) out.write(0)
        }
        return out.toByteArray()
    }
}

/** Little-endian reader with the HCI's exceptions (protocol ids and service ids are big-endian). */
class Rd(private val b: ByteArray, private var i: Int = 0) {
    fun u8() = b[i++].toInt() and 0xFF
    fun i8() = b[i++].toInt()
    fun u16() = u8() or (u8() shl 8)
    fun u16be() = (u8() shl 8) or u8()
    fun u32() = u16().toLong() or (u16().toLong() shl 16)
    fun i32be() = (u8() shl 24) or (u8() shl 16) or (u8() shl 8) or u8()
    fun bytes(n: Int) = b.copyOfRange(i, i + n).also { i += n }
    fun str() = String(bytes(u8()), Charsets.UTF_8)
    fun rest() = b.copyOfRange(i, b.size).also { i = b.size }
    fun left() = b.size - i
}

data class Info(
    val api: Int, val chip: String, val rev: Int, val firmware: String, val name: String, val addr: ByteArray,
    val pub: ByteArray, val channel: Int, val privacy: Boolean, val epoch: Long, val features: Int,
    val ota: Boolean, val pendingVerify: Boolean, val partition: String, val credits: Int,
)

fun parseInfo(b: ByteArray): Info {
    val r = Rd(b)
    val i = Info(r.u8(), r.str(), r.u16(), r.str(), r.str(), r.bytes(6), r.bytes(32), r.u8(), r.u8() != 0, r.u32(),
        r.u8(), r.u8() != 0, r.u8() != 0, r.str(), 1)
    return if (r.left() > 0) i.copy(credits = maxOf(1, r.u8())) else i
}

sealed class HciEvent {
    data class Conf(val tag: Int, val delivered: Boolean) : HciEvent()
    class UnitData(val src: ByteArray, val rssi: Int, val proto: Int, val sdu: ByteArray) : HciEvent()
    class Group(val src: ByteArray, val rssi: Int, val public: Boolean, val proto: Int, val sdu: ByteArray) : HciEvent()
    class Nbr(val event: Int, val addr: ByteArray, val pub: ByteArray, val rssi: Int, val ageMs: Long, val awayCh: Int,
              val contactName: String) : HciEvent()
    class Svc(val addr: ByteArray, val services: Map<Int, ByteArray>) : HciEvent()
    class Chan(val rendezvous: Boolean, val channel: Int, val leaseMs: Long, val peer: ByteArray) : HciEvent()
    class Contact(val name: String, val from: ByteArray) : HciEvent()

    companion object {
        const val NEW = 0; const val UPDATED = 1; const val AWAY = 2; const val BACK = 3; const val LOST = 4; const val PRESENT = 0xFF

        fun parse(p: ByteArray): HciEvent? = runCatching {
            val r = Rd(p, 1)
            when (p[0].toInt() and 0xFF) {
                0x81 -> Conf(r.u16(), r.u8() != 0)
                0x82 -> UnitData(r.bytes(6), r.i8(), r.u16be(), r.rest())
                0x83 -> Group(r.bytes(6), r.i8(), r.u8() == 0, r.u16be(), r.rest())
                0x84 -> {
                    val ev = r.u8(); r.u8()
                    val a = r.bytes(6); val pub = r.bytes(32); val rssi = r.i8(); val age = r.u32(); r.u16()
                    val away = r.u8(); r.u32(); r.i8()
                    Nbr(ev, a, pub, rssi, age, away, r.str())
                }
                0x85 -> {
                    val a = r.bytes(6)
                    val m = LinkedHashMap<Int, ByteArray>()
                    repeat(r.u8()) { val id = r.i32be(); m[id] = r.bytes(r.u8()) }
                    Svc(a, m)
                }
                0x86 -> Chan(r.u8() != 0, r.u8(), r.u32(), r.bytes(6))
                0x87 -> { r.u8(); val n = r.str(); Contact(n, r.bytes(6)) }
                else -> null
            }
        }.getOrNull()
    }
}

/**
 * The controller on USB. Commands are matched to their response by (op, seq); data requests wait for a
 * credit (FLOW.ind), so the node's USB buffer never overflows; everything else goes to [onEvent].
 */
class Hci(private val port: CdcAcm, private val onEvent: (HciEvent) -> Unit, private val onClosed: (Throwable?) -> Unit) {
    private val seq = AtomicInteger(0)
    private val waiting = ConcurrentHashMap<Int, LinkedBlockingQueue<Pair<Int, ByteArray>>>()
    private val flowLock = Object()
    private var inflight = 0
    private var credits = 1
    @Volatile private var running = true

    private val reader = thread(name = "opal-hci-rx", isDaemon = true) {
        val buf = ByteArray(16384)
        val frame = ByteArray(4096)
        var fl = 0
        var inPkt = false
        var err: Throwable? = null
        try {
            while (running) {
                val n = port.read(buf)
                for (k in 0 until n) {
                    val b = buf[k]
                    if (b.toInt() == 0) {
                        if (inPkt && fl > 0) {
                            Cobs.decode(frame, fl)?.let { if (it.isNotEmpty()) packet(it) }
                        }
                        inPkt = true; fl = 0  // the closing zero may open the next packet
                    } else if (inPkt && fl < frame.size) {
                        frame[fl++] = b
                    }
                }
            }
        } catch (t: Throwable) {
            err = t
        }
        waiting.values.forEach { it.offer(-127 to ByteArray(0)) }
        if (running) onClosed(err)
    }

    init {
        port.write(byteArrayOf(0, 0))
    }

    private fun packet(p: ByteArray) {
        when (p[0].toInt() and 0xFF) {
            0x80 -> if (p.size >= 4) {
                val key = ((p[1].toInt() and 0xFF) shl 8) or (p[2].toInt() and 0xFF)
                waiting.remove(key)?.offer(p[3].toInt() to p.copyOfRange(4, p.size))
            }
            0x88 -> if (p.size >= 2) synchronized(flowLock) {
                inflight = maxOf(0, inflight - (p[1].toInt() and 0xFF)); flowLock.notifyAll()
            }
            else -> HciEvent.parse(p)?.let(onEvent)
        }
    }

    private fun write(p: ByteArray) {
        val f = Cobs.encode(p)
        val out = ByteArray(f.size + 2)
        System.arraycopy(f, 0, out, 1, f.size)
        port.write(out)
    }

    /** Runs a command; throws [HciError] on a non-zero status. OTA.DATA returns its `next` even on error. */
    fun cmd(op: Int, params: ByteArray = ByteArray(0), timeoutMs: Long = 3000): ByteArray {
        val s = seq.getAndIncrement() and 0xFF
        val q = LinkedBlockingQueue<Pair<Int, ByteArray>>(1)
        waiting[(op shl 8) or s] = q
        write(byteArrayOf(op.toByte(), s.toByte()) + params)
        val (st, body) = q.poll(timeoutMs, TimeUnit.MILLISECONDS) ?: run {
            waiting.remove((op shl 8) or s)
            throw IOException("no answer to command 0x%02x".format(op))
        }
        if (st == -127) throw IOException("link closed")
        if (st != 0 && !(op == Op.OTA_DATA && body.size >= 4)) throw HciError(st, "command 0x%02x".format(op))
        return body
    }

    fun info(): Info = parseInfo(cmd(Op.INFO)).also { synchronized(flowLock) { credits = it.credits; flowLock.notifyAll() } }

    private fun data(p: ByteArray) {
        synchronized(flowLock) {
            val end = System.currentTimeMillis() + 1000
            while (inflight >= credits) {
                val left = end - System.currentTimeMillis()
                if (left <= 0) { inflight = 0; break } // a lost FLOW.ind must not block forever
                flowLock.wait(left)
            }
            inflight++
        }
        write(p)
    }

    fun unitData(dst: ByteArray, proto: Int, sdu: ByteArray, tag: Int = 0) =
        data(byteArrayOf(0x40, tag.toByte(), (tag shr 8).toByte()) + dst + byteArrayOf((proto shr 8).toByte(), proto.toByte()) + sdu)

    fun group(public: Boolean, proto: Int, sdu: ByteArray) =
        data(byteArrayOf(0x41, if (public) 0 else 1, (proto shr 8).toByte(), proto.toByte()) + sdu)

    fun close() {
        running = false
        port.close()
    }
}

fun le32(v: Int) = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(v).array()
fun be32(v: Int) = ByteBuffer.allocate(4).putInt(v).array()
