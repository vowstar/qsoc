// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "tui/qtuicompositor.h"

#include "common/qsocsvg.h"
#include "tui/qsoctablechart.h"
#include "tui/qtuigraphics.h"
#include "tui/qtuiimagepreviewblock.h"

#include <utility>

#include "tui/qsocmarkdownrenderer.h"

#include "tui/qtuiassistanttextblock.h"
#include "tui/qtuicodeblock.h"
#include "tui/qtuitoolblock.h"
#include "tui/qtuiuserblock.h"
#include "tui/qtuiwidget.h"

#include <cstdio>
#include <utility>

#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

QTuiCompositor::QTuiCompositor(QObject *parent)
    : QObject(parent)
    , timer(new QTimer(this))
{
    connect(timer, &QTimer::timeout, this, &QTuiCompositor::onTimer);
}

QTuiCompositor::~QTuiCompositor()
{
    if (active) {
        stop();
    }
}

void QTuiCompositor::setFocusOwner(FocusOwner owner)
{
    focusOwner_ = owner;
}

void QTuiCompositor::start(int intervalMs)
{
    if (active) {
        return;
    }
    active           = true;
    graphicsRevision = QTuiGraphics::revision();
    enterAltScreen();
    scrollView.resetGraphicsState();

    int termW = getTerminalWidth();
    int termH = getTerminalHeight();
    screen.resize(termW, termH);
    recalculateLayout();

    timer->start(intervalMs);
    render();
}

void QTuiCompositor::stop()
{
    if (!active) {
        return;
    }
    timer->stop();
    active = false;

    /* Free any bitmap caches that the live graphics layer asked the
     * terminal to hold. Sent before exiting the alt screen so the
     * destroy escapes execute while the terminal still considers
     * qsoc the foreground app. */
    const QString graphicsDestroy = scrollView.collectGraphicsDestroy();
    if (!graphicsDestroy.isEmpty()) {
        fputs(graphicsDestroy.toUtf8().constData(), stdout);
        fflush(stdout);
    }

    /* Fold every image preview before the cooked-mode dump runs.
     * Otherwise toAnsi would emit a kitty placement followed by
     * the reserved blank cell rectangle, doubling the vertical
     * footprint and leaving a large visually empty gap below each
     * image in the user's scrollback. */
    scrollView.foldAllImagePreviews();

    exitAltScreen();

    /* Block-aware ANSI dump preserves headings, code blocks, tool
     * boxes, diff colors, and OSC 8 hyperlinks in the user's normal
     * scrollback after the alt screen unwinds. Falling back to plain
     * text would erase every styling cue the agent produced. */
    const int     dumpWidth = qMax(20, getTerminalWidth());
    const QString content   = scrollView.toAnsi(dumpWidth);
    if (!content.isEmpty()) {
        fputs(content.toUtf8().constData(), stdout);
        if (!content.endsWith('\n')) {
            fputs("\n", stdout);
        }
        fflush(stdout);
    }

    scrollView.clear();
}

bool QTuiCompositor::isActive() const
{
    return active;
}

void QTuiCompositor::pause()
{
    if (!active) {
        return;
    }
    timer->stop();
    exitAltScreen();
}

void QTuiCompositor::resume()
{
    if (!active) {
        return;
    }
    enterAltScreen();
    scrollView.resetGraphicsState();
    int termW = getTerminalWidth();
    int termH = getTerminalHeight();
    screen.resize(termW, termH);
    screen.invalidate();
    recalculateLayout();
    timer->start();
    render();
}

void QTuiCompositor::setTitle(const QString &title)
{
    this->title = title;
}

void QTuiCompositor::printContent(const QString &content, QTuiScrollView::LineStyle style)
{
    /* Anything routed through printContent counts as non-streaming
     * output; seal both assistant and reasoning streams first so the
     * next streaming chunk starts after this content rather than
     * back-filling onto the wrong block. Sealing also clears the
     * code-block cursors and pending line buffers, and folds older
     * reasoning groups by virtue of resetting the run-group id. */
    sealStream(StreamMode::Assistant);
    sealStream(StreamMode::Reasoning);
    /* Old reasoning monologue (across all groups) collapses since the
     * user is clearly past it. */
    foldReasoningHistory();
    scrollView.appendPartial(content, style);
}

void QTuiCompositor::foldReasoningHistory()
{
    for (const auto &group : reasoningHistory) {
        for (auto *block : group.blocks) {
            block->setFolded(true);
        }
    }
    reasoningHistory.clear();
}

