/*
 * Copyright (C) 2009, 2010, 2011, 2012, 2013, 2015 Nicolas Bonnefon
 * and other contributors
 *
 * This file is part of glogg.
 *
 * glogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * glogg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with glogg.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Copyright (C) 2016 -- 2019 Anton Filimonov and other contributors
 *
 * This file is part of klogg.
 *
 * klogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * klogg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with klogg.  If not, see <http://www.gnu.org/licenses/>.
 */

// This file implements the AbstractLogView base class.
// Most of the actual drawing and event management common to the two views
// is implemented in this class.  The class only calls protected virtual
// functions when view specific behaviour is desired, using the template
// pattern.

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <qchar.h>
#include <qcolor.h>
#include <qscreen.h>
#include <utility>
#include <vector>

#include <QApplication>
#include <QActionGroup>
#include <QClipboard>
#include <QFileDialog>
#include <QFontMetrics>
#include <QGestureEvent>
#include <QInputDialog>
#include <QMenu>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QProgressDialog>
#include <QRect>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QStringView>
#include <QStyle>
#include <QtCore>

#include <tbb/flow_graph.h>

#include "abstractlogview.h"
#include "containers.h"
#include "highlightedmatch.h"
#include "highlightcompose.h"
#include "matchprojection.h"
#include "highlighterstatepublisher.h"
#include "linetypes.h"

#include "active_screen.h"
#include "clipboard.h"
#include "configuration.h"
#include "highlighterset.h"
#include "highlightersmenu.h"
#include "log.h"
#include "overview.h"
#include "quickfind.h"
#include "quickfindpattern.h"
#include "quicklabelpattern.h"
#include "platform/platform_intrinsics.h"
#include "platform/platform_clipboard.h"
#include "regularexpressionpattern.h"
#include "shortcuts.h"
#include "platform/platform_input.h"

namespace {

bool quickLabelMatchesText( const QuickLabelEntry& entry, const QString& text )
{
    const auto sensitivity
        = entry.ignoreCase ? Qt::CaseInsensitive : Qt::CaseSensitive;
    return QString::compare( entry.text, text, sensitivity ) == 0;
}
} // namespace

namespace {

int mapPullToFollowLength( int length );

int intLog2( uint64_t x )
{
    return 63 - klogg::platform::countLeadingZeroes( x | 1 );
}

// see https://lemire.me/blog/2021/05/28/computing-the-number-of-digits-of-an-integer-quickly/
int countDigits( uint64_t x )
{
    int l2 = intLog2( x );
    int ans = ( ( 77 * l2 ) >> 8 );
    static uint64_t table[] = { 9,
                                99,
                                999,
                                9999,
                                99999,
                                999999,
                                9999999,
                                99999999,
                                999999999,
                                9999999999,
                                99999999999,
                                999999999999,
                                9999999999999,
                                99999999999999,
                                999999999999999,
                                9999999999999999,
                                99999999999999999,
                                999999999999999999,
                                9999999999999999999u,
                                0xFFFFFFFFFFFFFF };
    if ( x > table[ ans ] ) {
        ans += 1;
    }
    return ans + 1;
}

int textWidth( const QFontMetrics& fm, const QString& text )
{
    return fm.horizontalAdvance( text );
}

int textWidth( const QFontMetrics& fm, const QStringView& text )
{
    if ( text.isEmpty() ) {
        return 0;
    }
    return textWidth( fm, QString::fromRawData( text.data(), klogg::isize( text ) ) );
}

std::unique_ptr<QPainter> pixmapPainter( QPaintDevice* paintDevice, const QFont& font )
{
    auto painter = std::make_unique<QPainter>( paintDevice );
    // LOG_DEBUG << "font: " << viewport()->font().family().toStdString();
    // LOG_DEBUG << "font painter: " << painter->font().family().toStdString();

    painter->setFont( font );
    painter->setRenderHints( QPainter::Antialiasing | QPainter::TextAntialiasing );

    return painter;
}

QFontMetrics pixmapFontMetrics( const QFont& font )
{
    QPixmap pm{ 1, 1 };
    auto devicePainter = pixmapPainter( &pm, font );
    return devicePainter->fontMetrics();
}

class LineChunk {
public:
    LineChunk( LineColumn firstCol, LineColumn endCol, QColor foreColor, QColor backColor )
        : start_{ firstCol }
        , end_{ endCol }
        , foreColor_{ foreColor }
        , backColor_{ backColor }
    {
    }

    LineColumn start() const
    {
        return start_;
    }
    LineColumn end() const
    {
        return end_;
    }

    LineLength size() const
    {
        auto length = end_.get() - start_.get() + 1;
        return length >= 0 ? LineLength{ length } : 0_length;
    }

    QColor foreColor() const
    {
        return foreColor_;
    }

    QColor backColor() const
    {
        return backColor_;
    }

private:
    LineColumn start_ = {};
    LineColumn end_ = {};

    QColor foreColor_;
    QColor backColor_;
};

// Utility class for syntax colouring.
// It stores the chunks of line to draw
// each chunk having a different colour
class LineDrawer {
public:
    explicit LineDrawer( const QColor& backColor )
        : backColor_( backColor )
    {
    }

    // Add a chunk of line using the given colours.
    // Both first_col and last_col are included
    // An empty chunk will be ignored.
    // the first column will be set to 0 if negative
    // The column are relative to the screen
    void addChunk( LineColumn firstCol, LineColumn lastCol, QColor fore, QColor back )
    {
        // LOG_INFO << "addChunk " << firstCol.get() << " " << lastCol.get();
        const auto length = lastCol.get() - firstCol.get() + 1;

        if ( length > 0 ) {
            chunks_.emplace_back( firstCol, lastCol, fore, back );
        }

        // LOG_INFO << "added Chunk of  " << length;
    }

    LineColumn endColumn() const
    {
        return chunks_.empty() ? 0_lcol : chunks_.back().end();
    }

    bool empty() const
    {
        return chunks_.empty();
    }

    // Draw the current line of text using the given painter,
    // in the passed block (in pixels)
    // The line must be cut to fit on the screen.
    // leftExtraBackgroundPx is the an extra margin to start drawing
    // the coloured // background, going all the way to the element
    // left of the line looks better.
    // linePitchPx is the vertical pitch between wrapped segments: it MUST match
    // the pitch the layout uses for the logical line's slot (the view's
    // charHeight_, which includes the configured line spacing). Stepping at raw
    // fm.height() instead packs the segments at the top of the slot and leaves
    // a blank band at the end of every wrapped line.
    void draw( QPainter* painter, int initialXPos, int initialYPos, int lineWidth,
               const WrappedString& wrappedLines, int leftExtraBackgroundPx, int linePitchPx,
               uint64_t& paintedTextUnits )
    {
        QFontMetrics fm = painter->fontMetrics();
        const int fontHeight = linePitchPx > 0 ? linePitchPx : fm.height();
        const int fontAscent = fm.ascent();

        int xPos = initialXPos;
        int yPos = initialYPos;
        bool firstChunk = true;
        // LOG_INFO << "drawing chunks " << chunks_.size();
        for ( const auto& chunk : chunks_ ) {
            // Draw each chunk
            // LOG_INFO << "draw chunk: " << chunk.start().get() << " " << chunk.size().get()
            //         << " empty w: " << wrappedLines.isEmpty();
            const auto& wrappedChunks = wrappedLines.mid( chunk.start(), chunk.size() );
            bool isFirstLine = true;
            for ( const auto& chunkText : wrappedChunks ) {
                // A clipped first chunk already starts at its painted wrap row.
                // mid() retains a leading empty boundary part for later chunks.
                if ( firstChunk && isFirstLine && chunkText.isEmpty() ) {
                    continue;
                }
                if ( !isFirstLine ) {
                    xPos = initialXPos;
                    yPos += fontHeight;
                }
                isFirstLine = false;

                if ( chunkText.isEmpty() ) {
                    continue;
                }

                auto chunkWidth = textWidth( fm, chunkText );
                if ( xPos == initialXPos ) {
                    // First chunk, we extend the left background a bit,
                    // it looks prettier.
                    painter->fillRect( xPos - leftExtraBackgroundPx, yPos,
                                       chunkWidth + leftExtraBackgroundPx, fontHeight,
                                       chunk.backColor() );
                }
                else {
                    // other chunks...
                    painter->fillRect( xPos, yPos, chunkWidth, fontHeight, chunk.backColor() );
                }

                paintedTextUnits += static_cast<uint64_t>( chunkText.size() );
                painter->setPen( chunk.foreColor() );
                painter->drawText(
                    xPos, yPos + fontAscent,
                    QString::fromRawData( chunkText.data(), klogg::isize( chunkText ) ) );

                xPos += chunkWidth;
            }
            firstChunk = false;
        }

        // Draw the empty block at the end of the line
        int blankWidth = lineWidth - xPos;

        if ( blankWidth > 0 )
            painter->fillRect( xPos, yPos, blankWidth, fontHeight, backColor_ );
    }

private:
    klogg::vector<LineChunk> chunks_;
    QColor backColor_;
};

} // namespace

void DigitsBuffer::reset()
{
    LOG_DEBUG << "DigitsBuffer::reset()";

    timer_.stop();
    digits_.clear();
}

void DigitsBuffer::add( char character )
{
    LOG_DEBUG << "DigitsBuffer::add()";

    digits_.append( QChar( character ) );
    timer_.start( DigitsTimeout, this );
}

LineNumber::UnderlyingType DigitsBuffer::content()
{
    const auto result = digits_.toULongLong();
    reset();

    return result;
}

bool DigitsBuffer::isEmpty() const
{
    return digits_.isEmpty();
}

void DigitsBuffer::timerEvent( QTimerEvent* event )
{
    if ( event->timerId() == timer_.timerId() ) {
        reset();
    }
    else {
        QObject::timerEvent( event );
    }
}

AbstractLogView::AbstractLogView( const AbstractLogData* newLogData,
                                  const QuickFindPattern* const quickFindPattern, QWidget* parent )
    : QAbstractScrollArea( parent )
    , followElasticHook_( HookThreshold )
    , logData_( newLogData )
    , searchEnd_( newLogData->getNbLine().get() )
    , configuredFont_( this->font() )
    , quickFindPattern_( quickFindPattern )
    , quickFind_( new QuickFind( *newLogData ) )
    , pixmapFontMetrics_( this->font() )
{
    setViewport( nullptr );
    bindSourceInterpretation();

    useTextWrap_ = Configuration::get().useTextWrap();

    // Hovering
    setMouseTracking( true );

    createMenu();
    connect( &HighlighterStatePublisher::instance(), &HighlighterStatePublisher::changed,
             this, [this] { forceRefresh(); } );

    connect( quickFindPattern_, SIGNAL( patternUpdated() ), this, SLOT( handlePatternUpdated() ) );
    connectQuickFindSource();

    connect( &followElasticHook_, SIGNAL( lengthChanged() ), this, SLOT( repaint() ) );
    connect( &followElasticHook_, SIGNAL( hooked( bool ) ), this,
             SIGNAL( followModeChanged( bool ) ) );

    connect( verticalScrollBar(), &QAbstractSlider::actionTriggered, this, [ this ]( int action ) {
        if ( !followMode_ ) {
            return;
        }

        if ( action == QAbstractSlider::SliderPageStepSub
             || action == QAbstractSlider::SliderSingleStepSub ) {
            disableFollow();
        }
    } );
}

void AbstractLogView::connectQuickFindSource()
{
    const QPointer<QuickFind> source{ quickFind_ };
    connect( quickFind_, &QuickFind::notify, this, [ this, source ]( const QFNotification& notice ) {
        if ( source && source == quickFind_ ) {
            Q_EMIT notifyQuickFind( notice );
        }
    } );
    connect( quickFind_, &QuickFind::clearNotification, this, [ this, source ] {
        if ( source && source == quickFind_ ) {
            Q_EMIT clearQuickFindNotification();
        }
    } );
    connect( quickFind_, &QuickFind::searchDone, this,
        [ this, source ]( const QuickFindResult& result ) {
            if ( source && source == quickFind_ && result.requestId == source->currentRequestId() ) {
                setQuickFindResult( result );
            }
        }, Qt::QueuedConnection );
}

std::vector<QFuture<void>> AbstractLogView::retireSearches()
{
    std::vector<QFuture<void>> completions;
    completions.reserve( matchSelectionWorkers_.size() + 1 );
    searchesRetiring_ = true;
    acceptQuickFindResults_ = false;
    if ( quickFind_ ) completions.push_back( quickFind_->retire() );
    for ( const auto& worker : matchSelectionWorkers_ ) {
        completions.push_back( worker.completion() );
    }
    // Cancellation can notify observers. Do not access this view afterward;
    // the returned values already retain every dispatched task's completion.
    cancelMatchSelection();
    return completions;
}

void AbstractLogView::stopSearchAndWait()
{
    cancelMatchSelection();
    for ( auto& worker : matchSelectionWorkers_ ) {
        worker.waitForFinished();
    }
    matchSelectionWorkers_.clear();
    // Interrupt and join the owned QuickFind task (stopSearch ->
    // interruptAndWait -> waitForFinished). Public so a host can join the worker
    // before the view's AbstractLogData source is destroyed, when the view
    // (deleted later as a Qt child) would otherwise outlive its data.
    try {
        if ( quickFind_ ) {
            quickFind_->stopSearch();
        }
    } catch ( const std::exception& e ) {
        LOG_ERROR << "Failed to stop search: " << e.what();
    }
}

AbstractLogView::~AbstractLogView()
{
    stopSearchAndWait();
    delete quickFind_;
}

//
// Received events
//

void AbstractLogView::changeEvent( QEvent* changeEvent )
{
    QAbstractScrollArea::changeEvent( changeEvent );

    // Stop the timer if the widget becomes inactive
    if ( changeEvent->type() == QEvent::ActivationChange ) {
        if ( !isActiveWindow() )
            autoScrollTimer_.stop();
    }

    // Restore the configured font if Qt resets the widget font (e.g., style change)
    if ( changeEvent->type() == QEvent::FontChange ) {
        if ( configuredFont_ != QFont{} && this->font() != configuredFont_ ) {
            setFont( configuredFont_ );
        }
    }

    viewport()->update();
}

