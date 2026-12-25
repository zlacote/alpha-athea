package iatheiya.ayana.engine

import java.io.File
import java.io.RandomAccessFile
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.Paths

/**
 * Keeps the clock of the container in the phone's time zone. A zone the user has chosen in the
 * container is left alone: [setFile] remembers what was set from here, and only that is replaced.
 *
 * The rules come from the container's own zoneinfo. A name it does not know (Android still uses some
 * old ones) is taken from Android's bundle, which has the same files one after another.
 */
internal class ContainerTimeZone(
    private val rootfs: File,
    private val setFile: File,
    private val bundles: List<String> = ANDROID_BUNDLES,
) {
    fun follow(zone: String) {
        if (!ZONE_NAME.matches(zone)) return
        val link = File(rootfs, "etc/localtime").toPath()
        val name = File(rootfs, "etc/timezone")
        val before = runCatching { setFile.readText().trim() }.getOrDefault(IMAGE_ZONE)
        if (!isZone(link, before) || (name.isFile && name.readText().trim() != before)) return

        val next = Files.createTempFile(link.parent, ".localtime", null)
        Files.delete(next)
        if (File(rootfs, "$ZONEINFO/$zone").isFile) {
            Files.createSymbolicLink(next, Paths.get("/$ZONEINFO/$zone"))
        } else {
            next.toFile().writeBytes(fromAndroid(zone) ?: return)
        }
        if (!next.toFile().renameTo(link.toFile())) {
            Files.deleteIfExists(next)
            return
        }
        name.writeText("$zone\n")
        setFile.writeText("$zone\n")
    }

    private fun isZone(link: Path, zone: String): Boolean = when {
        Files.isSymbolicLink(link) -> Files.readSymbolicLink(link).toString() == "/$ZONEINFO/$zone"
        Files.isRegularFile(link) -> fromAndroid(zone)?.contentEquals(Files.readAllBytes(link)) == true
        else -> true
    }

    /** Header: 12 bytes of version, then where the index, the data and the end of the index are. */
    private fun fromAndroid(zone: String): ByteArray? {
        for (path in bundles) {
            val found = runCatching {
                RandomAccessFile(path, "r").use { f ->
                    f.seek(12)
                    val index = f.readInt()
                    val data = f.readInt()
                    val entry = ByteArray(NAME_BYTES)
                    var at = index
                    while (at + NAME_BYTES + 12 <= data) {
                        f.seek(at.toLong())
                        f.readFully(entry)
                        val start = f.readInt()
                        val length = f.readInt()
                        if (String(entry, Charsets.US_ASCII).trimEnd('\u0000') == zone) {
                            f.seek(data.toLong() + start)
                            return@use ByteArray(length).also(f::readFully)
                        }
                        at += NAME_BYTES + 12
                    }
                    null
                }
            }.getOrNull()
            if (found != null) return found
        }
        return null
    }

    companion object {
        private const val ZONEINFO = "usr/share/zoneinfo"
        private const val IMAGE_ZONE = "Etc/UTC"
        private const val NAME_BYTES = 40
        private val ZONE_NAME = Regex("[A-Za-z0-9+_-]+(/[A-Za-z0-9+_-]+){0,2}")

        val ANDROID_BUNDLES: List<String> =
            (9 downTo 1).map { "/apex/com.android.tzdata/etc/tz/versioned/$it/tzdata" } +
                "/apex/com.android.tzdata/etc/tz/tzdata" + "/system/usr/share/zoneinfo/tzdata"
    }
}
