package iatheiya.ayana.session

/** A text and the place of the cursor in it. */
data class TypedText(val text: String, val cursor: Int)

/**
 * The opening of a list item in a line: a sign (`-`, `+`, `*`) or a number (`12.`, `3)`) from
 * [indent] to [markerEnd], and where its words begin. A number and a plus open an item with no
 * space after them as well, when a word follows at once (`+milk`, `1.milk`), as people write them;
 * the other signs do not, being the start of an option or of a file mask as often.
 */
class ListItem internal constructor(private val line: String, val indent: Int, val markerEnd: Int, val wordsAt: Int) {
    val isNumbered get() = line[indent].isDigit()
    val marker get() = line.substring(indent, markerEnd)
    val isEmpty get() = line.indices.none { it >= wordsAt && !line[it].isWhitespace() }
}

fun listItemIn(line: String): ListItem? {
    var at = 0
    while (at < line.length && (line[at] == ' ' || line[at] == '\t')) at++
    val indent = at
    val isDigit = { place: Int -> place < line.length && line[place] in '0'..'9' }
    if (isDigit(at)) {
        while (isDigit(at)) at++
        if (at - indent > LONGEST_NUMBER || at >= line.length || (line[at] != '.' && line[at] != ')')) return null
    } else if (at >= line.length || line[at] !in "-+*") {
        return null
    }
    at++
    val after = line.getOrNull(at) ?: return null
    if (after == ' ' || after == NO_BREAK_SPACE) return ListItem(line, indent, at, at + 1)
    val asWritten = after.isLetter() && line[indent] != '-' && line[indent] != '*'
    return if (asWritten) ListItem(line, indent, at, at) else null
}

/**
 * What a list makes of the line break just typed: [text] has it right before [cursor]. After an
 * item with words the next one is begun, numbered on (and those below it too); an item with none
 * ends the list, its line left empty. Null when the break is a plain one.
 */
fun listAfterBreak(text: String, cursor: Int): TypedText? {
    val breakAt = cursor - 1
    if (breakAt < 0 || text.getOrNull(breakAt) != '\n') return null
    val lineStart = text.lastIndexOf('\n', breakAt - 1) + 1
    val line = text.substring(lineStart, breakAt)
    val item = listItemIn(line) ?: return null
    val rest = text.substring(cursor)
    if (item.isEmpty) {
        // Words after the cursor are an item split at its start, not an empty one.
        if (rest.substringBefore('\n').isNotBlank()) return null
        return TypedText(text.substring(0, lineStart) + rest, lineStart)
    }
    val indent = line.substring(0, item.indent)
    val sign = item.marker.last()
    val number = if (item.isNumbered) item.marker.dropLast(1).toInt() else null
    val next = if (number == null) item.marker else "${number + 1}$sign"
    val opening = "$indent$next "
    val below = if (number == null) rest else renumbered(rest, indent, sign, number + 1)
    // The space the item was written without is put in, so it is one for whoever reads it.
    val above = text.substring(0, lineStart) + line.substring(0, item.markerEnd) + " " + line.substring(item.wordsAt) + "\n" + opening
    return TypedText(above + below, above.length)
}

/** [rest] is the end of an item and what follows: the items right below it, numbered from [from], move on by one. */
private fun renumbered(rest: String, indent: String, sign: Char, from: Int): String {
    val lines = rest.split('\n').toMutableList()
    var number = from
    for (at in 1 until lines.size) {
        val old = "$indent$number$sign "
        if (!lines[at].startsWith(old)) break
        number++
        lines[at] = "$indent$number$sign " + lines[at].removePrefix(old)
    }
    return lines.joinToString("\n")
}

private const val LONGEST_NUMBER = 8
private const val NO_BREAK_SPACE = '\u00a0'
