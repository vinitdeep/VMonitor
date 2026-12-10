package com.vmonitor.app

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ServiceInfo
import android.media.AudioManager
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.WifiManager
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import java.net.InetAddress
import androidx.compose.runtime.mutableStateOf
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat

/** App-wide state observed by the UI. */
object AppState {
    val running = mutableStateOf(false)
    val noisyMuted = mutableStateOf(false)   // muted because headphones were unplugged
    val wifiBound = mutableStateOf(false)   // bound to a network directly connected to the transmitter
    val network = mutableStateOf("-")
}

/**
 * Foreground service that keeps the engine alive with the screen off:
 * - foreground notification (type mediaPlayback)
 * - Wi-Fi locks (low-latency + high-perf) so the radio does not enter power save
 * - partial wake lock
 * - binds the process to the Wi-Fi network: on an offline monitor network Android would
 *   otherwise send traffic over mobile data, because Wi-Fi without internet is not default
 * - mutes when headphones are unplugged (ACTION_AUDIO_BECOMING_NOISY), for hearing safety
 */
class MonitorService : Service() {
    companion object {
        const val ACTION_START = "com.vmonitor.START"
        const val ACTION_STOP = "com.vmonitor.STOP"
        const val EXTRA_HOST = "host"
        const val EXTRA_PORT = "port"
        private const val CHANNEL = "monitor"
        private const val NOTIF_ID = 1

        fun start(context: Context, host: String, port: Int) {
            val i = Intent(context, MonitorService::class.java)
                .setAction(ACTION_START).putExtra(EXTRA_HOST, host).putExtra(EXTRA_PORT, port)
            ContextCompat.startForegroundService(context, i)
        }

        fun stop(context: Context) {
            context.startService(Intent(context, MonitorService::class.java).setAction(ACTION_STOP))
        }
    }

    private var wifiLockLow: WifiManager.WifiLock? = null
    private var wifiLockHigh: WifiManager.WifiLock? = null
    private var wakeLock: PowerManager.WakeLock? = null
    private var netCallback: ConnectivityManager.NetworkCallback? = null
    private var noisyRegistered = false

