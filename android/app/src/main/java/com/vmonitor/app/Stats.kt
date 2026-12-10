package com.vmonitor.app

/** Snapshot of native engine statistics. Indices mirror `enum Stat` in engine.h. */
class Stats(private val v: DoubleArray) {
    companion object {
        const val COUNT = 41
        const val STOPPED = 0
        const val CONNECTING = 1
        const val WAITING = 2
        const val PLAYING = 3
        const val SIGNAL_LOST = 4
        const val ERROR = 5
    }

    private fun i(n: Int) = v[n]

    val state get() = i(0).toInt()
    val packetsRx get() = i(1).toLong()
    val packetsLost get() = i(2).toLong()
    val packetsLate get() = i(3).toLong()
    val recoveredFrames get() = i(4).toLong()
    val underruns get() = i(5).toLong()
    val concealedFrames get() = i(6).toLong()
    val xruns get() = i(7).toLong()
    val jitterBufferMs get() = i(8)
    val headroomMs get() = i(9)
    val outputLatencyMs get() = i(10)
    val outputBufferMs get() = i(11)
    val burstFrames get() = i(12).toInt()
    val outputRate get() = i(13).toInt()
    val txRate get() = i(14).toInt()
    val txChannels get() = i(15).toInt()
    val framesPerPacket get() = i(16).toInt()
    val rttMs get() = i(17)
    val netP50 get() = i(18)
    val netP95 get() = i(19)
    val netP99 get() = i(20)
    val jitterMs get() = i(21)
    val driftPpm get() = i(22)
    val mmap get() = i(23) > 0
    val exclusive get() = i(24) > 0
    val peakL get() = i(25)
    val peakR get() = i(26)
    val limiterDb get() = i(27)
    val audioApi get() = if (i(28).toInt() == 1) "AAudio" else if (i(28).toInt() == 2) "OpenSL ES" else "-"
    val restarts get() = i(29).toLong()
    val deviceId get() = i(30).toInt()
    val captureToArrivalP50 get() = i(31)
    val signalLosses get() = i(32).toLong()
    val duplicates get() = i(34).toLong()
    val ratioPpm get() = i(35)
    val skips get() = i(36).toLong()
    val redundancy get() = i(37).toInt()
    val cbFramesMax get() = i(38).toInt()
    val cbGapMaxMs get() = i(39)
    val arrivalGapMaxMs get() = i(40)

    val stateName
        get() = when (state) {
            CONNECTING -> "Connecting…"
            WAITING -> "Connected – waiting for audio"
            PLAYING -> "Playing"
            SIGNAL_LOST -> "Signal lost – reconnecting"
            ERROR -> "Audio error"
            else -> "Stopped"
        }

    /** Receiver-side latency we can account for: jitter buffer + output path estimate. */
    val receiverLatencyMs get() = jitterBufferMs + (if (outputLatencyMs > 0) outputLatencyMs else outputBufferMs)
}
