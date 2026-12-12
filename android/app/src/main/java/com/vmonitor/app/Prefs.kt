package com.vmonitor.app

import android.content.Context

class Prefs(context: Context) {
    private val p = context.getSharedPreferences("vmonitor", Context.MODE_PRIVATE)

    var host: String
        get() = p.getString("host", "") ?: ""
        set(v) = p.edit().putString("host", v).apply()
    /** Name of the transmitter last picked from the discovery list (follows it if its IP changes). */
    var serverName: String
        get() = p.getString("serverName", "") ?: ""
        set(v) = p.edit().putString("serverName", v).apply()
    var port: Int
        get() = p.getInt("port", NativeEngine.DEFAULT_PORT)
        set(v) = p.edit().putInt("port", v).apply()
    var volumeDb: Float
        get() = p.getFloat("volumeDb", -6f)
        set(v) = p.edit().putFloat("volumeDb", v).apply()
    var muted: Boolean
        get() = p.getBoolean("muted", false)
        set(v) = p.edit().putBoolean("muted", v).apply()
    var latencyMode: Int
        get() = p.getInt("latencyMode", 1)
        set(v) = p.edit().putInt("latencyMode", v).apply()
}
