package dev.opal.tester.node

import dev.opal.tester.usb.CdcAcm
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.withTimeout
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong
import kotlin.concurrent.thread

/**
 * The node's machine interface (firmware/opal_node/main/host_api.c) over the USB console:
 * requests `j <id> <op> [args]`, replies `{"id":N,"ok":...}`, events `{"ev":...}`, one JSON object per line.
 * Anything else on the console (prompt, echo, logs) is ignored, but passed to [onRawLine] for the log.
 */
class NodeLink(
    private val port: CdcAcm,
    private val onEvent: (JSONObject) -> Unit,
    private val onRawLine: (String) -> Unit,
    private val onClosed: (Throwable?) -> Unit,
) {
    private val ids = AtomicLong(1)
    private val pending = ConcurrentHashMap<Long, CompletableDeferred<JSONObject>>()
    @Volatile private var running = true

    private val reader = thread(name = "opal-usb-rx", isDaemon = true) {
        val buf = ByteArray(16384)
        val line = ByteArrayOutputStream()
        var err: Throwable? = null
        try {
            while (running) {
                val n = port.read(buf)
                for (i in 0 until n) {
                    val b = buf[i]
                    if (b == '\n'.code.toByte()) {
                        handle(line.toString(Charsets.UTF_8.name()).trimEnd('\r'))
                        line.reset()
                    } else if (line.size() < 65536) {
                        line.write(b.toInt())
                    }
                }
            }
        } catch (t: Throwable) {
            err = t
        }
        pending.values.forEach { it.completeExceptionally(err ?: IllegalStateException("link closed")) }
        if (running) onClosed(err)
    }

    private fun handle(raw: String) {
        onRawLine(raw)
        // A JSON line can follow a prompt that the console redrew on the same line: parse from the first '{'.
        val k = raw.indexOf('{')
        if (k < 0) return
        val o = runCatching { JSONObject(raw.substring(k)) }.getOrNull() ?: return
        if (o.has("id")) {
            pending.remove(o.optLong("id"))?.complete(o)
        } else if (o.has("ev")) {
            onEvent(o)
        }
    }

    /** Sends one request and waits for its reply. Throws on timeout or `ok:false`. */
    suspend fun request(op: String, vararg args: String, timeoutMs: Long = 4000): JSONObject {
        val id = ids.getAndIncrement()
        val d = CompletableDeferred<JSONObject>()
        pending[id] = d
        val line = buildString {
            append("j ").append(id).append(' ').append(op)
            args.forEach { append(' ').append(it) }
            append("\r\n")
        }
        try {
            port.write(line.toByteArray(Charsets.US_ASCII))
            val r = withTimeout(timeoutMs) { d.await() }
            if (!r.optBoolean("ok")) throw NodeError(r.optString("err", "error"))
            return r
        } finally {
            pending.remove(id)
        }
    }

    fun close() {
        running = false
        port.close()
        reader.join(500)
    }
}

class NodeError(msg: String) : Exception(msg)

fun ByteArray.hex(): String = joinToString("") { "%02x".format(it) }

fun String.unhex(): ByteArray {
    val out = ByteArray(length / 2)
    for (i in out.indices) out[i] = ((Character.digit(this[2 * i], 16) shl 4) or Character.digit(this[2 * i + 1], 16)).toByte()
    return out
}