void QTuiCompositor::appendAssistantChunk(const QString &chunk)
{
    feedSplitChunk(chunk, StreamMode::Assistant);
}

void QTuiCompositor::appendReasoningChunk(const QString &chunk)
{
    feedSplitChunk(chunk, StreamMode::Reasoning);
}

void QTuiCompositor::finishStream()
{
    for (const auto &block : std::as_const(toolBlocks)) {
        if (block)
            block->finish(QTuiToolBlock::Status::Uncertain, {});
    }
    toolBlocks.clear();
    if (activeTool)
        activeTool->finish(QTuiToolBlock::Status::Uncertain, {});
    activeTool = nullptr;

    sealStream(StreamMode::Assistant);
    sealStream(StreamMode::Reasoning);
}

void QTuiCompositor::feedSplitChunk(const QString &chunk, StreamMode mode)
{
    if (chunk.isEmpty()) {
        return;
    }

    QString                 &pending   = (mode == StreamMode::Assistant) ? pendingAssistantLine
                                                                         : pendingReasoningLine;
    QString                 &committed = (mode == StreamMode::Assistant) ? committedAssistantSource
                                                                         : committedReasoningSource;
    QTuiAssistantTextBlock *&activeText = (mode == StreamMode::Assistant) ? activeAssistant
                                                                          : activeReasoning;
    QTuiCodeBlock          *&activeCode = (mode == StreamMode::Assistant) ? activeAssistantCode
                                                                          : activeReasoningCode;
    int       &currentGroup             = (mode == StreamMode::Assistant) ? currentAssistantGroupId
                                                                          : currentReasoningGroupId;
    const bool forceDim                 = (mode == StreamMode::Reasoning);

    /* Something else landed on top of our last block. Seal it so the line
     * it already shows stays there instead of being shown again below. */
    if ((activeText != nullptr || activeCode != nullptr) && scrollView.lastBlock() != activeText
        && scrollView.lastBlock() != activeCode) {
        sealStream(mode);
    }

    auto ensureRunGroup = [&]() {
        if (currentGroup != 0) {
            return;
        }
        ++nextGroupId;
        currentGroup = nextGroupId;
        if (mode == StreamMode::Reasoning) {
            /* Starting a new reasoning run collapses every prior
             * reasoning group so only the freshest monologue stays
             * expanded in the scrollback. */
            foldReasoningHistory();
            reasoningHistory.push_back({.groupId = currentGroup, .blocks = {}});
        }
    };

    auto trackReasoningBlock = [&](QTuiBlock *block) {
        if (mode != StreamMode::Reasoning) {
            return;
        }
        if (reasoningHistory.empty() || reasoningHistory.back().groupId != currentGroup) {
            return;
        }
        reasoningHistory.back().blocks.push_back(block);
    };

    pending.append(chunk);

    while (true) {
        const int idx = pending.indexOf(QLatin1Char('\n'));
        if (idx < 0) {
            break;
        }
        const QString line       = pending.left(idx);
        pending                  = pending.mid(idx + 1);
        const QString lineWithNl = line + QLatin1Char('\n');

        const QString trimmed = line.trimmed();
        const bool    isFence = trimmed.startsWith(QStringLiteral("```"))
                                && (activeCode != nullptr
                                    || !QSocMarkdownRenderer::protectsCodeFence(
                                        committed + lineWithNl, committed.size()));

        if (isFence) {
            if (activeCode == nullptr) {
                /* Opening fence: language tag is the rest of the
                 * fence line; lower-cased so the highlighter and the
                 * markdown round-trip both see a normalised id.
                 * Strip any provisional pending-display from the text
                 * block by reverting its markdown to committed prose. */
                const QString lang = trimmed.mid(3).trimmed().toLower();
                if (activeText != nullptr) {
                    activeText->setMarkdown(committed);
                    if (!forceDim)
                        appendTableCharts(committed);
                }
                activeText = nullptr;
                committed.clear();
                ensureRunGroup();
                auto block
                    = std::make_unique<QTuiCodeBlock>(lang, QString(), forceDim, currentGroup);
                activeCode = block.get();
                trackReasoningBlock(activeCode);
                scrollView.appendBlock(std::move(block));
            } else {
                /* Closing fence: code body is finalised; the next
                 * prose line will create a fresh assistant text block
                 * in the same run group. */
                closeCodeFence(activeCode, trimmed, forceDim);
                activeCode = nullptr;
            }
            continue;
        }

        if (activeCode != nullptr) {
            activeCode->appendBody(lineWithNl);
            continue;
        }

        ensureRunGroup();
        if (activeText == nullptr) {
            auto block = std::make_unique<QTuiAssistantTextBlock>();
            if (forceDim) {
                block->setDimAll(true);
            }
            activeText = block.get();
            trackReasoningBlock(activeText);
            scrollView.appendBlock(std::move(block));
        }
        committed.append(lineWithNl);
        activeText->setMarkdown(committed);
    }

    /* Provisionally show the pending trailing line so streaming text
     * appears live, even when chunks lack newlines. The next chunk
     * either commits this line (newline arrives) or keeps extending
     * it. The text block's setMarkdown is idempotent — subsequent
     * chunks rewrite the source rather than accumulate. */
    if (activeText != nullptr && !pending.isEmpty()) {
        activeText->setMarkdown(committed + pending);
    } else if (activeText == nullptr && activeCode == nullptr && !pending.isEmpty()) {
        /* No active block yet but a partial line is being typed (e.g.,
         * a pure prose chunk without trailing \n). Open a fresh text
         * block so the user sees the partial line. */
        ensureRunGroup();
        auto block = std::make_unique<QTuiAssistantTextBlock>();
        if (forceDim) {
            block->setDimAll(true);
        }
        activeText = block.get();
        trackReasoningBlock(activeText);
        scrollView.appendBlock(std::move(block));
        activeText->setMarkdown(pending);
    }
}

