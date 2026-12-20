package iatheiya.ayana.engine

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class ContainerImageManagerTest {

    @get:Rule
    val tmp = TemporaryFolder()

    @Test
    fun `OciImageRef parses official, user, and custom registry references`() {
        val deb = OciImageRef.parse("debian:trixie-slim")
        assertNotNull(deb)
        assertEquals("registry-1.docker.io", deb!!.registry)
        assertEquals("library/debian", deb.repository)
        assertEquals("trixie-slim", deb.tag)

        val alp = OciImageRef.parse("alpine")
        assertNotNull(alp)
        assertEquals("library/alpine", alp!!.repository)
        assertEquals("latest", alp.tag)

        val ghcr = OciImageRef.parse("ghcr.io/iatheiya/dev:1.2")
        assertNotNull(ghcr)
        assertEquals("ghcr.io", ghcr!!.registry)
        assertEquals("iatheiya/dev", ghcr.repository)
        assertEquals("1.2", ghcr.tag)
    }

    @Test
    fun `OciImageRef rejects blank or traversal references`() {
        assertNull(OciImageRef.parse(""))
        assertNull(OciImageRef.parse("   "))
        assertNull(OciImageRef.parse("debian/../../etc:latest"))
        assertNull(OciImageRef.parse("debian:"))
    }

    @Test
    fun `image catalog registers bundled rootfs, switches active, and protects bundled delete`() {
        val imagesDir = tmp.newFolder("images")
        val rootfsDir = tmp.newFolder("rootfs")
        val mgr = ContainerImageManager(imagesDir)

        val idx1 = mgr.ensureBundledRegistered(rootfsDir, nowMs = 1000L)
        assertEquals(ContainerImageManager.DEFAULT_IMAGE_ID, idx1.activeId)
        assertEquals(1, idx1.items.size)
        assertTrue(idx1.items.single().bundled)
        assertFalse(mgr.removeImage(ContainerImageManager.DEFAULT_IMAGE_ID))

        val extraRoot = tmp.newFolder("alpine-root")
        File(extraRoot, "marker").writeText("ok")
        val custom = InstalledImage(
            id = "alpine-latest",
            reference = "alpine:latest",
            rootfsPath = extraRoot.absolutePath,
            installedAtMs = 2000L,
            bundled = false,
        )
        mgr.saveIndex(idx1.copy(items = idx1.items + custom))
        assertTrue(mgr.setActiveImage("alpine-latest"))
        assertEquals("alpine-latest", mgr.activeImage()?.id)

        assertTrue(mgr.removeImage("alpine-latest"))
        assertFalse(extraRoot.exists())
        assertEquals(ContainerImageManager.DEFAULT_IMAGE_ID, mgr.activeImage()?.id)
    }
}
