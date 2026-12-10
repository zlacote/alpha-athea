package iatheiya.ayana.transcript

import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import iatheiya.ayana.session.SearchHit

/** Case-insensitive search over transcript blocks. The UI decides what to do with the hits. */
object TranscriptSearch {

    /** At most this many matches are listed, so a search for one letter in a huge output stays quick. */
    const val MAX_HITS = 5_000

    fun matchingBlockIds(blocks: List<BlockView>, query: String): List<String> =
        hits(blocks, query).map { it.blockId }.distinct()

    /** Every match in order: block by block, and inside a block from its start, never overlapping. */
    fun hits(blocks: List<BlockView>, query: String): List<SearchHit> {
        if (query.isBlank()) return emptyList()
        val needle = query.lowercase()
        val out = ArrayList<SearchHit>()
        for (view in blocks) {
            val haystack = when (val block = view.block) {
                is CommandBlock -> block.text
                is OutputBlock -> block.text
            }.lowercase()
            var from = 0
            var occurrence = 0
            while (out.size < MAX_HITS) {
                val at = haystack.indexOf(needle, from)
                if (at < 0) break
                out.add(SearchHit(view.block.id, occurrence++))
                from = at + needle.length
            }
            if (out.size >= MAX_HITS) break
        }
        return out
    }
}
