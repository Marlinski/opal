package dev.opal.tester.ui

import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.PickVisualMediaRequest
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.Chat
import androidx.compose.material.icons.automirrored.filled.List
import androidx.compose.material.icons.automirrored.filled.Send
import androidx.compose.material.icons.filled.AddPhotoAlternate
import androidx.compose.material.icons.filled.Hub
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import dev.opal.tester.node.Delivery
import dev.opal.tester.node.MeshModel
import dev.opal.tester.node.Msg
import dev.opal.tester.node.Nbr
import dev.opal.tester.node.PUBLIC
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

private enum class Tab(val label: String) { NEIGHBOURS("Neighbours"), CHAT("Chat"), LOG("Log"), NODE("Node") }

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun App(m: MeshModel, onConnect: () -> Unit, restartVpn: () -> Unit) {
    var tab by rememberSaveable { mutableStateOf(Tab.NEIGHBOURS) }
    Scaffold(
        topBar = {
            TopAppBar(title = {
                Column {
                    Text("OPAL Tester", fontWeight = FontWeight.SemiBold)
                    val s = m.self
                    Text(
                        if (m.connected && s != null) "${m.myName} · ${s.chip} · ${s.v6}" else m.status,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 1, overflow = TextOverflow.Ellipsis,
                    )
                }
            })
        },
        bottomBar = {
            NavigationBar {
                Tab.entries.forEach { t ->
                    NavigationBarItem(
                        selected = tab == t, onClick = { tab = t }, label = { Text(t.label) },
                        icon = {
                            Icon(
                                when (t) {
                                    Tab.NEIGHBOURS -> Icons.Filled.Hub
                                    Tab.CHAT -> Icons.AutoMirrored.Filled.Chat
                                    Tab.LOG -> Icons.AutoMirrored.Filled.List
                                    Tab.NODE -> Icons.Filled.Memory
                                }, null,
                            )
                        },
                    )
                }
            }
        },
    ) { pad ->
        Box(Modifier.padding(pad).fillMaxSize()) {
            if (!m.connected) {
                NotConnected(m, onConnect)
            } else when (tab) {
                Tab.NEIGHBOURS -> Neighbours(m) { peer -> m.chatPeer = peer; tab = Tab.CHAT }
                Tab.CHAT -> Chat(m, m.chatPeer) { m.chatPeer = it }
                Tab.LOG -> Log(m)
                Tab.NODE -> Node(m, restartVpn)
            }
        }
    }
}

@Composable
private fun NotConnected(m: MeshModel, onConnect: () -> Unit) {
    Column(
        Modifier.fillMaxSize().padding(32.dp),
        verticalArrangement = Arrangement.Center, horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        Text("Plug in an OPAL node", style = MaterialTheme.typography.titleLarge)
        Spacer(Modifier.height(8.dp))
        Text(
            "An ESP32-S3 or ESP32-C6 running firmware/opal_node, on the phone's USB port (USB-C OTG). " +
                "Plugging it in opens this app.",
            style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Spacer(Modifier.height(20.dp))
        Button(onClick = onConnect, enabled = m.devices().isNotEmpty()) { Text("Connect") }
        Spacer(Modifier.height(12.dp))
        Text(m.status, style = MaterialTheme.typography.bodySmall)
        m.updating?.let { Spacer(Modifier.height(8.dp)); Text(it, style = MaterialTheme.typography.bodySmall) }
    }
}

@Composable
private fun Neighbours(m: MeshModel, openChat: (String) -> Unit) {
    val list = m.nbrs.values.sortedBy { it.displayName }
    LazyColumn(Modifier.fillMaxSize(), contentPadding = androidx.compose.foundation.layout.PaddingValues(12.dp)) {
        item {
            Text(
                if (list.isEmpty()) "No neighbour yet. Bring another node within range." else "${list.size} in range",
                style = MaterialTheme.typography.labelLarge, color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(4.dp, 0.dp, 4.dp, 8.dp),
            )
        }
        items(list, key = { it.addr }) { n -> NbrCard(m, n, openChat) }
        if (m.pings.isNotEmpty()) {
            item { Text("Ping results", style = MaterialTheme.typography.titleSmall, modifier = Modifier.padding(4.dp, 16.dp)) }
            items(m.pings.take(30)) { Text(it, style = MaterialTheme.typography.bodySmall, modifier = Modifier.padding(4.dp, 2.dp)) }
        }
    }
}

@Composable
private fun NbrCard(m: MeshModel, n: Nbr, openChat: (String) -> Unit) {
    Card(Modifier.fillMaxWidth().padding(bottom = 10.dp)) {
        Column(Modifier.padding(14.dp)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                SignalDot(n.rssi)
                Spacer(Modifier.width(10.dp))
                Column(Modifier.weight(1f)) {
                    Text(n.displayName, style = MaterialTheme.typography.titleMedium)
                    Text(
                        "${n.v6}\n${n.addr} · ${n.rssi} dBm" +
                            (n.contact?.let { " · contact '$it'" } ?: "") +
                            (n.awayChannel?.let { " · away on ch $it" } ?: ""),
                        style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    if (n.statusText.isNotEmpty()) Text("“${n.statusText}”", style = MaterialTheme.typography.bodyMedium)
                }
            }
            Spacer(Modifier.height(8.dp))
            Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                TextButton(onClick = { openChat(n.addr) }) { Text("Message") }
                TextButton(onClick = { m.ping(n.addr) }) { Text("Ping ×10") }
                TextButton(onClick = { m.share(n.addr) }) { Text("Share key") }
                TextButton(onClick = { m.rendezvous(n.addr) }) { Text("Ch 11") }
            }
        }
    }
}