bool QTuiCompositor::drawsFigures() const
{
    return active && QTuiGraphics::protocol() != QTuiGraphics::Protocol::None;
}

void QTuiCompositor::appendSvgFigure(
    const QString &label, const QByteArray &source, QTuiCodeBlock *sourceBlock)
{
    if (sourceBlock != nullptr && !drawsFigures())
        return;
    auto block = std::make_unique<QTuiImagePreviewBlock>(
        label, QString::fromLatin1(QSocSvg::mimeType()), 0, 0, QByteArray());
    auto *figure = block.get();
    figure->setFullPreview(true);
    scrollView.appendBlock(std::move(block));
    if (!drawsFigures()) {
        figure->setFolded(true);
        return;
    }
    figure->drawSvg(source, [this, sourceBlock](bool drawn) {
        if (drawn && sourceBlock != nullptr && scrollView.contains(sourceBlock))
            sourceBlock->setFolded(true);
        invalidate();
    });
}

void QTuiCompositor::closeCodeFence(QTuiCodeBlock *code, const QString &fence, bool dim)
{
    if (fence != QStringLiteral("```"))
        return;
    code->setClosed();
    if (code->isSvg() && !dim)
        appendSvgFigure(QStringLiteral("svg"), code->source().toUtf8(), code);
}

bool QTuiCompositor::drawsTableCharts()
{
    const auto protocol = QTuiGraphics::protocol();
    return protocol != QTuiGraphics::Protocol::None && protocol != QTuiGraphics::Protocol::Cells
           && !qEnvironmentVariableIsSet("QSOC_NO_TABLE_CHARTS");
}

void QTuiCompositor::appendTableCharts(const QString &markdown)
{
    if (!active || !drawsTableCharts())
        return;
    for (const QByteArray &chart : QSocTableChart::charts(markdown))
        appendSvgFigure(QStringLiteral("table chart"), chart);
}

void QTuiCompositor::sealStream(StreamMode mode)
{
    QString                 &pending   = (mode == StreamMode::Assistant) ? pendingAssistantLine
                                                                         : pendingReasoningLine;
    QString                 &committed = (mode == StreamMode::Assistant) ? committedAssistantSource
                                                                         : committedReasoningSource;
    QTuiAssistantTextBlock *&activeText = (mode == StreamMode::Assistant) ? activeAssistant
                                                                          : activeReasoning;
    QTuiCodeBlock          *&activeCode = (mode == StreamMode::Assistant) ? activeAssistantCode
                                                                          : activeReasoningCode;
    int &currentGroup                   = (mode == StreamMode::Assistant) ? currentAssistantGroupId
                                                                          : currentReasoningGroupId;

    /* Promote any incomplete trailing line into a final commit so the
     * sealed block reflects everything the user saw. The receiving
     * consumer is forgiving about a missing final \n. */
    if (!pending.isEmpty()) {
        if (activeCode != nullptr) {
            /* Closing fence with no trailing newline (the LLM ended its
             * message on the fence line) must close the block, not land
             * inside the code body and double up at toMarkdown time. */
            if (pending.trimmed().startsWith(QStringLiteral("```"))) {
                closeCodeFence(activeCode, pending.trimmed(), mode == StreamMode::Reasoning);
                activeCode = nullptr;
            } else {
                activeCode->appendBody(pending);
            }
        } else if (activeText != nullptr) {
            committed.append(pending);
            activeText->setMarkdown(committed);
        }
        pending.clear();
    }
    if (activeText != nullptr && mode == StreamMode::Assistant)
        appendTableCharts(committed);
    committed.clear();
    activeText   = nullptr;
    activeCode   = nullptr;
    currentGroup = 0;
}

