package iatheiya.ayana.screen

import iatheiya.ayana.parse.SgrState
import iatheiya.ayana.text.Rgb

/**
 * How one cell looks, packed into a number so that a whole screen of cells is a few plain arrays:
 * 24 bits of each colour with a bit saying that it is set, then the attributes. A colour not set
 * is the terminal's own, which only the one who draws knows.
 */
@JvmInline
value class CellStyle(val bits: Long) {

    /** The text colour as 0xRRGGBB, or -1 for the terminal's own. */
    val foreground: Int get() = if (bits and FG_SET != 0L) (bits and 0xFFFFFF).toInt() else -1

    /** The colour behind the text as 0xRRGGBB, or -1 for the terminal's own. */
    val background: Int get() = if (bits and BG_SET != 0L) (bits shr BG_SHIFT and 0xFFFFFF).toInt() else -1

    val bold: Boolean get() = bits and BOLD != 0L
    val dim: Boolean get() = bits and DIM != 0L
    val italic: Boolean get() = bits and ITALIC != 0L
    val underline: Boolean get() = bits and UNDERLINE != 0L
    val inverse: Boolean get() = bits and INVERSE != 0L
    val strikethrough: Boolean get() = bits and STRIKETHROUGH != 0L
    val hidden: Boolean get() = bits and HIDDEN != 0L

    /** What erasing with this style leaves: its background and nothing else, as xterm does. */
    val erased: CellStyle get() = CellStyle(bits and ERASED)

    companion object {
        val DEFAULT = CellStyle(0)

        private const val FG_SET = 1L shl 24
        private const val BG_SHIFT = 25
        private const val BG_SET = 1L shl 49
        private const val BOLD = 1L shl 50
        private const val DIM = 1L shl 51
        private const val ITALIC = 1L shl 52
        private const val UNDERLINE = 1L shl 53
        private const val INVERSE = 1L shl 54
        private const val STRIKETHROUGH = 1L shl 55
        private const val HIDDEN = 1L shl 56
        private const val ERASED = (0xFFFFFFL shl BG_SHIFT) or BG_SET

        fun of(sgr: SgrState): CellStyle {
            var bits = 0L
            sgr.foreground?.let { bits = bits or it.rgb() or FG_SET }
            sgr.background?.let { bits = bits or (it.rgb() shl BG_SHIFT) or BG_SET }
            if (sgr.bold) bits = bits or BOLD
            if (sgr.dim) bits = bits or DIM
            if (sgr.italic) bits = bits or ITALIC
            if (sgr.underline) bits = bits or UNDERLINE
            if (sgr.reverse) bits = bits or INVERSE
            if (sgr.strikethrough) bits = bits or STRIKETHROUGH
            if (sgr.hidden) bits = bits or HIDDEN
            return CellStyle(bits)
        }

        private fun Rgb.rgb(): Long = argb and 0xFFFFFF
    }
}
