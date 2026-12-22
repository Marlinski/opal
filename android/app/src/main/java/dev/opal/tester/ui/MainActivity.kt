package dev.opal.tester.ui

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.viewModels
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.ui.graphics.Color
import androidx.core.content.ContextCompat
import androidx.core.content.IntentCompat
import dev.opal.tester.node.MeshModel
import dev.opal.tester.usb.CdcAcm

class MainActivity : ComponentActivity() {
    private val model: MeshModel by viewModels()

    private val usbReceiver = object : BroadcastReceiver() {
        override fun onReceive(c: Context, i: Intent) {
            val d = IntentCompat.getParcelableExtra(i, UsbManager.EXTRA_DEVICE, UsbDevice::class.java) ?: return
            when (i.action) {
                ACTION_PERMISSION -> if (i.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) model.connect(d)
                UsbManager.ACTION_USB_DEVICE_DETACHED -> if (CdcAcm.isOpalNode(d)) model.disconnect()
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        // A test bench: the screen stays on while the app is in front (no sleep in the middle of a test).
        window.addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        ContextCompat.registerReceiver(
            this, usbReceiver,
            IntentFilter().apply {
                addAction(ACTION_PERMISSION)
                addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
            },
            ContextCompat.RECEIVER_NOT_EXPORTED,
        )
        setContent {
            val dark = isSystemInDarkTheme()
            MaterialTheme(
                colorScheme = if (dark) darkColorScheme(primary = Color(0xFF338CED))
                else lightColorScheme(primary = Color(0xFF257DE0)),
            ) {
                App(model, onConnect = ::connectFirst)
            }
        }
        handle(intent)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        handle(intent)
    }

    override fun onDestroy() {
        unregisterReceiver(usbReceiver)
        super.onDestroy()
    }

    /** Opened by plugging a node in: Android has already granted the device. */
    private fun handle(i: Intent?) {
        if (i?.action == Intent.ACTION_SEND) {
            @Suppress("DEPRECATION")
            val uri = IntentCompat.getParcelableExtra(i, Intent.EXTRA_STREAM, android.net.Uri::class.java)
                ?: (i.extras?.get(Intent.EXTRA_STREAM) as? android.net.Uri)
            android.util.Log.i("OpalTester", "share intent: $uri, peer ${model.chatPeer}")
            if (uri != null) model.shareImage(uri)
            return
        }
        if (i?.action != UsbManager.ACTION_USB_DEVICE_ATTACHED) return
        val d = IntentCompat.getParcelableExtra(i, UsbManager.EXTRA_DEVICE, UsbDevice::class.java) ?: return
        if (CdcAcm.isOpalNode(d)) model.connect(d)
    }

    private fun connectFirst() {
        val d = model.devices().firstOrNull() ?: return
        if (model.hasPermission(d)) {
            model.connect(d)
            return
        }
        val pi = PendingIntent.getBroadcast(
            this, 0, Intent(ACTION_PERMISSION).setPackage(packageName), PendingIntent.FLAG_MUTABLE,
        )
        getSystemService(UsbManager::class.java).requestPermission(d, pi)
    }

    companion object {
        const val ACTION_PERMISSION = "dev.opal.tester.USB_PERMISSION"
    }
}
