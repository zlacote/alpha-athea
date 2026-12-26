package iatheiya.ayana.session

/** A text and the place of the cursor in it. */
data class TypedText(val text: String, val cursor: Int)

/** Where a list item's line has what: `indent`, the marker (`-`, `+`, `*`, `12.`, `3)`), a space, the words. */
private val ITEM = Regex("^([ \\t]*)([-+*]|\\d{1,9}[.)]) (.*)$")

/** The place in [line] of the sign that stands for a dot, or -1 when it opens no such item. */
fun bulletIn(line: String): Int {
    val item = ITEM.matchEntire(line) ?: return -1
    return if (item.groupValues[2].first().isDigit()) -1 else item.groupValues[1].length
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
    val (indent, marker, words) = ITEM.matchEntire(text.substring(lineStart, breakAt))?.destructured ?: return null
    val rest = text.substring(cursor)
    if (words.isBlank()) {
        // Words after the cursor are an item split at its start, not an empty one.
        if (rest.substringBefore('\n').isNotBlank()) return null
        return TypedText(text.substring(0, lineStart) + rest, lineStart)
    }
    val number = marker.dropLast(1).toIntOrNull()
    val next = if (number == null) marker else "${number + 1}${marker.last()}"
    val opening = "$indent$next "
    val below = if (number == null) rest else renumbered(rest, indent, marker.last(), number + 1)
    return TypedText(text.substring(0, cursor) + opening + below, cursor + opening.length)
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
