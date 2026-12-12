package com.vmonitor.app

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.media.AudioManager
import android.os.Build
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.FilterChip
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.delay
import java.util.Locale
import kotlin.math.log10

class MainActivity : ComponentActivity() {
    private val notifPermission = registerForActivityResult(ActivityResultContracts.RequestPermission()) {}

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) notifPermission.launch(Manifest.permission.POST_NOTIFICATIONS)
        setContent {
            MaterialTheme(colorScheme = darkColorScheme()) {
                Surface(Modifier.fillMaxSize()) { MonitorScreen() }
            }
        }
    }
}

private val Amber = Color(0xFFFFB300)
private val Red = Color(0xFFE53935)
private val Green = Color(0xFF43A047)

private fun f(v: Double, d: Int = 2) = String.format(Locale.US, "%.${d}f", v)
private fun dbfs(p: Double) = if (p > 1e-6) "${f(20 * log10(p), 1)} dBFS" else "-inf"

@Composable
fun MonitorScreen() {
    val ctx = LocalContext.current
    val prefs = remember { Prefs(ctx) }
    var host by remember { mutableStateOf(prefs.host) }
    var portText by remember { mutableStateOf(prefs.port.toString()) }
    var volumeDb by remember { mutableFloatStateOf(prefs.volumeDb) }
    var muted by remember { mutableStateOf(prefs.muted) }
    var mode by remember { mutableIntStateOf(prefs.latencyMode) }
    var stats by remember { mutableStateOf(NativeEngine.stats()) }
    var route by remember { mutableStateOf(Route.UNKNOWN) }
    val running by AppState.running
    val noisyMuted by AppState.noisyMuted
    val wifiBound by AppState.wifiBound
    var found by remember { mutableStateOf(emptyList<Transmitter>()) }
    var scanning by remember { mutableStateOf(false) }
    var scans by remember { mutableIntStateOf(0) }
    var rescan by remember { mutableIntStateOf(0) }

    fun connect(t: Transmitter?) {
        val port = t?.port ?: portText.toIntOrNull() ?: NativeEngine.DEFAULT_PORT
        val ip = t?.ip ?: host
        if (t != null) { host = t.ip; portText = t.port.toString() }
        prefs.host = ip; prefs.port = port
        prefs.serverName = t?.name ?: found.firstOrNull { it.ip == ip && it.port == port }?.name ?: ""
        MonitorService.start(ctx, ip, port)
    }

    // Look for transmitters every few seconds while not connected.
    LaunchedEffect(running, rescan) {
        while (!running) {
            scanning = true
            val port = portText.toIntOrNull() ?: NativeEngine.DEFAULT_PORT
            val list = Discovery.scan(ctx, port, listOfNotNull(host.takeIf { it.isNotBlank() }))
            found = list
            scanning = false
            scans++
            // The PC got a new address from DHCP: follow the transmitter picked last time by name.
            val moved = list.singleOrNull { it.name == prefs.serverName && prefs.serverName.isNotEmpty() }
            if (moved != null && moved.ip != host && host == prefs.host) {
                host = moved.ip; portText = moved.port.toString()
                prefs.host = moved.ip; prefs.port = moved.port
            }
            delay(3000)
        }
    }

    LaunchedEffect(Unit) {
        while (true) {
            stats = NativeEngine.stats()
            route = AudioRoute.current(ctx, stats.deviceId)
            NativeEngine.setOutputRoute(route.code)
            delay(250)
        }
    }

    Column(
        Modifier
            .fillMaxSize()
            .safeDrawingPadding()  // Android 15 draws apps edge to edge: keep clear of the status bar and keyboard
            .verticalScroll(rememberScrollState())
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text("V Monitor", fontSize = 26.sp, fontWeight = FontWeight.Bold)
            Spacer(Modifier.width(12.dp))
            val c = when (stats.state) {
                Stats.PLAYING -> Green
                Stats.SIGNAL_LOST, Stats.ERROR -> Red
                Stats.STOPPED -> Color.Gray
                else -> Amber
            }
            Text(
                stats.stateName, color = Color.Black, fontSize = 13.sp,
                modifier = Modifier
                    .background(c, RoundedCornerShape(12.dp))
                    .padding(horizontal = 10.dp, vertical = 4.dp)
            )
        }

        // ---- warnings ----
        if (route == Route.BLUETOOTH || (running && AudioRoute.bluetoothConnected(ctx) && route != Route.WIRED))
            Banner(Red, "Bluetooth audio is selected. Bluetooth adds roughly 100–300 ms of delay and is not usable for in-ear monitoring. Use wired earphones.")
        if (running && route == Route.SPEAKER)
            Banner(Amber, "Playing through the phone speaker. Plug in wired earphones.")
        if (noisyMuted)
            Banner(Amber, "Muted because the earphones were unplugged. Tap Unmute when they are back in.")
        if (running && !wifiBound && stats.state != Stats.PLAYING)
            Banner(Amber, "The transmitter's address is not on a network this phone is connected to. Join the monitor Wi-Fi (same network as the PC).")
        val err = if (stats.state == Stats.ERROR || (!running && stats.state == Stats.STOPPED)) NativeEngine.lastError() else ""
        if (err.isNotBlank()) Banner(Red, err)

        // ---- connection ----
        Card(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                if (!running) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text("Transmitters on this network", fontWeight = FontWeight.SemiBold, modifier = Modifier.weight(1f))
                        TextButton(onClick = { rescan++ }, enabled = !scanning) { Text(if (scanning) "Searching…" else "Search") }
                    }
                    if (found.isEmpty()) {
                        Text(
                            if (scans == 0) "Searching…"
                            else "None found. Start vmon-tx on the PC and join the same Wi-Fi, or type the PC's IP below.",
                            fontSize = 12.sp, color = Color.Gray
                        )
                    }
                    found.forEach { t ->
                        TransmitterRow(t, selected = t.ip == host && t.port.toString() == portText) { connect(t) }
                    }
                    Text("Or connect by IP", fontSize = 12.sp, color = Color.Gray)
                }
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    OutlinedTextField(
                        value = host, onValueChange = { host = it.trim() },
                        label = { Text("Transmitter IP") }, singleLine = true, enabled = !running,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Uri),
                        modifier = Modifier.weight(1f)
                    )
                    OutlinedTextField(
                        value = portText, onValueChange = { portText = it.filter(Char::isDigit).take(5) },
                        label = { Text("Port") }, singleLine = true, enabled = !running,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        modifier = Modifier.width(96.dp)
                    )
                }
                Button(
                    onClick = {
                        if (running) MonitorService.stop(ctx) else connect(null)
                    },
                    enabled = running || host.isNotBlank(),
                    colors = ButtonDefaults.buttonColors(containerColor = if (running) Red else Green),
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(52.dp)
                ) { Text(if (running) "Disconnect" else "Connect", fontSize = 18.sp) }
            }
        }

        // ---- level ----
        Card(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text("Volume ${f(volumeDb.toDouble(), 1)} dB", fontWeight = FontWeight.SemiBold)
                Slider(
                    value = volumeDb, valueRange = -40f..12f,
                    onValueChange = { volumeDb = it; NativeEngine.setVolumeDb(it) },
                    onValueChangeFinished = { prefs.volumeDb = volumeDb }
                )
                val isMuted = muted || noisyMuted
                Button(
                    onClick = {
                        if (isMuted) {
                            muted = false; AppState.noisyMuted.value = false
                        } else muted = true
                        prefs.muted = muted
                        NativeEngine.setMuted(muted)
                    },
                    colors = ButtonDefaults.buttonColors(containerColor = if (isMuted) Red else MaterialTheme.colorScheme.secondary),
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(52.dp)
                ) { Text(if (isMuted) "MUTED – tap to unmute" else "Mute", fontSize = 18.sp) }
                Text(
                    "Output L ${dbfs(stats.peakL)}   R ${dbfs(stats.peakR)}" +
                        if (stats.limiterDb > 0.05) "   limiter −${f(stats.limiterDb, 1)} dB" else "",
                    fontFamily = FontFamily.Monospace, fontSize = 12.sp
                )
            }
        }

        // ---- latency mode ----
        Card(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(12.dp)) {
                Text("Latency mode", fontWeight = FontWeight.SemiBold)
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    listOf("Ultra-low", "Balanced", "Stable").forEachIndexed { i, label ->
                        FilterChip(
                            selected = mode == i,
                            onClick = { mode = i; prefs.latencyMode = i; NativeEngine.setLatencyMode(i) },
                            label = { Text(label) }
                        )
                    }
                }
                Text(
                    when (mode) {
                        0 -> "Smallest buffer. Expect occasional dropouts on a busy network."
                        1 -> "Small buffer with a safety margin."
                        else -> "Larger buffer that rides out Wi-Fi delay spikes."
                    }, fontSize = 12.sp, color = Color.Gray
                )
            }
        }

        // ---- statistics ----
        Card(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(12.dp)) {
                Text("Receiver statistics", fontWeight = FontWeight.SemiBold)
                Spacer(Modifier.height(4.dp))
                StatsBlock(stats, route, ctx)
                Text("Network    ${AppState.network.value}", fontFamily = FontFamily.Monospace, fontSize = 11.sp)
            }
        }
        Text(
            "Latency shown here is the receiver's own estimate (jitter buffer + Android output). " +
                "True end-to-end latency is measured with the loopback test on the PC (vmon-tx --measure).",
            fontSize = 11.sp, color = Color.Gray
        )
    }
}

