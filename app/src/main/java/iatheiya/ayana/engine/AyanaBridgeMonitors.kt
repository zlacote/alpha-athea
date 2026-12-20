package iatheiya.ayana.engine

import android.app.ActivityManager
import android.content.Context
import android.os.StatFs
import android.os.storage.StorageManager
import iatheiya.ayana.util.AyanaLog
import java.io.File
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.TimeUnit
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/** Snapshot of device storage and memory health reported by the Android bridge. */
internal data class BridgeHealth(
    val storageAvailableMb: Long = -1L,
    val storageAllocatableMb: Long = -1L,
    val lowStorage: Boolean = false,
    val memoryAvailableMb: Long = -1L,
    val memoryThresholdMb: Long = -1L,
    val lowMemoryPressure: Boolean = false,
)

/**
 * Periodically samples Android storage availability and memory pressure against
 * Android's low-memory threshold (execution-model section 6).
 */
internal class AyanaBridgeMonitors(
    private val context: Context,
    private val storageRoot: File,
) {
    private val _health = MutableStateFlow(BridgeHealth())
    val health: StateFlow<BridgeHealth> = _health.asStateFlow()

    private var scheduler: ScheduledExecutorService? = null
    @Volatile private var warnedLowStorage = false
    @Volatile private var warnedLowMemory = false

    @Synchronized
    fun start() {
        if (scheduler != null) return
        sampleNow()
        val exec = Executors.newSingleThreadScheduledExecutor { r ->
            Thread(r, "ayana-bridge-monitor").apply { isDaemon = true }
        }
        exec.scheduleWithFixedDelay(
            { runCatching { sampleNow() } },
            POLL_INTERVAL_SEC,
            POLL_INTERVAL_SEC,
            TimeUnit.SECONDS,
        )
        scheduler = exec
    }

    fun sampleNow(): BridgeHealth {
        val availStorageMb = runCatching {
            StatFs(storageRoot.path).availableBytes shr 20
        }.getOrDefault(-1L)

        val allocStorageMb = runCatching {
            val sm = context.getSystemService(StorageManager::class.java)
            val uuid = sm?.getUuidForPath(storageRoot)
            if (sm != null && uuid != null) sm.getAllocatableBytes(uuid) shr 20 else availStorageMb
        }.getOrDefault(availStorageMb)

        val memInfo = ActivityManager.MemoryInfo()
        val hasMem = runCatching {
            val am = context.getSystemService(ActivityManager::class.java)
            if (am != null) {
                am.getMemoryInfo(memInfo)
                true
            } else {
                false
            }
        }.getOrDefault(false)

        val availMemMb = if (hasMem) memInfo.availMem shr 20 else -1L
        val threshMemMb = if (hasMem) memInfo.threshold shr 20 else -1L
        val lowMem = hasMem && (memInfo.lowMemory || memInfo.availMem <= (memInfo.threshold * 3L) / 2L)
        val effectiveStorageMb = maxOf(availStorageMb, allocStorageMb)
        val lowStorage = effectiveStorageMb in 0L until LOW_STORAGE_MB

        val snap = BridgeHealth(
            storageAvailableMb = availStorageMb,
            storageAllocatableMb = allocStorageMb,
            lowStorage = lowStorage,
            memoryAvailableMb = availMemMb,
            memoryThresholdMb = threshMemMb,
            lowMemoryPressure = lowMem,
        )
        _health.value = snap

        if (lowStorage && !warnedLowStorage) {
            warnedLowStorage = true
            AyanaLog.log("bridge", "low storage warning: ${availStorageMb} MB free (${allocStorageMb} MB allocatable)")
        } else if (!lowStorage) {
            warnedLowStorage = false
        }

        if (lowMem && !warnedLowMemory) {
            warnedLowMemory = true
            AyanaLog.log("bridge", "memory pressure warning: ${availMemMb} MB available (threshold ${threshMemMb} MB)")
        } else if (!lowMem) {
            warnedLowMemory = false
        }
        return snap
    }

    @Synchronized
    fun stop() {
        scheduler?.shutdownNow()
        scheduler = null
    }

    private companion object {
        const val POLL_INTERVAL_SEC = 15L
        const val LOW_STORAGE_MB = 250L
    }
}
