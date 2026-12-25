package iatheiya.ayana.screen

/** The cursor a program asked for. Whether it should blink is not kept: it never does here. */
enum class CursorShape { BLOCK, UNDERLINE, BAR }

/**
 * One row of a program's screen as it was at one moment. It never changes: a row not drawn on
 * since is the very same object in the next [ScreenSnapshot], so comparing two of them is cheap.
 */
class ScreenRow internal constructor(
    private val codes: IntArray,
    private val styles: LongArray,
    private val marks: Array<String?>?,
) {
    val cols: Int get() = codes.size

    /** The character in the cell, or [TAIL] for the second cell of the wide one before it. */
    fun code(col: Int): Int = codes[col]

    fun style(col: Int): CellStyle = CellStyle(styles[col])

    /** What is drawn over the cell's character (accents and the like); null in nearly every cell. */
    fun marks(col: Int): String? = marks?.get(col)

    /** The row as plain text, without the blanks at its end. */
    val text: String
        get() = buildString(codes.size) {
            for (col in codes.indices) {
                if (codes[col] == TAIL) continue
                appendCodePoint(codes[col])
                marks?.get(col)?.let(::append)
            }
        }.trimEnd(' ')

    companion object {
        const val TAIL = 0
        const val BLANK = 0x20
    }
}

/** What a full-screen program shows now, and where its cursor is. */
class ScreenSnapshot(
    val lines: List<ScreenRow>,
    val cols: Int,
    val cursorRow: Int,
    val cursorCol: Int,
    val cursorVisible: Boolean,
    val cursorShape: CursorShape,
) {
    /** The rows as plain text. */
    val rows: List<String> get() = lines.map { it.text }
}
