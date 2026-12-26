package iatheiya.ayana.session

/** How a piece of Markdown is meant to look. */
enum class MarkdownStyle { BOLD, ITALIC, STRUCK, CODE, CODE_BLOCK, HEADING }

/**
 * A piece of Markdown from [start] to [end], its signs included: [opening] of them at its start and
 * [closing] at its end. [mayBeCommand]: the same signs mean something to a shell on such a line, so
 * they are not to be hidden.
 */
data class MarkdownPiece(
    val style: MarkdownStyle,
    val start: Int,
    val end: Int,
    val opening: Int,
    val closing: Int,
    val mayBeCommand: Boolean = false,
)

/** The pieces of [text], and the places of the signs that stand for a dot of a list. */
class Markdown(val pieces: List<MarkdownPiece>, val dots: List<Int>)

fun markdownOf(text: String): Markdown {
    val pieces = ArrayList<MarkdownPiece>()
    val dots = ArrayList<Int>()
    var start = 0
    var fence = -1
    while (start <= text.length) {
        val end = text.indexOf('\n', start).let { if (it < 0) text.length else it }
        val line = text.substring(start, end)
        if (line.trimStart().startsWith(FENCE)) {
            if (fence < 0) {
                fence = start
            } else {
                pieces += MarkdownPiece(MarkdownStyle.CODE_BLOCK, fence, end, 0, 0)
                fence = -1
            }
        } else if (fence < 0) {
            val item = listItemIn(line)
            if (item != null && !item.isNumbered) dots += start + item.indent
            val heading = headingSigns(line)
            if (heading > 0) pieces += MarkdownPiece(MarkdownStyle.HEADING, start, end, heading, 0)
            LineScan(line, start, pieces).scan(maxOf(item?.wordsAt ?: 0, heading), line.length)
        }
        start = end + 1
    }
    // A block not closed yet runs to the end.
    if (fence >= 0) pieces += MarkdownPiece(MarkdownStyle.CODE_BLOCK, fence, text.length, 0, 0)
    return Markdown(pieces, dots)
}

/** How long the opening of a heading is (`## `), or 0 when [line] is none. */
private fun headingSigns(line: String): Int {
    val level = line.indexOfFirst { it != '#' }
    if (level !in 1..6 || line[level] != ' ') return 0
    val words = (level until line.length).firstOrNull { line[it] != ' ' } ?: return 0
    return words
}

private class LineScan(private val line: String, private val offset: Int, private val out: MutableList<MarkdownPiece>) {
    /** `rm *old*`, "echo `date`": a line that begins with a small Latin word may be a command. */
    private val mayBeCommand = line.trimStart().firstOrNull().let { it != null && (it in 'a'..'z' || it in "./$~") }

    fun scan(from: Int, to: Int) {
        var at = from
        while (at < to) {
            val sign = SIGNS.firstOrNull { line.startsWith(it.text, at) }
            val end = if (sign == null) -1 else endOf(sign, at, to)
            if (sign == null || end < 0) {
                // A sign that opens nothing is passed whole: two stars are not then taken for one.
                at += if (sign == null) 1 else line.runAt(at)
                continue
            }
            val length = sign.text.length
            out += MarkdownPiece(sign.style, offset + at, offset + end, length, length, mayBeCommand && length == 1)
            if (sign.style != MarkdownStyle.CODE) scan(at + length, end - length)
            at = end
        }
    }

    /** Where the piece opened by [sign] at [at] ends, or -1. */
    private fun endOf(sign: Sign, at: Int, to: Int): Int {
        val length = sign.text.length
        val inside = at + length
        if (sign.style == MarkdownStyle.CODE) {
            val close = line.indexOf('`', inside)
            return if (close in inside + 1 until to) close + 1 else -1
        }
        if (inside >= to || line[inside].isWhitespace() || line[inside] == sign.text[0] || line[inside] == '/' || !opensAfter(line.getOrNull(at - 1))) return -1
        var close = line.indexOf(sign.text, inside + 1)
        while (close >= 0 && close + length <= to) {
            val run = line.runAt(close)
            if (run == length && !line[close - 1].isWhitespace() && line[close - 1] != '/' && closesBefore(close + length)) return close + length
            close = line.indexOf(sign.text, close + run)
        }
        return -1
    }

    private fun opensAfter(before: Char?) = before == null || !(before.isLetterOrDigit() || before in "_/.")

    /** Not in the middle of a word, a path or a file name; a full stop ends a sentence, though. */
    private fun closesBefore(at: Int): Boolean {
        val after = line.getOrNull(at) ?: return true
        if (after == '.') return line.getOrNull(at + 1)?.isLetterOrDigit() != true
        return !(after.isLetterOrDigit() || after in "_/")
    }
}

/** How many times the sign at [at] is repeated from there. */
private fun String.runAt(at: Int): Int {
    var end = at
    while (end < length && this[end] == this[at]) end++
    return end - at
}

private class Sign(val text: String, val style: MarkdownStyle)

/** The longer first. */
private val SIGNS = listOf(
    Sign("**", MarkdownStyle.BOLD),
    Sign("~~", MarkdownStyle.STRUCK),
    Sign("`", MarkdownStyle.CODE),
    Sign("*", MarkdownStyle.ITALIC),
)

private const val FENCE = "```"
