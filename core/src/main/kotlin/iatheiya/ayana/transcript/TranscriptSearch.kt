package iatheiya.ayana.transcript

import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import iatheiya.ayana.session.SearchHit

/** Case-insensitive search over transcript blocks. The UI decides what to do with the hits. */
object TranscriptSearch {

    fun matchingBlockIds(blocks: List<BlockView>, query: String): List<String> =
        hits(blocks, query).map { it.blockId }

    /**
     * Every message with a match, in order, once each: the search goes from message to message,
     * and inside one marks all its matches and shows the first.
     */
    fun hits(blocks: List<BlockView>, query: String): List<SearchHit> {
        if (query.isBlank()) return emptyList()
        return blocks.mapNotNull { view ->
            val text = when (val block = view.block) {
                is CommandBlock -> block.text
                is OutputBlock -> block.text
            }
            if (text.contains(query, ignoreCase = true)) SearchHit(view.block.id) else null
        }
    }
}
