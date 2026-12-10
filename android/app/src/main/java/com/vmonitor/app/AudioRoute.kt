package com.vmonitor.app

import android.content.Context
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.os.Build

/** What the audio stream is actually playing through. Values match OutputRoute in vmon_protocol.h. */
enum class Route(val code: Int, val label: String) {
    UNKNOWN(0, "Unknown output"),
    WIRED(1, "Wired headphones"),
    BLUETOOTH(2, "Bluetooth"),
    SPEAKER(3, "Phone speaker"),
    USB(4, "USB audio"),
}

object AudioRoute {
    private val bluetoothTypes = buildSet {
        add(AudioDeviceInfo.TYPE_BLUETOOTH_A2DP)
        add(AudioDeviceInfo.TYPE_BLUETOOTH_SCO)
        add(AudioDeviceInfo.TYPE_HEARING_AID)
        if (Build.VERSION.SDK_INT >= 31) {
            add(AudioDeviceInfo.TYPE_BLE_HEADSET)
            add(AudioDeviceInfo.TYPE_BLE_SPEAKER)
        }
        if (Build.VERSION.SDK_INT >= 33) add(AudioDeviceInfo.TYPE_BLE_BROADCAST)
    }

    private fun classify(type: Int): Route = when (type) {
        AudioDeviceInfo.TYPE_WIRED_HEADPHONES, AudioDeviceInfo.TYPE_WIRED_HEADSET, AudioDeviceInfo.TYPE_LINE_ANALOG -> Route.WIRED
        AudioDeviceInfo.TYPE_USB_HEADSET, AudioDeviceInfo.TYPE_USB_DEVICE, AudioDeviceInfo.TYPE_USB_ACCESSORY -> Route.USB
        AudioDeviceInfo.TYPE_BUILTIN_SPEAKER, AudioDeviceInfo.TYPE_BUILTIN_EARPIECE -> Route.SPEAKER
        in bluetoothTypes -> Route.BLUETOOTH
        else -> Route.UNKNOWN
    }

    /**
     * Route of the stream's device id when the engine reports one; otherwise the likely media
     * route (Android prefers Bluetooth > wired/USB > speaker for media).
     */
    fun current(context: Context, streamDeviceId: Int): Route {
        val am = context.getSystemService(AudioManager::class.java)
        val outs = am.getDevices(AudioManager.GET_DEVICES_OUTPUTS)
        outs.firstOrNull { it.id == streamDeviceId }?.let { dev ->
            val r = classify(dev.type)
            if (r != Route.UNKNOWN) return r
        }
        val routes = outs.map { classify(it.type) }
        return when {
            Route.BLUETOOTH in routes -> Route.BLUETOOTH
            Route.WIRED in routes -> Route.WIRED
            Route.USB in routes -> Route.USB
            Route.SPEAKER in routes -> Route.SPEAKER
            else -> Route.UNKNOWN
        }
    }

    fun bluetoothConnected(context: Context): Boolean {
        val am = context.getSystemService(AudioManager::class.java)
        return am.getDevices(AudioManager.GET_DEVICES_OUTPUTS).any { it.type in bluetoothTypes }
    }
}