void AbstractLogView::mousePressEvent( QMouseEvent* mouseEvent )
{
    cancelMatchSelection();
    ensureLineMapFresh();
    auto line = convertCoordToLine( mouseEvent->pos().y() );

    if ( mouseEvent->button() == Qt::LeftButton ) {
        // Mark selection as changed for overlay redraw
        selectionChanged_ = true;

        // A Header row (folder-mode group header) toggles collapse/expand
        // instead of selecting or marking.
        if ( line.has_value() && lineKind( *line ) == LineKind::Header ) {
            Q_EMIT headerClicked( *line );
            return;
        }

        if ( line.has_value() ) {
            disableFollow();
        }

        if ( line.has_value()
             && mouseEvent->modifiers() & klogg::platform::PrimaryMod ) {
            // Command+click on macOS and Ctrl+click elsewhere toggle the line's
            // membership in a (possibly non-contiguous) selection without
            // disturbing the other selected lines. In the bullet zone it still
            // toggles selection:
            // marking stays a plain-click gesture. No drag is started, so a
            // subsequent move does not turn this into a range selection.
            if ( *line < logData_->getNbLine() ) {
                selection_.toggleLine( *line );
                selectionCurrentEndPos_ = convertCoordToFilePos( mouseEvent->pos() );
                Q_EMIT newSelection( *line, selection_.getSelectedLinesCount(), 0_lcol,
                                     0_length );
                update();
            }
        }
        else if ( line.has_value() && mouseEvent->modifiers() & Qt::ShiftModifier ) {
            selection_.selectRangeFromPrevious( *line );
            selectionCurrentEndPos_ = convertCoordToFilePos( mouseEvent->pos() );
            // Announce the full count: after a ctrl-click multi-selection the
            // extended range merges into the toggled set, so the selection is
            // more than the shift-clicked line (matches the drag path).
            Q_EMIT newSelection( *line, selection_.getSelectedLinesCount(), 0_lcol,
                                 0_length );
            update();
        }
        else if ( line.has_value() ) {
            if ( mouseEvent->pos().x() < bulletZoneWidthPx_ ) {
                // Mark a line if it is clicked in the left margin
                // (only if click and release in the same area)
                markingClickInitiated_ = true;
                markingClickLine_ = line;
            }
            else {
                // Select the line, and start a selection
                if ( *line < logData_->getNbLine() ) {
                    selection_.selectLine( *line );
                    Q_EMIT newSelection( *line, 1_lcount, 0_lcol, 0_length );
                    // Schedule a repaint so the new selection highlight is visible.
                    // The Shift-click branch (above) and the drag path already do
                    // this; having the base class self-repaint on every selection
                    // change means hosts no longer need a compensating
                    // connect(newSelection -> update()) -- which FolderCrawlerWidget
                    // never had, leaving its filtered-view clicks unhighlighted.
                    update();
                }

                // Remember the click in case we're starting a selection
                selectionStarted_ = true;
                selectionStartPos_ = convertCoordToFilePos( mouseEvent->pos() );
                selectionCurrentEndPos_ = selectionStartPos_;
            }
        }
    }
    else if ( mouseEvent->button() == Qt::RightButton ) {
        if ( line.has_value() && line >= logData_->getNbLine() ) {
            line = {};
        }

        const auto filePos = convertCoordToFilePos( mouseEvent->pos() );

        if ( line.has_value()
             && !selection_.isPortionSelected( *line, filePos.column(), filePos.column() ) ) {
            selection_.selectLine( *line );
            Q_EMIT newSelection( *line, 1_lcount, 0_lcol, 0_length );
            selectionChanged_ = true;
        }

        if ( selection_.isSingleLine() ) {
            copyAction_->setText( tr( "&Copy This Line" ) );
            copyWithLineNumbersAction_->setText( tr( "Copy This Line with Line Number" ) );

            setSearchStartAction_->setEnabled( true );
            setSearchEndAction_->setEnabled( true );

            setSelectionStartAction_->setEnabled( true );
            setSelectionEndAction_->setEnabled( !!selectionStart_ );
        }
        else {
            copyAction_->setText( tr( "&Copy" ) );
            copyAction_->setStatusTip( tr( "Copy the selection" ) );

            copyWithLineNumbersAction_->setText( tr( "Copy with Line Numbers" ) );

            setSearchStartAction_->setEnabled( false );
            setSearchEndAction_->setEnabled( false );

            setSelectionStartAction_->setEnabled( false );
            setSelectionEndAction_->setEnabled( false );
        }

        // Views whose search model cannot honor range limits (folder mode)
        // never offer the search-limits actions at all.
        setSearchStartAction_->setVisible( controlsSearchLimits_ );
        setSearchEndAction_->setVisible( controlsSearchLimits_ );
        clearSearchLimitAction_->setVisible( controlsSearchLimits_ );

        bool hasUnmarkedLines = false;
        bool hasMarkedLines = false;
        auto lines = selection_.getLines();
        for ( auto i = 0u; i < lines.size(); ++i ) {
            using LineTypeFlags = AbstractLogData::LineTypeFlags;
            const auto currentLineType = lineType( lines[ i ] );
            if ( !currentLineType.testFlag( LineTypeFlags::Mark ) ) {
                hasUnmarkedLines = true;
            }
            else {
                hasMarkedLines = true;
            }

            if ( hasUnmarkedLines && hasMarkedLines ) {
                break;
            }
        }
        markAction_->setEnabled( hasUnmarkedLines );
        deleteMarkAction_->setEnabled( hasMarkedLines );

        if ( selection_.canUseAsSearchOperand() ) {
            findNextAction_->setEnabled( true );
            findPreviousAction_->setEnabled( true );
            addToSearchAction_->setEnabled( true );
            replaceSearchAction_->setEnabled( true );
        }
        else {
            findNextAction_->setEnabled( false );
            findPreviousAction_->setEnabled( false );
            addToSearchAction_->setEnabled( false );
            replaceSearchAction_->setEnabled( false );
        }

        highlightersMenu_->createHighlightersMenu();
        highlightersMenu_->populateHighlightersMenu();

        QActionGroup* colorLablesActionGroup = nullptr;
        colorLabelsMenu_->clear();
        colorLabelsMenu_->setEnabled( selection_.isPortion() || selection_.isSingleLine() );
        if ( colorLabelsMenu_->isEnabled() ) {
            const auto selectedText = selection_.getSelectedText( logData_ );
            std::optional<size_t> currentLabel;
            for ( auto i = 0u; i < quickHighlighters_.size(); ++i ) {
                if ( std::any_of( quickHighlighters_[ i ].cbegin(), quickHighlighters_[ i ].cend(),
                                  [ &selectedText ]( const auto& entry ) {
                                      return quickLabelMatchesText( entry, selectedText );
                                  } ) ) {
                    currentLabel = i;
                    break;
                }
            }

            colorLablesActionGroup = new QActionGroup( colorLabelsMenu_ );
            colorLablesActionGroup->setExclusive( false );
            connect( colorLablesActionGroup, &QActionGroup::triggered, this,
                     &AbstractLogView::setColorLabel );

            auto noneAction = colorLabelsMenu_->addAction( tr( "None" ) );
            noneAction->setActionGroup( colorLablesActionGroup );
            noneAction->setCheckable( true );
            noneAction->setChecked( !currentLabel.has_value() );
            noneAction->setProperty( "removeColorLabel", true );

            const auto& quickHighlightersConfiguration
                = HighlighterSetCollection::get().quickHighlighters();
            const auto quickHighlighterDefaults
                = HighlighterSetCollection::get().quickHighlighterDefaults();

            colorLabelsMenu_->addSeparator();
            const auto maxLabel
                = std::min( quickHighlighters_.size(),
                            static_cast<size_t>( quickHighlightersConfiguration.size() ) );
            for ( auto i = 0u; i < maxLabel; ++i ) {

                const auto& currentLabelConfiguration
                    = quickHighlightersConfiguration.at( static_cast<int>( i ) );
                auto colorLabelAction
                    = colorLabelsMenu_->addAction( currentLabelConfiguration.name );
                colorLabelAction->setActionGroup( colorLablesActionGroup );
                colorLabelAction->setCheckable( true );
                colorLabelAction->setChecked( currentLabel == i );
                colorLabelAction->setData( i );

                QPixmap pixmap( 20, 10 );
                auto fillColor = currentLabelConfiguration.color.backColor;
                fillColor.setAlphaF( 1.0 );
                pixmap.fill( fillColor );
                colorLabelAction->setIcon( QIcon( pixmap ) );
                colorLabelAction->setIconVisibleInMenu( true );
            }

            colorLabelsMenu_->addSeparator();

            auto ignoreCaseAction = colorLabelsMenu_->addAction( tr( "Ignore Case" ) );
            ignoreCaseAction->setCheckable( true );
            ignoreCaseAction->setChecked( quickHighlighterDefaults.ignoreCase );

            auto wholeWordAction = colorLabelsMenu_->addAction( tr( "Whole Word" ) );
            wholeWordAction->setCheckable( true );
            wholeWordAction->setChecked( quickHighlighterDefaults.wholeWord );

            connect( ignoreCaseAction, &QAction::toggled, this,
                     [ this, ignoreCaseAction, wholeWordAction ]( bool ) {
                         Q_EMIT quickColorLabelDefaultsChanged( ignoreCaseAction->isChecked(),
                                                                wholeWordAction->isChecked() );
                     } );
            connect( wholeWordAction, &QAction::toggled, this,
                     [ this, ignoreCaseAction, wholeWordAction ]( bool ) {
                         Q_EMIT quickColorLabelDefaultsChanged( ignoreCaseAction->isChecked(),
                                                                wholeWordAction->isChecked() );
                     } );
        }
        // Display the popup (blocking)
        popupMenu_->exec( QCursor::pos( activeScreen( this ) ) );

        highlightersMenu_->clearHighlightersMenu();
        if ( colorLablesActionGroup != nullptr ) {
            colorLablesActionGroup->deleteLater();
        }
    }

    Q_EMIT activity();
}

void AbstractLogView::mouseMoveEvent( QMouseEvent* mouseEvent )
{
    ensureLineMapFresh();
    // Selection implementation
    if ( selectionStarted_ ) {
        // Mark selection as changed for overlay redraw (don't invalidate text cache)
        selectionChanged_ = true;

        const auto thisEndPos = convertCoordToFilePos( mouseEvent->pos() );

        if ( thisEndPos != selectionCurrentEndPos_ ) {
            const auto lineNumber = thisEndPos.line();
            // Are we on a different line?
            if ( selectionStartPos_.line() != thisEndPos.line() ) {
                if ( thisEndPos.line() != selectionCurrentEndPos_.line() ) {
                    // This is a 'range' selection
                    selection_.selectRange( selectionStartPos_.line(), lineNumber );

                    Q_EMIT newSelection(
                        lineNumber, selection_.getSelectedLinesCount(),
                        0_lcol,
                        0_length ); // nSymbols deferred to mouse release

                    update();
                }
            }
            // So we are on the same line. Are we moving horizontaly?
            else if ( thisEndPos.column() != selectionCurrentEndPos_.column() ) {
                // This is a 'portion' selection
                selection_.selectPortion( lineNumber, selectionStartPos_.column(),
                                          thisEndPos.column() );
                Q_EMIT newSelection( lineNumber, 1_lcount, selectionStartPos_.column(),
                                     selection_.getPortionForLine( lineNumber ).size() );
                update();
            }
            // On the same line, and moving vertically then
            else {
                // This is a 'line' selection
                selection_.selectLine( lineNumber );
                Q_EMIT newSelection( lineNumber, 1_lcount, 0_lcol, 0_length );
                update();
            }
            selectionCurrentEndPos_ = thisEndPos;
        }

        // Do we need to scroll while extending the selection?
        QRect visible = viewport()->rect();
        visible.setLeft( leftMarginPx_ );
        if ( visible.contains( mouseEvent->pos() ) )
            autoScrollTimer_.stop();
        else if ( !autoScrollTimer_.isActive() )
            autoScrollTimer_.start( 100, this );
    }
    else {
        considerMouseHovering( mouseEvent->pos().x(), mouseEvent->pos().y() );
    }
}

void AbstractLogView::mouseReleaseEvent( QMouseEvent* mouseEvent )
{
    ensureLineMapFresh();
    if ( markingClickInitiated_ ) {
        markingClickInitiated_ = false;
        const auto line = convertCoordToLine( mouseEvent->pos().y() );
        if ( line.has_value() && line == markingClickLine_ ) {
            // Invalidate our cache
            textAreaCache_.invalid_ = true;

            if ( lineType( *line ).testFlag( AbstractLogData::LineTypeFlags::Mark ) ) {
                Q_EMIT deleteMarkLines( { *line } );
            }
            else {
                Q_EMIT markLines( { *line } );
            }
        }
    }
    else {
        selectionStarted_ = false;
        if ( autoScrollTimer_.isActive() )
            autoScrollTimer_.stop();

        // Emit final selection with correct nSymbols (deferred from drag)
        if ( !selection_.isEmpty() && !selection_.isSingleLine() ) {
            const auto nSymbols = selection_.isPortion()
                ? selection_.getPortionForLine( selectionCurrentEndPos_.line() ).size()
                : LineLength{ getSelectedText().size() };
            Q_EMIT newSelection(
                selectionCurrentEndPos_.line(), selection_.getSelectedLinesCount(),
                selection_.isPortion() ? selection_.getPortionForLine( selectionCurrentEndPos_.line() ).startColumn() : 0_lcol,
                nSymbols );
        }

        updateGlobalSelection();
    }
}

void AbstractLogView::mouseDoubleClickEvent( QMouseEvent* mouseEvent )
{
    if ( mouseEvent->button() == Qt::LeftButton ) {
        selectionChanged_ = true;

        const auto pos = convertCoordToFilePos( mouseEvent->pos() );
        selectWordAtPosition( pos );
    }

    Q_EMIT activity();
}

void AbstractLogView::timerEvent( QTimerEvent* timerEvent )
{
    if ( timerEvent->timerId() == autoScrollTimer_.timerId() ) {
        QRect visible = viewport()->rect();
        visible.setLeft( leftMarginPx_ );
        const QPoint globalPos = QCursor::pos( activeScreen( this ) );
        const QPoint pos = viewport()->mapFromGlobal( globalPos );
        QMouseEvent ev( QEvent::MouseMove, pos, globalPos, Qt::LeftButton, Qt::LeftButton,
                        Qt::NoModifier );
        mouseMoveEvent( &ev );
        int deltaX = qMax( pos.x() - visible.left(), visible.right() - pos.x() ) - visible.width();
        int deltaY = qMax( pos.y() - visible.top(), visible.bottom() - pos.y() ) - visible.height();
        int delta = qMax( deltaX, deltaY );

        if ( delta >= 0 ) {
            if ( delta < 7 )
                delta = 7;
            int timeout = qMax( 30, 4900 / ( delta * delta ) );
            autoScrollTimer_.start( timeout, this );

            if ( deltaX > 0 )
                horizontalScrollBar()->triggerAction( pos.x() < visible.center().x()
                                                          ? QAbstractSlider::SliderSingleStepSub
                                                          : QAbstractSlider::SliderSingleStepAdd );

            if ( deltaY > 0 )
                verticalScrollBar()->triggerAction( pos.y() < visible.center().y()
                                                        ? QAbstractSlider::SliderSingleStepSub
                                                        : QAbstractSlider::SliderSingleStepAdd );
        }
    }
    QAbstractScrollArea::timerEvent( timerEvent );
}

void AbstractLogView::moveSelectionUp()
{
    const auto delta = qMax( LineNumber::UnderlyingType{ 1 }, digitsBuffer_.content() );
    disableFollow();
    moveSelection( LinesCount( delta ), true );
}

void AbstractLogView::moveSelectionDown()
{
    const auto delta = qMax( LineNumber::UnderlyingType{ 1 }, digitsBuffer_.content() );
    disableFollow();
    moveSelection( LinesCount( delta ), false );
}

void AbstractLogView::registerShortcut( const std::string& action, std::function<void()> func )
{
    const auto& config = Configuration::get();
    const auto& configuredShortcuts = config.shortcuts();

    ShortcutAction::registerShortcut( configuredShortcuts, shortcuts_, this,
                                      Qt::WidgetWithChildrenShortcut, action,
                                      [ this, func = std::move( func ) ] {
                                          const auto* focusWidget = QApplication::focusWidget();
                                          if ( focusWidget == nullptr
                                               || ( focusWidget != this && focusWidget != viewport()
                                                    && !isAncestorOf( focusWidget ) ) ) {
                                              return;
                                          }

                                          func();
                                      } );
}

void AbstractLogView::registerShortcuts()
{
    doRegisterShortcuts();
}

void AbstractLogView::doRegisterShortcuts()
{
    LOG_INFO << "Reloading shortcuts";

    for ( auto& shortcut : shortcuts_ ) {
        shortcut.second->deleteLater();
    }

    shortcuts_.clear();

    registerShortcut( ShortcutAction::LogViewSelectionUp, [ this ]() { moveSelectionUp(); } );
    registerShortcut( ShortcutAction::LogViewSelectionDown, [ this ]() { moveSelectionDown(); } );

    registerShortcut( ShortcutAction::LogViewScrollUp, [ this ]() {
        verticalScrollBar()->triggerAction( QScrollBar::SliderPageStepSub );
    } );
    registerShortcut( ShortcutAction::LogViewScrollDown, [ this ]() {
        verticalScrollBar()->triggerAction( QScrollBar::SliderPageStepAdd );
    } );
    registerShortcut( ShortcutAction::LogViewScrollLeft, [ this ]() {
        horizontalScrollBar()->triggerAction( QScrollBar::SliderPageStepSub );
    } );
    registerShortcut( ShortcutAction::LogViewScrollRight, [ this ]() {
        horizontalScrollBar()->triggerAction( QScrollBar::SliderPageStepAdd );
    } );

    registerShortcut( ShortcutAction::LogViewJumpToTop, [ this ]() {
        if ( logData_->getNbLine() == 0_lcount ) {
            return;
        }
        selectAndDisplayLine( 0_lnum );
    } );
    registerShortcut( ShortcutAction::LogViewJumpToBottom, [ this ]() {
        const auto totalRows = logData_->getNbLine();
        if ( totalRows == 0_lcount ) {
            return;
        }
        const bool wasAtBottom = verticalScrollBar()->value() == verticalScrollBar()->maximum();
        if ( !wasAtBottom ) {
            selectAndDisplayLine( LineNumber( totalRows.get() ) - 1_lcount );
            jumpToBottom();
        }
        else {
            Q_EMIT followModeChanged( true );
            followElasticHook_.hook( true );
        }
    } );

    registerShortcut( ShortcutAction::LogViewJumpToStartOfLine,
                      [ this ]() { jumpToStartOfLine(); } );
    registerShortcut( ShortcutAction::LogViewJumpToEndOfLine, [ this ]() { jumpToEndOfLine(); } );
    registerShortcut( ShortcutAction::LogViewJumpToRightOfScreen,
                      [ this ]() { jumpToRightOfScreen(); } );

    registerShortcut( ShortcutAction::LogViewQfForward, [ this ]() { Q_EMIT searchNext(); } );
    registerShortcut( ShortcutAction::LogViewQfBackward, [ this ]() { Q_EMIT searchPrevious(); } );
    registerShortcut( ShortcutAction::LogViewQfSelectedForward,
                      [ this ]() { findNextSelected(); } );
    registerShortcut( ShortcutAction::LogViewQfSelectedBackward,
                      [ this ]() { findPreviousSelected(); } );

    registerShortcut( ShortcutAction::LogViewMark, [ this ]() { markSelected(); } );
    registerShortcut( ShortcutAction::LogViewDeleteMark,
                      [ this ]() { deleteMarksSelected(); } );

    // Next/previous-mark navigation lives here (not in subclasses) so every
    // view kind gets it: LogMainView overrides selectNextMark/selectPrevMark
    // with its LogFilteredData index; the default covers FilteredView (lineType
    // walk) and folder views (injected MarkProvider).
    registerShortcut( ShortcutAction::LogViewNextMark, [ this ]() { selectNextMark(); } );
    registerShortcut( ShortcutAction::LogViewPrevMark, [ this ]() { selectPrevMark(); } );

    registerShortcut( ShortcutAction::LogViewJumpToLineNumber, [ this ]() {
        const auto newLine = qMax( 0ull, digitsBuffer_.content() - 1ull );
        trySelectLine( LineNumber( newLine ) );
    } );

    registerShortcut( ShortcutAction::LogViewExitView, [ this ]() { Q_EMIT exitView(); } );

    registerShortcut( ShortcutAction::LogViewSendSelectionToScratchpad,
                      [ this ]() { Q_EMIT sendSelectionToScratchpad(); } );

    registerShortcut( ShortcutAction::LogViewReplaceScratchpadWithSelection,
                      [ this ]() { Q_EMIT replaceScratchpadWithSelection(); } );

    registerShortcut( ShortcutAction::LogViewAddToSearch, [ this ]() { addToSearch(); } );
    registerShortcut( ShortcutAction::LogViewExcludeFromSearch,
                      [ this ]() { excludeFromSearch(); } );
    registerShortcut( ShortcutAction::LogViewReplaceSearch, [ this ]() { replaceSearch(); } );

    registerShortcut( ShortcutAction::LogViewSelectLinesUp, [ this ]() {
        auto newPosition = selectionCurrentEndPos_;
        if ( newPosition.line() == 0_lnum ) {
            // Reached the begin
            return;
        }
        newPosition = FilePosition( selectionCurrentEndPos_.line() - 1_lcount,
                                    selectionCurrentEndPos_.column() );
        selectAndDisplayRange( newPosition );
    } );

    registerShortcut( ShortcutAction::LogViewSelectLinesDown, [ this ]() {
        const auto totalRows = logData_->getNbLine();
        if ( totalRows == 0_lcount ) {
            return;
        }
        auto newPosition = selectionCurrentEndPos_;
        if ( newPosition.line() >= LineNumber( totalRows.get() ) - 1_lcount ) {
            // Reached the end
            return;
        }
        newPosition = FilePosition( selectionCurrentEndPos_.line() + 1_lcount,
                                    selectionCurrentEndPos_.column() );
        selectAndDisplayRange( newPosition );
    } );
}

