package dev.opal.tester.usb

import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbEndpoint
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import java.io.IOException

/**
 * Minimal CDC-ACM link to an Espressif USB-Serial-JTAG port (the console of an ESP32-S3 or ESP32-C6).
 *
 * Only the data interface (class 0x0A, one bulk IN and one bulk OUT endpoint) is used. No control
 * request is ever sent: on these chips the DTR/RTS lines drive the reset and boot pins, and leaving them
 * untouched is what keeps the node running when the phone connects. The baud rate is meaningless on
 * USB-Serial-JTAG, so it is not set either.
 */
class CdcAcm private constructor(
    private val conn: UsbDeviceConnection,
    private val data: UsbInterface,
    private val inEp: UsbEndpoint,
    private val outEp: UsbEndpoint,
) {
    @Volatile private var closed = false

    /** Blocks up to [timeoutMs]; returns the number of bytes read, 0 on timeout. */
    fun read(buf: ByteArray, timeoutMs: Int = 200): Int {
        if (closed) throw IOException("closed")
        val n = conn.bulkTransfer(inEp, buf, buf.size, timeoutMs)
        return if (n < 0) 0 else n
    }

    @Synchronized
    fun write(bytes: ByteArray, timeoutMs: Int = 1000) {
        var off = 0
        while (off < bytes.size) {
            if (closed) throw IOException("closed")
            val len = minOf(16384, bytes.size - off)
            val n = conn.bulkTransfer(outEp, bytes, off, len, timeoutMs)
            if (n <= 0) throw IOException("USB write failed")
            off += n
        }
    }

    fun close() {
        closed = true
        runCatching { conn.releaseInterface(data) }
        runCatching { conn.close() }
    }

    companion object {
        const val ESPRESSIF_VID = 0x303A
        const val USB_SERIAL_JTAG_PID = 0x1001

        fun isOpalNode(d: UsbDevice) = d.vendorId == ESPRESSIF_VID && d.productId == USB_SERIAL_JTAG_PID

        fun open(usb: UsbManager, device: UsbDevice): CdcAcm {
            val data = (0 until device.interfaceCount).map { device.getInterface(it) }
                .firstOrNull { it.interfaceClass == UsbConstants.USB_CLASS_CDC_DATA }
                ?: throw IOException("no CDC data interface on ${device.deviceName}")
            var inEp: UsbEndpoint? = null
            var outEp: UsbEndpoint? = null
            for (i in 0 until data.endpointCount) {
                val e = data.getEndpoint(i)
                if (e.type != UsbConstants.USB_ENDPOINT_XFER_BULK) continue
                if (e.direction == UsbConstants.USB_DIR_IN) inEp = e else outEp = e
            }
            if (inEp == null || outEp == null) throw IOException("CDC data interface without bulk endpoints")
            val conn = usb.openDevice(device) ?: throw IOException("cannot open ${device.deviceName} (permission?)")
            if (!conn.claimInterface(data, true)) {
                conn.close()
                throw IOException("cannot claim the CDC data interface")
            }
            return CdcAcm(conn, data, inEp, outEp)
        }
    }
}