void QTuiCompositor::beginToolUse(
    const QString &toolName, const QString &detail, const QString &callId)
{
    sealStream(StreamMode::Assistant);
    sealStream(StreamMode::Reasoning);
    if (!callId.isEmpty() && toolBlocks.value(callId))
        toolBlocks.value(callId)->finish(QTuiToolBlock::Status::Uncertain, {});
    auto block = std::make_unique<QTuiToolBlock>(toolName, detail);
    activeTool = block.get();
    if (!callId.isEmpty())
        toolBlocks.insert(callId, activeTool);
    scrollView.appendBlock(std::move(block));
}

void QTuiCompositor::appendToolUseBody(const QString &chunk, const QString &callId)
{
    auto block = callId.isEmpty() ? activeTool : toolBlocks.value(callId);
    if (block)
        block->appendBody(chunk);
}

void QTuiCompositor::replaceToolUseBody(const QString &text, const QString &callId)
{
    auto block = callId.isEmpty() ? activeTool : toolBlocks.value(callId);
    if (block)
        block->setBody(text);
}

void QTuiCompositor::finishToolUse(
    QTuiToolBlock::Status status, const QString &summary, const QString &callId)
{
    auto block = callId.isEmpty() ? activeTool : toolBlocks.take(callId);
    if (block)
        block->finish(status, summary);
    if (activeTool == block)
        activeTool = nullptr;
}

void QTuiCompositor::appendUserMessage(const QString &text)
{
    /* New user input ends every active streaming context; the next
     * agent chunk lands below the user's message in a fresh run group. */
    sealStream(StreamMode::Assistant);
    sealStream(StreamMode::Reasoning);
    activeTool = nullptr;
    scrollView.appendBlock(std::make_unique<QTuiUserBlock>(text));
}

void QTuiCompositor::clearTranscript(bool keepViewport)
{
    sealStream(StreamMode::Assistant);
    sealStream(StreamMode::Reasoning);
    reasoningHistory.clear();
    toolBlocks.clear();
    activeTool = nullptr;
    /* Bitmaps live in the terminal, not in the cells this clears. */
    const QString graphicsDestroy = scrollView.collectGraphicsDestroy();
    if (active && !graphicsDestroy.isEmpty()) {
        fputs(graphicsDestroy.toUtf8().constData(), stdout);
        fflush(stdout);
    }
    scrollView.clear(keepViewport);
}

void QTuiCompositor::swapTranscript(QTuiScrollView &other)
{
    sealStream(StreamMode::Assistant);
    sealStream(StreamMode::Reasoning);
    reasoningHistory.clear();
    toolBlocks.clear();
    activeTool = nullptr;
    if (active) {
        const QString graphicsDestroy = scrollView.collectGraphicsDestroy();
        if (!graphicsDestroy.isEmpty()) {
            fputs(graphicsDestroy.toUtf8().constData(), stdout);
            fflush(stdout);
        }
    }
    std::swap(scrollView, other);
    other.resetGraphicsState();
    scrollView.resetGraphicsState();
    screen.invalidate();
}

void QTuiCompositor::focusBlockAtScreenRow(int screenRow)
{
    const int idx = scrollView.blockAtScreenRow(screenRow);
    if (idx < 0) {
        scrollView.setFocusedBlockIdx(-1);
    } else if (idx == scrollView.focusedBlockIdx()) {
        /* Re-clicking the focused block toggles its fold. Lets users
         * collapse and re-expand a thinking / tool / table block with
         * the same gesture used to focus it. */
        scrollView.toggleFocusedFold(scrollView.mapScreenToBlock(screenRow).rowInBlock == 0);
    } else {
        scrollView.setFocusedBlockIdx(idx);
    }
    screen.invalidate();
    render();
}

