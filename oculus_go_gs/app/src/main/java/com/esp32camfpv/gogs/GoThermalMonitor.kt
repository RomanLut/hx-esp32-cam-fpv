package com.esp32camfpv.gogs

import android.os.PowerManager
import android.os.SystemClock
import java.io.File

//===================================================================================
//===================================================================================
// Tells how hot the headset is, as a PowerManager.THERMAL_STATUS_* value.
//
// Android 7 has no thermal status, so this repeats what the Go's own thermal-engine does
// ("thermal-engine -o" as root prints its limits): it computes the temperature of the front
// panel from three sensors, slows the processor down at 48 C until the panel is back at 43 C,
// and switches the headset off at 53 C. No single sensor shows this temperature: at a cool
// 35 C panel they read 44, 47 and 29. The factors are those of the thermal-engine binary; its
// small extra term for the speed of the change is left out.
class GoThermalMonitor
{
    companion object
    {
        private const val READ_INTERVAL_MS = 3000L
        private const val MAX_ZONES = 64
        private const val HOT_C = 48.0f
        private const val HOT_CLEAR_C = 43.0f
        // Our own limit: a warning while there is still time before the 53 C.
        private const val CRITICAL_C = 51.0f
        private const val CRITICAL_CLEAR_C = 49.0f
    }

    //===================================================================================
    //===================================================================================
    // Share of one sensor in the front panel temperature: weight * (gain * reading + offset).
    private class Sensor(val type: String, val weight: Float, val gain: Float, val offset: Float)
    {
        var file: File? = null
    }

    private val sensors = listOf(
        Sensor("quiet_therm", 0.364f, 0.984f, 0.538f),
        Sensor("pa_therm1", 0.323f, 0.122f, 3.701f),
        Sensor("pa_therm0", 0.312f, 1.609f, 3.773f)
    )
    private var sensorsSearched = false
    private var nextReadMs = 0L
    private var lastStatus = PowerManager.THERMAL_STATUS_NONE

    //===================================================================================
    //===================================================================================
    // Latest status. Cheap to call often: the sensors are read every 3 seconds.
    @Synchronized
    fun status(): Int
    {
        val now = SystemClock.elapsedRealtime()
        if (now >= nextReadMs)
        {
            nextReadMs = now + READ_INTERVAL_MS
            lastStatus = nextStatus(readFrontPanelCelsius())
        }
        return lastStatus
    }

    //===================================================================================
    //===================================================================================
    // Status for a new temperature. A warning ends at a lower temperature than it begins, as
    // the throttling itself does. Unknown temperature: no warning.
    private fun nextStatus(celsius: Float?): Int
    {
        if (celsius == null)
        {
            return PowerManager.THERMAL_STATUS_NONE
        }
        val wasCritical = lastStatus == PowerManager.THERMAL_STATUS_CRITICAL
        val wasHot = lastStatus != PowerManager.THERMAL_STATUS_NONE
        return when
        {
            celsius >= (if (wasCritical) CRITICAL_CLEAR_C else CRITICAL_C) -> PowerManager.THERMAL_STATUS_CRITICAL
            celsius >= (if (wasHot) HOT_CLEAR_C else HOT_C) -> PowerManager.THERMAL_STATUS_SEVERE
            else -> PowerManager.THERMAL_STATUS_NONE
        }
    }

    //===================================================================================
    //===================================================================================
    // Front panel temperature, or null when a sensor is missing or unreadable.
    private fun readFrontPanelCelsius(): Float?
    {
        if (!sensorsSearched)
        {
            sensorsSearched = true
            findSensors()
        }
        var celsius = 0.0f
        for (sensor in sensors)
        {
            // These three sensors report whole degrees, unlike others of the Go.
            val reading = sensor.file?.let { readLine(it) }?.toFloatOrNull() ?: return null
            celsius += sensor.weight * (sensor.gain * reading + sensor.offset)
        }
        return celsius
    }

    //===================================================================================
    //===================================================================================
    // Finds the sensors by name: the numbers of the zones are not fixed.
    private fun findSensors()
    {
        for (zone in 0 until MAX_ZONES)
        {
            val directory = File("/sys/class/thermal/thermal_zone$zone")
            val type = readLine(File(directory, "type")) ?: continue
            sensors.find { it.type == type }?.file = File(directory, "temp")
        }
    }

    //===================================================================================
    //===================================================================================
    // Content of a one-line system file, or null when it cannot be read.
    private fun readLine(file: File): String?
    {
        return try
        {
            file.readText().trim()
        }
        catch (_: java.io.IOException)
        {
            null
        }
    }
}
