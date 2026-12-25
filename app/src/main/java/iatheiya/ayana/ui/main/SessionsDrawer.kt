package iatheiya.ayana.ui.main

import androidx.compose.runtime.setValue
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.snapshotFlow
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.zIndex
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.geometry.Rect
import iatheiya.ayana.ui.liquid.GlassTuning
import iatheiya.ayana.ui.common.ContextMenuLayer
import iatheiya.ayana.ui.common.ContextMenuRequest
import iatheiya.ayana.ui.common.ContextMenuState
import androidx.compose.animation.core.tween
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.statusBars
import androidx.compose.ui.draw.drawBehind
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.WindowInsetsSides
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.only
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.Edit
import androidx.compose.material.icons.filled.PushPin
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material.icons.outlined.StarBorder
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import iatheiya.ayana.R
import iatheiya.ayana.session.SessionView
import iatheiya.ayana.ui.common.AyanaPill
import iatheiya.ayana.ui.common.AyanaPillIcon
import iatheiya.ayana.ui.liquid.LocalLiquidBackdrop
import iatheiya.ayana.ui.liquid.Edge
import iatheiya.ayana.ui.liquid.edgeBlur
import iatheiya.ayana.ui.liquid.edgeDim
import iatheiya.ayana.ui.liquid.liquidBackdrop
import iatheiya.ayana.ui.liquid.rememberLiquidBackdrop
import iatheiya.ayana.ui.theme.Glass
import iatheiya.ayana.ui.theme.Ui

/**
 * Persistent navigation drawer: sessions on top (pinned first),
 * favorites and settings pinned to the bottom.
 */
