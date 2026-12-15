package iatheiya.ayana.ui.main

import androidx.compose.runtime.setValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.zIndex
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.geometry.Rect
import iatheiya.ayana.ui.common.ContextMenuLayer
import iatheiya.ayana.ui.common.ContextMenuRequest
import iatheiya.ayana.ui.common.ContextMenuState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.ui.graphics.graphicsLayer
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
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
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
import androidx.compose.ui.graphics.lerp
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.platform.LocalDensity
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
import iatheiya.ayana.ui.liquid.liquidGlass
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
    modifier: Modifier = Modifier,
) {
    // Stable sort: pinned rise to the top, original order preserved otherwise.
    val ordered = remember(sessions) {
        sessions.sortedByDescending { it.pinned }
    }

    // The bottom pill is glass over the drawer: it bends and blurs the drawer exactly as it shows
    // on screen (its own frosted glass, its shade, the sessions scrolling by). So the drawer, all
    // of it, is recorded into its own backdrop, and the pill lies over it, outside it.
    val drawerBackdrop = rememberLiquidBackdrop()
    // A held session's menu is the same glass as every other menu: drawn in the drawer itself, over
    // the drawer as it is seen, not in a grey popup window that cannot see what is under it.
    val sessionMenu = remember { ContextMenuState() }

    // Surface (not a bare background) so inner text picks up the proper
    // content color instead of the default dark one.
    val listScroll = rememberScrollState()
    // The top edge comes in as the list leaves its top, growing down from the edge with the scroll:
    // the first session, where nothing lies above it, is never shaded.
    val edgeIn = with(LocalDensity.current) { TOP_EDGE_IN.toPx() }
    val topReach = { listScroll.value / edgeIn }
    val statusTop = WindowInsets.statusBars.asPaddingValues().calculateTopPadding()
    val navBottom = WindowInsets.safeDrawing.only(WindowInsetsSides.Bottom).asPaddingValues().calculateBottomPadding()
    // The list as it is, its glass under it: what the soft edges blur.
    val listBackdrop = rememberLiquidBackdrop()
    val edgeExtent = Ui.edgeFadeExtent * DRAWER_EDGE_SCALE
    Box(
        modifier
            .fillMaxHeight()
            .fillMaxWidth(Ui.drawerWidthFraction),
    ) {
        Surface(
            color = Color.Transparent,
            contentColor = MaterialTheme.colorScheme.onSurface,
            modifier = Modifier
                .fillMaxSize()
                // All of the drawer as it is seen, its edges too, for the pill's glass.
                .liquidBackdrop(drawerBackdrop),
        ) {
            Box(Modifier.fillMaxSize()) {
                Box(Modifier.fillMaxSize().liquidBackdrop(listBackdrop)) {
                    // The glass and the dark tint over it, in a layer of their own: the list
                    // scrolling over them does not draw them again, and their lens is not run
                    // again each frame of a scroll.
                    Box(
                        Modifier
                            .fillMaxSize()
                            .graphicsLayer()
                            .liquidGlass(LocalLiquidBackdrop.current, RectangleShape, 0.dp, lit = false, strong = true, flat = true)
                            .background(Color.Black.copy(alpha = Ui.drawerDarkenAlpha)),
                    )
                    // The list runs the whole height, under the title and the pill, which float over
                    // it on soft edges, so nothing is cut off by a band.
                    Column(
                        Modifier
                            .fillMaxSize()
                            .windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Start))
                            .verticalScroll(listScroll)
                            .padding(top = statusTop + DRAWER_TITLE_HEIGHT, bottom = navBottom + DRAWER_LIST_BOTTOM),
                    ) {
                        ordered.forEach { session ->
                            SessionRow(
                                menuState = sessionMenu,
                                session = session,
                                selected = session.id == currentSessionId,
                                onSelect = { onSelectSession(session.id) },
                                onRename = { onRenameSession(session.id) },
                                onTogglePin = { onTogglePin(session.id) },
                                onDelete = { onDeleteSession(session.id) },
                            )
                        }
                    }
                }
                // The soft edges, blurring and darkening the list under them; part of the drawer as
                // it is seen, so the pill's glass shows them.
                Box(
                    Modifier
                        .align(Alignment.TopStart)
                        .fillMaxWidth()
                        .height(statusTop + edgeExtent)
                        .edgeBlur(Edge.Top, listBackdrop, topReach)
                        .edgeDim(Edge.Top, topReach),
                )
                Box(
                    Modifier
                        .align(Alignment.BottomStart)
                        .fillMaxWidth()
                        .height(navBottom + edgeExtent)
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
) {
    // Read here: the menu's items are composed in the drawer's menu layer, not in this row.
    val renameLabel = stringResource(R.string.menu_rename)
    val pinLabel = stringResource(if (session.pinned) R.string.menu_unpin else R.string.menu_pin)
    val deleteLabel = stringResource(R.string.menu_delete)
    var rowBounds by remember { mutableStateOf(Rect.Zero) }

    Box(
        Modifier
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

/** A session's dot: hollow while it is idle, filled and breathing with the glow while a command runs. */
@Composable
private fun ProcessDot(running: Boolean) {
    val color = MaterialTheme.colorScheme.primary
    val pulse = LocalCommandPulse.current
    Box(
        Modifier
            .size(9.dp)
            .clip(CircleShape)
            .then(
                when {
                    // The beat is read only as it is drawn: it costs no recomposition. Black at the
                    // bottom of each beat, full colour at its top, in step with the glow above.
                    running && pulse != null -> Modifier.drawBehind {
                        drawRect(lerp(Color.Black, color, pulse.value))
                    }
                    running -> Modifier.background(color.copy(alpha = Ui.dotAlpha))
                    else -> Modifier.border(DOT_RING, color.copy(alpha = Ui.dotAlpha), CircleShape)
                },
            ),
    )
}

/** How far the list scrolls for the top edge to reach all the way down. */
private val TOP_EDGE_IN = 160.dp

/** The drawer's soft edges reach this much further than the main screen's: it is narrow and tall. */
private const val DRAWER_EDGE_SCALE = 2f

/** The ring of an idle session's dot. */
private val DOT_RING = 1.5.dp

/** The drawer's title row, over the top soft edge; the list starts under it. */
private val DRAWER_TITLE_HEIGHT = 52.dp

/** Room at the end of the list, so its last row scrolls clear of the pill. */
private val DRAWER_LIST_BOTTOM = 104.dp