void AbstractLogView::selectNextMark()
{
    const auto line = markProvider_ != nullptr ? markProvider_->markAfter( getViewPosition() )
                                               : findMarkedLine( getViewPosition(), true );
    if ( line.has_value() ) {
        selectAndDisplayLine( *line );
    }
}

void AbstractLogView::selectPrevMark()
{
    const auto line = markProvider_ != nullptr ? markProvider_->markBefore( getViewPosition() )
                                               : findMarkedLine( getViewPosition(), false );
    if ( line.has_value() ) {
        selectAndDisplayLine( *line );
    }
}

std::optional<LineNumber> AbstractLogView::findMarkedLine( LineNumber from, bool forward ) const
{
    using LineTypeFlags = AbstractLogData::LineTypeFlags;
    if ( forward ) {
        const auto totalRows = logData_->getNbLine();
        if ( totalRows == 0_lcount ) {
            return {};
        }
        for ( auto i = from + 1_lcount; i < totalRows; ++i ) {
            if ( lineType( i ).testFlag( LineTypeFlags::Mark ) ) {
                return i;
            }
        }
    }
    else {
        // Pre-decrement so the loop reaches line 0 without unsigned underflow.
        for ( auto i = from; i > 0_lnum; ) {
            --i;
            if ( lineType( i ).testFlag( LineTypeFlags::Mark ) ) {
                return i;
            }
        }
    }
    return {};
}

void AbstractLogView::keyPressEvent( QKeyEvent* keyEvent )
{
    if ( keyEvent->key() == Qt::Key_Escape
         && ( matchSelection_ || selection_.isMultiPortion() ) ) {
        invalidateMatchSelection();
        keyEvent->accept();
        return;
    }
    LOG_DEBUG << "keyPressEvent received " << keyEvent->text();

    const auto text = keyEvent->text();

    if ( keyEvent->modifiers() == Qt::NoModifier && text.size() == 1 ) {
        const auto character = text.at( 0 ).toLatin1();
        if ( ( ( character > '0' ) && ( character <= '9' ) )
             || ( !digitsBuffer_.isEmpty() && character == '0' ) ) {
            // Adds the digit to the timed buffer
            digitsBuffer_.add( character );
            keyEvent->accept();
        }
        else if ( digitsBuffer_.isEmpty() && character == '0' ) {
            jumpToStartOfLine();
            keyEvent->accept();
        }
    }
    else {
        keyEvent->ignore();
    }

    if ( keyEvent->isAccepted() ) {
        Q_EMIT activity();
    }
    else {
        // Only pass bare keys to the superclass this is so that
        // shortcuts such as Ctrl+Alt+Arrow are handled by the parent.
        if ( keyEvent->modifiers() == Qt::NoModifier
             || keyEvent->modifiers() == Qt::KeypadModifier ) {
            QAbstractScrollArea::keyPressEvent( keyEvent );
        }
    }
}

void AbstractLogView::wheelEvent( QWheelEvent* wheelEvent )
{
    Q_EMIT activity();

    int yDelta = 0;
    const auto pixelDelta = wheelEvent->pixelDelta();

    if ( pixelDelta.isNull() ) {
        yDelta = static_cast<int>(
            std::floor( static_cast<float>( wheelEvent->angleDelta().y() ) / 0.7f ) );
    }
    else {
        yDelta = pixelDelta.y();
    }

    // Gesture-phase bookkeeping first and unconditionally: Qt delivers
    // zero-delta ScrollBegin/ScrollEnd events (macOS trackpads), and the scroll
    // range can collapse mid-gesture (e.g. a new search shrinking the content).
    // Gating hold/release on deltas or scroll position used to strand the hook
    // in the held state, freezing its tension indefinitely.
    const auto scrollPhase = wheelEvent->phase();
    if ( scrollPhase == Qt::ScrollBegin ) {
        followElasticHook_.hold();
    }
    else if ( scrollPhase == Qt::ScrollEnd || scrollPhase == Qt::ScrollMomentum ) {
        followElasticHook_.release();
    }

    if ( yDelta == 0 ) {
        QAbstractScrollArea::wheelEvent( wheelEvent );
        return;
    }

    constexpr auto FontSizeMod = klogg::platform::FontSizeMod;
    if ( wheelEvent->modifiers().testFlag( FontSizeMod ) ) {
        Q_EMIT changeFontSize( yDelta > 0 );
        return;
    }

    // LOG_DEBUG << "wheelEvent";

    // This is to handle the case where follow mode is on, but the user
    // has moved using the scroll bar. We take them back to the bottom.
    if ( followMode_ )
        jumpToBottom();

    const auto allowFollowOnScroll = Configuration::get().allowFollowOnScroll();
    if ( verticalScrollBar()->maximum() > 0
         && verticalScrollBar()->value() == verticalScrollBar()->maximum()
         && ( allowFollowOnScroll || yDelta > 0 ) ) {
        followElasticHook_.move( -yDelta );

        // LOG_DEBUG << "Elastic " << y_delta;
    }

    // LOG_DEBUG << "Length = " << followElasticHook_.size();
    if ( !allowFollowOnScroll
         || ( followElasticHook_.size() == 0 && !followElasticHook_.isHooked() ) ) {
        QAbstractScrollArea::wheelEvent( wheelEvent );
    }
}

void AbstractLogView::resizeEvent( QResizeEvent* )
{
    if ( logData_ == nullptr )
        return;

    LOG_DEBUG << "resizeEvent received";

    updateDisplaySize();
}

bool AbstractLogView::event( QEvent* e )
{
    if ( e->type() == QEvent::Hide ) {
        cancelMatchSelection();
    }
    LOG_DEBUG << "Event! Type: " << e->type();

    // Make sure we ignore the gesture events as
    // they seem to be accepted by default.
    if ( e->type() == QEvent::Gesture ) {
        const auto gestureEvent = static_cast<QGestureEvent*>( e );
        if ( gestureEvent ) {
            const auto gestures = gestureEvent->gestures();
            for ( QGesture* gesture : gestures ) {
                LOG_DEBUG << "Gesture: " << gesture->gestureType();
                gestureEvent->ignore( gesture );
            }

            // Ensure the event is sent up to parents who might care
            return false;
        }
    }

    return QAbstractScrollArea::event( e );
}

int AbstractLogView::lineNumberToVerticalScroll( LineNumber line ) const
{
    const auto scrollPosition
        = std::round( static_cast<double>( line.get() ) * verticalScrollMultiplicator() );
    if ( !( scrollPosition > 0.0 ) ) {
        return 0;
    }
    if ( scrollPosition >= static_cast<double>( std::numeric_limits<int>::max() ) ) {
        return std::numeric_limits<int>::max();
    }
    return static_cast<int>( scrollPosition );
}

LineNumber AbstractLogView::verticalScrollToLineNumber( int scrollPosition ) const
{
    if ( scrollPosition <= 0 ) {
        return 0_lnum;
    }
    const auto nbLines = logData_->getNbLine().get();
    if ( nbLines == 0 ) {
        return 0_lnum;
    }
    const auto maxLine = nbLines - 1;
    const auto maxAnchor = logicalScrollMax_ > 0 ? std::min( logicalScrollMax_, maxLine ) : maxLine;
    const int scrollMax = verticalScrollBar()->maximum();
    if ( scrollMax == std::numeric_limits<int>::max() && scrollPosition >= scrollMax ) {
        // NOLINTNEXTLINE(modernize-return-braced-init-list) -- The strong typedef constructor is explicit.
        return LineNumber( maxAnchor );
    }
    const auto scaled = static_cast<LineNumber::UnderlyingType>(
        std::round( static_cast<double>( scrollPosition ) / verticalScrollMultiplicator() ) );
    // NOLINTNEXTLINE(modernize-return-braced-init-list) -- The strong typedef constructor is explicit.
    return LineNumber( std::min( scaled, maxAnchor ) );
}

double AbstractLogView::verticalScrollMultiplicator() const
{
    const int scrollMax = verticalScrollBar()->maximum();
    if ( scrollMax < std::numeric_limits<int>::max()
         || logicalScrollMax_ <= static_cast<uint64_t>( scrollMax ) ) {
        return 1.0;
    }
    return static_cast<double>( std::numeric_limits<int>::max() )
           / static_cast<double>( logicalScrollMax_ );
}

void AbstractLogView::scrollContentsBy( int dx, int /*dy*/ )
{
    const auto scrollValue = verticalScrollBar()->value();
    const auto scrollMax = verticalScrollBar()->maximum();
    const auto scrollPosition = verticalScrollToLineNumber( scrollValue );

    // Determine if we're at the bottom by checking if scroll value >= maximum.
    // This avoids the expensive getWrappedBottomFrame() call on every scroll.
    // The scroll range is already calculated correctly by updateScrollBars().
    const bool atBottom = scrollMax > 0 && scrollValue >= scrollMax;

    if ( atBottom ) {
        // We're at or past the bottom, lock the last line at the bottom
        // For text wrap mode, use the scroll maximum as the firstLine anchor.
        // scrollMax is derived from the bottom-frame composition: the logical
        // lines above the frame (plus one step when the whole document fits
        // the frame count but the wrapped content still overflows), so at max
        // the frame shows the tail fully.
        firstLine_ = verticalScrollToLineNumber( scrollMax );
        lastLineAligned_ = true;
    }
    else {
        firstLine_ = scrollPosition;
        lastLineAligned_ = false;
        // Scrollbar drags, keyboard scrolling and selection jumps reach here
        // without passing through wheelEvent or updateScrollBars; tension left
        // over from a bottom pull would otherwise keep painting the
        // pull-to-follow bar mid-list and swallow wheel events it cannot drain.
        followElasticHook_.resetTension();
    }

    firstCol_ = ( firstCol_.get() - dx ) >= 0 ? LineColumn{ firstCol_.get() - dx } : 0_lcol;

    // Update the overview if we have one
    if ( overview_ != nullptr ) {
        const auto lastLine = firstLine_ + getNbVisibleLines();
        overview_->updateCurrentPosition( firstLine_, lastLine );
    }

    // Are we hovering over a new line?
    const auto mousePos = mapFromGlobal( QCursor::pos( activeScreen( this ) ) );
    considerMouseHovering( mousePos.x(), mousePos.y() );

    // Redraw
    update();
}

void AbstractLogView::paintEvent( QPaintEvent* paintEvent )
{
    const QRect invalidRect = paintEvent->rect();
    if ( ( invalidRect.isEmpty() ) || ( logData_ == nullptr ) )
        return;

    auto start = std::chrono::system_clock::now();

    // Can we use our cache?
    auto deltaY = textAreaCache_.first_line_.get() - firstLine_.get();

    if ( textAreaCache_.invalid_ || ( textAreaCache_.first_column_ != firstCol_ )
         || selectionChanged_
         || ( useTextWrap_ && textAreaCache_.bottom_aligned_ != shouldBottomAlignFrame() ) ) {
        // Force a full redraw
        deltaY = std::numeric_limits<decltype( deltaY )>::max();
    }

    if ( deltaY != 0 ) {
        // Full or partial redraw
        drawTextArea( &textAreaCache_.pixmap_ );

        textAreaCache_.invalid_ = false;
        selectionChanged_ = false;
        textAreaCache_.first_line_ = firstLine_;
        textAreaCache_.first_column_ = firstCol_;

        LOG_DEBUG << "End of writing "
                  << std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::system_clock::now() - start )
                         .count();
    }
    else {
        // Use the cache as is: nothing to do!
    }
    
    // Handle deferred scrollbar update after drawing is complete
    // This avoids reentrancy issues from calling updateScrollBars() during drawTextArea()
    // Use QMetaObject::invokeMethod to defer the call until after paintEvent() completes
    // This prevents infinite loops and works correctly in test environments
    if ( pendingScrollBarUpdate_ ) {
        pendingScrollBarUpdate_ = false;
        // Defer the call using Qt::QueuedConnection to execute after paintEvent() completes.
        QMetaObject::invokeMethod(
            this,
            [ this ] {
                updateScrollBars();
                forceRefresh();
            },
            Qt::QueuedConnection );
    }

    // Height in pixels of the "pull to follow" bottom bar.
    const auto pullToFollowHeight = mapPullToFollowLength( followElasticHook_.size() );

    if ( pullToFollowHeight && ( pullToFollowCache_.nb_columns_ != getNbVisibleCols() ) ) {
        LOG_DEBUG << "Drawing pull to follow bar";
        pullToFollowCache_.pixmap_
            = drawPullToFollowBar( viewport()->width(), viewport()->devicePixelRatio() );
        pullToFollowCache_.nb_columns_ = getNbVisibleCols();
    }

    QPainter devicePainter( viewport() );

    // Calculate effective height for text wrapping and pull-to-follow bar positioning
    const int availableTextHeight = textViewportHeight();
    drawingTopOffset_ = drawingOffsetForHeight( textAreaCache_.actual_height_ );
    const int drawingTopPosition = drawingTopOffset_ + textAreaCache_.origin_y_;

    // The pull-to-follow strip occupies the bottom pullToFollowHeight pixels of
    // the text viewport; the stripe pixmap is taller and is clipped by the
    // viewport edge. It must never be anchored to the content end: with content
    // shorter than the viewport that floods the whole empty area below the last
    // line with stripes, regardless of the actual pull length.
    const int drawingPullToFollowTopPosition
        = std::max( 0, availableTextHeight - pullToFollowHeight );

    devicePainter.drawPixmap( 0, drawingTopPosition, textAreaCache_.pixmap_ );

    // Draw the "pull to follow" zone if needed
    if ( pullToFollowHeight ) {
        devicePainter.drawPixmap( 0, drawingPullToFollowTopPosition, pullToFollowCache_.pixmap_ );
    }

    LOG_DEBUG << "End of repaint "
              << std::chrono::duration_cast<std::chrono::microseconds>(
                     std::chrono::system_clock::now() - start )
                     .count();
}

bool AbstractLogView::shouldBottomAlignFrame() const
{
    if ( followElasticHook_.isHooked() || lastLineAligned_ ) {
        return true;
    }

    const auto scrollValue = verticalScrollBar()->value();
    const auto scrollMax = verticalScrollBar()->maximum();
    return scrollMax > 0 && scrollValue >= scrollMax;
}

// These two functions are virtual and this implementation is clearly
// only valid for a non-filtered display.
// We count on the 'filtered' derived classes to override them.
LineNumber AbstractLogView::displayLineNumber( LineNumber lineNumber ) const
{
    return lineNumber + 1_lcount; // show a 1-based index
}

LineNumber AbstractLogView::lineIndex( LineNumber lineNumber ) const
{
    return lineNumber;
}

LineNumber AbstractLogView::maxDisplayLineNumber() const
{
    return LineNumber( logData_->getNbLine().get() );
}

bool AbstractLogView::shouldApplySearchRangeGraying() const
{
    // By default, apply search range graying (for LogMainView)
    // FilteredView overrides this to return false
    return true;
}

void AbstractLogView::setOverview( Overview* overview, OverviewWidget* overviewWidget )
{
    overview_ = overview;
    overviewWidget_ = overviewWidget;

    if ( overviewWidget_ ) {
        connect( overviewWidget_, &OverviewWidget::lineClicked, this,
                 &AbstractLogView::jumpToLine );
    }
    refreshOverview();
}

LineNumber AbstractLogView::getViewPosition() const
{
    LineNumber line;

    const auto selectedLine = selection_.selectedLine();
    if ( selectedLine.has_value() ) {
        line = *selectedLine;
    }
    else {
        // Middle of the view
        line = firstLine_ + LinesCount( getNbVisibleLines().get() / 2 );
    }

    return line;
}

void AbstractLogView::searchUsingFunction( QuickFindSearchFn searchFunction )
{
    if ( searchesRetiring_ ) return;
    cancelMatchSelection();
    acceptQuickFindResults_ = true;
    disableFollow();
    ( quickFind_->*searchFunction )( selection_, quickFindPattern_->getMatcher() );
}

void AbstractLogView::setQuickFindResult( const QuickFindResult& result ) try
{
    if ( searchesRetiring_ || !acceptQuickFindResults_ ) {
        return;
    }
    auto selected = result.selection;
    auto presented = result.line;
    klogg::LogSnapshot::Ptr presentation;
    if ( result.rowIdentity ) {
        presentation = remapMatchSelection( selected );
        if ( !logData_->containsRowIdentity( *result.rowIdentity ) || !presentation ) {
            return;
        }
        presented = logData_->rowForIdentity( *result.rowIdentity );
    }
    selection_ = std::move( selected );
    matchSelectionPresentation_ = selection_.hasCapturedPayload() || selection_.hasStableNavigationAnchor()
        ? std::move( presentation ) : nullptr;
    if ( presented ) {
        displayLine( *presented );
        Q_EMIT newSelection( *presented, selection_.getSelectedLinesCount(), 0_lcol, 0_length );
    }
    forceRefresh();
}
catch ( const std::exception& error ) {
    LOG_ERROR << "Cannot publish Quick Find selection: " << error.what();
}

void AbstractLogView::searchForward()
{
    searchUsingFunction( &QuickFind::searchForward );
}

void AbstractLogView::searchBackward()
{
    searchUsingFunction( &QuickFind::searchBackward );
}

void AbstractLogView::incrementallySearchForward()
{
    searchUsingFunction( &QuickFind::incrementallySearchForward );
}

void AbstractLogView::incrementallySearchBackward()
{
    searchUsingFunction( &QuickFind::incrementallySearchBackward );
}

void AbstractLogView::incrementalSearchAbort()
{
    if ( searchesRetiring_ ) return;
    // Reset routing clears the preview; restore only after those synchronous updates.
    const QPointer<AbstractLogView> guard{ this };
    Q_EMIT changeQuickFind( "", QuickFindMux::Forward );
    if ( !guard ) {
        return;
    }
    selection_ = quickFind_->incrementalSearchAbort();
    matchSelectionPresentation_.reset();
    refreshMatchSelection();
    forceRefresh();
}

void AbstractLogView::incrementalSearchStop()
{
    if ( searchesRetiring_ ) return;
    auto oldSelection = quickFind_->incrementalSearchStop();
    if ( selection_.isEmpty() && !selection_.hasStableNavigationAnchor() ) {
        selection_ = std::move( oldSelection );
        matchSelectionPresentation_.reset();
        refreshMatchSelection();
        forceRefresh();
    }
}

void AbstractLogView::allowFollowMode( bool allow )
{
    followElasticHook_.allowHook( allow );
}

