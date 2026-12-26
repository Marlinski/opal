package dev.opal.tester.net

import android.content.Intent
import android.net.VpnService
import android.os.ParcelFileDescriptor
import java.io.FileInputStream
import java.io.FileOutputStream
import kotlin.concurrent.thread

/**
 * The OPAL network interface on Android: a VPN whose TUN carries the OPAL prefixes only
 * (fd4f:5041:4c00::/64 and 10.0.0.0/8), with this node's addresses derived from its key. Everything
 * else keeps using the phone's normal networks.
 */
class OpalVpnService : VpnService() {
    private var tun: ParcelFileDescriptor? = null
    @Volatile private var reader: Thread? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            close()
            stopSelf()
            return START_NOT_STICKY
        }
        val v6 = OpalStack.v6
        val v4 = OpalStack.v4
        if (v6 == null || v4 == null) {
            stopSelf()
            return START_NOT_STICKY
        }
        close()
        val fd = Builder()
            .setSession("OPAL")
            .setMtu(OpalStack.MTU)
            .addAddress(v6, 64)
            .addAddress(v4, 8)
            .addRoute("fd4f:5041:4c00::", 64)
            .addRoute("10.0.0.0", 8)
            .setBlocking(true)
            .establish() ?: run { stopSelf(); return START_NOT_STICKY }
        tun = fd
        OpalStack.tunOut = FileOutputStream(fd.fileDescriptor)
        running = true
        current = "$v6, $v4"
        reader = thread(name = "opal-tun", isDaemon = true) {
            val inp = FileInputStream(fd.fileDescriptor)
            val buf = ByteArray(2048)
            try {
                while (true) {
                    val n = inp.read(buf)
                    if (n <= 0) break
                    OpalStack.routeOut(buf, n)
                }
            } catch (_: Throwable) {
            }
        }
        return START_STICKY
    }

    private fun close() {
        OpalStack.tunOut = null
        tun?.let { runCatching { it.close() } }
        tun = null
        running = false
        current = null
    }

    override fun onRevoke() {
        close()
        super.onRevoke()
    }

    override fun onDestroy() {
        close()
        super.onDestroy()
    }

    companion object {
        const val ACTION_STOP = "dev.opal.tester.VPN_STOP"
        @Volatile var running = false
        @Volatile var current: String? = null
    }
}