void QTuiCompositor::clearBlockFocus()
{
    scrollView.setFocusedBlockIdx(-1);
    screen.invalidate();
    render();
}

bool QTuiCompositor::copyFocusedBlock()
{
    /* Markdown form is the right copy default: it round-trips through
     * the next agent turn intact, so users can paste a block back as
     * input without losing structure. */
    const QString payload = scrollView.copyFocusedAsMarkdown();
    if (payload.isEmpty()) {
        return false;
    }
    /* OSC 52 clipboard write. tmux gates this behind
     * `set-clipboard on`; modern terminals (iTerm2, Alacritty, Kitty,
     * WezTerm, foot) accept it without configuration. */
    const QByteArray base64 = payload.toUtf8().toBase64();
    const QByteArray osc    = QByteArray("\x1b]52;c;") + base64 + QByteArray("\x1b\\");
    fwrite(osc.constData(), 1, osc.size(), stdout);
    fflush(stdout);
    return true;
}

void QTuiCompositor::dismissTopBanner()
{
    if (topBannerWidget.isHidden()) {
        return;
    }
    topBannerWidget.setHidden(true);
    screen.invalidate();
}

void QTuiCompositor::flushContent()
{
    /* Force partial line to become complete line */
    scrollView.appendPartial("\n", QTuiScrollView::Normal);
}

void QTuiCompositor::onTimer()
{
    QTuiGraphics::refreshTerminal();
    if (graphicsRevision != QTuiGraphics::revision()) {
        const QString destroy = scrollView.collectGraphicsDestroy();
        if (!destroy.isEmpty()) {
            fputs(destroy.toUtf8().constData(), stdout);
            fflush(stdout);
        }
        graphicsRevision = QTuiGraphics::revision();
        scrollView.resetGraphicsState();
        screen.invalidate();
    }
    /* Check terminal resize */
    int termW = getTerminalWidth();
    int termH = getTerminalHeight();
    if (termW != screen.width() || termH != screen.height()) {
        screen.resize(termW, termH);
        screen.invalidate();
        recalculateLayout();
    }

    /* Tick animations */
    todoWidget.tick();
    statusBarWidget.tick();
    topBannerWidget.tick();
    taskOverlayWidget.tick();
    emit tick();

    render();
}

void QTuiCompositor::resetExecution()
{
    statusBarWidget.stopTimers();
    statusBarWidget.setStatus("Ready");
    queueWidget.clearAll();
    scrollView.scrollToBottom();
    render();
}

void QTuiCompositor::invalidate()
{
    screen.invalidate();
}

void QTuiCompositor::scrollContentUp(int lines)
{
    scrollView.scrollUp(lines);
}

void QTuiCompositor::scrollContentDown(int lines)
{
    scrollView.scrollDown(lines);
}

void QTuiCompositor::render(int menuRows)
{
    if (!active) {
        return;
    }

    screen.clear();
    recalculateLayout();
    layout.contentHeight = qMax(1, layout.contentHeight - menuRows);

    renderTitle();
    renderTopBanner();
    renderContent();
    renderTodo();
    renderQueued();
    renderCompletionPopup();
    renderStatusBar();
    const bool confirming = taskOverlayWidget.mode() == QTuiTaskOverlay::Mode::ConfirmInterrupt;
    if (!confirming) {
        renderSeparator();
        renderInput();
    }
    renderTaskOverlay();

    /* Overlay selection highlight after all widgets so selected cells
     * invert regardless of which widget owns them. */
    if (selection.active) {
        applySelectionHighlight();
    }

    const QString graphicsClear = scrollView.prepareGraphicsLayer(screen);
    fputs(graphicsClear.toUtf8().constData(), stdout);
    QString ansi = screen.toAnsi();
    fputs(ansi.toUtf8().constData(), stdout);

    /* Graphics overlay: each visible block that owns a graphics
     * payload (image preview, future plot widgets) emits its raw
     * escape sequence directly to stdout on top of the cell grid.
     * The cell grid has already reserved blank cells for the image
     * area, so the image lands in the right place without clobbering
     * any text. Empty for blocks that do not need overlays. */
    const QString graphicsOverlay = scrollView.collectGraphicsLayer(screen.writtenRows());
    if (!graphicsOverlay.isEmpty()) {
        fputs(graphicsOverlay.toUtf8().constData(), stdout);
    }

    if (confirming) {
        fputs("\033[?25l", stdout);
        fflush(stdout);
        return;
    }

    /* Park real cursor at input line for IME support.
     * Terminal emulators render IME preedit at the physical cursor.
     * Disable auto-wrap to prevent IME preedit from causing line wrap.
     * Clamp the column to the screen width so a long pasted/typed
     * line does not push the cursor past the right edge — when the
     * cursor sits past the boundary, terminals clamp to the last
     * column and any subsequent typed character lingers there,
     * producing the column-of-stray-glyphs artifact during streams. */
    int cursorCol = qBound(1, inputWidget.cursorColumn() + 1, screen.width());
    int cursorRow = qBound(1, layout.inputRow + inputWidget.cursorLine() + 1, screen.height());
    fprintf(stdout, "\033[?7l\033[%d;%dH\033[?25h", cursorRow, cursorCol);

    fflush(stdout);
}

