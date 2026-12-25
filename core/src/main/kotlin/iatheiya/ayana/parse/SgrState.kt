package iatheiya.ayana.parse

import iatheiya.ayana.text.Rgb

/**
 * Current SGR (Select Graphic Rendition) attributes.
 *
 * Every consumer of the byte stream must interpret colour codes identically:
 * a 256-colour index resolves to the same RGB wherever it is rendered. So the
 * interpretation lives here once; each projection maps the resulting
 * attributes to its own representation.
 */
class SgrState {

    var foreground: Rgb? = null
        private set
    var background: Rgb? = null
        private set
    var bold: Boolean = false
        private set
    var dim: Boolean = false
        private set
    var italic: Boolean = false
        private set
    var underline: Boolean = false
        private set
    var reverse: Boolean = false
        private set
    var hidden: Boolean = false
        private set
    var strikethrough: Boolean = false
        private set

    /** Returns to the unstyled state. */
    fun reset() {
        foreground = null
        background = null
        bold = false
        dim = false
        italic = false
        underline = false
        reverse = false
        hidden = false
        strikethrough = false
    }

    /** Takes over every attribute of [other], as restoring a saved cursor does. */
    fun copyFrom(other: SgrState) {
        foreground = other.foreground
        background = other.background
        bold = other.bold
        dim = other.dim
        italic = other.italic
        underline = other.underline
        reverse = other.reverse
        hidden = other.hidden
        strikethrough = other.strikethrough
    }

    // The numbers of the sequence being applied, reused: a program redrawing its screen sends one
    // for nearly every word.
    private var codes = IntArray(16)
    private var joined = BooleanArray(16)
    private var count = 0

    /**
     * Applies one SGR sequence body, e.g. `"1;31"` or `"38;5;196"`. An empty
     * body is the SGR shorthand for a full reset (`ESC[m`), and an empty
     * number stands for 0. Numbers joined by colons (`4:3`, `38:2::1:2:3`)
     * belong to the one they start with.
     */
    fun applySgr(parameters: CharSequence) {
        if (!parse(parameters)) return
        var i = 0
        while (i < count) {
            // The colon-joined numbers after this one say how, not what else.
            var end = i + 1
            while (end < count && joined[end]) end++
            when (val code = codes[i]) {
                0 -> reset()
                1 -> bold = true
                2 -> dim = true
                3 -> italic = true
                4 -> underline = end == i + 1 || codes[i + 1] != 0
                7 -> reverse = true
                8 -> hidden = true
                9 -> strikethrough = true
                21, 22 -> {
                    bold = false
                    dim = false
                }
                23 -> italic = false
                24 -> underline = false
                27 -> reverse = false
                28 -> hidden = false
                29 -> strikethrough = false
                39 -> foreground = null
                49 -> background = null
                in 30..37 -> foreground = BASIC[code - 30]
                in 90..97 -> foreground = BRIGHT[code - 90]
                in 40..47 -> background = BASIC[code - 40]
                in 100..107 -> background = BRIGHT[code - 100]
                38, 48, 58 -> end = if (end > i + 1) applyColonColor(i, end) else applyExtendedColor(i)
            }
            i = end
        }
    }

    /**
     * Splits the body into [codes], what is no number as -1. False when it starts with a private
     * mark: then the sequence is not about colours at all (`CSI > 4 ; 2 m` sets key codes).
     */
    private fun parse(parameters: CharSequence): Boolean {
        count = 0
        if (parameters.isNotEmpty() && parameters[0] in '<'..'?') return false
        var value = 0
        var isJoined = false
        for (k in 0..parameters.length) {
            val ch = if (k < parameters.length) parameters[k] else ';'
            when (ch) {
                in '0'..'9' -> if (value >= 0) value = (value * 10 + (ch - '0')).coerceAtMost(MAX_CODE)
                ';', ':' -> {
                    if (count == codes.size) {
                        codes = codes.copyOf(count * 2)
                        joined = joined.copyOf(count * 2)
                    }
                    codes[count] = value
                    joined[count] = isJoined
                    count++
                    value = 0
                    isJoined = ch == ':'
                }
                else -> value = -1
            }
        }
        return true
    }