void AbstractLogView::setSearchPattern( const RegularExpressionPattern& pattern )
{
    invalidateMatchSelection();
    searchPattern_ = pattern;
    forceRefresh();
}

void AbstractLogView::setQuickHighlighters(
    std::vector<QuickHighlighters> quickHighlighters )
{
    // Callers may prepare the projection before a multi-owner commit. Adopting
    // that owned value does not allocate or expose a partial label collection.
    quickHighlighters_.swap( quickHighlighters );
    forceRefresh();
}

void AbstractLogView::followSet( bool checked )
{
    followMode_ = checked;
    followElasticHook_.hook( checked );
    forceRefresh();

    if ( checked )
        jumpToBottom();
}

void AbstractLogView::textWrapSet( bool checked )
{
    LOG_DEBUG << "[TextWrap:Toggle] Text wrap changed to " << checked
              << " (was " << useTextWrap_ << ")";
    
    const bool wasAtBottom = lastLineAligned_;
    useTextWrap_ = checked;
    
    // Reset bottom alignment state when toggling text wrap
    // The scroll position and alignment will be recalculated by updateScrollBars
    lastLineAligned_ = false;
    textAreaCache_.invalid_ = true;
    textAreaCache_.actual_height_ = 0;
    wrappedLinesInfo_.clear();

    // The cached pixmap size is mode-dependent:
    // - In wrap mode, the correct height depends on wrapped layout; force re-allocation in drawTextArea().
    // - In non-wrap mode, we can allocate the exact visible height.
    if ( useTextWrap_ ) {
        textAreaCache_.pixmap_ = QPixmap{};
    }
    else {
        textAreaCache_.pixmap_ = QPixmap{
            static_cast<int>( std::ceil( viewport()->width() * viewport()->devicePixelRatio() ) ),
            static_cast<int>( std::ceil( static_cast<int>( getNbVisibleLines().get() ) * charHeight_
                                         * viewport()->devicePixelRatio() ) )
        };
        textAreaCache_.pixmap_.setDevicePixelRatio( viewport()->devicePixelRatio() );
    }

    // Invalidate cached column count - text wrap may affect column calculations
    cachedVisibleColsValid_ = false;
    
    updateScrollBars();
    
    // If we were at the bottom before, try to stay at the bottom
    if ( wasAtBottom ) {
        verticalScrollBar()->setValue( verticalScrollBar()->maximum() );
    }
    else {
        // If a line is selected, scroll to keep it visible
        const auto selected = selection_.selectedLine();
        if ( selected.has_value() ) {
            displayLine( *selected );
        }
    }

    forceRefresh();
}

void AbstractLogView::refreshOverview()
{
    assert( overviewWidget_ );

    // Create space for the Overview if needed
    if ( ( getOverview() != nullptr ) && getOverview()->isVisible() ) {
        setViewportMargins( 0, 0, OverviewWidth, 0 );
        overviewWidget_->show();
    }
    else {
        setViewportMargins( 0, 0, 0, 0 );
        overviewWidget_->hide();
    }
}

// Reset the QuickFind when the pattern is changed.
void AbstractLogView::handlePatternUpdated()
{
    LOG_DEBUG << "AbstractLogView::handlePatternUpdated()";

    // Pattern edits replace the preview but retain the original selection for Escape.
    clearCurrentMatchSelection();
    quickFind_->resetLimits();
    forceRefresh();
}

// OR the current selection with the current search expression
void AbstractLogView::addToSearch()
{
    if ( selection_.canUseAsSearchOperand() ) {
        LOG_DEBUG << "AbstractLogView::addToSearch()";
        Q_EMIT addToSearch( selection_.getSelectedText( logData_ ) );
    }
    else {
        LOG_ERROR << "AbstractLogView::addToSearch called for a wrong type of selection";
    }
}

// Replace the current search expression with the current selection
void AbstractLogView::replaceSearch()
{
    if ( selection_.canUseAsSearchOperand() ) {
        LOG_DEBUG << "AbstractLogView::replaceSearch()";
        Q_EMIT replaceSearch( selection_.getSelectedText( logData_ ) );
    }
    else {
        LOG_ERROR << "AbstractLogView::replaceSearch called for a wrong type of selection";
    }
}

void AbstractLogView::excludeFromSearch()
{
    if ( selection_.canUseAsSearchOperand() ) {
        LOG_DEBUG << "AbstractLogView::excludeFromSearch()";
        Q_EMIT excludeFromSearch( selection_.getSelectedText( logData_ ) );
    }
    else {
        LOG_ERROR << "AbstractLogView::excludeFromSearch called for a wrong type of selection";
    }
}

// Find next occurrence of the selected text (*)
void AbstractLogView::findNextSelected()
{
    // Use the selected 'word' and search forward
    if ( selection_.canUseAsSearchOperand() ) {
        Q_EMIT changeQuickFind( selection_.getSelectedText( logData_ ), QuickFindMux::Forward );
        Q_EMIT searchNext();
    }
}

// Find next previous of the selected text (#)
void AbstractLogView::findPreviousSelected()
{
    if ( selection_.canUseAsSearchOperand() ) {
        Q_EMIT changeQuickFind( selection_.getSelectedText( logData_ ), QuickFindMux::Backward );
        Q_EMIT searchNext();
    }
}

// Copy the selection to the clipboard
void AbstractLogView::copy()
{
    if ( deferCopyUntilMatchSelection() ) {
        return;
    }
    try {
        auto text = selection_.getSelectedText( logData_ );
        text.replace( QChar::Null, QChar::Space );
        sendTextToClipboard( text );
    } catch ( std::exception& err ) {
        LOG_ERROR << "failed to copy data to clipboard " << err.what();
    }
}

// Copy the selection with line numbers to the clipboard
void AbstractLogView::copyWithLineNumbers()
{
    if ( serializeMatchSelection( true ) ) {
        return;
    }
    try {
        auto text = selection_.getSelectedText( logData_, true );
        text.replace( QChar::Null, QChar::Space );
        sendTextToClipboard( text );
    } catch ( std::exception& err ) {
        LOG_ERROR << "failed to copy data to clipboard " << err.what();
    }
}

void AbstractLogView::markSelected()
{
    auto lines = selection_.getLines();
    if ( !lines.empty() ) {
        Q_EMIT markLines( lines );
    }
}

void AbstractLogView::deleteMarksSelected()
{
    auto lines = selection_.getLines();
    if ( !lines.empty() ) {
        Q_EMIT deleteMarkLines( lines );
    }
}

void AbstractLogView::saveToFile()
{
    auto start = 0_lnum;
    const auto totalLines = logData_->getNbLine();
    auto end = LineNumber{ totalLines.get() };

    saveLinesToFile( start, end );
}

void AbstractLogView::saveSelectedToFile()
{
    const auto selectedLines = selection_.getLines();
    if ( selectedLines.empty() ) {
        return;
    }

    const auto start = selectedLines.front();
    const auto lastLine = selectedLines.back();
    const auto end = lastLine + 1_lcount;
    saveLinesToFile( start, end );
}

void AbstractLogView::saveLinesToFile( LineNumber begin, LineNumber end )
{
    auto filename = QFileDialog::getSaveFileName( this, "Save content" );
    if ( filename.isEmpty() ) {
        return;
    }

    QSaveFile saveFile{ filename };
    if ( !saveFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) ) {
        LOG_ERROR << "Failed to open file to save: " << saveFile.errorString().toStdString();
        return;
    }

    QProgressDialog progressDialog( this );
    progressDialog.setLabelText( tr( "Saving content to %1" ).arg( filename ) );
    klogg::vector<std::pair<LineNumber, LinesCount>> offsets;
    auto lineOffset = begin;
    const auto chunkSize = 5000_lcount;
    offsets.reserve( ( end - ( lineOffset + chunkSize ) ).get() );

    for ( ; lineOffset + chunkSize < end; lineOffset += LinesCount( chunkSize.get() ) ) {
        offsets.emplace_back( lineOffset, chunkSize );
    }
    offsets.emplace_back( lineOffset, LinesCount( ( end - lineOffset ).get() % chunkSize.get() ) );

    const QTextCodec* codec = logData_->getDisplayEncoding();
    if ( !codec ) {
        codec = QTextCodec::codecForName( "utf-8" );
    }

    AtomicFlag interruptRequest;

    progressDialog.setRange( 0, 1000 );
    connect( &progressDialog, &QProgressDialog::canceled,
             [ &interruptRequest ]() { interruptRequest.set(); } );

    tbb::flow::graph saveFileGraph;
    using LinesData = std::pair<klogg::vector<QString>, bool>;
    auto lineReader = tbb::flow::input_node<LinesData>(
        saveFileGraph,
        [ this, &offsets, &interruptRequest, &progressDialog, offsetIndex = 0u,
          finalLine = false ]( tbb::flow_control& fc ) mutable -> LinesData {
            if ( !interruptRequest && offsetIndex < offsets.size() ) {
                const auto& offset = offsets.at( offsetIndex );
                LinesData lines{ logData_->getLines( offset.first, offset.second ), true };
                for ( auto& l : lines.first ) {
if constexpr ( klogg::platform::clipboardNewlineBeforeLf ) {
                    l.append( QChar::CarriageReturn );
                }
                    l.append( QChar::LineFeed );
                }

                offsetIndex++;
                progressDialog.setValue( static_cast<int>(
                    std::floor( static_cast<float>( offsetIndex )
                                / static_cast<float>( offsets.size() + 1 ) * 1000.f ) ) );
                return lines;
            }
            else if ( !finalLine ) {
                finalLine = true;
            }
            else {
                fc.stop();
            }

            return {};
        } );

    auto lineWriter = tbb::flow::function_node<LinesData, tbb::flow::continue_msg>(
        saveFileGraph, 1,
        [ &interruptRequest, &codec, &saveFile,
          &progressDialog ]( const LinesData& lines ) mutable {
            if ( !lines.second ) {
                if ( !interruptRequest ) {
                    saveFile.commit();
                }

                progressDialog.finished( 0 );
                return tbb::flow::continue_msg{};
            }

            for ( const auto& l : lines.first ) {

                const auto encodedLine = codec->fromUnicode( l );
                const auto written = saveFile.write( encodedLine );

                if ( written != encodedLine.size() ) {
                    LOG_ERROR << "Saving file write failed";
                    interruptRequest.set();
                    return tbb::flow::continue_msg{};
                }
            }
            return tbb::flow::continue_msg{};
        } );

    tbb::flow::make_edge( lineReader, lineWriter );

    progressDialog.setWindowModality( Qt::ApplicationModal );
    progressDialog.open();

    lineReader.activate();
    saveFileGraph.wait_for_all();
}

void AbstractLogView::updateSearchLimits()
{
    forceRefresh();

    Q_EMIT changeSearchLimits( searchStart_, searchEnd_ );
}

void AbstractLogView::setSearchStart()
{
    const auto selectedLine = selection_.selectedLine();
    searchStart_
        = selectedLine.has_value() ? displayLineNumber( *selectedLine ) - 1_lcount : 0_lnum;
    forceRefresh();
    Q_EMIT changeSearchStart( searchStart_ );
}

void AbstractLogView::setSearchEnd()
{
    const auto selectedLine = selection_.selectedLine();
    searchEnd_ = selectedLine.has_value() ? displayLineNumber( *selectedLine )
                                          : LineNumber( logData_->getNbLine().get() );
    updateSearchLimits();
}

void AbstractLogView::setSelectionStart()
{
    selectionStart_ = selection_.selectedLine();
}

void AbstractLogView::setSelectionEnd()
{
    const auto selectionEnd = selection_.selectedLine();

    if ( selectionStart_ && selectionEnd ) {
        selection_.selectRange( *selectionStart_, *selectionEnd );
        selectionStart_ = {};

        forceRefresh();
    }
}

//
// Public functions
//

void AbstractLogView::updateData()
{
    LOG_DEBUG << "AbstractLogView::updateData";

    ++updateDataCountForTest_;
    visibleLineMapKeyValid_ = false;
    presentedLineCountForTest_ = logData_->getNbLine().get();
    const auto lastLineNumber = LineNumber( logData_->getNbLine().get() );
    refreshMatchSelection();

    // Check the top Line is within range
    if ( firstLine_ >= lastLineNumber ) {
        firstLine_ = 0_lnum;
        firstCol_ = 0_lcol;
        verticalScrollBar()->setValue( 0 );
        horizontalScrollBar()->setValue( 0 );
    }

    // Avoid unsigned underflow when a source is cleared.
    if ( !selection_.hasCapturedPayload() && !selection_.hasStableNavigationAnchor() ) {
        if ( lastLineNumber == 0_lnum ) {
            selection_.clear();
        }
        else {
            selection_.crop( lastLineNumber - 1_lcount );
        }
    }

    // Invalidate cached column count - file size change affects nbDigitsInLineNumber
    // which affects leftMarginPx_ in drawTextArea()
    cachedVisibleColsValid_ = false;

    // Adapt the scroll bars to the new content
    updateScrollBars();

    // Reset the QuickFind in case we have new stuff to search into
    quickFind_->resetLimits();

    if ( followMode_ )
        jumpToBottom();

    // Update the overview if we have one
    if ( overview_ != nullptr ) {
        // Calculate the index of the last line shown
        const LineNumber lastLine = qMin( lastLineNumber, firstLine_ + getNbVisibleLines() );
        overview_->updateCurrentPosition( firstLine_, lastLine );
    }

    forceRefresh();
}

void AbstractLogView::updateData( LineNumber searchStart, LineNumber searchEnd )
{
    searchStart_ = searchStart;
    searchEnd_ = searchEnd;
    updateData();
}

void AbstractLogView::updateFont( const QFont& font )
{
    configuredFont_ = font;
    setFont( font );
    pixmapFontMetrics_ = pixmapFontMetrics( font );
    // Invalidate cached column count - font change affects charWidth_
    cachedVisibleColsValid_ = false;
    updateDisplaySize();
    update();
}

void AbstractLogView::updateDisplaySize()
{
    // Font is assumed to be mono-space (is restricted by options dialog)
    const auto fontHeight = std::max( pixmapFontMetrics_.height(), 1 );
    const auto lineSpacingPercent = Configuration::get().lineSpacingPercent();
    charHeight_ = std::max(
        static_cast<int>(
            std::ceil( fontHeight * ( static_cast<double>( lineSpacingPercent ) / 100.0 ) ) ),
        1 );
    charWidth_ = textWidth( pixmapFontMetrics_, QString( "m" ) );
    
    // Invalidate cached column count - will be recalculated on next getNbVisibleCols() call
    cachedVisibleColsValid_ = false;

    LOG_DEBUG << "[TextWrap:Resize] updateDisplaySize called"
              << " viewport=" << viewport()->width() << "x" << viewport()->height()
              << " useTextWrap_=" << useTextWrap_
              << " lastLineAligned_=" << lastLineAligned_
              << " followMode_=" << followMode_;

    // Remember if the user was looking at EOF before the size change.  The
    // scrollbar maximum changes with the viewport height, so this must be
    // captured before updateScrollBars() recalculates the range.
    const bool wasBottomAligned = shouldBottomAlignFrame();

    // Update the scroll bars first - this recalculates range based on new viewport size
    updateScrollBars();

    if ( followMode_ )
        jumpToBottom();

    if ( overviewWidget_ )
        overviewWidget_->setGeometry( viewport()->width() + 2, 1, OverviewWidth - 1,
                                      viewport()->height() );

    // Our text area cache is now invalid
    textAreaCache_.invalid_ = true;
    // Reset actual_height_ so it will be recalculated on next draw
    textAreaCache_.actual_height_ = 0;

    // When text wrapping is enabled, we can't pre-calculate the correct pixmap height
    // since wrapped lines have variable heights. Create a null pixmap and let drawTextArea
    // determine the correct size based on actual wrapped content.
    if ( useTextWrap_ ) {
        textAreaCache_.pixmap_ = QPixmap{};
    }
    else {
        textAreaCache_.pixmap_ = QPixmap{
            static_cast<int>( std::ceil( viewport()->width() * viewport()->devicePixelRatio() ) ),
            static_cast<int>( std::ceil( static_cast<int>( getNbVisibleLines().get() ) * charHeight_
                                         * viewport()->devicePixelRatio() ) )
        };
        textAreaCache_.pixmap_.setDevicePixelRatio( viewport()->devicePixelRatio() );
    }

    // If we were aligned to the bottom, we want to stay aligned to the bottom
    // even if the viewport size has changed (which changes the 'lastTopLine').
    if ( wasBottomAligned && !followMode_ ) {
        LOG_DEBUG << "[TextWrap:Resize] Restoring bottom alignment after resize";
        const auto newMax = verticalScrollBar()->maximum();
        // Explicitly set the bottom alignment state.
        // This is needed because setValue() might not trigger scrollContentsBy()
        // if the value doesn't change (e.g., when scrollMax = 0 before and after resize).
        lastLineAligned_ = true;
        firstLine_ = verticalScrollToLineNumber( newMax );
        // Set scroll value to max (might not trigger scrollContentsBy if value unchanged)
        verticalScrollBar()->setValue( newMax );
    }
}

AbstractLogView::PaneMetadata AbstractLogView::paneMetadata() const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    PaneMetadata state;
    state.available = logData_ != nullptr;
    if ( logData_ ) {
        state.sourceRowCount = logData_->getNbLine();
        if ( state.sourceRowCount > 0_lcount ) {
            state.topPresentedRow = getTopLine();
        }
    }
    state.selectedRow = selection_.selectedLine();
    if ( state.selectedRow ) state.selectionKind = "line";
    else if ( selection_.isPortion() ) state.selectionKind = "portion";
    else if ( !selection_.isEmpty() ) state.selectionKind = "lines";
    state.follow = isFollowEnabled();
    state.wrap = isTextWrapEnabled();
    state.visible = isVisible();
    state.focused = hasFocus();
    return state;
}