@Composable
private fun SignalDot(rssi: Int) {
    val c = when {
        rssi >= -60 -> MaterialTheme.colorScheme.primary
        rssi >= -75 -> MaterialTheme.colorScheme.tertiary
        else -> MaterialTheme.colorScheme.error
    }
    Box(Modifier.size(12.dp).clip(CircleShape).background(c))
}

@Composable
private fun Chat(m: MeshModel, peer: String, select: (String) -> Unit) {
    val peers = listOf(PUBLIC) + m.nbrs.keys.sorted()
    val msgs = m.messages.filter { it.peer == peer }
    val state = rememberLazyListState()
    LaunchedEffect(msgs.size) { if (msgs.isNotEmpty()) state.animateScrollToItem(msgs.size - 1) }
    var text by remember { mutableStateOf("") }
    val pick = rememberLauncherForActivityResult(ActivityResultContracts.PickVisualMedia()) { uri ->
        if (uri != null) m.sendImage(peer, uri)
    }
    Column(Modifier.fillMaxSize().imePadding()) {
        LazyRow(
            Modifier.fillMaxWidth().padding(horizontal = 8.dp),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            items(peers) { p ->
                FilterChip(
                    selected = p == peer, onClick = { select(p) },
                    label = { Text(if (p == PUBLIC) "Everyone (group)" else m.nbrs[p]?.displayName ?: p) },
                )
            }
        }
        HorizontalDivider()
        LazyColumn(Modifier.weight(1f).fillMaxWidth().padding(horizontal = 12.dp), state = state) {
            items(msgs, key = { it.id }) { Bubble(m, it) }
        }
        Row(Modifier.fillMaxWidth().padding(8.dp), verticalAlignment = Alignment.CenterVertically) {
            if (peer != PUBLIC) {
                IconButton(onClick = { pick.launch(PickVisualMediaRequest(ActivityResultContracts.PickVisualMedia.ImageOnly)) }) {
                    Icon(Icons.Filled.AddPhotoAlternate, "Send a picture")
                }
            }
            OutlinedTextField(
                value = text, onValueChange = { text = it }, modifier = Modifier.weight(1f),
                placeholder = { Text(if (peer == PUBLIC) "Message everyone in range" else "Encrypted message") },
                keyboardOptions = KeyboardOptions(imeAction = ImeAction.Send),
                keyboardActions = KeyboardActions(onSend = { m.send(peer, text); text = "" }),
                maxLines = 4,
            )
            IconButton(onClick = { m.send(peer, text); text = "" }) { Icon(Icons.AutoMirrored.Filled.Send, "Send") }
        }
    }
}

private val hhmmss = SimpleDateFormat("HH:mm:ss", Locale.ROOT)