    /**
     * Handles `38;5;n` and `38;2;r;g;b` (and the 48 background and 58 underline forms, the last
     * only to step over its numbers). Returns the index after the last code consumed.
     */
    private fun applyExtendedColor(i: Int): Int {
        if (i + 2 < count && codes[i + 1] == 5) {
            setColor(codes[i], fromPalette256(codes[i + 2]))
            return i + 3
        }
        if (i + 4 < count && codes[i + 1] == 2) {
            setColor(codes[i], rgb(codes[i + 2], codes[i + 3], codes[i + 4]))
            return i + 5
        }
        return i + 1
    }

    /** The colon forms: `38:5:n`, `38:2:r:g:b`, and `38:2::r:g:b` with a colour space before the red. */
    private fun applyColonColor(i: Int, end: Int): Int {
        if (codes[i + 1] == 5 && end - i >= 3) {
            setColor(codes[i], fromPalette256(codes[i + 2]))
        } else if (codes[i + 1] == 2 && end - i >= 5) {
            val red = if (end - i >= 6) i + 3 else i + 2
            setColor(codes[i], rgb(codes[red], codes[red + 1], codes[red + 2]))
        }
        return end
    }

    private fun setColor(code: Int, color: Rgb) {
        when (code) {
            38 -> foreground = color
            48 -> background = color
        }
    }

    companion object {
        /** Numbers past this mean nothing here; it keeps a very long one from overflowing. */
        private const val MAX_CODE = 99_999

        /** Standard colours 0-7, shared by foreground (30-37) and background (40-47). */
        private val BASIC = arrayOf(
            Rgb(0xFF000000), Rgb(0xFFCC0000), Rgb(0xFF00CC00), Rgb(0xFFCCCC00),
            Rgb(0xFF0000CC), Rgb(0xFFCC00CC), Rgb(0xFF00CCCC), Rgb(0xFFCCCCCC),
        )

        /** Bright foreground colours 8-15 (90-97). */
        private val BRIGHT = arrayOf(
            Rgb(0xFF777777), Rgb(0xFFFF5555), Rgb(0xFF55FF55), Rgb(0xFFFFFF55),
            Rgb(0xFF5555FF), Rgb(0xFFFF55FF), Rgb(0xFF55FFFF), Rgb(0xFFFFFFFF),
        )

        /** xterm's default 0-15 palette, used by the palette lookup below. */
        private val SYSTEM_PALETTE = longArrayOf(
            0xFF000000, 0xFF800000, 0xFF008000, 0xFF808000,
            0xFF000080, 0xFF800080, 0xFF008080, 0xFFC0C0C0,
            0xFF808080, 0xFFFF0000, 0xFF00FF00, 0xFFFFFF00,
            0xFF0000FF, 0xFFFF00FF, 0xFF00FFFF, 0xFFFFFFFF,
        )

        /** xterm's six intensity levels for the 6x6x6 colour cube. */
        private val CUBE = intArrayOf(0, 95, 135, 175, 215, 255)

        /**
         * Resolves an xterm-256 palette index: 0-15 system colours, 16-231 the
         * 6x6x6 cube, 232-255 the greyscale ramp.
         */
        fun fromPalette256(n: Int): Rgb {
            val index = n.coerceIn(0, 255)
            return when {
                index < 16 -> Rgb(SYSTEM_PALETTE[index])
                index < 232 -> {
                    val cube = index - 16
                    rgb(CUBE[cube / 36], CUBE[(cube % 36) / 6], CUBE[cube % 6])
                }
                else -> {
                    val gray = (index - 232) * 10 + 8
                    rgb(gray, gray, gray)
                }
            }
        }

        private fun rgb(r: Int, g: Int, b: Int): Rgb =
            Rgb(
                0xFF000000L or
                    (r.coerceIn(0, 255).toLong() shl 16) or
                    (g.coerceIn(0, 255).toLong() shl 8) or
                    b.coerceIn(0, 255).toLong(),
            )
    }
}