klogg::ReviewNavigation AbstractLogView::navigateReviewRow( const klogg::LogRowId& identity )
{
    Q_ASSERT( QThread::currentThread() == thread() );
    using Error = klogg::ReviewNavigationError;
    // Native selection disables Follow and can cancel a user's pending copy.
    // Neither is a pane-local side effect: decline rather than interrupt either.
    if ( !logData_ || searchesRetiring_ || followMode_ || selectionStarted_ || matchSelection_
         || ( quickFind_ && quickFind_->isSearchRunning() ) ) return Error::NotAvailable;
    OptionalLineNumber row;
    try {
        row = logData_->rowForIdentity( identity );
        if ( !row || *row >= logData_->getNbLine() || !logData_->isLineCopyable( *row ) )
            return Error::RowNotPresent;
    }
    catch ( ... ) { return Error::NotAvailable; }

    // A human result click forwards newSelection to the main pane, and a
    // scrollbar move can forward mouse hover to its overview. Keep native
    // selection/scroll behavior but do not route those gestures to a peer.
    const QSignalBlocker paneSignals{ this };
    acceptQuickFindResults_ = false;
    selectAndDisplayLine( *row );
    return *row;
}

klogg::LogSnapshot::Ptr AbstractLogView::createPaneSnapshot( klogg::SnapshotScope scope ) const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    return logData_ ? logData_->createReadSnapshot( scope ) : klogg::LogSnapshot::Ptr{};
}

LineNumber AbstractLogView::getTopLine() const
{
    return firstLine_;
}

QString AbstractLogView::getSelectedText() const
{
    ++getSelectedTextCallCount_;
    return selection_.getSelectedText( logData_ );
}

QStringList AbstractLogView::getSelectedLinesText() const
{
    return selection_.getSelectedLinesText( logData_ );
}

bool AbstractLogView::canUseSelectionAsSearchOperand() const
{
    return selection_.canUseAsSearchOperand();
}

void AbstractLogView::selectAll()
{
    cancelMatchSelection();
    if ( logData_->getNbLine() == 0_lcount ) {
        selection_.clear();
    }
    else {
        selection_.selectRange( 0_lnum, LineNumber( logData_->getNbLine().get() ) - 1_lcount );
    }
    forceRefresh();
}

void AbstractLogView::trySelectLine( LineNumber lineToSelect )
{
    if ( lineToSelect >= logData_->getNbLine() ) {
        lineToSelect = lineToSelect - 1_lcount;
    }

    selectAndDisplayLine( lineToSelect );
}

void AbstractLogView::selectAndDisplayLine( LineNumber line )
{
    cancelMatchSelection();
    disableFollow();
    selection_.selectLine( line );
    selectionStartPos_ = FilePosition{ line, 0_lcol };
    selectionCurrentEndPos_ = selectionStartPos_;
    displayLine( line );
    Q_EMIT newSelection( line, 1_lcount, 0_lcol, 0_length );
}

void AbstractLogView::selectPortionAndDisplayLine( LineNumber line, LinesCount nLines,
                                                   LineColumn startCol, LineLength nSymbols )
{
    cancelMatchSelection();
    disableFollow();
    selection_.selectLine( line );
    selectionStartPos_ = FilePosition{ line, startCol };
    selectionCurrentEndPos_ = FilePosition{ line, startCol + nSymbols };
    displayLine( line );
    Q_EMIT newSelection( line, nLines, startCol, nSymbols );
}

// The difference between this function and displayLine() is quite
// subtle: this one always jump, even if the line passed is visible.
void AbstractLogView::jumpToLine( LineNumber line )
{
    // Put the selected line in the middle if possible.
    // When text wrap is enabled, lines can wrap to multiple visual lines, so
    // we use a smaller offset (divide by 4 instead of 2) to ensure the line
    // is actually visible in the upper portion of the viewport.
    const LinesCount::UnderlyingType divisor = useTextWrap_ ? 4 : 2;
    const auto scrollMax = verticalScrollBar()->maximum();
    const auto scrollMaxLine = verticalScrollToLineNumber( scrollMax );

    // In wrap mode, the number of *logical* lines visible is not a reliable proxy for what fits
    // on screen (each line can wrap to many visual rows). Centering by "visibleLines/divisor"
    // can leave the requested line off-screen if earlier lines wrap heavily.
    //
    // To guarantee visibility in wrap mode, place the requested logical line at the top
    // (except for the end-of-file snap-to-bottom case below).
    const auto centerOffset = getNbVisibleLines().get() / divisor;
    auto desiredTopLine = line;
    if ( !useTextWrap_ ) {
        desiredTopLine = line.get() > centerOffset
                             ? LineNumber( line.get() - centerOffset )
                             : 0_lnum;
    }
    const bool snapToBottom = useTextWrap_ && ( line >= scrollMaxLine );
    const auto newTopLine = snapToBottom ? scrollMaxLine : desiredTopLine;

    // This will also trigger a scrollContents event
    const int newScrollValue = snapToBottom ? scrollMax : lineNumberToVerticalScroll( newTopLine );

    verticalScrollBar()->setValue( newScrollValue );
}

void AbstractLogView::setLineNumbersVisible( bool lineNumbersVisible )
{
    lineNumbersVisible_ = lineNumbersVisible;
    // Invalidate cached column count - line number visibility affects leftMarginPx_
    cachedVisibleColsValid_ = false;
}

void AbstractLogView::setControlsSearchLimits( bool controlsSearchLimits )
{
    controlsSearchLimits_ = controlsSearchLimits;
    // The menu is built once at construction, so re-assert visibility here for
    // hosts that set the flag after construction (folder mode), and again in
    // the right-click prepare block.
    if ( popupMenu_ != nullptr ) {
        setSearchStartAction_->setVisible( controlsSearchLimits_ );
        setSearchEndAction_->setVisible( controlsSearchLimits_ );
        clearSearchLimitAction_->setVisible( controlsSearchLimits_ );
    }
}


void AbstractLogView::setQuickFindPattern( const QuickFindPattern* qfp )
{
    if ( qfp == quickFindPattern_ ) {
        return;
    }
    if ( quickFindPattern_ != nullptr ) {
        disconnect( quickFindPattern_, SIGNAL( patternUpdated() ), this, SLOT( handlePatternUpdated() ) );
    }
    quickFindPattern_ = qfp;
    if ( quickFindPattern_ != nullptr ) {
        connect( quickFindPattern_, SIGNAL( patternUpdated() ), this, SLOT( handlePatternUpdated() ) );
    }
}

void AbstractLogView::forceRefresh()
{
    ++forceRefreshCountForTest_;
    // Invalidate our cache
    textAreaCache_.invalid_ = true;
    // Invalidate cached column count - forceRefresh may trigger leftMarginPx_ recalculation
    cachedVisibleColsValid_ = false;
    update();
}

LineKind AbstractLogView::lineKind( LineNumber /*lineNumber*/ ) const
{
    // Single-file views have only Data rows; FolderFilteredView overrides this
    // to identify group-header rows.
    return LineKind::Data;
}

void AbstractLogView::setDataSource( const AbstractLogData* newLogData )
{
    if ( searchesRetiring_ ) return;
    auto nextSearch = std::make_unique<QuickFind>( *newLogData );
    stopSearchAndWait();
    invalidateMatchSelection();
    acceptQuickFindResults_ = false;
    delete quickFind_;
    quickFind_ = nextSearch.release();
    logData_ = newLogData;
    connectQuickFindSource();
    bindSourceInterpretation();
    // A new document invalidates the search range inherited from the previous
    // data: the folder main view is built on an empty placeholder, so the
    // inherited range ended at line 0 and every line of a real file rendered as
    // "out of search range" (gray). Span the whole new document, matching the
    // constructor and CrawlerWidget::setSearchLimits(0, getNbLine()).
    searchStart_ = 0_lnum;
    searchEnd_ = LineNumber{ newLogData->getNbLine().get() };
    firstLine_ = 0_lnum;
    firstCol_ = 0_lcol;
    selection_.clear();
    wrappedLinesInfo_.clear();
    verticalScrollBar()->setValue( 0 );
    horizontalScrollBar()->setValue( 0 );
    quickFind_->resetLimits();
    updateScrollBars();
    forceRefresh();
}

void AbstractLogView::setSearchLimits( LineNumber startLine, LineNumber endLine )
{
    // Owners also extend the end on ordinary appends. That must not grow or
    // discard an existing snapshot; explicit user changes invalidate at source.
    if ( startLine != searchStart_ || endLine < searchEnd_ ) {
        invalidateMatchSelection();
    }
    searchStart_ = startLine;
    searchEnd_ = endLine;

    forceRefresh();
}

void AbstractLogView::ensureLineMapFresh()
{
    // Painting and paint-free hit testing publish the same frame geometry.
    // Source/interpretation updates retire it even when the row count is stable;
    // color-only refreshes and unchanged mouse events keep the reusable map.
    const auto key = currentVisibleLineMapKey();
    const bool fontMatches = !useTextWrap_
        || ( wrappedLayoutFont_ && *wrappedLayoutFont_ == pixmapFontMetrics_ );
    if ( visibleLineMapKeyValid_ && !wrappedLinesInfo_.empty()
         && lastVisibleLineMapKey_ == key && fontMatches ) {
        // Scrolling can change the transform without changing a logical row.
        drawingTopOffset_ = drawingOffsetForHeight(
            static_cast<int>( wrappedLinesInfo_.size() ) * charHeight_ );
        return;
    }
    buildVisibleLineMap();
}

AbstractLogView::VisibleLineMapKey AbstractLogView::currentVisibleLineMapKey() const
{
    VisibleLineMapKey key;
    key.logData = logData_;
    key.totalLines = logData_ != nullptr ? logData_->getNbLine().get() : 0;
    key.firstLine = firstLine_.get();
    key.useTextWrap = useTextWrap_;
    key.viewportWidth = viewport()->width();
    key.viewportHeight = textViewportHeight();
    key.charWidth = charWidth_;
    key.charHeight = charHeight_;
    key.lineNumbersVisible = lineNumbersVisible_;
    return key;
}

std::shared_ptr<const WrappedString> AbstractLogView::layoutLine(
    LineNumber line, const QString& text ) const
{
    const QString expanded = untabify( QString{ text } );
    if ( !useTextWrap_ ) {
        return std::make_shared<const WrappedString>(
            expanded, LineLength{ klogg::isize( expanded ) + 1 } );
    }
    const int width = viewport()->width() - leftMarginPx_ - 1;
    if ( wrappedLayoutFont_ && *wrappedLayoutFont_ == pixmapFontMetrics_
         && wrappedLayoutWidth_ == width ) {
        const auto previous = std::lower_bound(
            wrappedLinesInfo_.begin(), wrappedLinesInfo_.end(), line,
            []( const WrappedLineData& row, LineNumber candidate ) {
                return row.lineNumber < candidate;
            } );
        if ( previous != wrappedLinesInfo_.end() && previous->lineNumber == line
             && previous->wrappedString->text() == expanded ) {
            return previous->wrappedString;
        }
    }
    return std::make_shared<const WrappedString>( expanded, width,
        [ this ]( QStringView part ) { return textWidth( pixmapFontMetrics_, part ); } );
}

klogg::vector<AbstractLogView::FrameLine> AbstractLogView::layoutFrame() const
{
    klogg::vector<FrameLine> frame;
    if ( !logData_ || firstLine_ >= logData_->getNbLine() || charHeight_ <= 0 ) {
        return frame;
    }
    const auto available = logData_->getNbLine() - LinesCount{ firstLine_.get() };
    const auto count = std::min( available, getNbVisibleLines() + ( useTextWrap_ ? 1_lcount : 0_lcount ) );
    auto lines = logData_->getLines( firstLine_, count );
    int height = 0;
    for ( size_t index = 0; index < lines.size(); ++index ) {
        const auto line = firstLine_ + LinesCount{ index };
        auto layout = layoutLine( line, lines[ index ] );
        height += charHeight_ * static_cast<int>( layout->wrappedLinesCount() );
        frame.push_back( { line, std::move( lines[ index ] ), std::move( layout ) } );
        if ( useTextWrap_ && !shouldBottomAlignFrame() && height > viewport()->height() ) {
            break;
        }
    }
    return frame;
}

void AbstractLogView::publishLineMap( const klogg::vector<FrameLine>& frame )
{
    wrappedLinesInfo_.clear();
    for ( const auto& line : frame ) {
        for ( size_t row = 0; row < line.layout->wrappedLinesCount(); ++row ) {
            wrappedLinesInfo_.push_back( { line.lineNumber, row, line.layout } );
        }
    }
    wrappedLayoutFont_ = useTextWrap_ ? std::optional<QFontMetrics>{ pixmapFontMetrics_ } : std::nullopt;
    wrappedLayoutWidth_ = viewport()->width() - leftMarginPx_ - 1;
    lastVisibleLineMapKey_ = currentVisibleLineMapKey();
    visibleLineMapKeyValid_ = true;
}

int AbstractLogView::drawingOffsetForHeight( int height ) const
{
    if ( !shouldBottomAlignFrame() ) {
        return -mapPullToFollowLength( followElasticHook_.size() );
    }
    const int availableHeight = textViewportHeight();
    const bool wrappedOverflow = useTextWrap_ && height > availableHeight;
    if ( verticalScrollBar()->maximum() == 0 && !wrappedOverflow ) {
        return 0;
    }
    const int effectiveHeight = height > 0 ? height
        : static_cast<int>( getNbVisibleLines().get() ) * charHeight_;
    return -std::max( 0, effectiveHeight - availableHeight );
}

void AbstractLogView::buildVisibleLineMap()
{
    // Test instrumentation: counts every entry into the paint-free rebuild so
    // headless tests can assert the signature cache (in ensureLineMapFresh)
    // suppresses redundant rebuilds across mouse events.
    ++visibleLineMapBuildCount_;

    // Resolve the same frame without a QPainter. Only the margin preamble is
    // needed here; layoutFrame owns the shared wrapping and row-cutoff rules.
    if ( logData_ == nullptr || firstLine_ >= logData_->getNbLine() || charHeight_ <= 0 ) {
        wrappedLinesInfo_.clear();
        return;
    }

    constexpr int SeparatorWidth = 1;
    constexpr int BulletAreaWidth = 11;
    constexpr int LineNumberPadding = 3;

    // Recompute leftMarginPx_ (drawTextArea's preamble sets it during paint; it
    // may still be 0 on a never-painted viewport). getNbVisibleCols guards on
    // leftMarginPx_ > 0, so it must be set before any wrap-width math.
    int contentStartPosX = BulletAreaWidth + SeparatorWidth;
    if ( lineNumbersVisible_ ) {
        const int nbDigitsInLineNumber = countDigits( maxDisplayLineNumber().get() );
        const auto lineNumberWidth = charWidth_ * nbDigitsInLineNumber;
        const auto lineNumberAreaWidth = 2 * LineNumberPadding + lineNumberWidth;
        contentStartPosX += lineNumberAreaWidth;
    }
    leftMarginPx_ = contentStartPosX + SeparatorWidth;
    cachedVisibleColsValid_ = false;

    const auto frame = layoutFrame();
    int height = 0;
    for ( const auto& line : frame ) {
        height += charHeight_ * static_cast<int>( line.layout->wrappedLinesCount() );
    }
    publishLineMap( frame );
    drawingTopOffset_ = drawingOffsetForHeight( height );
}

//
// Private functions
//

// Returns the number of lines visible in the viewport
LinesCount AbstractLogView::getNbVisibleLines() const
{
    return LinesCount(
        static_cast<LinesCount::UnderlyingType>( textViewportHeight() / charHeight_ + 1 ) );
}

int AbstractLogView::textViewportHeight() const
{
    return std::max( 0, viewport()->height() - horizontalScrollBarOverlayHeight() );
}

int AbstractLogView::horizontalScrollBarOverlayHeight() const
{
    if ( horizontalScrollBarPolicy() == Qt::ScrollBarAlwaysOff ) {
        return 0;
    }

    const auto scrollBarHeight = horizontalScrollBar()->sizeHint().height();
    if ( scrollBarHeight <= 0 ) {
        return 0;
    }

    return scrollBarHeight;
}

// Returns the number of columns visible in the viewport
LineLength AbstractLogView::getNbVisibleCols() const
{
    // Use cached value if valid to avoid repeated calculations
    // However, don't use cache if leftMarginPx_ hasn't been set yet (still 0)
    // This prevents caching incorrect values during initialization before drawTextArea() runs
    if ( cachedVisibleColsValid_ && leftMarginPx_ > 0 ) {
        return cachedVisibleCols_;
    }
    
    // On macOS, scrollbars can auto-hide while still being functionally present (range > 0),
    // so isVisible() is not stable. Reserve scrollbar width based on range to keep wrapping stable.
    const bool reserveVScroll = ( verticalScrollBar()->maximum() > 0 )
        && ( verticalScrollBarPolicy() != Qt::ScrollBarAlwaysOff );
    const int scrollBarWidth = reserveVScroll ? verticalScrollBar()->sizeHint().width() : 0;

    cachedVisibleCols_
        = LineLength{ ( viewport()->width() - leftMarginPx_ - scrollBarWidth ) / charWidth_ + 1 };
    // Only cache if leftMarginPx_ has been set (not 0), otherwise recalculate on next call
    cachedVisibleColsValid_ = ( leftMarginPx_ > 0 );
    return cachedVisibleCols_;
}

// Converts the mouse x, y coordinates to the line number in the file
OptionalLineNumber AbstractLogView::convertCoordToLine( int yPos ) const
{
    // Report the row under the cursor, or nullopt if the click falls outside the
    // rendered rows (above the first row or below the last row's bottom).
    //
    // This used to CLAMP out-of-range clicks to the last visible row. That made
    // a blank-space click below the content resolve to the last row -- in folder
    // mode (after Collapse All) the last row is a group Header, so the click
    // fired headerClicked and expanded the last file's group. It also caused a
    // latent phantom last-line selection on single-file/live-log blank-space
    // clicks. Returning nullopt makes blank space a no-op for every view.
    //
    // Integer division keeps in-row clicks correct: a click within the last row
    // (y in [top+(n-1)*charH, top+n*charH)) yields offsetLines == n-1 (returned);
    // only a click strictly below the last row's bottom yields offsetLines == n
    // (nullopt). Drag/auto-scroll use convertCoordToFilePos (independent clamp),
    // so they are unaffected.
    if ( wrappedLinesInfo_.empty() || charHeight_ <= 0 ) {
        return OptionalLineNumber{};
    }

    const int offsetPx = yPos - drawingTopOffset_;
    const int offsetLines = offsetPx / charHeight_;
    if ( offsetLines < 0
         || offsetLines >= static_cast<int>( wrappedLinesInfo_.size() ) ) {
        return OptionalLineNumber{};
    }

    return wrappedLinesInfo_[ static_cast<size_t>( offsetLines ) ].lineNumber;
}

