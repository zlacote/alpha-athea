package iatheiya.ayana.engine

import java.io.ByteArrayOutputStream
import java.io.DataOutputStream
import java.io.File
import java.nio.file.Files
import java.nio.file.Paths
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class ContainerTimeZoneTest {
    @get:Rule val dir = TemporaryFolder()

    private val root by lazy { dir.newFolder("rootfs") }
    private val link by lazy { File(root, "etc/localtime").toPath() }
    private val name by lazy { File(root, "etc/timezone") }

    private fun image() {
        for (zone in listOf("Etc/UTC", "Europe/Moscow", "Asia/Tokyo")) {
            File(root, "usr/share/zoneinfo/$zone").apply { parentFile!!.mkdirs() }.writeText(zone)
        }
        File(root, "etc").mkdirs()
        Files.createSymbolicLink(link, Paths.get("/usr/share/zoneinfo/Etc/UTC"))
        name.writeText("Etc/UTC\n")
    }

    private fun bundle(vararg zones: Pair<String, String>): String {
        val out = ByteArrayOutputStream()
        DataOutputStream(out).run {
            writeBytes("tzdata2026a\u0000")
            writeInt(24)
            writeInt(24 + zones.size * 52)
            writeInt(0)
            var at = 0
            for ((zone, data) in zones) {
                writeBytes(zone.padEnd(40, '\u0000'))
                writeInt(at)
                writeInt(data.length)
                writeInt(0)
                at += data.length
            }
            zones.forEach { writeBytes(it.second) }
        }
        return dir.newFile("tzdata").apply { writeBytes(out.toByteArray()) }.path
    }

    private fun subject(vararg bundles: String) =
        ContainerTimeZone(root, File(dir.root, "zone"), listOf("/nowhere/tzdata") + bundles)

    private fun target() = Files.readSymbolicLink(link).toString()

    @Test
    fun `the container follows the phone from zone to zone`() {
        image()
        subject().follow("Europe/Moscow")
        assertEquals("/usr/share/zoneinfo/Europe/Moscow", target())
        assertEquals("Europe/Moscow\n", name.readText())
        subject().follow("Asia/Tokyo")
        assertEquals("/usr/share/zoneinfo/Asia/Tokyo", target())
    }

    @Test
    fun `a zone chosen in the container stays`() {
        image()
        subject().follow("Europe/Moscow")
        Files.delete(link)
        Files.createSymbolicLink(link, Paths.get("/usr/share/zoneinfo/Etc/UTC"))
        subject().follow("Asia/Tokyo")
        assertEquals("/usr/share/zoneinfo/Etc/UTC", target())
    }

    @Test
    fun `a zone only Android knows is copied and can be left again`() {
        image()
        val android = bundle("Asia/Calcutta" to "TZif-india", "Europe/Kiev" to "TZif-ua")
        subject(android).follow("Europe/Kiev")
        assertFalse(Files.isSymbolicLink(link))
        assertArrayEquals("TZif-ua".toByteArray(), Files.readAllBytes(link))
        subject(android).follow("Asia/Tokyo")
        assertEquals("/usr/share/zoneinfo/Asia/Tokyo", target())
    }

    @Test
    fun `an unknown or crooked name changes nothing`() {
        image()
        subject().follow("Mars/Olympus")
        subject().follow("../../secret")
        assertEquals("/usr/share/zoneinfo/Etc/UTC", target())
        assertEquals(listOf("localtime", "timezone"), File(root, "etc").list()!!.sorted())
    }

    @Test
    fun `a link written from its own folder is known too`() {
        image()
        subject().follow("Europe/Moscow")
        Files.delete(link)
        Files.createSymbolicLink(link, Paths.get("../usr/share/zoneinfo/Europe/Moscow"))
        subject().follow("Asia/Tokyo")
        assertEquals("/usr/share/zoneinfo/Asia/Tokyo", target())
    }

    @Test
    fun `a broken bundle changes nothing`() {
        image()
        val other = dir.newFile("other").apply { writeText("not a bundle at all, only some words of text") }.path
        val whole = File(bundle("Europe/Kiev" to "TZif-ua")).readBytes()
        val cut = dir.newFile("cut").apply { writeBytes(whole.copyOf(whole.size - 3)) }.path
        subject(other, cut, dir.newFile("empty").path).follow("Europe/Kiev")
        assertEquals("/usr/share/zoneinfo/Etc/UTC", target())
    }
}
