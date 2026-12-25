package iatheiya.ayana.engine

import android.content.Context
import android.os.Build
import android.os.Process
import android.system.Os
import android.system.OsConstants
import iatheiya.ayana.util.AyanaLog
import java.io.File
import java.io.FileInputStream
import java.io.IOException
import java.util.concurrent.TimeUnit
import kotlinx.coroutines.flow.StateFlow

/** Immutable parameters required by a session to spawn libayanart.so. */
internal data class ContainerLaunchSpec(
    val rtExecPath: String,
    val rootfsDir: File,
    val containerHomeDir: File,
    val stateFile: File,
    val keeperSock: String,
    val censusCsv: String,
    val hostname: String,
    val bridgePort: Int,
    val bridgeToken: String,
    /** Offer the last container snapshot to this session instead of a fresh shell. */
    val restoreSnapshot: Boolean,
)

/**
 * Coordinates the native Ayana container infrastructure for the whole app:
 *   1. First-run Debian rootfs extraction ([RootfsInstaller]).
 *   2. Android DNS proxy ([AndroidDnsProxy]) via DnsResolver.rawQuery on
 *      127.0.0.35:53 (Private DNS & VPN transparent, execution-model 3.5).
 *   3. Storage & memory-pressure monitors ([AyanaBridgeMonitors]).
 *   4. Cached per-device platform seccomp census (libayanacensus.so).
 *   5. Single container keeper daemon (libayanakeeper.so) owning shared state,
 *      port remap table (AYANA_TBL_PORTS), generated /proc VFDs, and ptrace cleanup.
 */
internal class AyanaContainerRuntime(private val context: Context) {

    val installer = RootfsInstaller(context)
    val imageManager = ContainerImageManager(File(context.filesDir, "images"))
    private val dnsProxy = AndroidDnsProxy(context)
    private val hostBridge = AndroidHostBridge(
        platformInfoProvider = { DeviceSetupChecker.collectBridgeInfo(context) },
    )
    private val monitors = AyanaBridgeMonitors(context, context.filesDir)
    private val runtimeDir = File(context.filesDir, "runtime")
    private val lockFile = File(runtimeDir, "keeper.lock")
    private val stateFile = File(runtimeDir, "state")
    private val censusFile = File(runtimeDir, "census.txt")
    private val rtLinkFile = File(runtimeDir, "ayana-rt")
    private val keeperSock = "@ayana-keeper-${Process.myPid()}"

    val health: StateFlow<BridgeHealth> get() = monitors.health

    @Volatile private var keeperProcess: java.lang.Process? = null
    @Volatile private var keeperDnsEndpoints: AndroidDnsProxy.Endpoints? = null
    @Volatile private var cachedCensus: String? = null
    private var restoreOffered = false
    @Volatile private var setupLogged: Boolean = false

    @Synchronized
    fun ensureReady(): ContainerLaunchSpec {
        installer.ensureReady()
        imageManager.ensureBundledRegistered(installer.rootfsDir)
        if (!setupLogged) {
            setupLogged = true
            DeviceSetupChecker.logStartupSummary(context)
        }
        monitors.start()
        val dnsEndpoints = dnsProxy.start()
        installer.writeResolvConf(dnsEndpoints.bindIp)
        val bridgeEndpoint = hostBridge.start()
        installer.writeBridgeEndpoint(bridgeEndpoint.port, bridgeEndpoint.token)

        if (!runtimeDir.isDirectory && !runtimeDir.mkdirs()) {
            throw IOException("cannot create runtime dir: ${runtimeDir.absolutePath}")
        }

        val nativeLibDir = context.applicationInfo.nativeLibraryDir
        val rtBin = File(nativeLibDir, "libayanart.so")
        val keeperBin = File(nativeLibDir, "libayanakeeper.so")
        val censusBin = File(nativeLibDir, "libayanacensus.so")
        if (!rtBin.isFile) {
            throw IOException("missing native runtime: ${rtBin.absolutePath}")
        }

        val rtExec = ensureRuntimeSymlink(rtBin)
        val censusCsv = loadOrMeasureCensus(censusBin)
        ensureKeeperRunning(keeperBin, dnsEndpoints)

        return ContainerLaunchSpec(
            rtExecPath = rtExec,
            rootfsDir = installer.rootfsDir,
            containerHomeDir = installer.containerHomeDir,
            stateFile = stateFile,
            keeperSock = keeperSock,
            censusCsv = censusCsv,
            hostname = DEFAULT_HOSTNAME,
            bridgePort = bridgeEndpoint.port,
            bridgeToken = bridgeEndpoint.token,
            restoreSnapshot = takeRestoreOffer(),
        )
    }