// Converts the mouse x, y coordinates to the char coordinates (in the file)
// This function ensure the pos exists in the file.
FilePosition AbstractLogView::convertCoordToFilePos( const QPoint& pos ) const
{
    if ( wrappedLinesInfo_.empty() ) {
        return FilePosition{ 0_lnum, 0_lcol };
    }

    const int offsetPx = pos.y() - drawingTopOffset_;
    const int offsetLines = offsetPx / charHeight_;
    const auto wrappedLineInfoIndex = static_cast<size_t>( std::clamp(
        offsetLines, 0, static_cast<int>( wrappedLinesInfo_.size() ) - 1 ) );

    const auto [ lineIndex, wrappedLineIndex, wrappedString ]
        = wrappedLinesInfo_[ wrappedLineInfoIndex ];

    auto clampedLineIndex = lineIndex;
    if ( clampedLineIndex >= logData_->getNbLine() ) {
        clampedLineIndex = LineNumber( logData_->getNbLine().get() ) - 1_lcount;
    }

    const WrappedString::WrappedStringPart lineText = wrappedString->unwrappedLine();

    if ( lineText.size() <= 1 ) {
        return FilePosition{ clampedLineIndex, 0_lcol };
    }

    const WrappedString::WrappedStringPart visibleText
        = useTextWrap_ ? wrappedString->wrappedLine( wrappedLineIndex )
                       : lineText.mid( firstCol_.get(), getNbVisibleCols().get() );

    klogg::vector<LineColumn> possibleColumns( static_cast<size_t>( visibleText.size() ) );
    klogg::vector<int> columnsWidth( static_cast<size_t>( visibleText.size() ), -1 );
    std::iota( possibleColumns.begin(), possibleColumns.end(), 0_lcol );

    const auto columnIt = std::lower_bound(
        possibleColumns.cbegin(), possibleColumns.cend(), pos,
        [ this, &visibleText, &columnsWidth ]( LineColumn c, const QPoint& p ) {
            const size_t columnIndex = static_cast<size_t>( c.get() );
            if ( columnsWidth[ columnIndex ] == -1 ) {
                columnsWidth[ columnIndex ]
                    = textWidth( pixmapFontMetrics_, visibleText.left( c.get() ) ) + leftMarginPx_;
            }

            return columnsWidth[ columnIndex ] < p.x();
        } );

    const auto length
        = LineColumn{ type_safe::narrow_cast<LineColumn::UnderlyingType>( visibleText.size() ) };

    auto column = ( columnIt != possibleColumns.end() ? *columnIt : length ) - 1_length;
    if ( useTextWrap_ ) {
        for ( auto i = 0u; i < wrappedLineIndex; ++i ) {
            column += LineLength{ type_safe::narrow_cast<LineLength::UnderlyingType>(
                wrappedString->wrappedLine( i ).size() ) };
        }
    }
    else {
        column += LineLength{ firstCol_.get() };
    }

    const auto maxColumn
        = LineColumn( type_safe::narrow_cast<LineColumn::UnderlyingType>( std::min(
              lineText.size(), static_cast<decltype( lineText.size() )>(
                                   std::numeric_limits<LineColumn::UnderlyingType>::max() ) ) ) )
          - 1_length;

    column = std::clamp( column, 0_lcol, maxColumn );

    LOG_DEBUG << "AbstractLogView::convertCoordToFilePos col=" << column
              << " line=" << clampedLineIndex;
    return FilePosition{ clampedLineIndex, column };
}

// Makes the widget adjust itself to display the passed line.
// Doing so, it will throw itself a scrollContents event.
void AbstractLogView::displayLine( LineNumber line )
{
    // When text wrap is enabled, the check for "line is on screen" is unreliable
    // because wrapped lines take up more vertical space than getNbVisibleLines() accounts for.
    // Always call jumpToLine() to ensure correct positioning in text wrap mode.
    if ( useTextWrap_ ) {
        jumpToLine( line );
    }
    else {
        // If the line is already on the screen (non-wrap mode)
        if ( ( line >= firstLine_ ) && ( line < ( firstLine_ + getNbVisibleLines() ) ) ) {
            // Invalidate our cache
            forceRefresh();
        }
        else {
            jumpToLine( line );
        }
    }

    const auto portion = selection_.getPortionForLine( line );
    if ( portion.isValid() ) {
        horizontalScrollBar()->setValue( type_safe::narrow_cast<int>(
            portion.endColumn().get() - getNbVisibleCols().get() + 1 ) );
    }
}

// Move the selection up and down by the passed number of lines
void AbstractLogView::moveSelection( LinesCount delta, bool isDeltaNegative )
{
    cancelMatchSelection();
    LOG_DEBUG << "AbstractLogView::moveSelection delta=" << delta;

    auto selection = selection_.getLines();
    LineNumber newLine;

    if ( !selection.empty() ) {
        if ( isDeltaNegative )
            newLine = selection.front() - delta;
        else
            newLine = selection.back() + delta;
    }

    if ( newLine >= logData_->getNbLine() ) {
        newLine = LineNumber( logData_->getNbLine().get() ) - 1_lcount;
    }

    // Select and display the new line
    selection_.selectLine( newLine );
    displayLine( newLine );
    selectionStartPos_ = FilePosition{ newLine, 0_lcol };
    selectionCurrentEndPos_ = selectionStartPos_;
    selectionChanged_ = true;
    Q_EMIT newSelection( newLine, selection_.getSelectedLinesCount(), 0_lcol,
                         logData_->getLineLength( newLine ) );
}

// Make the start of the lines visible
void AbstractLogView::jumpToStartOfLine()
{
    horizontalScrollBar()->setValue( 0 );
}

LineLength AbstractLogView::maxLineLength( const klogg::vector<LineNumber>& lines ) const
{
    if ( lines.empty() ) {
        return 0_length;
    }
    const auto longestLine = std::max_element(
        lines.cbegin(), lines.cend(), [ this ]( const auto& lhs, const auto& rhs ) {
            const auto lhsLength = logData_->getLineLength( lhs );
            const auto rhsLength = logData_->getLineLength( rhs );
            return lhsLength < rhsLength;
        } );

    return logData_->getLineLength( LineNumber( *longestLine ) );
}

// Make the end of the lines in the selection visible
void AbstractLogView::jumpToEndOfLine()
{
    const auto selection = selection_.getLines();
    if ( selection.empty() ) {
        return;
    }
    horizontalScrollBar()->setValue( type_safe::narrow_cast<int>( maxLineLength( selection ).get()
                                                                  - getNbVisibleCols().get() ) );
}

// Make the end of the lines on the screen visible
void AbstractLogView::jumpToRightOfScreen()
{
    const auto nbVisibleLines = getNbVisibleLines();

    klogg::vector<LineNumber::UnderlyingType> visibleLinesNumbers( nbVisibleLines.get() );
    std::iota( visibleLinesNumbers.begin(), visibleLinesNumbers.end(), firstLine_.get() );

    klogg::vector<LineNumber> visibleLines( nbVisibleLines.get() );
    std::transform( visibleLinesNumbers.cbegin(), visibleLinesNumbers.cend(), visibleLines.begin(),
                    []( auto number ) { return LineNumber{ number }; } );
    horizontalScrollBar()->setValue( type_safe::narrow_cast<int>(
        maxLineLength( visibleLines ).get() - getNbVisibleCols().get() ) );
}

// Jump to the first line
void AbstractLogView::jumpToTop()
{
    // This will also trigger a scrollContents event
    verticalScrollBar()->setValue( 0 );
    forceRefresh(); // in case the screen hasn't moved
}

// Jump to the last line
void AbstractLogView::jumpToBottom()
{
    const int scrollMax = verticalScrollBar()->maximum();
    const bool alreadyAtMax = verticalScrollBar()->value() == scrollMax;
    // This will also trigger a scrollContents event when the value changes
    verticalScrollBar()->setValue( scrollMax );
    if ( alreadyAtMax && scrollMax > 0 ) {
        // When the scrollbar is already capped at INT_MAX, growing
        // logicalScrollMax_ leaves the widget value unchanged so
        // scrollContentsBy() does not run to advance firstLine_.
        firstLine_ = verticalScrollToLineNumber( scrollMax );
        lastLineAligned_ = true;
        if ( overview_ != nullptr ) {
            const auto lastLine = firstLine_ + getNbVisibleLines();
            overview_->updateCurrentPosition( firstLine_, lastLine );
        }
    }

    forceRefresh();
}

// Select the word under the given position
void AbstractLogView::selectWordAtPosition( const FilePosition& pos )
{
    const QString line = logData_->getExpandedLineString( pos.line() );

    const int clickPos = type_safe::narrow_cast<int>( pos.column().get() );

    const auto isWordSeparator = []( QChar c ) {
        return !c.isLetterOrNumber() && c.category() != QChar::Punctuation_Connector;
    };

    if ( line.isEmpty() || isWordSeparator( line[ clickPos ] ) ) {
        return;
    }

    const auto wordStart
        = std::find_if( line.rbegin() + line.size() - clickPos, line.rend(), isWordSeparator );
    const auto selectionStart = LineColumn{ type_safe::narrow_cast<LineColumn::UnderlyingType>(
        std::distance( line.begin(), wordStart.base() ) ) };

    const auto wordEnd = std::find_if( line.begin() + clickPos, line.end(), isWordSeparator );
    const auto selectionEnd = LineColumn{ type_safe::narrow_cast<LineColumn::UnderlyingType>(
        std::distance( line.begin(), wordEnd ) - 1 ) };

    selection_.selectPortion( pos.line(), selectionStart, selectionEnd );
    updateGlobalSelection();
    forceRefresh();
}

// Update the system global (middle click) selection (X11 only)
void AbstractLogView::updateGlobalSelection()
{
    try {
        auto clipboard = QApplication::clipboard();
        // Updating it only for "non-trivial" (range or portion) selections
        if ( !selection_.isSingleLine() )
            clipboard->setText( selection_.getSelectedText( logData_ ), QClipboard::Selection );
    } catch ( std::exception& err ) {
        LOG_ERROR << "failed to copy data to clipboard " << err.what();
    }
}

void AbstractLogView::selectAndDisplayRange( FilePosition pos )
{
    cancelMatchSelection();
    disableFollow();
    selection_.selectRange( selectionStartPos_.line(), pos.line() );
    selectionCurrentEndPos_ = pos;
    displayLine( pos.line() );
    selectionChanged_ = true;
    Q_EMIT newSelection( pos.line(), selection_.getSelectedLinesCount(), 0_lcol,
                         0_length );
}

void AbstractLogView::setCopyMatchesEnabled( bool enabled )
{
    copyMatchesAction_->setEnabled( enabled );
}

