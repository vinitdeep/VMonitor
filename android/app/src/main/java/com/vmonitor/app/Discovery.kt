package com.vmonitor.app

import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.withContext
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.NetworkInterface
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.random.Random

/** A transmitter that answered a Discover (see docs/PROTOCOL.md, "Discovery"). */
data class Transmitter(
    val ip: String,
    val port: Int,
    val name: String,
    val sampleRate: Int,
    val channels: Int,
    val framesPerPacket: Int,
    val redundancy: Int,
    val receivers: Int,
    val testSignal: Boolean,
    val measuring: Boolean,
    val streamId: Int,
    val replyMs: Long,
)

/**
 * Finds transmitters on the local networks: sends a small Discover packet to every local
 * broadcast address (UDP, not multicast) and collects the unicast Announce replies.
 *
 * Wi-Fi and Ethernet networks get a socket bound to that network, because on a dedicated
 * monitor Wi-Fi without internet Android routes unbound sockets over mobile data. A second,
 * unbound socket covers interfaces Android does not list as networks (USB tethering).
 */
object Discovery {
    private const val MAGIC = 0x4E4F4D56
    private const val VERSION: Byte = 1
    private const val TYPE_DISCOVER: Byte = 5
    private const val TYPE_ANNOUNCE: Byte = 6
    private const val DISCOVER_LEN = 16
    private const val ANNOUNCE_LEN = 60

    suspend fun scan(ctx: Context, port: Int, extraHosts: List<String> = emptyList(), timeoutMs: Long = 1200): List<Transmitter> =
        withContext(Dispatchers.IO) {
            val nonce = Random.nextInt()
            val packet = ByteBuffer.allocate(DISCOVER_LEN).order(ByteOrder.LITTLE_ENDIAN)
                .putInt(MAGIC).put(VERSION).put(TYPE_DISCOVER).putShort(DISCOVER_LEN.toShort())
                .putInt(nonce).putInt(0).array()

            val unicast = extraHosts.mapNotNull { h ->
                runCatching { InetAddress.getByName(h) as? Inet4Address }.getOrNull()
            }
            val sockets = mutableListOf<Pair<DatagramSocket, List<InetAddress>>>()
            val cm = ctx.getSystemService(ConnectivityManager::class.java)
            @Suppress("DEPRECATION")
            for (n in cm.allNetworks) {
                val caps = cm.getNetworkCapabilities(n) ?: continue
                val local = caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) ||
                    caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
                if (!local || caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) continue
                val lp = cm.getLinkProperties(n) ?: continue
                val targets = lp.linkAddresses.mapNotNull { la ->
                    val a = la.address as? Inet4Address ?: return@mapNotNull null
                    broadcastOf(a, la.prefixLength)
                } + InetAddress.getByName("255.255.255.255") + unicast
                runCatching {
                    val s = DatagramSocket().apply { broadcast = true; soTimeout = 100 }
                    n.bindSocket(s)
                    sockets += s to targets.distinct()
                }
            }
            val ifTargets = runCatching {
                NetworkInterface.getNetworkInterfaces().toList()
                    .filter { it.isUp && !it.isLoopback }
                    .flatMap { it.interfaceAddresses }
                    .mapNotNull { ia -> ia.broadcast?.takeIf { ia.address is Inet4Address } }
            }.getOrDefault(emptyList())
            runCatching {
                val s = DatagramSocket().apply { broadcast = true; soTimeout = 100 }
                sockets += s to (ifTargets + unicast).distinct()
            }

            val start = System.currentTimeMillis()
            val found = try {
                coroutineScope {
                    sockets.map { (s, targets) ->
                        async { listen(s, targets, packet, nonce, port, start, timeoutMs) }
                    }.awaitAll().flatten()
                }
            } finally {
                sockets.forEach { it.first.close() }
            }
            // One transmitter answers once per address it was reached on: keep one entry per stream.
            found.groupBy { it.streamId }.map { (_, v) -> v.minBy { it.replyMs } }.sortedBy { it.name.lowercase() }
        }

    private fun listen(
        s: DatagramSocket, targets: List<InetAddress>, packet: ByteArray, nonce: Int, port: Int,
        start: Long, timeoutMs: Long,
    ): List<Transmitter> {
        val out = mutableListOf<Transmitter>()
        val buf = ByteArray(1500)
        var sends = 0
        // Wi-Fi sends broadcasts without retries, so the query goes out three times.
        while (true) {
            val elapsed = System.currentTimeMillis() - start
            if (elapsed >= timeoutMs) break
            if (sends < 3 && elapsed >= sends * 350L) {
                for (t in targets) runCatching { s.send(DatagramPacket(packet, packet.size, t, port)) }
                sends++
            }
            val dp = DatagramPacket(buf, buf.size)
            try {
                s.receive(dp)
            } catch (_: SocketTimeoutException) {
                continue
            } catch (_: Exception) {
                break
            }
            parse(dp, nonce, System.currentTimeMillis() - start)?.let { out += it }
        }
        return out
    }

    private fun parse(dp: DatagramPacket, nonce: Int, replyMs: Long): Transmitter? {
        if (dp.length != ANNOUNCE_LEN) return null
        val b = ByteBuffer.wrap(dp.data, dp.offset, dp.length).order(ByteOrder.LITTLE_ENDIAN)
        if (b.getInt() != MAGIC || b.get() != VERSION || b.get() != TYPE_ANNOUNCE) return null
        if ((b.getShort().toInt() and 0xFFFF) != ANNOUNCE_LEN) return null
        if (b.getInt() != nonce) return null
        val streamId = b.getInt()
        val rate = b.getInt()
        val port = b.getShort().toInt() and 0xFFFF
        val fpp = b.getShort().toInt() and 0xFFFF
        val ch = b.get().toInt() and 0xFF
        val red = b.get().toInt() and 0xFF
        val clients = b.get().toInt() and 0xFF
        val flags = b.get().toInt() and 0xFF
        val nameBytes = ByteArray(32).also { b.get(it) }
        val end = nameBytes.indexOf(0).let { if (it < 0) 32 else it }
        val ip = dp.address.hostAddress ?: return null
        return Transmitter(
            ip, port, String(nameBytes, 0, end, Charsets.UTF_8), rate, ch, fpp, red, clients,
            flags and 1 != 0, flags and 2 != 0, streamId, replyMs,
        )
    }

    private fun broadcastOf(a: Inet4Address, prefix: Int): InetAddress? {
        if (prefix !in 1..30) return null
        val ip = ByteBuffer.wrap(a.address).int
        val mask = -1 shl (32 - prefix)
        return InetAddress.getByAddress(ByteBuffer.allocate(4).putInt(ip or mask.inv()).array())
    }
}