@Composable
fun SessionsDrawerContent(
    sessions: List<SessionView>,
    currentSessionId: Long?,
    onSelectSession: (Long) -> Unit,
    onRenameSession: (Long) -> Unit,
    onTogglePin: (Long) -> Unit,
    onDeleteSession: (Long) -> Unit,
    /** Null while favorites are off: the pill then shows Settings alone. */
    onOpenFavorites: (() -> Unit)?,
    onSettings: () -> Unit,
    /** Whether the drawer is out at all (opening, open or closing). */
    isOut: () -> Boolean = { true },
    modifier: Modifier = Modifier,
) {
    // Stable sort: pinned first, in the order they were pinned (the newest last); the rest as made.
    val ordered = remember(sessions) {
        sessions.sortedWith(compareBy({ !it.pinned }, { if (it.pinned) it.pinnedAt else 0L }))
    }

    // The bottom pill is glass over the drawer: it bends and blurs the drawer exactly as it shows
    // on screen (its own frosted glass, its shade, the sessions scrolling by). So the drawer, all
    // of it, is recorded into its own backdrop, and the pill lies over it, outside it.
    val drawerBackdrop = rememberLiquidBackdrop(kept = GlassTuning.enabled)
    // A held session's menu is the same glass as every other menu: drawn in the drawer itself, over
    // the drawer as it is seen, not in a grey popup window that cannot see what is under it.
    val sessionMenu = remember { ContextMenuState() }
    // A menu left open goes with the drawer: it is not there again when the drawer comes back.
    LaunchedEffect(sessionMenu) {
        snapshotFlow { isOut() }.collect { out -> if (!out) sessionMenu.dismiss() }
    }

    // Surface (not a bare background) so inner text picks up the proper
    // content color instead of the default dark one.
    val listState = rememberLazyListState()
    // A session just made goes to the end of the list: the list glides down to it, so it is seen
    // however many there are. Only on a new one, never on first showing the list.
    var knownIds by remember { mutableStateOf<Set<Long>?>(null) }
    LaunchedEffect(ordered) {
        val ids = ordered.mapTo(HashSet()) { it.id }
        val before = knownIds
        knownIds = ids
        if (before == null) return@LaunchedEffect
        val added = ordered.indexOfLast { it.id !in before }
        if (added >= 0) listState.animateScrollToItem(added)
    }
    val statusTop = WindowInsets.statusBars.asPaddingValues().calculateTopPadding()
    val navBottom = WindowInsets.safeDrawing.only(WindowInsetsSides.Bottom).asPaddingValues().calculateBottomPadding()
    // The list as it is: what the soft edges blur.
    val listBackdrop = rememberLiquidBackdrop(kept = true)
    val titleBottom = statusTop + DRAWER_TITLE_HEIGHT
    Box(
        modifier
            .fillMaxHeight()
            .fillMaxWidth(Ui.drawerWidthFraction),
    ) {
        Surface(
            color = Color.Black,
            contentColor = MaterialTheme.colorScheme.onSurface,
            modifier = Modifier
                .fillMaxSize()
                // All of the drawer as it is seen, its edges too, for the pill's glass.
                .liquidBackdrop(drawerBackdrop, Color.Black),
        ) {
            Box(Modifier.fillMaxSize()) {
                Box(Modifier.fillMaxSize().liquidBackdrop(listBackdrop, Color.Black)) {
                    // The list runs the whole height, under the title and the pill, which float over
                    // it, so nothing is cut off by a band. At rest the first session sits clear
                    // under the title's soft edge.
                    LazyColumn(
                        state = listState,
                        contentPadding = PaddingValues(
                            top = titleBottom + DRAWER_TITLE_FADE + DRAWER_FIRST_GAP,
                            bottom = navBottom + DRAWER_LIST_BOTTOM,
                        ),
                        modifier = Modifier
                            .fillMaxSize()
                            .windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Start)),
                    ) {
                        // Pinned or unpinned, a session is a new row: it fades out where it was and
                        // fades in where it goes, rather than flying across the list (often out of
                        // sight), while the rest close up and make room.
                        items(ordered, key = { "${it.id}:${it.pinned}" }) { session ->
                            SessionRow(
                                menuState = sessionMenu,
                                session = session,
                                selected = session.id == currentSessionId,
                                onSelect = { onSelectSession(session.id) },
                                onRename = { onRenameSession(session.id) },
                                onTogglePin = { onTogglePin(session.id) },
                                onDelete = { onDeleteSession(session.id) },
                                // A session deleted fades away and the rest close up after it.
                                modifier = Modifier.animateItem(
                                    fadeInSpec = tween(ROW_FADE_MS),
                                    placementSpec = tween(ROW_MOVE_MS, easing = FastOutSlowInEasing),
                                    fadeOutSpec = tween(ROW_FADE_MS),
                                ),
                            )
                        }
                    }
                }
                // Under the title, a black band the list goes under as it is scrolled up, and a
                // short soft edge below it, so a session going there blurs and darkens away instead
                // of being cut. It is fixed: the first session, at rest, sits clear of it.
                Box(
                    Modifier
                        .align(Alignment.TopStart)
                        .padding(top = titleBottom)
                        .fillMaxWidth()
                        .height(DRAWER_TITLE_FADE)
                        .edgeBlur(Edge.Top, listBackdrop, blur = DRAWER_TITLE_BLUR)
                        .edgeDim(Edge.Top, peak = 1f),
                )
                Box(
                    Modifier
                        .align(Alignment.TopStart)
                        .fillMaxWidth()
                        .height(titleBottom)
                        .background(Color.Black),
                )
                // The soft edge at the bottom, under the pill.
                Box(
                    Modifier
                        .align(Alignment.BottomStart)
                        .fillMaxWidth()
                        .height(navBottom + Ui.edgeFadeExtent)
                        .edgeBlur(Edge.Bottom, listBackdrop)
                        .edgeDim(Edge.Bottom),
                )
            }
        }

        // The title, over the top edge.
        Box(
            Modifier
                .align(Alignment.TopStart)
                .statusBarsPadding()
                .windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Start))
                .height(DRAWER_TITLE_HEIGHT)
                .padding(horizontal = 20.dp),
            contentAlignment = Alignment.CenterStart,
        ) {
            Text(
                text = stringResource(R.string.drawer_sessions),
                style = MaterialTheme.typography.titleMedium,
                color = MaterialTheme.colorScheme.onSurface,
            )
        }

        CompositionLocalProvider(LocalLiquidBackdrop provides drawerBackdrop) {
            Box(Modifier.matchParentSize().zIndex(1f)) { ContextMenuLayer(sessionMenu) }
        }

        // The compact pill, as at the top right of the main screen, left-aligned: glass over the
        // drawer, bending and blurring it as it is seen.
        CompositionLocalProvider(LocalLiquidBackdrop provides drawerBackdrop) {
            AyanaPill(
                modifier = Modifier
                    .align(Alignment.BottomStart)
                    .windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Start + WindowInsetsSides.Bottom))
                    .padding(start = 14.dp, bottom = 16.dp),
            ) {
                AyanaPillIcon(
                    icon = Icons.Default.Settings,
                    contentDescription = stringResource(R.string.settings),
                    onClick = onSettings,
                )
                if (onOpenFavorites != null) {
                    AyanaPillIcon(
                        icon = Icons.Outlined.StarBorder,
                        contentDescription = stringResource(R.string.favorites),
                        onClick = onOpenFavorites,
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun SessionRow(
    menuState: ContextMenuState,
    session: SessionView,
    selected: Boolean,
    onSelect: () -> Unit,
    onRename: () -> Unit,
    onTogglePin: () -> Unit,
    onDelete: () -> Unit,
    modifier: Modifier = Modifier,
) {
    // Read here: the menu's items are composed in the drawer's menu layer, not in this row.
    val renameLabel = stringResource(R.string.menu_rename)
    val pinLabel = stringResource(if (session.pinned) R.string.menu_unpin else R.string.menu_pin)
    val deleteLabel = stringResource(R.string.menu_delete)
    var rowBounds by remember { mutableStateOf(Rect.Zero) }

    Box(
        modifier
            .fillMaxWidth()
            .onGloballyPositioned { rowBounds = it.boundsInRoot() }
            // Full-bleed selection, like before — edge to edge, no pill.
            .background(
                if (selected) Glass.SELECTED
                else Color.Transparent
            )
            .combinedClickable(
                onClick = onSelect,
                onLongClick = {
                    menuState.show(
                        ContextMenuRequest(rowBounds) {
                            item(icon = Icons.Default.Edit, text = renameLabel) { onRename() }
                            item(icon = Icons.Default.PushPin, text = pinLabel, crossed = session.pinned) { onTogglePin() }
                            item(icon = Icons.Default.Delete, text = deleteLabel, tinted = true) { onDelete() }
                        },
                    )
                },
            ),
    ) {
        Row(
            Modifier.padding(start = 20.dp, end = 16.dp, top = 12.dp, bottom = 12.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            ProcessDot(running = session.running)
            Text(
                text = session.name,
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier
                    .weight(1f)
                    .padding(horizontal = 10.dp),
            )
            if (session.pinned) {
                Icon(
                    Icons.Default.PushPin,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(15.dp),
                )
                Spacer(Modifier.width(2.dp))
            }
        }
    }
}

/**
 * A session's dot: a hollow ring while it is idle, filled and pulsing with the glow while a command
 * runs, see-through at the bottom of each beat. Between the two it fills in and empties out
 * smoothly rather than switching.
 */
@Composable
private fun ProcessDot(running: Boolean) {
    val color = MaterialTheme.colorScheme.primary
    val pulse = LocalCommandPulse.current
    val fill by animateFloatAsState(
        targetValue = if (running) 1f else 0f,
        animationSpec = tween(DOT_CHANGE_MS, easing = FastOutSlowInEasing),
        label = "dotFill",
    )
    Box(
        Modifier
            .size(9.dp)
            // The beat is read only as it is drawn: it costs no recomposition.
            .drawBehind {
                val ring = DOT_RING.toPx()
                val radius = size.minDimension / 2f
                if (fill < 1f) {
                    drawCircle(
                        color.copy(alpha = Ui.dotAlpha * (1f - fill)),
                        radius = radius - ring / 2f,
                        style = Stroke(width = ring),
                    )
                }
                if (fill > 0f) {
                    val beat = pulse?.value ?: Ui.dotAlpha
                    drawCircle(color.copy(alpha = (fill * beat).coerceIn(0f, 1f)), radius = radius)
                }
            },
    )
}

/** How long a dot takes to fill in as a command starts, or to empty out as it ends. */
private const val DOT_CHANGE_MS = 420

/** The soft edge under the title, between its black band and the first session. */
private val DRAWER_TITLE_FADE = 20.dp
/** Its blur: light, the edge being short. */
private val DRAWER_TITLE_BLUR = 8.dp
/** Room between that edge and the first session at rest. */
private val DRAWER_FIRST_GAP = 0.dp
/** How long a session takes to fade in or out of the list, and the rest to close up. */
private const val ROW_FADE_MS = 220
private const val ROW_MOVE_MS = 260

/** The ring of an idle session's dot. */
private val DOT_RING = 1.5.dp

/** The drawer's title row, over the top soft edge; the list starts under it. */
private val DRAWER_TITLE_HEIGHT = 30.dp

/** Room at the end of the list, so its last row scrolls clear of the pill. */
private val DRAWER_LIST_BOTTOM = 104.dp