void QTuiCompositor::enterAltScreen()
{
    /* Hide cursor + enter alt screen + clear + disable auto-wrap.
     * Mouse: ?1000h (button press/release/wheel) + ?1002h (drag motion)
     * + ?1006h (SGR encoding). Enables in-app click-drag text selection
     * with auto-copy to clipboard via OSC 52. */
    fputs(
        "\033[?25l\033[?1049h\033[2J\033[H"
        "\033[?7l"
        "\033[?1000h\033[?1002h\033[?1006h",
        stdout);
    fflush(stdout);
}

void QTuiCompositor::exitAltScreen()
{
    /* Disable mouse + re-enable auto-wrap + exit alt screen + show cursor */
    fputs(
        "\033[?1006l\033[?1002l\033[?1000l"
        "\033[?7h"
        "\033[?1049l\033[?25h",
        stdout);
    fflush(stdout);
}

int QTuiCompositor::getTerminalWidth() const
{
#ifdef Q_OS_WIN
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
        return csbi.srWindow.Right - csbi.srWindow.Left + 1;
    }
    return 80;
#else
    struct winsize winsz = {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &winsz) == 0 && winsz.ws_col > 0) {
        return winsz.ws_col;
    }
    return 80;
#endif
}

int QTuiCompositor::getTerminalHeight() const
{
#ifdef Q_OS_WIN
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
        return csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    }
    return 24;
#else
    struct winsize winsz = {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &winsz) == 0 && winsz.ws_row > 0) {
        return winsz.ws_row;
    }
    return 24;
#endif
}

void QTuiCompositor::recalculateLayout()
{
    int totalH = screen.height();
    int totalW = screen.width();

    /* Dynamic input height: grows with multi-line content, capped at 1/3 of
     * screen. Tell the input widget the current width first so soft-wrap
     * can be reflected in the visual row count. */
    inputWidget.setTerminalWidth(totalW);
    const bool confirming = taskOverlayWidget.mode() == QTuiTaskOverlay::Mode::ConfirmInterrupt;
    inputWidget.setMaxVisibleLines(confirming ? 1 : totalH / 3);
    const int inputH    = inputWidget.lineCount();
    layout.inputRow     = totalH - inputH;
    layout.separatorRow = layout.inputRow - 1;
    layout.statusRow    = layout.separatorRow - statusBarWidget.lineCount();

    /* Completion popup: appears just above the status bar when visible */
    popupWidget.setMaxHeight(layout.statusRow);
    int popupLines    = popupWidget.lineCount();
    layout.popupStart = layout.statusRow - popupLines;

    int queueLines    = queueWidget.lineCount();
    layout.queueStart = layout.popupStart - queueLines;

    int todoLines    = todoWidget.lineCount();
    layout.todoStart = layout.queueStart - todoLines;

    /* Top banner sits between title and content; its height depends
     * on terminal width (responsive layout) and visibility. */
    layout.titleRow     = 0;
    layout.topBannerRow = 1;
    topBannerWidget.setTerminalWidth(totalW);
    layout.topBannerH = topBannerWidget.lineCount();

    layout.contentStart  = layout.topBannerRow + layout.topBannerH;
    layout.contentHeight = layout.todoStart - layout.contentStart;

    layout.activityHeight = taskOverlayWidget.previewHeight(totalW, layout.contentHeight);
    layout.activityStart  = layout.todoStart - layout.activityHeight;
    layout.contentHeight  = qMax(1, layout.contentHeight - layout.activityHeight);
}