// Create the pop-up menu
void AbstractLogView::createMenu()
{
    copyAction_ = new QAction( tr( "&Copy" ), this );
    // No text as this action title depends on the type of selection
    connect( copyAction_, &QAction::triggered, this, [ this ]( auto ) { this->copy(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    copyWithLineNumbersAction_ = new QAction( tr( "Copy with Line Numbers" ), this );
    // No text as this action title depends on the type of selection
    connect( copyWithLineNumbersAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->copyWithLineNumbers(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    copyMatchesAction_ = new QAction( tr( "Copy Matches" ), this );
    copyMatchesAction_->setObjectName( QStringLiteral( "copyMatchesAction" ) );
    copyMatchesAction_->setStatusTip(
        tr( "Copy all match fragments from the current filter results" ) );
    copyMatchesAction_->setEnabled( false );
    connect( copyMatchesAction_, &QAction::triggered, this,
             &AbstractLogView::copyMatchesRequested );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    markAction_ = new QAction( tr( "Add Line Mark" ), this );
    connect( markAction_, &QAction::triggered, this, [ this ]( auto ) { this->markSelected(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    deleteMarkAction_ = new QAction( tr( "Delete Line Mark" ), this );
    connect( deleteMarkAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->deleteMarksSelected(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    saveToFileAction_ = new QAction( tr( "Save to File..." ), this );
    connect( saveToFileAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->saveToFile(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    saveSelectedToFileAction_ = new QAction( tr( "Save Selected to File..." ), this );
    connect( saveSelectedToFileAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->saveSelectedToFile(); } );

    // For '#' and '*', shortcuts doesn't seem to work but
    // at least it displays them in the menu, we manually handle those keys
    // as keys event anyway (in keyPressEvent).
    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    findNextAction_ = new QAction( tr( "Find &Next" ), this );
    findNextAction_->setShortcut( Qt::Key_Asterisk );
    findNextAction_->setStatusTip( tr( "Find the next occurrence" ) );
    connect( findNextAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->findNextSelected(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    findPreviousAction_ = new QAction( tr( "Find &Previous" ), this );
    findPreviousAction_->setShortcut( tr( "/" ) );
    findPreviousAction_->setStatusTip( tr( "Find the previous occurrence" ) );
    connect( findPreviousAction_, &QAction::triggered,
             [ this ]( auto ) { this->findPreviousSelected(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    replaceSearchAction_ = new QAction( tr( "&Replace Search" ), this );
    replaceSearchAction_->setStatusTip( tr( "Replace the search expression with the selection" ) );
    connect( replaceSearchAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->replaceSearch(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    addToSearchAction_ = new QAction( tr( "&Add to Search" ), this );
    addToSearchAction_->setStatusTip( tr( "Add the selection to the current search" ) );
    connect( addToSearchAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->addToSearch(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    excludeFromSearchAction_ = new QAction( tr( "&Exclude from Search" ), this );
    excludeFromSearchAction_->setStatusTip( tr( "Excludes the selection from search" ) );
    connect( excludeFromSearchAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->excludeFromSearch(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    setSearchStartAction_ = new QAction( tr( "Set Search Start" ), this );
    setSearchStartAction_->setObjectName( QStringLiteral( "setSearchStartAction" ) );
    connect( setSearchStartAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->setSearchStart(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    setSearchEndAction_ = new QAction( tr( "Set Search End" ), this );
    setSearchEndAction_->setObjectName( QStringLiteral( "setSearchEndAction" ) );
    connect( setSearchEndAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->setSearchEnd(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    clearSearchLimitAction_ = new QAction( tr( "Clear Search Limits" ), this );
    clearSearchLimitAction_->setObjectName( QStringLiteral( "clearSearchLimitAction" ) );
    connect( clearSearchLimitAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->clearSearchLimits(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    setSelectionStartAction_ = new QAction( tr( "Set Selection Start" ), this );
    connect( setSelectionStartAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->setSelectionStart(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    setSelectionEndAction_ = new QAction( tr( "Set Selection End" ), this );
    connect( setSelectionEndAction_, &QAction::triggered, this,
             [ this ]( auto ) { this->setSelectionEnd(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    saveDefaultSplitterSizesAction_ = new QAction( tr( "Save Splitter Position" ), this );
    connect( saveDefaultSplitterSizesAction_, &QAction::triggered, this,
             [ this ]( auto ) { Q_EMIT saveDefaultSplitterSizes(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    sendToScratchpadAction_ = new QAction( tr( "Send to Scratchpad" ), this );
    connect( sendToScratchpadAction_, &QAction::triggered, this,
             [ this ]( auto ) { Q_EMIT sendSelectionToScratchpad(); } );

    // QObject parentage owns this action.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    replaceInScratchpadAction_ = new QAction( tr( "Replace Scratchpad" ), this );
    connect( replaceInScratchpadAction_, &QAction::triggered, this,
             [ this ]( auto ) { Q_EMIT replaceScratchpadWithSelection(); } );

    popupMenu_ = new QMenu( this );
    connect( popupMenu_, &QMenu::aboutToShow, this, &AbstractLogView::contextMenuAboutToShow );
    // popupMenu_ owns the submenu through QObject parentage.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    highlightersMenu_ = new HighlightersMenu( tr( "Highlighters" ), popupMenu_ );
    popupMenu_->addMenu( highlightersMenu_ );
    colorLabelsMenu_ = popupMenu_->addMenu( tr( "Color Labels" ) );

    popupMenu_->addSeparator();
    popupMenu_->addAction( markAction_ );
    popupMenu_->addAction( deleteMarkAction_ );
    popupMenu_->addSeparator();
    popupMenu_->addAction( copyAction_ );
    popupMenu_->addAction( copyWithLineNumbersAction_ );
    popupMenu_->addAction( copyMatchesAction_ );
    popupMenu_->addAction( sendToScratchpadAction_ );
    popupMenu_->addAction( replaceInScratchpadAction_ );
    popupMenu_->addSeparator();
    popupMenu_->addAction( findNextAction_ );
    popupMenu_->addAction( findPreviousAction_ );
    popupMenu_->addSeparator();
    popupMenu_->addAction( replaceSearchAction_ );
    popupMenu_->addAction( addToSearchAction_ );
    popupMenu_->addAction( excludeFromSearchAction_ );
    popupMenu_->addSeparator();
    popupMenu_->addAction( setSearchStartAction_ );
    popupMenu_->addAction( setSearchEndAction_ );
    popupMenu_->addAction( clearSearchLimitAction_ );
    popupMenu_->addSeparator();
    popupMenu_->addAction( setSelectionStartAction_ );
    popupMenu_->addAction( setSelectionEndAction_ );
    popupMenu_->addSeparator();
    popupMenu_->addAction( saveDefaultSplitterSizesAction_ );
    popupMenu_->addAction( saveToFileAction_ );
    popupMenu_->addAction( saveSelectedToFileAction_ );
}

void AbstractLogView::considerMouseHovering( int xPos, int yPos )
{
    const auto line = convertCoordToLine( yPos );
    if ( ( xPos < leftMarginPx_ ) && ( line.has_value() ) && ( *line < logData_->getNbLine() ) ) {
        // Mouse moved in the margin, send event up
        // (possibly to highlight the overview)
        if ( line != lastHoveredLine_ ) {
            LOG_DEBUG << "Mouse moved in margin line: " << *line;
            Q_EMIT mouseHoveredOverLine( *line );
            lastHoveredLine_ = line;
        }
    }
    else {
        if ( lastHoveredLine_.has_value() ) {
            Q_EMIT mouseLeftHoveringZone();
            lastHoveredLine_ = {};
        }
    }
}

AbstractLogView::WrappedBottomFrame AbstractLogView::getWrappedBottomFrame() const
{
    const LinesCount visibleLines = getNbVisibleLines();

    // "Unknown, assume fits" fallbacks for callers that run before the wrap
    // layout is available (pre-first-paint) or without wrap enabled.
    if ( !useTextWrap_ || leftMarginPx_ == 0 ) {
        return { visibleLines, false };
    }

    const LineLength visibleColumns = getNbVisibleCols();

    const auto totalLines = logData_->getNbLine();
    if ( totalLines.get() == 0 ) {
        return { LinesCount{ 0 }, false };
    }

    // Ensure we have valid column count (can happen during initialization)
    if ( visibleColumns.get() <= 0 ) {
        LOG_DEBUG << "[TextWrap:Calc] getWrappedBottomFrame: invalid visibleColumns="
                  << visibleColumns.get() << ", returning visibleLines";
        return { visibleLines, false };
    }

    LinesCount wrappedLinesCount{ 0 };
    LinesCount frameLines{ 0 };
    bool contentOverflows = false;
    LineNumber unwrappedLineNumber{ totalLines.get() - 1 };

    // Count from bottom: how many unwrapped lines the bottom frame holds when
    // the viewport is filled with wrapped lines. The frame's top line is
    // counted even when it only partially fits, so the frame stays filled.
    while ( wrappedLinesCount < visibleLines ) {
        const auto wrapped = layoutLine( unwrappedLineNumber, logData_->getLineString( unwrappedLineNumber ) );
        const auto thisLineWrappedCount = LinesCount(
            type_safe::narrow_cast<LinesCount::UnderlyingType>( wrapped->wrappedLinesCount() ) );

        if ( wrappedLinesCount + thisLineWrappedCount > visibleLines ) {
            // The frame's top line does not fully fit: the wrapped document is
            // taller than the viewport even if every logical line ended up
            // inside the frame count.
            frameLines++;
            contentOverflows = true;
            break;
        }

        wrappedLinesCount += thisLineWrappedCount;
        frameLines++;

        if ( unwrappedLineNumber.get() == 0 ) {
            // Every logical line fully inside the frame: content fits.
            return { frameLines, false };
        }
        unwrappedLineNumber--;
    }

    // Stopped before reaching the first line: lines above the frame remain.
    contentOverflows = true;

    LOG_DEBUG << "[TextWrap:Calc] getWrappedBottomFrame:"
              << " totalLines=" << totalLines.get()
              << " visibleLines=" << visibleLines.get()
              << " visibleColumns=" << visibleColumns.get()
              << " frameLines=" << frameLines.get()
              << " contentOverflows=" << contentOverflows;

    return { frameLines, contentOverflows };
}

void AbstractLogView::updateScrollBars()
{
    const LinesCount visibleLines = getNbVisibleLines();
    const auto totalLines = logData_->getNbLine();

    // Store scrollbar visibility before any calculations to detect changes
    const bool scrollBarWasVisible = verticalScrollBar()->isVisible();

    // Track if scrollbar visibility changed during calculation
    // This is needed because visibility can change multiple times (e.g., visible -> hidden -> visible)
    // and we need to invalidate cache even if final state matches initial state
    bool scrollBarVisibilityChanged = false;

    // Derive the wrap-mode range from the bottom-frame composition: every
    // logical line above the frame gets one scroll step, plus one extra step
    // when the whole document fits the frame count but the wrapped content
    // still overflows (the frame's top line is clipped -- without the extra
    // step an empty range would leave the clipped rows unreachable).
    static constexpr auto maxScrollBarRange
        = static_cast<uint64_t>( std::numeric_limits<int>::max() );
    const auto wrapLogicalMax = [totalLines]( const WrappedBottomFrame& frame ) -> uint64_t {
        if ( totalLines > frame.frameLines ) {
            return ( totalLines - frame.frameLines ).get();
        }
        if ( frame.contentOverflows ) {
            return 1;
        }
        return 0;
    };

    uint64_t logicalMax = 0;
    int scrollMax = 0;
    if ( useTextWrap_ && leftMarginPx_ > 0 ) {
        // Wrap mode: the range reflects the WRAPPED document height, not the
        // logical line count -- a few long lines can overflow the viewport
        // without ever reaching it in count, so no totalLines >= visibleLines
        // gate applies here. The iterative loop resolves the circular
        // dependency between scrollbar visibility and the visible-column count
        // (a appearing scrollbar shrinks the text area, rewrapping taller).
        // Maximum iterations to prevent infinite loops (should rarely exceed 2-3).
        constexpr int maxIterations = 10;
        bool previousVisibility = scrollBarWasVisible;

        logicalMax = wrapLogicalMax( getWrappedBottomFrame() );
        logicalScrollMax_ = logicalMax;
        scrollMax = static_cast<int>( std::min( logicalMax, maxScrollBarRange ) );

        for ( int iteration = 0; iteration < maxIterations; ++iteration ) {
            // Set range to determine actual scrollbar visibility
            verticalScrollBar()->setRange( 0, scrollMax );

            // Check if visibility changed
            const bool currentVisibility = verticalScrollBar()->isVisible();
            if ( currentVisibility == previousVisibility ) {
                // Visibility stabilized - we're done
                break;
            }

            // Visibility changed - invalidate cache and recalculate
            scrollBarVisibilityChanged = true;
            cachedVisibleColsValid_ = false;

            // Recalculate the bottom frame with correct scrollbar visibility
            logicalMax = wrapLogicalMax( getWrappedBottomFrame() );
            logicalScrollMax_ = logicalMax;
            scrollMax = static_cast<int>( std::min( logicalMax, maxScrollBarRange ) );
            previousVisibility = currentVisibility;
        }
    }
    else if ( useTextWrap_ ) {
        // leftMarginPx_ not initialized - use simple logical calculation as
        // fallback. This happens during initialization before drawTextArea()
        // sets leftMarginPx_; the deferred pendingScrollBarUpdate_ path
        // recomputes the real wrapped range after the first paint. The
        // subtraction must be done in SIGNED math: LinesCount is uint64_t, so
        // totalLines < visibleLines would underflow to a huge range.
        logicalMax = totalLines > visibleLines ? ( totalLines - visibleLines ).get() : 0;
        logicalScrollMax_ = logicalMax;
        scrollMax = static_cast<int>( std::min( logicalMax, maxScrollBarRange ) );
        verticalScrollBar()->setRange( 0, scrollMax );
        // Check if visibility changed after setting range
        if ( scrollBarWasVisible != verticalScrollBar()->isVisible() ) {
            scrollBarVisibilityChanged = true;
        }
    }
    else if ( totalLines >= visibleLines ) {
        logicalMax = ( totalLines - visibleLines ).get();
        logicalScrollMax_ = logicalMax;
        scrollMax = static_cast<int>( std::min( logicalMax, maxScrollBarRange ) );
        verticalScrollBar()->setRange( 0, scrollMax );
        // Check if visibility changed after setting range
        if ( scrollBarWasVisible != verticalScrollBar()->isVisible() ) {
            scrollBarVisibilityChanged = true;
        }
    }
    else {
        // No scrolling needed - ensure range is (0,0)
        logicalScrollMax_ = 0;
        verticalScrollBar()->setRange( 0, 0 );
        // Check if visibility changed after setting range to (0,0)
        if ( scrollBarWasVisible != verticalScrollBar()->isVisible() ) {
            scrollBarVisibilityChanged = true;
        }
    }

    const auto scaledPageStep = std::max(
        1, static_cast<int>( std::round( static_cast<double>( visibleLines.get() )
                                         * verticalScrollMultiplicator() ) ) );
    verticalScrollBar()->setPageStep( scaledPageStep );
    
    // Calculate visibleColumns after setRange() to ensure correct scrollbar width
    // setRange() may show/hide the scrollbar based on range (0,0) vs (0,>0)
    // which affects the available width for columns calculation
    // If visibility changed at any point during calculation, invalidate cache and recalculate
    // This handles cases where visibility changes multiple times (e.g., visible -> hidden -> visible)
    // and ensures cache is invalidated even if final state matches initial state
    if ( scrollBarVisibilityChanged ) {
        cachedVisibleColsValid_ = false;
    }
    
    // Check if leftMarginPx_ has been initialized before calculating horizontal scrollbar
    // If not initialized (still 0), skip horizontal scrollbar calculation to avoid
    // using incorrect column count. This happens during initialization before drawTextArea()
    // sets leftMarginPx_. The horizontal scrollbar will be correctly calculated after
    // the first paint event when leftMarginPx_ is set.
    if ( leftMarginPx_ > 0 ) {
        const LineLength visibleColumns = getNbVisibleCols();

        int64_t hScrollMaxValue = 0;
        if ( !useTextWrap_ && logData_->getMaxLength().get() >= visibleColumns.get() ) {
            hScrollMaxValue = logData_->getMaxLength().get() - visibleColumns.get() + 1;
        }

        hScrollMaxValue
            = std::min( hScrollMaxValue, static_cast<int64_t>( std::numeric_limits<int>::max() ) );

        horizontalScrollBar()->setRange( 0, type_safe::narrow_cast<int>( hScrollMaxValue ) );
        horizontalScrollBar()->setPageStep(
            type_safe::narrow_cast<int>( visibleColumns.get() * 7 / 8 ) );
    }
    else {
        // leftMarginPx_ not initialized - skip horizontal scrollbar calculation
        // This prevents using incorrect column count (calculated with leftMarginPx_ = 0)
        // The horizontal scrollbar will be correctly calculated after the first paint event
        horizontalScrollBar()->setRange( 0, 0 );
    }

    // The pull-to-follow tension only has meaning while the view sits at the end
    // of a scrollable range. Enforce that invariant here so a collapsing data set
    // (new search, filter switch, truncation) or leaving the bottom can never
    // strand residual tension -- a stale pull both paints the pull-to-follow bar
    // over empty space and makes wheelEvent swallow scrolls it cannot drain.
    if ( verticalScrollBar()->maximum() == 0
         || verticalScrollBar()->value() < verticalScrollBar()->maximum() ) {
        followElasticHook_.resetTension();
    }
}

void AbstractLogView::drawTextArea( QPaintDevice* paintDevice )
{
    paintedTextUnitsForTest_ = 0;
    const auto dpr = viewport()->devicePixelRatioF();

    if ( !useTextWrap_ && paintDevice == &textAreaCache_.pixmap_ ) {
        const int requiredPixW = static_cast<int>( std::ceil( viewport()->width() * dpr ) );
        const int requiredPixH = static_cast<int>(
            std::ceil( static_cast<int>( getNbVisibleLines().get() ) * charHeight_ * dpr ) );

        const bool needsRecreate = textAreaCache_.pixmap_.isNull()
            || ( textAreaCache_.pixmap_.devicePixelRatioF() != dpr )
            || ( textAreaCache_.pixmap_.width() != requiredPixW )
            || ( textAreaCache_.pixmap_.height() != requiredPixH );

        if ( needsRecreate ) {
            textAreaCache_.pixmap_ = QPixmap{ requiredPixW, requiredPixH };
            textAreaCache_.pixmap_.setDevicePixelRatio( dpr );
        }
    }

    // Cache a viewport-sized window, not every wrapped row of a long record.
    // The logical origin below preserves bottom alignment without a giant pixmap.
    if ( useTextWrap_ && paintDevice == &textAreaCache_.pixmap_ ) {
        static constexpr int MinWrapCacheHeightPx = 512;
        const int estimatedHeight = std::max( viewport()->height() * 2, MinWrapCacheHeightPx );
        // Add charWidth_ padding to prevent last-character clipping from font rounding
        const int requiredPixW = static_cast<int>( std::ceil( ( viewport()->width() + charWidth_ ) * dpr ) );
        const int requiredPixH = static_cast<int>( std::ceil( estimatedHeight * dpr ) );

        const bool needsRecreate = textAreaCache_.pixmap_.isNull()
            || ( textAreaCache_.pixmap_.devicePixelRatioF() != dpr )
            || ( textAreaCache_.pixmap_.width() != requiredPixW )
            || ( textAreaCache_.pixmap_.height() != requiredPixH );

        if ( needsRecreate ) {
            textAreaCache_.pixmap_ = QPixmap{ requiredPixW, requiredPixH };
            textAreaCache_.pixmap_.setDevicePixelRatio( dpr );
        }
    }
    // LOG_DEBUG << "devicePixelRatio: " << viewport()->devicePixelRatio();
    // LOG_DEBUG << "viewport size: " << viewport()->size().width();
    // LOG_DEBUG << "pixmap size: " << textPixmap.width();
    // Repaint the viewport
    auto painter = pixmapPainter( paintDevice, configuredFont_ );
    // LOG_DEBUG << "font: " << viewport()->font().family().toStdString();
    // LOG_DEBUG << "font painter: " << painter->font().family().toStdString();

    const int fontHeight = charHeight_;
    const int fontAscent = painter->fontMetrics().ascent();

    const int paintDeviceHeight
        = static_cast<int>( std::floor( paintDevice->height() / viewport()->devicePixelRatio() ) );
    const int paintDeviceWidth
        = static_cast<int>( std::floor( paintDevice->width() / viewport()->devicePixelRatio() ) );

    const QPalette& palette = viewport()->palette();
    const HighlighterSet& highlighterSet = HighlighterSetCollection::get().currentActiveSet();
    const auto& quickHighlighters = HighlighterSetCollection::get().quickHighlighters();
    QColor foreColor, backColor;

    static const QBrush normalBulletBrush = QBrush( Qt::white );
    static const QBrush matchBulletBrush = QBrush( Qt::red );
    static const QBrush markBrush = QBrush( "dodgerblue" );
    static const QBrush markedMatchBrush = QBrush( "violet" );

    static constexpr int SeparatorWidth = 1;
    static constexpr int BulletAreaWidth = 11;
    static constexpr int ContentMarginWidth = 1;
    static constexpr int LineNumberPadding = 3;

    // First check the lines to be drawn are within range (might not be the case if
    // the file has just changed)
    const auto linesInFile = logData_->getNbLine();

    if ( firstLine_ >= linesInFile )
        firstLine_ = LineNumber( linesInFile.get() ? linesInFile.get() - 1 : 0 );

    painter->fillRect( 0, 0, paintDeviceWidth, paintDeviceHeight,
                       palette.color( QPalette::Window ) );

    // First draw the bullet left margin
    painter->setPen( palette.color( QPalette::Text ) );
    painter->fillRect( 0, 0, BulletAreaWidth, paintDeviceHeight, Qt::darkGray );

    // Column at which the content should start (pixels)
    int contentStartPosX = BulletAreaWidth + SeparatorWidth;

    // This is also the bullet zone width, used for marking clicks
    bulletZoneWidthPx_ = contentStartPosX;

    // Update the length of line numbers
    const int nbDigitsInLineNumber = countDigits( maxDisplayLineNumber().get() );

    // Draw the line numbers area
    int lineNumberAreaStartX = 0;
    if ( lineNumbersVisible_ ) {
        const auto lineNumberWidth = charWidth_ * nbDigitsInLineNumber;
        const auto lineNumberAreaWidth = 2 * LineNumberPadding + lineNumberWidth;
        lineNumberAreaStartX = contentStartPosX;

        painter->setPen( palette.color( QPalette::Text ) );
        painter->fillRect( contentStartPosX - SeparatorWidth, 0,
                           lineNumberAreaWidth + SeparatorWidth, paintDeviceHeight, Qt::darkGray );

        painter->drawLine( contentStartPosX + lineNumberAreaWidth - SeparatorWidth, 0,
                           contentStartPosX + lineNumberAreaWidth - SeparatorWidth,
                           paintDeviceHeight );

        // Update for drawing the actual text
        contentStartPosX += lineNumberAreaWidth;
    }
    else {
        painter->fillRect( contentStartPosX - SeparatorWidth, 0, SeparatorWidth + 1,
                           paintDeviceHeight, palette.color( QPalette::Disabled, QPalette::Text ) );
        // contentStartPosX += SEPARATOR_WIDTH;
    }

    painter->drawLine( BulletAreaWidth, 0, BulletAreaWidth, paintDeviceHeight - 1 );

    // This is the total width of the 'margin' (including line number if any)
    // used for mouse calculation etc...
    const bool leftMarginWasUninitialized = ( leftMarginPx_ == 0 );
    leftMarginPx_ = contentStartPosX + SeparatorWidth;
    
    // Invalidate cached column count - leftMarginPx_ is now correctly calculated
    // This ensures getNbVisibleCols() recalculates with correct leftMarginPx_ value
    // instead of using stale cached value from before leftMarginPx_ was set
    cachedVisibleColsValid_ = false;
    
    // Recalculate nbVisibleCols now that leftMarginPx_ is correctly set
    // This fixes the issue where nbVisibleCols was calculated before leftMarginPx_
    // was set, causing incorrect column count for text rendering
    LineLength nbVisibleCols = getNbVisibleCols();

    const int narrowColumnWidth = std::max(
        1,
        std::min( { charWidth_, pixmapFontMetrics_.averageCharWidth(),
                    textWidth( pixmapFontMetrics_, QStringLiteral( "i" ) ),
                    textWidth( pixmapFontMetrics_, QStringLiteral( "." ) ),
                    textWidth( pixmapFontMetrics_, QStringLiteral( "x" ) ) } ) );
    const LineLength renderColumnOverscan
        = useTextWrap_
              ? 0_length
              : LineLength{ static_cast<LineLength::UnderlyingType>(
                  ( viewport()->width() / narrowColumnWidth ) + 2 ) };

    // If leftMarginPx_ was uninitialized (0) and is now set, we need to recalculate
    // scrollbar ranges. This happens during initialization when updateScrollBars() was
    // called before drawTextArea() set leftMarginPx_. The fallback calculation used
    // unwrapped line counts, which can produce incorrect scrollMax for text wrap mode.
    // In non-wrap mode, the horizontal scrollbar also depends on leftMarginPx_ (via
    // visibleColumns calculation), so we need to recalculate in both modes.
    // 
    // IMPORTANT: Do not call updateScrollBars() directly during paintEvent() as it modifies
    // scrollbar ranges which can trigger additional paint events or cause visual artifacts.
    // Instead, set a flag to defer the update until after paintEvent() completes.
    // This prevents reentrancy issues and works correctly in test environments.
    if ( leftMarginWasUninitialized ) {
        // Set flag to update scrollbars after paintEvent() completes
        // This will be handled in paintEvent() after drawing is complete
        pendingScrollBarUpdate_ = true;
        
        // Note: We cannot recalculate nbVisibleCols here because updateScrollBars() hasn't
        // been called yet. The deferred updateScrollBars() call will handle cache invalidation
        // if scrollbar visibility changes, and the next paintEvent() will recalculate correctly.
    }

    const auto searchStartIndex = lineIndex( searchStart_ );
    const auto searchEndIndex = [ this ] {
        auto index = lineIndex( searchEnd_ );
        if ( searchEnd_ + 1_lcount != displayLineNumber( index ) ) {
            // in filtered view lineIndex for "past the end" returns last line
            // it should not be marked as excluded
            index = index + 1_lcount;
        }

        return index;
    }();

    // Resolve logical geometry once before choosing the cached pixel window.
    // Existing immutable row layouts are reusable only for equal text/font/width.
    const auto frame = layoutFrame();
    int frameHeight = 0;
    for ( const auto& line : frame ) {
        frameHeight += fontHeight * static_cast<int>( line.layout->wrappedLinesCount() );
    }
    textAreaCache_.actual_height_ = frameHeight;
    textAreaCache_.bottom_aligned_ = shouldBottomAlignFrame();
    textAreaCache_.origin_y_ = useTextWrap_ && textAreaCache_.bottom_aligned_
        ? std::max( 0, frameHeight - paintDeviceHeight ) : 0;
    const int paintOrigin = textAreaCache_.origin_y_;
    painter->translate( 0, -paintOrigin );

    const auto highlightPatternMatches = Configuration::get().mainSearchHighlight();
    const auto variateHighlightPatternMatches = Configuration::get().variateMainSearchHighlight();

    std::optional<Highlighter> patternHighlight;
    if ( highlightPatternMatches && !searchPattern_.isBoolean && !searchPattern_.isExclude
         && !searchPattern_.pattern.isEmpty() ) {
        const auto mainSearchBackColor = Configuration::get().mainSearchBackColor();
        patternHighlight = Highlighter{};
        patternHighlight->setHighlightOnlyMatch( true );
        patternHighlight->setVariateColors( variateHighlightPatternMatches );
        patternHighlight->setPattern( searchPattern_.pattern );
        patternHighlight->setIgnoreCase( !searchPattern_.isCaseSensitive );
        patternHighlight->setUseRegex( !searchPattern_.isPlainText );

        patternHighlight->setBackColor( mainSearchBackColor );
        patternHighlight->setForeColor( Qt::black );
    }

    klogg::vector<Highlighter> additionalHighlighters;
    for ( auto i = 0u; i < quickHighlighters_.size(); ++i ) {
        const auto quickHighlighterIndex = static_cast<int>( i );
        if ( quickHighlighterIndex >= quickHighlighters.size() ) {
            LOG_WARNING << "Not enough quickHighlighters configured";
            break;
        }

        const auto quickHighlighter = quickHighlighters.at( quickHighlighterIndex );

        std::transform( quickHighlighters_[ i ].begin(), quickHighlighters_[ i ].end(),
                        std::back_inserter( additionalHighlighters ),
                        [ quickHighlighter ]( const auto& entry ) {
                            Highlighter h{ quicklabel::pattern( entry ), entry.ignoreCase, true,
                                           quickHighlighter.color.foreColor,
                                           quickHighlighter.color.backColor };
                            h.setUseRegex( true );
                            return h;
                        } );
    }

    // Position in pixel of the base line of the line to print
    int yPos = 0;
    klogg::vector<std::pair<QColor, QColor>> highlightColors;
    for ( const auto& frameLine : frame ) {
        const auto lineNumber = frameLine.lineNumber;
        const QString& logLine = frameLine.text;
        const auto& wrappedLineView = *frameLine.layout;
        const int finalLineHeight = fontHeight * static_cast<int>( wrappedLineView.wrappedLinesCount() );
        if ( yPos + finalLineHeight <= paintOrigin || yPos >= paintOrigin + paintDeviceHeight ) {
            yPos += finalLineHeight;
            continue;
        }

        const int xPos = contentStartPosX + ContentMarginWidth;

        const auto isWholeLineSelected = selection_.isLineSelected( lineNumber );

        // Set base colors
        if ( isWholeLineSelected ) {
            foreColor = palette.color( QPalette::HighlightedText );
            backColor = palette.color( QPalette::Highlight );
            painter->setPen( palette.color( QPalette::Text ) );
        }
        else {
            foreColor = palette.color( QPalette::Text );
            backColor = palette.color( QPalette::Base );
        }

        // Apply search range graying for lines outside the search range
        const auto isOutsideSearchRange = shouldApplySearchRangeGraying()
            && ( lineNumber < searchStartIndex || lineNumber >= searchEndIndex );
        if ( !isWholeLineSelected && isOutsideSearchRange ) {
            foreColor = palette.brush( QPalette::Disabled, QPalette::Text ).color();
        }

        // Gather per-source highlight matches and compose them through a single
        // explicit priority + blend contract (see highlightcompose.h). logLine-
        // space sources (ANSI, HighlighterSet, search-match gray, quick
        // highlighters) are mapped to the expanded (untabified) column space;
        // QuickFind is mapped identically; Selection is already in that space. composeLineHighlights
        // is now the ONLY owner of the z-order -- it replaces the scattered
        // addMatches() calls whose implicit order let the gray search match mask
        // configured HighlighterSet colors. On a search-match/highlighter overlap
        // the two are blended instead of one masking the other.
        klogg::vector<HighlightSource> highlightSources;

        const auto toColor = []( quint32 rgb ) {
            return QColor( static_cast<int>( ( rgb >> 16 ) & 0xff ),
                           static_cast<int>( ( rgb >> 8 ) & 0xff ),
                           static_cast<int>( rgb & 0xff ) );
        };
        // Map a logLine-space match into the expanded (untabified) column
        // space. logLine is still alive here: it is moved into expandedLine
        // only after every logLine-space source has been gathered.
        const klogg::MatchTextColumns textColumns{ logLine };
        const auto untabifyMatch = [ &textColumns ]( const HighlightedMatch& match ) {
            const auto start = textColumns.displayColumn( match.startColumn() );
            const auto end = textColumns.displayColumn( match.startColumn() + match.size() );
            return HighlightedMatch{ start, end - start, match.foreColor(), match.backColor() };
        };

        // ANSI color spans (lowest layer). Unset channels inherit the base.
        // ANSI spans come from the raw log content and are file-intrinsic —
        // apply them even to grayed-out lines outside the search range.
        klogg::vector<HighlightedMatch> ansiMatches;
        for ( const auto& span : logData_->getLineAnsiColors( lineNumber ) ) {
            ansiMatches.push_back( HighlightedMatch{
                span.startColumn, span.length,
                span.foreground.has_value() ? toColor( *span.foreground ) : foreColor,
                span.background.has_value() ? toColor( *span.background ) : backColor } );
        }
        std::transform( ansiMatches.begin(), ansiMatches.end(), ansiMatches.begin(),
                        untabifyMatch );
        highlightSources.push_back( { HighlightLayer::Ansi, std::move( ansiMatches ) } );

        if ( !isOutsideSearchRange ) {
            // Search-match gray. Sits BELOW configured highlighters so it no
            // longer masks them; on overlap the two are blended.
            if ( patternHighlight ) {
                klogg::vector<HighlightedMatch> patternMatches;
                patternHighlight->matchLine( logLine, patternMatches );
                std::transform( patternMatches.begin(), patternMatches.end(),
                                patternMatches.begin(), untabifyMatch );
                highlightSources.push_back(
                    { HighlightLayer::SearchMatch, std::move( patternMatches ) } );
            }

            // Configured HighlighterSet rules. matchLine fills a
            // HighlightedMatchRanges; extract its matches for composition.
            HighlightedMatchRanges highlighterMatches;
            const auto highlightType = highlighterSet.matchLine( logLine, highlighterMatches );
            // LineMatch whole-line coloring sets the line's base color (used by
            // the fill rect and any gaps); capture it before extracting matches.
            if ( highlightType == HighlighterMatchType::LineMatch && !isWholeLineSelected ) {
                foreColor = highlighterMatches.front().foreColor();
                backColor = highlighterMatches.front().backColor();
            }
            klogg::vector<HighlightedMatch> highlighterMatchesVec = highlighterMatches.matches();
            std::transform( highlighterMatchesVec.begin(), highlighterMatchesVec.end(),
                            highlighterMatchesVec.begin(), untabifyMatch );
            highlightSources.push_back(
                { HighlightLayer::Highlighter, std::move( highlighterMatchesVec ) } );

            // Quick highlighters / color labels.
            for ( const auto& highlighter : additionalHighlighters ) {
                klogg::vector<HighlightedMatch> patternMatches;
                highlighter.matchLine( logLine, patternMatches );
                std::transform( patternMatches.begin(), patternMatches.end(),
                                patternMatches.begin(), untabifyMatch );
                highlightSources.push_back(
                    { HighlightLayer::QuickHighlighter, std::move( patternMatches ) } );
            }
        }

        // Quick Find uses the same matching text and mapping as Filter.
        klogg::vector<HighlightedMatch> quickFindMatches;
        quickFindPattern_->matchLine( logLine, quickFindMatches );
        std::transform( quickFindMatches.begin(), quickFindMatches.end(),
                        quickFindMatches.begin(), untabifyMatch );
        highlightSources.push_back(
            { HighlightLayer::QuickFind, std::move( quickFindMatches ) } );

        // string to print, cut to fit the length and position of the view
        const QString& expandedLine = wrappedLineView.text();

        // Selection (already in the expanded column space).
        klogg::vector<HighlightedMatch> selectionMatches;
        for ( const auto& portion : selection_.getPortionsForLine( lineNumber ) ) {
            selectionMatches.emplace_back( portion.startColumn(), portion.size(),
                                           palette.color( QPalette::HighlightedText ),
                                           palette.color( QPalette::Highlight ) );
        }
        highlightSources.push_back( { HighlightLayer::Selection, std::move( selectionMatches ) } );

        painter->fillRect( xPos - ContentMarginWidth, yPos, viewport()->width(), finalLineHeight,
                           backColor );

        LineDrawer lineDrawer( backColor );
        auto firstVisibleColumn = std::clamp( useTextWrap_ ? 0_lcol : firstCol_, 0_lcol,
                                              LineColumn{ klogg::isize( expandedLine ) } );
        int firstPaintedRow = 0;
        auto lastVisibleColumn = std::min( LineColumn{ klogg::isize( expandedLine ) },
                                          firstCol_ + nbVisibleCols + renderColumnOverscan );
        if ( useTextWrap_ ) {
            firstPaintedRow = std::max( 0, paintOrigin - yPos ) / std::max( 1, fontHeight );
            const auto paintableRows = static_cast<size_t>(
                ( std::max( 0, paintOrigin + paintDeviceHeight - yPos ) + fontHeight - 1 )
                / std::max( 1, fontHeight ) );
            const auto count = std::min( paintableRows, wrappedLineView.wrappedLinesCount() );
            firstVisibleColumn = 0_lcol;
            lastVisibleColumn = 0_lcol;
            for ( size_t row = 0; row < count; ++row ) {
                const LineLength length{ type_safe::narrow_cast<LineLength::UnderlyingType>(
                    wrappedLineView.wrappedLine( row ).size() ) };
                lastVisibleColumn = lastVisibleColumn + length;
                if ( row < static_cast<size_t>( firstPaintedRow ) ) {
                    firstVisibleColumn = firstVisibleColumn + length;
                }
            }
        }
        HighlightedMatchRanges allHighlights = composeLineHighlights(
            highlightSources, nullptr, HighlightViewport{ firstVisibleColumn, lastVisibleColumn - 1_length } );

        if ( !allHighlights.empty() && !expandedLine.isEmpty() ) {
            // first part without highlight
            if ( allHighlights.front().startColumn() > firstVisibleColumn ) {
                lineDrawer.addChunk( firstVisibleColumn,
                                     allHighlights.front().startColumn() - 1_length, foreColor,
                                     backColor );
            }

            for ( const auto& match : allHighlights.matches() ) {
                const auto matchStart = match.startColumn();

                // a part between two highlight regions
                if ( !lineDrawer.empty() && matchStart - lineDrawer.endColumn() > 1_length ) {
                    lineDrawer.addChunk( lineDrawer.endColumn() + 1_length, matchStart - 1_length,
                                         foreColor, backColor );
                }

                const auto matchEnd = match.endColumn();
                auto matchLengthInString = match.size();
                if ( matchEnd >= LineColumn{ expandedLine.size() } ) {
                    matchLengthInString
                        = LineLength{ klogg::isize( expandedLine ) - match.startColumn().get() };
                }
                if ( matchLengthInString > 0_length ) {
                    lineDrawer.addChunk( match.startColumn(), matchEnd, match.foreColor(),
                                         match.backColor() );
                }
            }

            // last part without highlight
            const auto lastHighlightColumn = allHighlights.back().endColumn();
            if ( lastHighlightColumn + 1_length < lastVisibleColumn ) {
                lineDrawer.addChunk( lastHighlightColumn + 1_length, lastVisibleColumn - 1_length,
                                     foreColor, backColor );
            }
        }
        else {
            lineDrawer.addChunk( firstVisibleColumn, lastVisibleColumn - 1_length, foreColor, backColor );
        }
        lineDrawer.draw( painter.get(), xPos, yPos + firstPaintedRow * fontHeight,
                         viewport()->width(), wrappedLineView, ContentMarginWidth, fontHeight,
                         paintedTextUnitsForTest_ );

        if ( isWholeLineSelected || selection_.getPortionForLine( lineNumber ).isValid() ) {
            auto selectionPen = QPen( palette.color( QPalette::Highlight ) );
            selectionPen.setWidth( 1 );
            painter->setPen( selectionPen );
            painter->drawLine( xPos - ContentMarginWidth + 1, yPos, viewport()->width(), yPos );
            painter->drawLine( xPos - ContentMarginWidth + 1, yPos + finalLineHeight - 1,
                               viewport()->width(), yPos + finalLineHeight - 1 );
        }

        // Then draw the bullet (folder-mode Header rows have no bullet).
        if ( lineKind( lineNumber ) == LineKind::Data ) {
        painter->setPen( Qt::black );
        const int circleSize = 3;
        const int arrowHeight = 4;
        const int middleXLine = BulletAreaWidth / 2;
        const int middleYLine = yPos + ( fontHeight / 2 );

        using LineTypeFlags = AbstractLogData::LineTypeFlags;
        const auto currentLineType = lineType( lineNumber );
        if ( currentLineType.testFlag( LineTypeFlags::Mark ) ) {
            // A pretty arrow if the line is marked
            const QPointF points[ 7 ] = {
                QPointF( 1, middleYLine - 2 ),
                QPointF( middleXLine, middleYLine - 2 ),
                QPointF( middleXLine, middleYLine - arrowHeight ),
                QPointF( BulletAreaWidth - 1, middleYLine ),
                QPointF( middleXLine, middleYLine + arrowHeight ),
                QPointF( middleXLine, middleYLine + 2 ),
                QPointF( 1, middleYLine + 2 ),
            };

            painter->setBrush( currentLineType.testFlag( LineTypeFlags::Match ) ? markedMatchBrush
                                                                                : markBrush );
            painter->drawPolygon( points, 7 );
        }
        else {
            // For pretty circles
            painter->setRenderHint( QPainter::Antialiasing );

            QBrush brush = normalBulletBrush;
            if ( currentLineType.testFlag( LineTypeFlags::Match ) )
                brush = matchBulletBrush;
            painter->setBrush( brush );
            painter->drawEllipse( middleXLine - circleSize, middleYLine - circleSize,
                                  circleSize * 2, circleSize * 2 );
        }
        } // end Data-only bullet draw

        // Draw the line number (Header rows have no line number).
        if ( lineNumbersVisible_ && lineKind( lineNumber ) == LineKind::Data ) {
            static const QString lineNumberFormat( "%1" );
            const QString& lineNumberStr = lineNumberFormat.arg(
                displayLineNumber( lineNumber ).get(), nbDigitsInLineNumber );
            painter->setPen( Qt::white );
            painter->drawText( lineNumberAreaStartX + LineNumberPadding, yPos + fontAscent,
                               lineNumberStr );
        }
        yPos += finalLineHeight;
    }
    publishLineMap( frame );
}

// Draw the "pull to follow" bar and return a pixmap.
// The width is passed in "logic" pixels.
QPixmap AbstractLogView::drawPullToFollowBar( int width, qreal pixelRatio )
{
    static constexpr int barWidth = 40;
    QPixmap pixmap( static_cast<int>( width * pixelRatio ), static_cast<int>( barWidth * 6.0 ) );
    pixmap.setDevicePixelRatio( pixelRatio );
    pixmap.fill( this->palette().color( this->backgroundRole() ) );
    const int nbBars = width / ( barWidth * 2 ) + 1;

    QPainter painter( &pixmap );
    painter.setPen( QPen( QColor( 0, 0, 0, 0 ) ) );
    painter.setBrush( QBrush( QColor( "lightyellow" ) ) );

    for ( int i = 0; i < nbBars; ++i ) {
        QPoint points[ 4 ] = { { ( i * 2 + 1 ) * barWidth, 0 },
                               { 0, ( i * 2 + 1 ) * barWidth },
                               { 0, ( i + 1 ) * 2 * barWidth },
                               { ( i + 1 ) * 2 * barWidth, 0 } };
        painter.drawConvexPolygon( points, 4 );
    }

    return pixmap;
}

void AbstractLogView::disableFollow()
{
    const bool wasFollowing = followMode_ || followElasticHook_.isHooked();
    followMode_ = false;
    followElasticHook_.hook( false );
    if ( wasFollowing ) {
        Q_EMIT followModeChanged( false );
        forceRefresh();
    }
}

void AbstractLogView::setColorLabel( QAction* action )
{
    if ( action->property( "removeColorLabel" ).toBool() ) {
        Q_EMIT removeColorLabel();
    }
    else if ( action->data().isValid() ) {
        Q_EMIT addColorLabel( static_cast<size_t>( action->data().toInt() ) );
    }
}

namespace {

// Convert the length of the pull to follow bar to pixels
int mapPullToFollowLength( int length )
{
    return length / 14;
}

} // namespace
