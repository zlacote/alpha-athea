package iatheiya.ayana.ui.common

import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.foundation.lazy.LazyItemScope
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.runtime.snapshots.Snapshot
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.Modifier

/**
 * How rows come and go in a list the user changes. One that goes fades away and the rest close up
 * after it; for one that comes the rest first make room, and it fades in there.
 */
fun LazyItemScope.gentleRow(): Modifier = Modifier.animateItem(
    fadeInSpec = tween(ROW_IN_MS, delayMillis = ROW_IN_AFTER_MS),
    placementSpec = tween(ROW_MOVE_MS, easing = FastOutSlowInEasing),
    fadeOutSpec = tween(ROW_OUT_MS),
)

/**
 * Lets a row just added be seen: made, or brought back. In sight, it takes its place and nothing
 * else moves; out of sight, the list glides to it. Never on first showing the list. [ids] are all
 * rows there are, [indexOf] where one of them stands in the list now (-1 when it does not).
 * To be called before the list, which it may tell where to stay.
 */
@Composable
fun ShowAddedRow(state: LazyListState, ids: List<Long>, indexOf: (Long) -> Int) {
    val seen = remember { arrayOfNulls<Set<Long>>(1) }
    val added = remember(ids) {
        val before = seen[0]
        seen[0] = ids.toHashSet()
        ids.lastOrNull { before != null && it !in before }
    }
    remember(ids) {
        // A list at its start stays there: by its own rule it holds on to the row it had first, and
        // one that comes in above that would be out of sight.
        if (added != null) Snapshot.withoutReadObservation {
            if (state.firstVisibleItemIndex == 0) state.requestScrollToItem(0, state.firstVisibleItemScrollOffset)
        }
    }
    LaunchedEffect(ids) {
        val index = indexOf(added ?: return@LaunchedEffect)
        if (index < 0) return@LaunchedEffect
        withFrameNanos {} // laid out with it
        val room = state.layoutInfo
        val row = room.visibleItemsInfo.firstOrNull { it.index == index }
        val clear = row != null && row.offset >= 0 && row.offset + row.size <= room.viewportEndOffset - room.afterContentPadding
        if (!clear) state.animateScrollToItem(index)
    }
}

private const val ROW_IN_MS = 260
private const val ROW_IN_AFTER_MS = 140
private const val ROW_MOVE_MS = 320
private const val ROW_OUT_MS = 200