void QTuiCompositor::renderTitle()
{
    int width = screen.width();

    /* Fill title bar with inverted style */
    for (int col = 0; col < width; col++) {
        screen.putChar(col, 0, ' ', true, false, true);
    }

    /* Title text */
    QString titleText = " " + title;
    screen.putString(0, 0, QTuiText::truncate(titleText, width), true, false, true);
}

void QTuiCompositor::renderTopBanner()
{
    if (layout.topBannerH <= 0) {
        return;
    }
    topBannerWidget.render(screen, layout.topBannerRow, screen.width());
}

void QTuiCompositor::renderContent()
{
    scrollView.render(screen, layout.contentStart, layout.contentHeight, screen.width());
}

void QTuiCompositor::renderTodo()
{
    if (todoWidget.lineCount() == 0) {
        return;
    }
    todoWidget.render(screen, layout.todoStart, screen.width());
}

void QTuiCompositor::renderQueued()
{
    if (queueWidget.lineCount() == 0) {
        return;
    }
    queueWidget.render(screen, layout.queueStart, screen.width());
}

void QTuiCompositor::renderCompletionPopup()
{
    if (popupWidget.lineCount() == 0) {
        return;
    }
    popupWidget.render(screen, layout.popupStart, screen.width());
}

void QTuiCompositor::renderTaskOverlay()
{
    if (taskOverlayWidget.mode() == QTuiTaskOverlay::Mode::ConfirmInterrupt) {
        taskOverlayWidget.setMaxHeight(screen.height());
        taskOverlayWidget.render(screen, layout.separatorRow, screen.width());
        return;
    }
    if (taskOverlayWidget.mode() == QTuiTaskOverlay::Mode::Hidden) {
        taskOverlayWidget
            .renderPreview(screen, layout.activityStart, screen.width(), layout.activityHeight);
        return;
    }
    taskOverlayWidget.setTerminalWidth(screen.width());
    taskOverlayWidget.setMaxHeight(qMax(0, layout.contentHeight));
    if (!taskOverlayWidget.lineCount()) {
        const int row = qMax(0, layout.separatorRow);
        screen.putString(
            0,
            row,
            QTuiText::truncate(
                QStringLiteral("Esc back | Expand terminal to view tasks"), screen.width()),
            true);
        return;
    }
    taskOverlayWidget.render(screen, layout.contentStart, screen.width());
}

void QTuiCompositor::renderStatusBar()
{
    statusBarWidget.render(screen, layout.statusRow, screen.width());
}

void QTuiCompositor::renderSeparator()
{
    screen.hline(layout.separatorRow, '-');
}

void QTuiCompositor::renderInput()
{
    inputWidget.setCompletionPreview(popupWidget.preview());
    inputWidget.render(screen, layout.inputRow, screen.width());
}

/* ── Mouse selection ─────────────────────────────────────────────────── */

void QTuiCompositor::selectionStart(int col, int row)
{
    selection.anchorCol = col;
    selection.anchorRow = row;
    selection.focusCol  = col;
    selection.focusRow  = row;
    selection.active    = true;
    /* Immediate feedback — invert the anchor cell. */
    invalidate();
}

void QTuiCompositor::selectionUpdate(int col, int row)
{
    if (!selection.active) {
        return;
    }
    selection.focusCol = col;
    selection.focusRow = row;
    invalidate();
}

void QTuiCompositor::selectionFinish(int col, int row)
{
    if (!selection.active) {
        return;
    }
    selection.focusCol = col;
    selection.focusRow = row;
    /* No drag happened (release at the same cell as press): treat as
     * a block-focus tap. Otherwise carry on with the text-range copy. */
    const bool noDrag
        = (selection.anchorCol == selection.focusCol && selection.anchorRow == selection.focusRow);
    if (noDrag) {
        focusBlockAtScreenRow(row);
    } else {
        copySelectionToClipboard();
    }
    selection.active = false;
    invalidate();
}

void QTuiCompositor::applySelectionHighlight()
{
    /* Normalise so start <= end in reading order (top-left to bottom-right). */
    int startRow = selection.anchorRow;
    int startCol = selection.anchorCol;
    int endRow   = selection.focusRow;
    int endCol   = selection.focusCol;
    if (startRow > endRow || (startRow == endRow && startCol > endCol)) {
        std::swap(startRow, endRow);
        std::swap(startCol, endCol);
    }

    for (int row = startRow; row <= endRow && row < screen.height(); row++) {
        int colBegin = (row == startRow) ? startCol : 0;
        int colEnd   = (row == endRow) ? endCol : screen.width() - 1;
        for (int col = colBegin; col <= colEnd && col < screen.width(); col++) {
            QTuiCell &cell = screen.at(col, row);
            /* Decorative cells (gutters, banners, frame borders, the
             * scrollbar track / thumb) are excluded from the visible
             * selection so the user sees exactly which payload cells
             * will end up on the clipboard. */
            if (cell.decorative) {
                continue;
            }
            cell.inverted = !cell.inverted;
        }
    }
}

