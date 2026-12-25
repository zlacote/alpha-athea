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
import java.nio.charset.StandardCharsets
import java.util.concurrent.TimeUnit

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
    val supported32BitAbis: List<String>,
    val linker32Probe: String,
    val getpropModelProbe: String,
)

/**
 * Inspects Android permissions, battery exemption, phantom-process monitor,
 * storage/memory headroom, active container image, and host ABI/exec probes
 * for onboarding guidance, diagnostics, and `ayana android info`.
 */
internal object DeviceSetupChecker {

    private const val PROBE_TIMEOUT_MS = 3000L
    private const val MAX_PROBE_OUT_CHARS = 120

    fun probeHostBinary(
        path: String,
        vararg args: String,
        timeoutMs: Long = PROBE_TIMEOUT_MS,
    ): String {
        return try {
            val cmd = ArrayList<String>(1 + args.size)
            cmd.add(path)
            for (a in args) cmd.add(a)
            val proc = ProcessBuilder(cmd)
                .redirectErrorStream(true)
                .start()
            runCatching { proc.outputStream.close() }
            val captured = StringBuilder()
            val readerThread = Thread({
                try {
                    val buf = ByteArray(256)
                    val inp = proc.inputStream
                    while (true) {
                        val n = inp.read(buf)
                        if (n <= 0) break
                        synchronized(captured) {
                            if (captured.length < MAX_PROBE_OUT_CHARS) {
                                val chunk = String(buf, 0, n, StandardCharsets.UTF_8)
                                val rem = MAX_PROBE_OUT_CHARS - captured.length
                                captured.append(if (chunk.length <= rem) chunk else chunk.substring(0, rem))
                            }
                        }
                    }
                } catch (_: Exception) {
                }
            }, "ayana-probe-reader").apply {
                isDaemon = true
                start()
            }
            val finished = proc.waitFor(timeoutMs.coerceAtLeast(50L), TimeUnit.MILLISECONDS)
            if (!finished) {
                proc.destroyForcibly()
                runCatching { proc.inputStream.close() }
                runCatching { readerThread.join(250) }
                return "timeout"
            }
            runCatching { readerThread.join(500) }
            val text = synchronized(captured) { captured.toString() }
                .trim()
                .replace('\r', ' ')
                .replace('\n', ' ')
                .take(MAX_PROBE_OUT_CHARS)
            val code = proc.exitValue()
            if (text.isEmpty()) "exit=$code" else "exit=$code out=$text"
        } catch (e: Exception) {
            "err=${e::class.java.simpleName}:${e.message ?: "unknown"}"
        }
    }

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

        val abis32 = runCatching { Build.SUPPORTED_32_BIT_ABIS.toList() }.getOrDefault(emptyList())
        val linker32 = probeHostBinary("/system/bin/linker")
        val getpropModel = probeHostBinary("/system/bin/getprop", "ro.product.model")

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
            supported32BitAbis = abis32,
            linker32Probe = linker32,
            getpropModelProbe = getpropModel,
        )
    }

    fun collectBridgeInfo(context: Context): List<Pair<String, String>> {
        val s = inspect(context)
        val abis = runCatching { Build.SUPPORTED_ABIS.joinToString(",") }.getOrDefault("")
        val abis64 = runCatching { Build.SUPPORTED_64_BIT_ABIS.joinToString(",") }.getOrDefault("")
        return listOf(
            "model" to (Build.MODEL ?: ""),
            "device" to (Build.DEVICE ?: ""),
            "sdk" to Build.VERSION.SDK_INT.toString(),
            "release" to (Build.VERSION.RELEASE ?: ""),
            "abis" to abis,
            "abis64" to abis64,
            "abis32" to s.supported32BitAbis.joinToString(","),
            "probe_linker32" to s.linker32Probe,
            "probe_getprop_model" to s.getpropModelProbe,
        )
    }

    fun logStartupSummary(context: Context) {
        val s = inspect(context)
        AyanaLog.log(
            "setup",
            "notif=${s.notificationsGranted} batteryExempt=${s.batteryUnrestricted} " +
                "allFiles=${s.allFilesAccess} phantom=${s.phantomMonitorSetting ?: "default"} " +
                "storage=${s.storageAvailableMb}/${s.storageAllocatableMb}MB " +
                "mem=${s.memoryAvailableMb}MB(thr=${s.memoryThresholdMb}MB) " +
                "abis32=${s.supported32BitAbis.joinToString(",").ifEmpty { "none" }} " +
                "linker32=(${s.linker32Probe})",
        )
    }

    fun formatDiagnostics(context: Context): String {
        val s = inspect(context)
        return buildString {
            appendLine("image: ${s.activeImageRef ?: "debian:trixie-slim (bundled)"}")
            appendLine("storage: ${s.storageAvailableMb} MB free, ${s.storageAllocatableMb} MB allocatable")
            appendLine("memory: ${s.memoryAvailableMb} MB available (low-memory threshold ${s.memoryThresholdMb} MB)")
            appendLine("abis32: ${s.supported32BitAbis.joinToString(",").ifEmpty { "none" }}")
            appendLine("probe_linker32: ${s.linker32Probe}")
            appendLine("probe_getprop_model: ${s.getpropModelProbe}")
            append(
                "permissions: notifications=${s.notificationsGranted}, " +
                    "batteryExempt=${s.batteryUnrestricted}, " +
                    "allFiles=${s.allFilesAccess}, " +
                    "phantomMonitor=${s.phantomMonitorSetting ?: "default"}",
            )
        }
    }
}
