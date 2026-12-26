package dev.opal.tester.node

import android.content.Context

/** An ESP-IDF application image: chip and version read from its header and esp_app_desc_t. */
data class FirmwareImage(val chip: String, val version: String, val bytes: ByteArray) {
    companion object {
        private val CHIPS = mapOf(0 to "esp32", 2 to "esp32s2", 5 to "esp32c3", 9 to "esp32s3", 12 to "esp32c2", 13 to "esp32c6", 16 to "esp32h2", 18 to "esp32p4")

        /** null if this is not an application image. */
        fun parse(b: ByteArray): FirmwareImage? {
            if (b.size < 0x100 || (b[0].toInt() and 0xff) != 0xE9) return null
            val chipId = (b[12].toInt() and 0xff) or ((b[13].toInt() and 0xff) shl 8)
            // first segment header at 24, its data (starting with esp_app_desc_t) at 32
            val magic = (b[32].toInt() and 0xff) or ((b[33].toInt() and 0xff) shl 8) or ((b[34].toInt() and 0xff) shl 16) or ((b[35].toInt() and 0xff) shl 24)
            if (magic != 0xABCD5432.toInt()) return null
            val v = b.copyOfRange(48, 80)
            val version = String(v, 0, v.indexOf(0).let { if (it < 0) 32 else it }, Charsets.UTF_8)
            return FirmwareImage(CHIPS[chipId] ?: "chip $chipId", version, b)
        }

        /** The image built for [chip] and bundled in the APK (assets/firmware/CHIP.bin), if any. */
        fun bundled(ctx: Context, chip: String): FirmwareImage? =
            runCatching { ctx.assets.open("firmware/$chip.bin").use { it.readBytes() } }.getOrNull()?.let(::parse)
    }
}