@Composable
private fun TransmitterRow(t: Transmitter, selected: Boolean, onClick: () -> Unit) {
    val format = "${t.sampleRate / 1000.0} kHz ${if (t.channels == 2) "stereo" else "mono"}"
    val who = when (t.receivers) { 0 -> "no listeners"; 1 -> "1 listener"; else -> "${t.receivers} listeners" }
    val extra = listOfNotNull(if (t.testSignal) "test signal" else null, if (t.measuring) "measuring" else null)
    Row(
        Modifier
            .fillMaxWidth()
            .background(
                if (selected) Green.copy(alpha = 0.25f) else MaterialTheme.colorScheme.surfaceVariant,
                RoundedCornerShape(8.dp)
            )
            .clickable(onClick = onClick)
            .padding(horizontal = 12.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Column(Modifier.weight(1f)) {
            Text(t.name.ifBlank { "V Monitor TX" }, fontWeight = FontWeight.SemiBold, fontSize = 16.sp)
            Text(
                (listOf("${t.ip}:${t.port}", format, who) + extra).joinToString(" · "),
                fontSize = 12.sp, color = Color.LightGray
            )
        }
        Text("Connect", color = Green, fontWeight = FontWeight.SemiBold)
    }
}

@Composable
private fun Banner(color: Color, text: String) {
    Text(
        text, color = Color.Black, fontSize = 13.sp,
        modifier = Modifier
            .fillMaxWidth()
            .background(color, RoundedCornerShape(8.dp))
            .padding(10.dp)
    )
}

@Composable
private fun StatsBlock(s: Stats, route: Route, ctx: Context) {
    val am = remember { ctx.getSystemService(AudioManager::class.java) }
    val pm = ctx.packageManager
    val nativeRate = am.getProperty(AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE) ?: "?"
    val nativeBurst = am.getProperty(AudioManager.PROPERTY_OUTPUT_FRAMES_PER_BUFFER) ?: "?"
    val lowLat = pm.hasSystemFeature(PackageManager.FEATURE_AUDIO_LOW_LATENCY)
    val pro = pm.hasSystemFeature(PackageManager.FEATURE_AUDIO_PRO)
    val lossPct = if (s.packetsRx + s.packetsLost > 0) 100.0 * s.packetsLost / (s.packetsRx + s.packetsLost) else 0.0
    val out = if (s.outputLatencyMs > 0) "${f(s.outputLatencyMs, 1)} ms (Android estimate)" else "n/a (buffer ${f(s.outputBufferMs, 1)} ms)"
    val lines = listOf(
        "Stream     ${if (s.txRate > 0) "${s.txRate} Hz, ${if (s.txChannels == 2) "stereo" else "mono"}, ${s.framesPerPacket} frames/pkt, redundancy ${s.redundancy}" else "-"}",
        "Output     ${route.label}, ${s.outputRate} Hz, ${s.audioApi}${if (s.mmap) " MMAP" else ""}${if (s.exclusive) " exclusive" else " shared"}",
        "           burst ${s.burstFrames} frames, buffer ${f(s.outputBufferMs, 2)} ms",
        "Jitter buf ${f(s.jitterBufferMs)} ms avg, headroom ${f(s.headroomMs)} ms",
        "Output lat $out",
        "RX total   ≈ ${f(s.receiverLatencyMs, 1)} ms (jitter buffer + output)",
        "Network    rtt ${if (s.rttMs >= 0) f(s.rttMs) else "-"} ms, jitter ${f(s.jitterMs)} ms",
        "One-way    p50 ${f(s.netP50)}  p95 ${f(s.netP95)}  p99 ${f(s.netP99)} ms (clock-sync estimate)",
        "Capture→rx p50 ${f(s.captureToArrivalP50)} ms",
        "Packets    ${s.packetsRx} rx, ${s.packetsLost} lost (${f(lossPct, 3)}%), ${s.packetsLate} late",
        "Recovered  ${s.recoveredFrames} frames by redundancy, ${s.concealedFrames} concealed",
        "Timing     2 s max: callback gap ${f(s.cbGapMaxMs, 1)} ms (${s.cbFramesMax} fr), packet gap ${f(s.arrivalGapMaxMs, 1)} ms",
        "Underruns  ${s.underruns} buffer, ${s.xruns} device xruns, ${s.signalLosses} signal losses",
        "Drift      ${f(s.driftPpm, 1)} ppm, rate trim ${f(s.ratioPpm, 0)} ppm, skips ${s.skips}, restarts ${s.restarts}",
        "Device     native ${nativeRate} Hz / ${nativeBurst} frames, low-latency ${if (lowLat) "yes" else "no"}, pro ${if (pro) "yes" else "no"}",
    )
    Text(lines.joinToString("\n"), fontFamily = FontFamily.Monospace, fontSize = 11.sp, lineHeight = 15.sp)
}