    /**
     * True once per app process, for its first session: only then can the saved
     * processes be gone. The runtime itself decides whether the snapshot can be
     * resumed and starts the requested shell when it cannot.
     */
    private fun takeRestoreOffer(): Boolean {
        if (restoreOffered) return false
        restoreOffered = true
        return keeperProcess != null &&
            File(installer.rootfsDir, ".ayana/snapshots/current").isFile
    }

    fun attachmentsDir(): File = installer.attachmentsDir.apply { mkdirs() }

    @Synchronized
    fun shutdown() {
        monitors.stop()
        hostBridge.stop()
        dnsProxy.stop()
        val kp = keeperProcess
        keeperProcess = null
        keeperDnsEndpoints = null
        if (kp != null) {
            runCatching { kp.destroy() }
        }
    }

    private fun ensureRuntimeSymlink(rtBin: File): String {
        val currentTarget = runCatching { Os.readlink(rtLinkFile.path) }.getOrNull()
        if (currentTarget != rtBin.absolutePath) {
            rtLinkFile.delete()
            runCatching { Os.symlink(rtBin.absolutePath, rtLinkFile.path) }
        }
        return if (rtLinkFile.exists()) rtLinkFile.absolutePath else rtBin.absolutePath
    }

    private fun loadOrMeasureCensus(censusBin: File): String {
        cachedCensus?.let { return it }
        val fp = Build.FINGERPRINT ?: "unknown"
        if (censusFile.isFile) {
            val lines = runCatching { censusFile.readLines() }.getOrDefault(emptyList())
            if (lines.size >= 2 && lines[0] == fp) {
                val csv = lines[1].trim()
                cachedCensus = csv
                return csv
            }
        }
        if (!censusBin.isFile) {
            cachedCensus = ""
            return ""
        }
        val measured = runCatching {
            val proc = ProcessBuilder(censusBin.absolutePath)
                .redirectError(ProcessBuilder.Redirect.to(File("/dev/null")))
                .start()
            val out = proc.inputStream.bufferedReader().readText().trim()
            proc.waitFor(10, TimeUnit.SECONDS)
            if (proc.isAlive) proc.destroyForcibly()
            out.filter { it in '0'..'9' || it == ',' }
        }.onFailure { e ->
            AyanaLog.error("runtime", "platform seccomp census failed", e)
        }.getOrDefault("")

        runCatching { censusFile.writeText("$fp\n$measured\n") }
        AyanaLog.log("runtime", "platform seccomp census: ${measured.ifEmpty { "(none)" }}")
        cachedCensus = measured
        return measured
    }

    private fun isKeeperStateReady(): Boolean {
        if (!stateFile.isFile || stateFile.length() < MIN_STATE_BYTES) return false
        val hdr = ByteArray(12)
        val n = runCatching {
            FileInputStream(stateFile).use { it.read(hdr) }
        }.getOrDefault(-1)
        if (n < 12) return false
        val magic = (hdr[0].toInt() and 0xff) or
            ((hdr[1].toInt() and 0xff) shl 8) or
            ((hdr[2].toInt() and 0xff) shl 16) or
            ((hdr[3].toInt() and 0xff) shl 24)
        val tableCount = (hdr[8].toInt() and 0xff) or
            ((hdr[9].toInt() and 0xff) shl 8) or
            ((hdr[10].toInt() and 0xff) shl 16) or
            ((hdr[11].toInt() and 0xff) shl 24)
        return magic == SHSTATE_MAGIC && tableCount >= 6
    }

