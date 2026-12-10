package com.vmonitor.app

/** JNI bridge to the native audio engine (app/src/main/cpp). One engine per process. */
object NativeEngine {
    init {
        System.loadLibrary("vmonitor")
    }

    const val DEFAULT_PORT = 47800
    const val LOCAL_PORT = 47801

    private val handle: Long = nativeCreate()

    fun start(host: String, port: Int, name: String): Boolean = nativeStart(handle, host, port, LOCAL_PORT, name)
    fun stop() = nativeStop(handle)
    fun setVolumeDb(db: Float) = nativeSetVolumeDb(handle, db)
    fun setMuted(muted: Boolean) = nativeSetMuted(handle, muted)
    fun setLatencyMode(mode: Int) = nativeSetLatencyMode(handle, mode)
    fun setOutputRoute(route: Int) = nativeSetOutputRoute(handle, route)
    fun lastError(): String = nativeLastError(handle)

    fun stats(): Stats {
        val a = DoubleArray(Stats.COUNT)
        nativeGetStats(handle, a)
        return Stats(a)
    }

    private external fun nativeCreate(): Long
    private external fun nativeDestroy(h: Long)
    private external fun nativeStart(h: Long, host: String, port: Int, localPort: Int, name: String): Boolean
    private external fun nativeStop(h: Long)
    private external fun nativeSetVolumeDb(h: Long, db: Float)
    private external fun nativeSetMuted(h: Long, muted: Boolean)
    private external fun nativeSetLatencyMode(h: Long, mode: Int)
    private external fun nativeSetOutputRoute(h: Long, route: Int)
    private external fun nativeGetStats(h: Long, out: DoubleArray)
    private external fun nativeLastError(h: Long): String
}
