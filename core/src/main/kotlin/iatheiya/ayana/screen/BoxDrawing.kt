package iatheiya.ayana.screen

/**
 * The line-drawing characters U+2500 to U+257F as lines from the middle of the cell to its edges.
 * A font leaves gaps between them as soon as a cell is not exactly the size of its glyph, so they
 * are drawn as lines instead, and those have to know which way each one goes.
 */
object BoxDrawing {
    const val NONE = 0
    const val LIGHT = 1
    const val HEAVY = 2
    const val DOUBLE = 3

    /** Whether [codePoint] is made of lines to the edges; the three diagonals are not. */
    fun isLines(codePoint: Int): Boolean = codePoint in FIRST..LAST && codePoint !in 0x2571..0x2573

    fun up(codePoint: Int): Int = lines(codePoint) and 3
    fun right(codePoint: Int): Int = lines(codePoint) shr 2 and 3
    fun down(codePoint: Int): Int = lines(codePoint) shr 4 and 3
    fun left(codePoint: Int): Int = lines(codePoint) shr 6 and 3

    /** The corners drawn as an arc. */
    fun isRound(codePoint: Int): Boolean = codePoint in 0x256D..0x2570

    /** Into how many dashes a line is cut; 0 for an unbroken one. */
    fun dashes(codePoint: Int): Int = when (codePoint) {
        in 0x2504..0x2507 -> 3
        in 0x2508..0x250B -> 4
        in 0x254C..0x254F -> 2
        else -> 0
    }

    private fun lines(codePoint: Int): Int = LINES[codePoint - FIRST].toInt()

    private const val FIRST = 0x2500
    private const val LAST = 0x257F

    /** Two hex digits for each character: from the low bits, the weight up, right, down and left. */
    private val LINES: ByteArray = (
        "44881122448811224488112214182428" +
        "509060A00509060A4181428215191625" +
        "261A292A519152616292A1A254945898" +
        "64A468A84585498946864A8A55955999" +
        "566566965AA5699AA9A66AAA44881122" +
        "CC331C343CD070F00D070FC143C31D37" +
        "3FD173F3DC74FCCD47CFDD77FF145041" +
        "05000000400104108002082048218412"
        ).chunked(2) { it.toString().toInt(16).toByte() }.toByteArray()
}