    private val noisyReceiver = object : BroadcastReceiver() {
        override fun onReceive(c: Context, i: Intent) {
            if (i.action == AudioManager.ACTION_AUDIO_BECOMING_NOISY) {
                NativeEngine.setMuted(true)
                AppState.noisyMuted.value = true
            }
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            shutdown()
            stopSelf()
            return START_NOT_STICKY
        }
        val prefs = Prefs(this)
        val host = intent?.getStringExtra(EXTRA_HOST) ?: prefs.host
        val port = intent?.getIntExtra(EXTRA_PORT, prefs.port) ?: prefs.port
        if (host.isBlank()) {
            stopSelf()
            return START_NOT_STICKY
        }

        ServiceCompat.startForeground(
            this, NOTIF_ID, buildNotification(host),
            if (Build.VERSION.SDK_INT >= 29) ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK else 0
        )
        acquireLocks()
        bindToWifi(host)
        if (!noisyRegistered) {
            ContextCompat.registerReceiver(
                this, noisyReceiver, IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY),
                ContextCompat.RECEIVER_NOT_EXPORTED
            )
            noisyRegistered = true
        }
        NativeEngine.setVolumeDb(prefs.volumeDb)
        NativeEngine.setLatencyMode(prefs.latencyMode)
        NativeEngine.setMuted(prefs.muted || AppState.noisyMuted.value)
        AppState.running.value = NativeEngine.start(host, port, Build.MODEL ?: "Android")
        return START_STICKY
    }

    override fun onDestroy() {
        shutdown()
        super.onDestroy()
    }

    private fun shutdown() {
        NativeEngine.stop()
        AppState.running.value = false
        if (noisyRegistered) {
            unregisterReceiver(noisyReceiver)
            noisyRegistered = false
        }
        releaseLocks()
        unbindWifi()
        ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
    }

    private fun buildNotification(host: String): Notification {
        val nm = getSystemService(NotificationManager::class.java)
        if (nm.getNotificationChannel(CHANNEL) == null) {
            nm.createNotificationChannel(
                NotificationChannel(CHANNEL, "In-ear monitor", NotificationManager.IMPORTANCE_LOW)
            )
        }
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE
        )
        val stop = PendingIntent.getService(
            this, 1, Intent(this, MonitorService::class.java).setAction(ACTION_STOP), PendingIntent.FLAG_IMMUTABLE
        )
        return NotificationCompat.Builder(this, CHANNEL)
            .setSmallIcon(android.R.drawable.ic_media_play)
            .setContentTitle("V Monitor is listening")
            .setContentText("Transmitter $host")
            .setOngoing(true)
            .setContentIntent(open)
            .addAction(android.R.drawable.ic_media_pause, "Stop", stop)
            .build()
    }

    private fun acquireLocks() {
        val wm = applicationContext.getSystemService(WifiManager::class.java)
        if (wifiLockHigh == null) {
            @Suppress("DEPRECATION")
            wifiLockHigh = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "vmonitor:high").apply {
                setReferenceCounted(false); acquire()
            }
        }
        if (wifiLockLow == null && Build.VERSION.SDK_INT >= 29) {
            wifiLockLow = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "vmonitor:low").apply {
                setReferenceCounted(false); acquire()
            }
        }
        if (wakeLock == null) {
            val pm = getSystemService(PowerManager::class.java)
            wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "vmonitor:engine").apply {
                setReferenceCounted(false); acquire()
            }
        }
    }

    private fun releaseLocks() {
        wifiLockLow?.release(); wifiLockLow = null
        wifiLockHigh?.release(); wifiLockHigh = null
        wakeLock?.release(); wakeLock = null
    }

    /**
     * Routes the app's sockets through the network that is directly connected to the
     * transmitter. On a dedicated monitor Wi-Fi without internet, Android's default network
     * stays on mobile data, so unbound sockets would never reach the PC. If no network has a
     * direct route (e.g. USB tethering, whose subnet Android routes for every app), the
     * process stays unbound. Wi-Fi is also requested, so Android keeps an offline Wi-Fi up.
     */
    private fun bindToWifi(host: String) {
        targetHost = host
        val cm = getSystemService(ConnectivityManager::class.java)
        if (netCallback == null) {
            val cb = object : ConnectivityManager.NetworkCallback() {
                override fun onAvailable(network: Network) = rebind()
                override fun onLost(network: Network) = rebind()
                override fun onLinkPropertiesChanged(network: Network, lp: android.net.LinkProperties) = rebind()
            }
            // requestNetwork (not just register) keeps an internet-less Wi-Fi connected.
            val req = NetworkRequest.Builder().addTransportType(NetworkCapabilities.TRANSPORT_WIFI).build()
            runCatching { cm.requestNetwork(req, cb) }
                .recoverCatching { cm.registerNetworkCallback(req, cb) }
                .onSuccess { netCallback = cb }
        }
        rebind()
    }

    private var targetHost = ""

    private fun rebind() {
        val cm = getSystemService(ConnectivityManager::class.java)
        val ipv4 = Regex("""^\d{1,3}(\.\d{1,3}){3}$""")
        val addr = if (ipv4.matches(targetHost)) runCatching { InetAddress.getByName(targetHost) }.getOrNull() else null
        @Suppress("DEPRECATION")
        val match = addr?.let { a ->
            cm.allNetworks.firstOrNull { n ->
                cm.getLinkProperties(n)?.routes?.any { r -> !r.isDefaultRoute && r.matches(a) } == true
            }
        }
        runCatching { cm.bindProcessToNetwork(match) }
        val caps = match?.let { cm.getNetworkCapabilities(it) }
        AppState.network.value = when {
            match == null -> "system routing (no directly connected network for $targetHost)"
            caps?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true -> "Wi-Fi (bound)"
            caps?.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) == true -> "Ethernet (bound)"
            else -> "local network (bound)"
        }
        AppState.wifiBound.value = match != null
    }

    private fun unbindWifi() {
        val cm = getSystemService(ConnectivityManager::class.java)
        netCallback?.let { runCatching { cm.unregisterNetworkCallback(it) } }
        netCallback = null
        cm.bindProcessToNetwork(null)
        AppState.wifiBound.value = false
        AppState.network.value = "-"
    }
}