@Composable
private fun Bubble(m: MeshModel, msg: Msg) {
    val mine = msg.outgoing
    Row(Modifier.fillMaxWidth().padding(vertical = 4.dp), horizontalArrangement = if (mine) Arrangement.End else Arrangement.Start) {
        Column(
            Modifier.widthIn(max = 300.dp).clip(RoundedCornerShape(14.dp))
                .background(if (mine) MaterialTheme.colorScheme.primaryContainer else MaterialTheme.colorScheme.surfaceVariant)
                .padding(10.dp, 7.dp),
        ) {
            if (!mine && msg.from != null) {
                Text(m.nbrs[msg.from]?.displayName ?: msg.from, style = MaterialTheme.typography.labelSmall, fontWeight = FontWeight.SemiBold)
            }
            val f = msg.file
            if (f == null) Text(msg.text) else {
                f.bitmap?.let { b ->
                    Image(b.asImageBitmap(), f.name, Modifier.widthIn(max = 280.dp).clip(RoundedCornerShape(10.dp)),
                        contentScale = ContentScale.FillWidth)
                    Spacer(Modifier.height(6.dp))
                }
                Text("${f.name} · ${"%.1f".format(f.size / 1024.0)} KB over TCP",
                    style = MaterialTheme.typography.bodySmall, fontWeight = FontWeight.SemiBold)
                if (f.elapsedMs == null) {
                    LinearProgressIndicator(progress = { if (f.size == 0L) 0f else f.done / f.size.toFloat() },
                        modifier = Modifier.width(220.dp).padding(vertical = 4.dp))
                    Text("${f.done / 1024} / ${f.size / 1024} KB", style = MaterialTheme.typography.labelSmall)
                } else {
                    Text("%.2f s · %.0f kbit/s".format(f.elapsedMs / 1000, f.size * 8 / f.elapsedMs), style = MaterialTheme.typography.labelSmall)
                }
            }
            val meta = buildString {
                append(hhmmss.format(Date(msg.at)))
                when (msg.delivery) {
                    Delivery.SENDING -> append(" · sending")
                    Delivery.QUEUED -> append(if (msg.peer == PUBLIC) " · sent to ff02::1 (group frame)" else if (msg.file != null) " · sending over TCP" else " · sent over UDP")
                    Delivery.DELIVERED -> append(" · delivered")
                    Delivery.NOT_ACKED -> append(" · NOT acknowledged")
                    Delivery.FAILED -> append(" · failed: ${msg.error}")
                    Delivery.RECEIVED -> msg.rssi?.let { append(" · $it dBm") }
                }
            }
            Text(meta, style = MaterialTheme.typography.labelSmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
    }
}

private val hhmmssms = SimpleDateFormat("HH:mm:ss.SSS", Locale.ROOT)

@Composable
private fun Log(m: MeshModel) {
    val state = rememberLazyListState()
    LaunchedEffect(m.log.size) { if (m.log.isNotEmpty()) state.scrollToItem(m.log.size - 1) }
    LazyColumn(Modifier.fillMaxSize().padding(horizontal = 8.dp), state = state) {
        items(m.log.toList()) { l ->
            Text(
                "${hhmmssms.format(Date(l.at))} ${l.kind} ${l.text}",
                fontFamily = FontFamily.Monospace, fontSize = 11.sp, lineHeight = 14.sp,
                color = when (l.kind) {
                    '>' -> MaterialTheme.colorScheme.primary
                    '!' -> MaterialTheme.colorScheme.tertiary
                    else -> MaterialTheme.colorScheme.onSurface
                },
            )
        }
    }
}

@Composable
private fun Node(m: MeshModel, restartVpn: () -> Unit) {
    val s = m.self ?: return
    var epoch by remember { mutableIntStateOf(60) }
    val pickFw = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri -> if (uri != null) m.updateFromFile(uri) }
    LazyColumn(Modifier.fillMaxSize().padding(16.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
        item {
            Card(Modifier.fillMaxWidth()) {
                Column(Modifier.padding(14.dp)) {
                    Text("This node", style = MaterialTheme.typography.titleMedium)
                    Kv("Chip", s.chip)
                    Kv("Firmware", s.firmware)
                    Kv("OPAL address", s.addr)
                    Kv("Public key", s.pub.take(16) + "…")
                    Kv("IPv6", s.v6)
                    Kv("IPv4", s.v4)
                    Kv("VPN", if (m.vpn == "off") "off" else "on")
                    Kv("Channel", "${s.channel} (${m.channelState})")
                    Kv("Features", s.features.joinToString(", ").ifEmpty { "core only" })
                    Kv("Boot slot", s.partition)
                }
            }
        }
        item {
            Card(Modifier.fillMaxWidth()) {
                Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text("Firmware", style = MaterialTheme.typography.titleMedium)
                    Kv("Running", s.firmware)
                    val b = m.bundled
                    Kv("In this app", b?.version ?: "none for ${s.chip}")
                    if (!s.ota) Text("This node has no second slot: flash it over USB once (idf.py flash).",
                        style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.error)
                    m.updating?.let { Text(it, style = MaterialTheme.typography.bodySmall) }
                    if (m.updating?.startsWith("Updating") == true) {
                        LinearProgressIndicator(progress = { m.updateProgress / 100f }, modifier = Modifier.fillMaxWidth())
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Button(onClick = { b?.let(m::updateFirmware) }, enabled = b != null && s.ota && m.updating?.startsWith("Updating") != true) {
                            Text(if (b != null && b.version == s.firmware) "Reinstall" else "Update")
                        }
                        OutlinedButton(onClick = { pickFw.launch(arrayOf("*/*")) }, enabled = s.ota) { Text("From a file…") }
                    }
                }
            }
        }
        item {
            Card(Modifier.fillMaxWidth()) {
                Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text("Published in beacons", style = MaterialTheme.typography.titleMedium)
                    OutlinedTextField(m.myName, { m.myName = it.take(32) }, label = { Text("Display name") }, singleLine = true,
                        modifier = Modifier.fillMaxWidth())
                    OutlinedTextField(m.myStatus, { m.myStatus = it.take(32) }, label = { Text("Status") }, singleLine = true,
                        modifier = Modifier.fillMaxWidth())
                    OutlinedButton(onClick = { m.publishName(); m.publishStatus() }) { Text("Publish") }
                }
            }
        }
        item {
            Card(Modifier.fillMaxWidth()) {
                Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("Privacy extension", style = MaterialTheme.typography.titleMedium)
                            Text("Rotating key and addresses (OPAL and IP) every epoch; contacts still recognise you.",
                                style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        Switch(checked = s.privacy, enabled = "privacy" in s.features, onCheckedChange = { m.setPrivacy(it, epoch, restartVpn) })
                    }
                    OutlinedTextField(epoch.toString(), { v -> v.toIntOrNull()?.let { epoch = it.coerceIn(10, 86400) } },
                        label = { Text("Epoch (s), same on every node") }, singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number))
                }
            }
        }
        item {
            Card(Modifier.fillMaxWidth()) {
                Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text("Radio settings", style = MaterialTheme.typography.titleMedium, modifier = Modifier.weight(1f))
                        TextButton(onClick = m::refreshSettings) { Text(if (m.settings.isEmpty()) "Load" else "Refresh") }
                    }
                    if (m.settings.isNotEmpty()) Text("Kept on the node across reboots. Empty a field to return to the default.",
                        style = MaterialTheme.typography.bodySmall)
                    m.settings.forEach { st -> SettingRow(st, m) }
                }
            }
        }
        item {
            Card(Modifier.fillMaxWidth()) {
                Column(Modifier.padding(14.dp)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text("Counters", style = MaterialTheme.typography.titleMedium, modifier = Modifier.weight(1f))
                        TextButton(onClick = { m.refreshStats() }) { Text("Refresh") }
                    }
                    m.stats.forEach { (k, v) -> Kv(k, v) }
                }
            }
        }
        item { OutlinedButton(onClick = { m.disconnect() }) { Text("Disconnect") } }
    }
}

@Composable
private fun Kv(k: String, v: String) {
    Row(Modifier.padding(top = 4.dp)) {
        Text(k, Modifier.width(110.dp), style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
        Text(v, style = MaterialTheme.typography.bodySmall, fontFamily = FontFamily.Monospace)
    }
}


@Composable
private fun SettingRow(st: dev.opal.tester.hci.Setting, m: MeshModel) {
    var text by remember(st.id, st.value) { mutableStateOf(st.value.toString()) }
    val v = text.toIntOrNull()
    val valid = text.isEmpty() || (v != null && v in st.min..st.max)
    Row(verticalAlignment = Alignment.CenterVertically) {
        OutlinedTextField(
            value = text, onValueChange = { text = it.filter { c -> c.isDigit() || c == '-' } },
            label = { Text(st.name) }, singleLine = true, isError = !valid,
            supportingText = { Text("${st.min}–${st.max}, default ${st.default}" + if (st.afterReboot) ", after a reboot" else "") },
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
            modifier = Modifier.weight(1f),
        )
        TextButton(onClick = { m.setSetting(st, if (text.isEmpty()) null else v) },
            enabled = valid && text != st.value.toString()) { Text("Set") }
    }
}
