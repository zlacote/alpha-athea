package iatheiya.ayana.engine

import android.content.Context
import android.os.Build
import android.os.Process
import android.system.Os
import iatheiya.ayana.util.AyanaLog
import java.io.File
import java.io.IOException
import java.util.concurrent.TimeUnit

/** Immutable parameters required by a session to spawn libayanart.so. */
internal data class ContainerLaunchSpec(
    val rtExecPath: String,
    val rootfsDir: File,
    val containerHomeDir: File,
    val stateFile: File,
    val keeperSock: String,
    val censusCsv: String,
    val hostname: String,
)

/**
 * Coordinates the native Ayana container infrastructure for the whole app:
 *   1. First-run Debian rootfs extraction ([RootfsInstaller]).
 *   2. Active network DNS synchronization ([NetworkDnsBridge]).
 *   3. Cached per-device platform seccomp census (libayanacensus.so).
 *   4. Single container keeper daemon (libayanakeeper.so) owning shared state,
 *      generated /proc virtual descriptors, and ptrace death cleanup.
 */
internal class AyanaContainerRuntime(private val context: Context) {

    val installer = RootfsInstaller(context)
    private val dnsBridge = NetworkDnsBridge(context, installer.rootfsDir)
    private val runtimeDir = File(context.filesDir, "runtime")
    private val lockFile = File(runtimeDir, "keeper.lock")
    private val stateFile = File(runtimeDir, "state")
    private val censusFile = File(runtimeDir, "census.txt")
    private val rtLinkFile = File(runtimeDir, "ayana-rt")
    private val keeperSock = "@ayana-keeper-${Process.myPid()}"

    @Volatile private var keeperProcess: java.lang.Process? = null
    @Volatile private var cachedCensus: String? = null

    @Synchronized
    fun ensureReady(): ContainerLaunchSpec {
        installer.ensureReady()
        dnsBridge.start()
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
        ensureKeeperRunning(keeperBin)

        return ContainerLaunchSpec(
            rtExecPath = rtExec,
            rootfsDir = installer.rootfsDir,
            containerHomeDir = installer.containerHomeDir,
            stateFile = stateFile,
            keeperSock = keeperSock,
            censusCsv = censusCsv,
            hostname = DEFAULT_HOSTNAME,
        )
    }

    fun attachmentsDir(): File = installer.attachmentsDir.apply { mkdirs() }

    @Synchronized
    fun shutdown() {
        dnsBridge.stop()
        val kp = keeperProcess
        keeperProcess = null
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

    private fun ensureKeeperRunning(keeperBin: File) {
        val current = keeperProcess
        if (current != null && current.isAlive && stateFile.length() > 0L) return
        if (!keeperBin.isFile) {
            AyanaLog.error("runtime", "missing keeper binary: ${keeperBin.absolutePath}")
            return
        }
        if (current != null && !current.isAlive) {
            keeperProcess = null
        }
        // Remove stale state file only when no keeper is running for this process.
        if (keeperProcess == null) {
            stateFile.delete()
        }
        val devNull = File("/dev/null")
        val proc = ProcessBuilder(
            keeperBin.absolutePath,
            "--lock", lockFile.absolutePath,
            "--state", stateFile.absolutePath,
            "--sock", keeperSock,
        )
            .redirectOutput(ProcessBuilder.Redirect.to(devNull))
            .redirectError(ProcessBuilder.Redirect.to(devNull))
            .start()
        keeperProcess = proc

        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(3)
        while (System.nanoTime() < deadline) {
            if (!proc.isAlive) {
                AyanaLog.error("runtime", "keeper exited prematurely with code ${proc.exitValue()}")
                keeperProcess = null
                return
            }
            if (stateFile.length() > 0L) {
                AyanaLog.log("runtime", "keeper ready on $keeperSock")
                return
            }
            Thread.sleep(25)
        }
        AyanaLog.error("runtime", "timed out waiting for keeper shared state")
    }

    private companion object {
        const val DEFAULT_HOSTNAME = "ayana"
    }
}
