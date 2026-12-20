package iatheiya.ayana.engine

import android.app.ActivityManager
import android.content.Context
import android.os.Build
import android.os.Environment
import android.os.PowerManager
import android.os.StatFs
import android.os.storage.StorageManager
import android.provider.Settings
import iatheiya.ayana.util.AyanaLog
import iatheiya.ayana.util.notificationsAllowed
import java.io.File

/** Snapshot of Android platform prerequisites from execution-model sections 6 & 7. */
internal data class DeviceSetupStatus(
    val notificationsGranted: Boolean,
    val batteryUnrestricted: Boolean,
    val allFilesAccess: Boolean,
    val phantomMonitorSetting: String?,
    val storageAvailableMb: Long,
    val storageAllocatableMb: Long,
    val memoryAvailableMb: Long,
    val memoryThresholdMb: Long,
    val activeImageRef: String?,
)

/**
 * Inspects Android permissions, battery exemption, phantom-process monitor,
 * storage/memory headroom, and active container image for onboarding guidance
 * and one-tap diagnostic reports.
 */
internal object DeviceSetupChecker {

    fun inspect(context: Context): DeviceSetupStatus {
        val notifications = runCatching { context.notificationsAllowed() }.getOrDefault(false)
        val battery = runCatching {
            val pm = context.getSystemService(PowerManager::class.java)
            pm?.isIgnoringBatteryOptimizations(context.packageName) ?: false
        }.getOrDefault(false)
        val allFiles = runCatching {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                Environment.isExternalStorageManager()
            } else {
                true
            }
        }.getOrDefault(false)
        val phantom = runCatching {
            Settings.Global.getString(
                context.contentResolver,
                "settings_enable_monitor_phantom_procs",
            )
        }.getOrNull()

        val root = context.filesDir
        val availMb = runCatching { StatFs(root.path).availableBytes shr 20 }.getOrDefault(-1L)
        val allocMb = runCatching {
            val sm = context.getSystemService(StorageManager::class.java)
            val uuid = sm?.getUuidForPath(root)
            if (sm != null && uuid != null) sm.getAllocatableBytes(uuid) shr 20 else availMb
        }.getOrDefault(availMb)

        val mi = ActivityManager.MemoryInfo()
        val hasMem = runCatching {
            val am = context.getSystemService(ActivityManager::class.java)
            if (am != null) {
                am.getMemoryInfo(mi)
                true
            } else {
                false
            }
        }.getOrDefault(false)

        val activeImg = runCatching {
            ContainerImageManager(File(context.filesDir, "images")).loadIndex().activeId
        }.getOrNull()

        return DeviceSetupStatus(
            notificationsGranted = notifications,
            batteryUnrestricted = battery,
            allFilesAccess = allFiles,
            phantomMonitorSetting = phantom,
            storageAvailableMb = availMb,
            storageAllocatableMb = allocMb,
            memoryAvailableMb = if (hasMem) mi.availMem shr 20 else -1L,
            memoryThresholdMb = if (hasMem) mi.threshold shr 20 else -1L,
            activeImageRef = activeImg,
        )
    }

    fun logStartupSummary(context: Context) {
        val s = inspect(context)
        AyanaLog.log(
            "setup",
            "notif=${s.notificationsGranted} batteryExempt=${s.batteryUnrestricted} " +
                "allFiles=${s.allFilesAccess} phantom=${s.phantomMonitorSetting ?: "default"} " +
                "storage=${s.storageAvailableMb}/${s.storageAllocatableMb}MB " +
                "mem=${s.memoryAvailableMb}MB(thr=${s.memoryThresholdMb}MB)",
        )
    }

    fun formatDiagnostics(context: Context): String {
        val s = inspect(context)
        return buildString {
            appendLine("image: ${s.activeImageRef ?: "debian:trixie-slim (bundled)"}")
            appendLine("storage: ${s.storageAvailableMb} MB free, ${s.storageAllocatableMb} MB allocatable")
            appendLine("memory: ${s.memoryAvailableMb} MB available (low-memory threshold ${s.memoryThresholdMb} MB)")
            append(
                "permissions: notifications=${s.notificationsGranted}, " +
                    "batteryExempt=${s.batteryUnrestricted}, " +
                    "allFiles=${s.allFilesAccess}, " +
                    "phantomMonitor=${s.phantomMonitorSetting ?: "default"}",
            )
        }
    }
}
