package iatheiya.ayana.engine

import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class RootfsInstallerTest {
    @Test
    fun ordinaryFilesNeedNoRecord() {
        assertNull(RootfsInstaller.accessRecord(0x1a4, 0, 0, isDir = false)) // 0644
        assertNull(RootfsInstaller.accessRecord(0x1ed, 0, 0, isDir = true)) // 0755
    }

    @Test
    fun setuidOwnersAndClosedFilesAreNoted() {
        val su = ByteBuffer.wrap(RootfsInstaller.accessRecord(0x9ed, 0, 0, isDir = false)!!).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(listOf(0x41594d44, 7, 0, 0, 0x9ed, 0, 0, 0), List(8) { su.getInt(it * 4) })
        val shadow = ByteBuffer.wrap(RootfsInstaller.accessRecord(0x1a0, 0, 42, isDir = false)!!).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(listOf(0, 42, 0x1a0), List(3) { shadow.getInt(8 + it * 4) })
        val none = ByteBuffer.wrap(RootfsInstaller.accessRecord(0, 0, 0, isDir = false)!!).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(0, none.getInt(16))
    }
}