    private fun ensureKeeperRunning(keeperBin: File, dns: AndroidDnsProxy.Endpoints) {
        val current = keeperProcess
        if (current != null && current.isAlive && keeperDnsEndpoints == dns && isKeeperStateReady()) {
            return
        }
        if (current != null && current.isAlive) {
            AyanaLog.log("runtime", "restarting keeper due to updated state schema or DNS endpoints")
        }
        if (!keeperBin.isFile) {
            AyanaLog.error("runtime", "missing keeper binary: ${keeperBin.absolutePath}")
            return
        }
        if (current != null) {
            runCatching { current.destroy() }
            runCatching { current.waitFor(1, TimeUnit.SECONDS) }
            keeperProcess = null
            keeperDnsEndpoints = null
        }
        terminateOrphanKeeperIfAny()
        stateFile.delete()
        val devNull = File("/dev/null")
        val proc = ProcessBuilder(
            keeperBin.absolutePath,
            "--lock", lockFile.absolutePath,
            "--state", stateFile.absolutePath,
            "--sock", keeperSock,
            "--dns-ip", dns.bindIp,
            "--dns-udp", dns.udpPort.toString(),
            "--dns-tcp", dns.tcpPort.toString(),
            "--root", installer.rootfsDir.absolutePath,
            "--container-id", containerIdFor(installer.rootfsDir).toString(),
        )
            .redirectOutput(ProcessBuilder.Redirect.to(devNull))
            .redirectError(ProcessBuilder.Redirect.to(devNull))
            .start()
        keeperProcess = proc
        keeperDnsEndpoints = dns

        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(3)
        while (System.nanoTime() < deadline) {
            if (!proc.isAlive) {
                AyanaLog.error("runtime", "keeper exited prematurely with code ${proc.exitValue()}")
                keeperProcess = null
                keeperDnsEndpoints = null
                return
            }
            if (isKeeperStateReady()) {
                AyanaLog.log("runtime", "keeper ready on $keeperSock (dns ${dns.bindIp}:53 -> udp=${dns.udpPort}/tcp=${dns.tcpPort})")
                return
            }
            Thread.sleep(25)
        }
        AyanaLog.error("runtime", "timed out waiting for keeper shared state")
        throw IOException("keeper did not become ready within 3 seconds")
    }

    /**
     * Terminates a leftover keeper process from a prior app instance if it still holds
     * [lockFile], preventing a flock deadlock during app restarts or upgrades.
     */
    private fun terminateOrphanKeeperIfAny() {
        if (!lockFile.isFile) return
        val pid = runCatching { lockFile.readText().trim().toIntOrNull() }.getOrNull() ?: return
        if (pid <= 1 || pid == Process.myPid()) return
        val cmdline = runCatching {
            File("/proc/$pid/cmdline").readBytes().toString(Charsets.UTF_8)
        }.getOrNull() ?: return
        if (!cmdline.contains("libayanakeeper.so") && !cmdline.contains("ayana-keeper")) return
        AyanaLog.log("runtime", "terminating orphan keeper pid=$pid before starting fresh keeper")
        runCatching { Os.kill(pid, OsConstants.SIGTERM) }
        val waitUntil = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(500)
        while (System.nanoTime() < waitUntil) {
            val alive = runCatching {
                Os.kill(pid, 0)
                true
            }.getOrDefault(false)
            if (!alive) return
            Thread.sleep(20)
        }
        runCatching { Os.kill(pid, OsConstants.SIGKILL) }
    }

    private fun containerIdFor(rootDir: File): Long {
        val h = rootDir.absolutePath.hashCode().toLong() and 0xffffL
        return if (h == 0L) 1L else h
    }

    private companion object {
        const val DEFAULT_HOSTNAME = "ayana"
        const val MIN_STATE_BYTES = 98304L
        const val SHSTATE_MAGIC = 0x41595353 // "AYSS"
    }
}