QString QTuiCompositor::buildSelectionPayload() const
{
    /* Normalise so start <= end in reading order. */
    int startRow = selection.anchorRow;
    int startCol = selection.anchorCol;
    int endRow   = selection.focusRow;
    int endCol   = selection.focusCol;
    if (startRow > endRow || (startRow == endRow && startCol > endCol)) {
        std::swap(startRow, endRow);
        std::swap(startCol, endCol);
    }

    const int lastCol = screen.width() - 1; /* scrollbar occupies width-1 */

    /* Preferred path: route each touched block's visual sub-rectangle to
     * its logical-text extractor so wrapped lines copy as one line and
     * gutters / line numbers / signs stay out of the clipboard. Bail to
     * the cell scrape below if any row maps to no block or any block
     * declines to map (null result). */
    bool    routed = true;
    QString routedText;
    int     curBlk     = -2;
    int     spanFirst  = 0;
    int     spanLast   = 0;
    int     spanCol0   = 0;
    int     spanColEnd = 0;
    auto    flushSpan  = [&]() -> bool {
        if (curBlk < 0) {
            return false;
        }
        const QString piece
            = scrollView.blockSelectedLogicalText(curBlk, spanFirst, spanCol0, spanLast, spanColEnd);
        if (piece.isNull()) {
            return false;
        }
        if (!routedText.isEmpty()) {
            routedText += QLatin1Char('\n');
        }
        routedText += piece;
        return true;
    };
    for (int row = startRow; row <= endRow && row < screen.height() && routed; row++) {
        const QTuiScrollView::ScreenRowMap map = scrollView.mapScreenToBlock(row);
        if (map.blockIdx < 0) {
            routed = false;
            break;
        }
        const int colBegin = (row == startRow) ? startCol : 0;
        const int colEnd   = (row == endRow) ? endCol : lastCol;
        if (map.blockIdx != curBlk) {
            if (curBlk != -2 && !flushSpan()) {
                routed = false;
                break;
            }
            curBlk    = map.blockIdx;
            spanFirst = map.rowInBlock;
            spanCol0  = colBegin;
        }
        spanLast   = map.rowInBlock;
        spanColEnd = colEnd;
    }
    if (routed && curBlk != -2 && !flushSpan()) {
        routed = false;
    }
    if (routed) {
        return routedText;
    }

    /* Fallback: scrape the screen cell buffer, skipping decorative cells
     * (gutter / banner / frame / scrollbar track) and trimming trailing
     * spaces per row. */
    QString text;
    for (int row = startRow; row <= endRow && row < screen.height(); row++) {
        const int colBegin = (row == startRow) ? startCol : 0;
        const int colEnd   = (row == endRow) ? endCol : lastCol;
        QString   line;
        const int firstCell = colBegin > 0
                                      && QTuiText::isWideChar(
                                          screen.at(colBegin - 1, row).codePoint())
                                  ? colBegin - 1
                                  : colBegin;
        for (int col = firstCell; col <= colEnd && col < screen.width(); col++) {
            const QTuiCell &cell = screen.at(col, row);
            if (cell.decorative) {
                continue;
            }
            line += cell.text();
            col += QTuiText::isWideChar(cell.codePoint()) ? 1 : 0;
        }
        while (line.endsWith(QLatin1Char(' '))) {
            line.chop(1);
        }
        if (row > startRow) {
            text += QLatin1Char('\n');
        }
        text += line;
    }
    return text;
}

void QTuiCompositor::copySelectionToClipboard()
{
    const QString text = buildSelectionPayload();
    if (text.isEmpty()) {
        return;
    }

    /* Write to clipboard via OSC 52 escape sequence. Supported by most
     * modern terminals (xterm, kitty, iTerm2, alacritty, Windows Terminal).
     * Format: ESC ] 52 ; c ; <base64> ESC \ */
    const QByteArray base64 = text.toUtf8().toBase64();
    fprintf(stdout, "\033]52;c;%s\033\\", base64.constData());
    fflush(stdout);
}

#include "moc_qtuicompositor.cpp"
