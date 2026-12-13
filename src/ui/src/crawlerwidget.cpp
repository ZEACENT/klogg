/*
 * Copyright (C) 2009, 2010, 2011, 2012, 2013, 2014, 2015 Nicolas Bonnefon and other contributors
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

// This file implements the CrawlerWidget class.
// It is responsible for creating and managing the two views and all
// the UI elements.  It implements the connection between the UI elements.
// It also interacts with the sets of data (full and filtered).

#include "abstractlogview.h"
#include "logdata.h"
#include "active_screen.h"
#include "emptyfilterpolicy.h"
#include "linetypes.h"
#include "log.h"
#include "qtcompat/qtcompat.h"
#include "searchgeneration.h"

#include <algorithm>
#include <cassert>

#include <QAction>
#include <QApplication>
#include <QCompleter>
#include <QEvent>
#include <QCoreApplication>
#include <QFontMetrics>
#include <QInputDialog>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLineEdit>
#include <QListView>
#include <QShortcut>
#include <QStandardItemModel>
#include <QStringListModel>
#include <QThread>
#include <qglobal.h>
#include <qobject.h>
#include <string>

#include "regularexpression.h"

#include "crawlerwidget.h"

#include "configuration.h"
#include "crawlershortcuts.h"
#include "filewatcher.h"
#include "fontutils.h"
#include "infoline.h"
#include "predefinedfilters.h"
#include "quickfindpattern.h"
#include "savedsearches.h"
#include "shortcuts.h"

// Throttle intervals (ms) for coalescing search updates during live streaming.
static constexpr int kSearchThrottleActiveMs = 250;

// Palette for error signaling (yellow background)
const QPalette CrawlerWidget::ErrorPalette( Qt::darkYellow );

// Implementation of the view context for the CrawlerWidget
class CrawlerWidgetContext : public ViewContextInterface {
public:
    // Construct from the stored string representation
    explicit CrawlerWidgetContext( const QString& string );
    // Construct from the value passsed
    CrawlerWidgetContext( QList<int> sizes, bool ignoreCase, bool autoRefresh, bool followFile,
                          bool useRegexp, bool inverseRegexp, bool useBooleanCombination,
                          QList<LineNumber> markedLines )
        : sizes_( sizes )
        , ignoreCase_( ignoreCase )
        , autoRefresh_( autoRefresh )
        , followFile_( followFile )
        , useRegexp_( useRegexp )
        , inverseRegexp_( inverseRegexp )
        , useBooleanCombination_( useBooleanCombination )
    {
        std::transform( markedLines.cbegin(), markedLines.cend(), std::back_inserter( marks_ ),
                        []( const auto& m ) { return m.get(); } );
    }

    // Implementation of the ViewContextInterface function
    QString toString() const override;

    // Access the Qt sizes array for the QSplitter
    QList<int> sizes() const
    {
        return sizes_;
    }

    bool ignoreCase() const
    {
        return ignoreCase_;
    }
    bool autoRefresh() const
    {
        return autoRefresh_;
    }
    bool followFile() const
    {
        return followFile_;
    }
    bool useRegexp() const
    {
        return useRegexp_;
    }
    bool inverseRegexp() const
    {
        return inverseRegexp_;
    }
    bool useBooleanCombination() const
    {
        return useBooleanCombination_;
    }

    QList<LineNumber::UnderlyingType> marks() const
    {
        return marks_;
    }

private:
    void loadFromString( const QString& string );
    void loadFromJson( const QString& json );

private:
    QList<int> sizes_;

    bool ignoreCase_;
    bool autoRefresh_;
    bool followFile_;
    bool useRegexp_;
    bool inverseRegexp_;
    bool useBooleanCombination_;

    QList<LineNumber::UnderlyingType> marks_;
};

// Constructor only does trivial construction. The real work is done once
// the data is attached.
CrawlerWidget::~CrawlerWidget()
{
    // Join each view's in-flight QuickFind worker BEFORE the data-source members
    // (logData_ / logFilteredData_ / filteredViewsData_) are released. Same
    // destruction-order hazard as ~FolderCrawlerWidget: a view's QuickFind worker
    // is a QThreadPool task that holds a `const AbstractLogData&` into the
    // LogData/LogFilteredData it was constructed over; the default
    // member-destruction order frees those shared_ptrs before ~QObject deletes
    // the child views (whose ~AbstractLogView joins the worker), so the worker
    // would read already-freed memory. stopSearchAndWait only joins the worker
    // (no view deletion / reparent / signals), so it cannot trigger Qt's
    // child-removal cascade. The views themselves are deleted later by ~QObject.
    if ( logMainView_ != nullptr ) {
        logMainView_->stopSearchAndWait();
    }
    for ( const auto& entry : filteredViewsData_ ) {
        if ( entry.first != nullptr ) {
            // QWidget deletes child views after this object's members. A
            // pending close's destroyed callback must not touch the retired map.
            disconnect( entry.first, nullptr, this, nullptr );
            entry.first->stopSearchAndWait();
        }
    }
}

CrawlerWidget::CrawlerWidget( QWidget* parent, InitialFocusPolicy initialFocus )
    : QSplitter( parent )
    , iconLoader_{ this }
    , colorLabelsController_( this, [ this ]() { return activeView(); } )
    , initialFocusPolicy_( initialFocus )
{
}

std::vector<QFuture<void>> CrawlerWidget::retireResources()
{
    const auto sourceData = logData_;
    const auto models = filteredViewsData_; // Includes panes already queued for deletion.
    const auto currentModel = logFilteredData_;
    std::vector<QPointer<AbstractLogView>> views;
    views.reserve( models.size() + 1 );
    views.emplace_back( logMainView_ );
    for ( const auto& entry : models ) views.emplace_back( entry.first );
    std::vector<QFuture<void>> completions;
    completions.reserve( models.size() * 2 + 3 );

    resourcesRetiring_ = true;
    presentationActive_ = false;
    presentationDirty_ = false;
    presentationCatchUpQueued_ = false;
    presentationSearchCatchUpPending_ = false;
    searchUpdatePending_ = false;
    searchUpdateThrottleTimer_.stop();
    // Closed kept panes still belong to this QObject tree. Claim all of their
    // deferred deletion before any cancellation can reenter an observer.
    for ( const auto& view : views ) {
        if ( view ) QCoreApplication::removePostedEvents( view.data(), QEvent::DeferredDelete );
    }
    setEnabled( false );

    // Hold model/source values across cancellation observers. No widget members
    // are read below: an observer may destroy or otherwise retire this widget.
    for ( const auto& view : views ) {
        if ( !view ) continue;
        const auto pending = view->retireSearches();
        completions.insert( completions.end(), pending.begin(), pending.end() );
    }
    for ( const auto& entry : models ) {
        if ( entry.second ) completions.push_back( entry.second->retire() );
    }
    if ( currentModel && std::none_of( models.begin(), models.end(),
            [&]( const auto& entry ) { return entry.second == currentModel; } ) ) {
        completions.push_back( currentModel->retire() );
    }
    if ( auto* indexed = dynamic_cast<LogData*>( sourceData.get() ) ) {
        completions.push_back( indexed->retire() );
    }
    return completions;
}

std::vector<klogg::ReviewMarksOwner*> CrawlerWidget::reviewMarksOwners()
{
    Q_ASSERT( QThread::currentThread() == thread() );
    std::vector<klogg::ReviewMarksOwner*> result;
    for ( const auto& entry : filteredViewsData_ ) {
        if ( tabbedFilteredView_ && tabbedFilteredView_->indexOf( entry.first ) >= 0 && entry.second )
            result.push_back( entry.second.get() );
    }
    return result;
}

std::vector<AbstractCrawlerWidget::PaneReference> CrawlerWidget::reviewPanes() const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    std::vector<PaneReference> result;
    if ( logMainView_ ) result.push_back( { logMainView_, Pane::Main, tr( "Main view" ), true,
        logFilteredData_ ? logFilteredData_->reviewMarksId() : QString{} } );
    for ( int index = 0; tabbedFilteredView_ && index < tabbedFilteredView_->count(); ++index ) {
        auto* view = qobject_cast<FilteredView*>( tabbedFilteredView_->widget( index ) );
        if ( !view ) continue;
        const auto owner = filteredViewsData_.find( view );
        const auto* model = owner != filteredViewsData_.end() ? owner->second.get() : nullptr;
        result.push_back( { view, Pane::Results, tabbedFilteredView_->tabText( index ), true,
            model ? model->reviewMarksId() : QString{},
            model ? std::optional<klogg::ReviewAppliedFilter>{ {
                model->appliedSearchPattern(), model->isSearchComplete() } } : std::nullopt } );
    }
    return result;
}

const AbstractLogView* CrawlerWidget::reviewPane( Pane pane ) const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    switch ( pane ) {
    case Pane::Main:
        return logMainView_;
    case Pane::Results:
        return filteredView_;
    }
    return nullptr;
}

// The top line is first one on the main display
LineNumber CrawlerWidget::getTopLine() const
{
    return logMainView_->getTopLine();
}

QString CrawlerWidget::getSelectedText() const
{
    return activeView()->getSelectedText();
}

bool CrawlerWidget::canUseSelectionAsSearchOperand() const
{
    return activeView()->canUseSelectionAsSearchOperand();
}

void CrawlerWidget::selectAll()
{
    activeView()->selectAll();
}

bool CrawlerWidget::canSelectAllMatches( bool quickFind ) const
{
    if ( quickFind ) {
        auto* const view = activeView();
        return view != nullptr && view->canSelectAllMatches( true );
    }
    if ( filteredView_ == nullptr || logFilteredData_ == nullptr
         || logFilteredData_->getNbMatches() == 0_lcount ) {
        return false;
    }
    return logFilteredData_->isSearchComplete() && filteredView_->canSelectAllMatches();
}

bool CrawlerWidget::selectAllMatches( bool quickFind, bool copy )
{
    if ( !canSelectAllMatches( quickFind ) ) {
        return false;
    }
    auto* const view = quickFind ? activeView() : filteredView_;
    view->setFocus();
    return view->selectAllMatches( quickFind, copy );
}

bool CrawlerWidget::deferCopyUntilMatchSelection()
{
    auto* const view = activeView();
    return view != nullptr && view->deferCopyUntilMatchSelection();
}

std::optional<int> CrawlerWidget::encodingMib() const
{
    return encodingMib_;
}

bool CrawlerWidget::isFollowEnabled() const
{
    return logMainView_->isFollowEnabled();
}

bool CrawlerWidget::isFirstLoadDone() const
{
    return firstLoadDone_;
}

bool CrawlerWidget::isTextWrapEnabled() const
{
    return logMainView_->isTextWrapEnabled();
}

QString CrawlerWidget::encodingText() const
{
    return encodingText_;
}

// Return a pointer to the view in which we should do the QuickFind
SearchableWidgetInterface* CrawlerWidget::doGetActiveSearchable() const
{
    return activeView();
}

// Return all the searchable widgets (views)
std::vector<QObject*> CrawlerWidget::doGetAllSearchables() const
{
    std::vector<QObject*> searchables = { logMainView_, filteredView_ };

    return searchables;
}

// Update the state of the parent
void CrawlerWidget::doSendAllStateSignals()
{
    Q_EMIT newSelection( currentLineNumber_, 0_lcount, 0_lcol, 0_length );
    if ( !loadingInProgress_ )
        Q_EMIT loadingFinished( LoadingStatus::Successful );
}

void CrawlerWidget::changeEvent( QEvent* event )
{
    if ( event->type() == QEvent::StyleChange ) {
        QTimer::singleShot( 0, this, [ this ] {
            loadIcons();
            searchInfoLineDefaultPalette_ = this->palette();
        } );
    }

    QWidget::changeEvent( event );
}

//
// Public Q_SLOTS:
//

void CrawlerWidget::stopLoading()
{
    logFilteredData_->interruptSearch();
    logData_->interruptLoading();
}

void CrawlerWidget::reload()
{
    if ( resourcesRetiring_ ) return;
    invalidateMatchSelections();
    searchUpdateThrottleTimer_.stop();
    searchUpdatePending_ = false;
    presentationSelectionRestorePending_ = false;
    searchState_.resetState();
    retireSearchStatusPresentation();
    constexpr auto DropCache = true;
    for ( const auto& entry : filteredViewsData_ ) {
        entry.second->clearSearch( DropCache );
        entry.second->clearMarks();
        if ( presentationActive_ ) {
            entry.first->updateData();
        }
    }
    nbMatches_ = 0_lcount;
    lastPublishedMatchCount_ = 0_lcount;
    if ( !presentationActive_ ) {
        queuePresentationRefresh( false );
    }
    printSearchInfoMessage();

    logData_->reload();

    // A reload is considered as a first load,
    // this is to prevent the "new data" icon to be triggered.
    firstLoadDone_ = false;
}

void CrawlerWidget::setEncoding( std::optional<int> mib )
{
    encodingMib_ = std::move( mib );
    updateEncoding();
    if ( presentationActive_ ) {
        update();
    }
}

void CrawlerWidget::setPresentationActive( bool active )
{
    if ( resourcesRetiring_ ) return;
    if ( presentationActive_ == active ) {
        return;
    }

    presentationActive_ = active;
    if ( !presentationActive_ ) {
        searchUpdateThrottleTimer_.stop();
        if ( searchUpdatePending_ ) {
            const bool dispatchPending = searchState_.isAutorefreshAllowed();
            searchUpdatePending_ = false;
            if ( dispatchPending ) {
                logFilteredData_->updateSearch( searchStartLine_, pendingSearchEndLine_ );
                queuePresentationRefresh( false );
            }
        }
        presentationCatchUpQueued_ = false;
        return;
    }

    if ( presentationDirty_ || searchUpdatePending_ || presentationSearchCatchUpPending_ ) {
        queuePresentationRefresh( searchUpdatePending_ || presentationSearchCatchUpPending_ );
    }
}

void CrawlerWidget::queuePresentationRefresh( bool searchCatchUp )
{
    if ( resourcesRetiring_ ) return;
    presentationDirty_ = true;
    presentationSearchCatchUpPending_ = presentationSearchCatchUpPending_ || searchCatchUp;
    if ( !presentationActive_ || presentationCatchUpQueued_ ) {
        return;
    }

    presentationCatchUpQueued_ = true;
    QTimer::singleShot( 0, this, [ this ] {
        if ( !presentationCatchUpQueued_ ) {
            return;
        }
        QTimer::singleShot( 0, this, [ this ] { deliverPresentationCatchUp(); } );
    } );
}

void CrawlerWidget::deliverPresentationCatchUp()
{
    if ( resourcesRetiring_ ) return;
    if ( !presentationCatchUpQueued_ ) {
        return;
    }
    presentationCatchUpQueued_ = false;
    if ( !presentationActive_ ) {
        return;
    }

    if ( presentationDirty_ ) {
        presentationDirty_ = !refreshAuthoritativePresentation();
    }
    startPendingSearchCatchUp();
}

bool CrawlerWidget::refreshAuthoritativePresentation()
{
    if ( logData_ == nullptr || logFilteredData_ == nullptr || logMainView_ == nullptr
         || filteredView_ == nullptr ) {
        return false;
    }

    nbMatches_ = logFilteredData_->getNbMatches();
    if ( presentationSearchPatternPending_ ) {
        logMainView_->setSearchPattern( currentSearchPattern_ );
        filteredView_->setSearchPattern( currentSearchPattern_ );
        presentationSearchPatternPending_ = false;
    }
    logMainView_->updateData( searchStartLine_, searchEndLine_ );
    filteredView_->updateData( searchStartLine_, searchEndLine_ );
    if ( presentationSelectionRestorePending_ && !isFollowEnabled()
         && !filteredView_->hasMatchSelection() && logFilteredData_->getNbLine() > 0_lcount ) {
        const auto currentLineIndex = logFilteredData_->getLineIndexNumber( currentLineNumber_ );
        filteredView_->selectAndDisplayLine( currentLineIndex );
    }
    presentationSelectionRestorePending_ = false;
    overview_.updateData( logData_->getNbLine() );
    update();
    if ( presentationFocusPending_ ) {
        logMainView_->setFocus();
        presentationFocusPending_ = false;
    }
    ++presentationRefreshCountForTest_;
    ++overviewUpdateCountForTest_;
    ++bulletRefreshCountForTest_;
    return true;
}

void CrawlerWidget::startPendingSearchCatchUp()
{
    if ( !presentationActive_ || !searchUpdatePending_
         || !searchState_.isAutorefreshAllowed() ) {
        presentationSearchCatchUpPending_ = false;
        return;
    }

    presentationSearchCatchUpPending_ = false;
    if ( !searchUpdateThrottleTimer_.isActive() ) {
        searchUpdateThrottleTimer_.start( kSearchThrottleActiveMs );
        ++searchCatchUpCountForTest_;
    }
}

void CrawlerWidget::focusSearchEdit()
{
    searchToolbar_->searchLineEdit()->lineEdit()->setFocus( Qt::ShortcutFocusReason );
}

bool CrawlerWidget::eventFilter( QObject* watched, QEvent* event )
{
    // The search-input Home/End handling now lives in SearchToolbar (which
    // installs its own eventFilter on the combo it owns). CrawlerWidget no
    // longer filters the search input.
    return QSplitter::eventFilter( watched, event );
}

void CrawlerWidget::jumpToTop()
{
    // Scroll filtered view first — it emits newSelection which triggers
    // jumpToMatchingLine, moving the main view to the matching line.
    // Then scroll the main view to absolute line 0, overriding that.
    filteredView_->selectAndDisplayLine( 0_lnum );
    logMainView_->selectAndDisplayLine( 0_lnum );
}

void CrawlerWidget::goToLine()
{
    bool isLineSelected = true;
    auto newLine = QInputDialog::getText( this, "Jump to line", "Line number" )
                       .toULongLong( &isLineSelected );

    if ( isLineSelected ) {
        if ( newLine == 0 ) {
            newLine = 1;
        }

        const auto selectedLine
            = LineNumber( static_cast<LineNumber::UnderlyingType>( newLine - 1 ) );
        filteredView_->trySelectLine( logFilteredData_->getLineIndexNumber( selectedLine ) );
        logMainView_->trySelectLine( selectedLine );
    }
}

//
// Protected functions
//
void CrawlerWidget::doSetData( std::shared_ptr<SearchableLogData> logData,
                               std::shared_ptr<LogFilteredData> filteredData )
{
    if ( resourcesRetiring_ ) return;
    logData_ = std::move( logData );
    logFilteredData_ = std::move( filteredData );
}

void CrawlerWidget::doSetQuickFindPattern( std::shared_ptr<QuickFindPattern> qfp )
{
    quickFindPattern_ = std::move( qfp );
}

void CrawlerWidget::doSetSavedSearches( SavedSearches* saved_searches )
{
    if ( resourcesRetiring_ ) return;
    savedSearches_ = saved_searches;

    // We do setup now, assuming doSetData has been called before
    // us, that's not great really...
    setup();
}

void CrawlerWidget::doSetViewContext( const QString& view_context )
{
    LOG_DEBUG << "CrawlerWidget::doSetViewContext: " << view_context.toLocal8Bit().data();

    const auto context = CrawlerWidgetContext{ view_context };

    setSizes( context.sizes() );
    searchToolbar_->setMatchCase( !context.ignoreCase() );
    searchToolbar_->setUseRegexp( context.useRegexp() );
    searchToolbar_->setInverse( context.inverseRegexp() );
    searchToolbar_->setBoolean( context.useBooleanCombination() );

    searchToolbar_->setAutoRefresh( context.autoRefresh() );
    // Manually call the handler as it is not called when changing the state programmatically
    searchRefreshChangedHandler( context.autoRefresh() );

    const auto& config = Configuration::get();
    const auto allowFollow = followAllowedWithoutFileWatch_ || config.anyFileWatchEnabled();
    Q_EMIT followSet( context.followFile() && allowFollow );

    const auto savedMarks = context.marks();
    std::transform( savedMarks.cbegin(), savedMarks.cend(), std::back_inserter( savedMarkedLines_ ),
                    []( const auto& l ) { return LineNumber( l ); } );
}

std::shared_ptr<const ViewContextInterface> CrawlerWidget::doGetViewContext() const
{
    auto context = std::make_shared<const CrawlerWidgetContext>(
        sizes(), ( !searchToolbar_->isMatchCase() ), searchToolbar_->isAutoRefresh(),
        logMainView_->isFollowEnabled(), searchToolbar_->isUseRegexp(), searchToolbar_->isInverse(),
        searchToolbar_->isBoolean(), logFilteredData_->getMarks() );

    return static_cast<std::shared_ptr<const ViewContextInterface>>( context );
}

//
// Q_SLOTS:
//

void CrawlerWidget::startNewSearch()
{
    if ( resourcesRetiring_ ) return;
    if ( searchToolbar_->isKeepResultsChecked() ) {
        searchToolbar_->setKeepResultsChecked( false );

        searchUpdateThrottleTimer_.stop();
        searchUpdatePending_ = false;
        logFilteredData_->interruptSearch();
        logFilteredData_ = logData_->getNewFilteredData();

        filteredView_ = new FilteredView( logFilteredData_.get(), quickFindPattern_.get() );
        filteredViewsData_[ filteredView_ ] = logFilteredData_;

        // Reset context lines for new filtered data
        logFilteredData_->setContextLines( 0, 0 );

        connectAllFilteredViewSlots( filteredView_ );

        auto index = tabbedFilteredView_->addTab( filteredView_, "" );
        tabbedFilteredView_->setTabsClosable( true );
        tabbedFilteredView_->setCurrentIndex( index );

        connectModelPublication( logFilteredData_.get() );

        logMainView_->useNewFiltering( logFilteredData_.get() );

        applyConfiguration();
    }

    tabbedFilteredView_->setTabText( tabbedFilteredView_->currentIndex(),
                                     "Find \"" + searchToolbar_->currentSearchText() + "\"" );

    // Record the search line in the recent list (shared with folder mode:
    // reloads first in case another klogg changed it, saves, refreshes the
    // dropdown).
    searchToolbar_->recordSearch();

    // Call the private function to do the search
    replaceCurrentSearch( searchToolbar_->currentSearchText() );
}

void CrawlerWidget::updatePredefinedFiltersWidget()
{
    searchToolbar_->predefinedFilters()->clearCurrentSelection();
}

void CrawlerWidget::stopSearch()
{
    searchUpdateThrottleTimer_.stop();
    searchUpdatePending_ = false;
    presentationSelectionRestorePending_ = false;
    retireSearchStatusPresentation();
    logFilteredData_->interruptSearch();
    searchState_.stopSearch();
    printSearchInfoMessage();
}

void CrawlerWidget::clearSearchHistory()
{
    // Clear line
    searchToolbar_->searchLineEdit()->clear();

    // Sync and clear saved searches
    auto& searches = SavedSearches::getSynced();
    savedSearches_->clear();
    searches.save();

    searchToolbar_->searchLineCompleter()->setModel(
        new QStringListModel( {}, searchToolbar_->searchLineCompleter() ) );
}

void CrawlerWidget::editSearchHistory()
{
    // Sync and clear saved searches
    auto& searches = SavedSearches::getSynced();

    auto history = savedSearches_->recentSearches().join( QChar::LineFeed );
    bool ok;
    QString newHistory = QInputDialog::getMultiLineText( this, tr( "klogg" ),
                                                         tr( "Search history:" ), history, &ok );

    if ( ok ) {
        savedSearches_->clear();
        auto items = newHistory.split( QChar::LineFeed, klogg::qtcompat::skipEmptyParts() );
        std::for_each( items.rbegin(), items.rend(), [ this ]( const auto& item ) {
            savedSearches_->addRecent( item );
            LOG_INFO << item;
        } );
    }
    searches.save();

    updateSearchCombo();
}

void CrawlerWidget::connectModelPublication( LogFilteredData* source )
{
    connect( source, &LogFilteredData::marksChanged, this, [this, source] {
        const auto found = std::find_if( filteredViewsData_.cbegin(), filteredViewsData_.cend(),
            [source]( const auto& item ) { return item.second.get() == source; } );
        if ( found == filteredViewsData_.cend() || tabbedFilteredView_->indexOf( found->first ) < 0 ) return;
        auto* view = found->first;
        if ( view != filteredView_ ) {
            // A kept model owns its presentation; never switch or rebind the
            // active pane/main view merely because its marks were published.
            view->updateData();
        }
        else if ( presentationActive_ ) {
            view->updateData();
            logMainView_->updateData();
            overview_.updateData( logData_->getNbLine() );
            update();
        }
        else {
            view->refreshMatchSelection();
            queuePresentationRefresh( false );
        }
    } );
    connect( source, &LogFilteredData::searchProgressed, this,
             [ this, source ]( LinesCount nbMatches, int progress, LineNumber initialPosition,
                              quint64 generation ) {
                 updateSearchStatus( source, nbMatches, progress, initialPosition, generation );
             },
             Qt::QueuedConnection );
    connect( source, &LogFilteredData::searchResultsChanged, this,
             [ this, source ]( LinesCount nbMatches, LineNumber initialPosition, bool terminal,
                              quint64 generation ) {
                 updateFilteredResults( source, nbMatches, initialPosition, terminal, generation );
             },
             Qt::QueuedConnection );
}

bool CrawlerWidget::acceptsSearchPublication( const LogFilteredData* source,
                                               quint64 generation ) const
{
    if ( resourcesRetiring_ || source == nullptr || source != logFilteredData_.get() ) {
        return false;
    }
    return !klogg::isStaleSearchGeneration( generation,
                                            logFilteredData_->currentSearchGeneration() );
}

void CrawlerWidget::retireSearchStatusPresentation()
{
    if ( searchPendingLines_ != 0 ) {
        searchPendingLines_ = 0;
        Q_EMIT searchPendingLinesChanged();
    }
    searchInfoLine_->hideGauge();
    searchToolbar_->setSearchInProgress( false );
}

void CrawlerWidget::updateSearchStatus( LogFilteredData* source, LinesCount nbMatches,
                                        int progress, LineNumber initialPosition,
                                        quint64 generation )
{
    Q_UNUSED( initialPosition )
    if ( !acceptsSearchPublication( source, generation ) ) {
        return;
    }

    searchInfoLine_->show();
    if ( progress == 100 ) {
        retireSearchStatusPresentation();
        printSearchInfoMessage( nbMatches );
        return;
    }

    if ( progress <= 0 ) {
        return;
    }

    const auto totalLines = logData_->getNbLine();
    const auto remaining = totalLines.get()
                         * static_cast<LinesCount::UnderlyingType>( 100 - progress ) / 100;
    const auto newPending = static_cast<qint64>( remaining );
    if ( newPending != searchPendingLines_ ) {
        searchPendingLines_ = newPending;
        Q_EMIT searchPendingLinesChanged();
    }

    const auto progressText
        = followAllowedWithoutFileWatch_ && remaining > 0
              ? tr( "Search in progress — %1 lines pending..." ).arg( QString::number( remaining ) )
              : tr( "Search in progress (%1 %)..." ).arg( QString::number( progress ) );
    searchInfoLine_->setText(
        progressText
        + ( nbMatches.get() > 1
                ? tr( " %1 matches found so far." ).arg( QString::number( nbMatches.get() ) )
                : tr( " %1 match found so far." ).arg( QString::number( nbMatches.get() ) ) ) );
    searchInfoLine_->displayGauge( progress );
}

void CrawlerWidget::updateFilteredResults( LogFilteredData* source, LinesCount nbMatches,
                                           LineNumber initialPosition, bool terminal,
                                           quint64 generation )
{
    if ( !acceptsSearchPublication( source, generation ) ) {
        return;
    }

    if ( terminal && contextLinesMode_ > 0 && contextLinesSpinBox_->value() > 0 ) {
        updateContextLinesModel();
    }
    if ( initialPosition > 0_lnum && nbMatches != lastPublishedMatchCount_ ) {
        changeDataStatus( DataStatus::NEW_FILTERED_DATA );
    }
    lastPublishedMatchCount_ = nbMatches;
    const bool restoreSelection = terminal && initialPosition == searchStartLine_
                                  && !isFollowEnabled() && !filteredView_->hasMatchSelection()
                                  && logFilteredData_->getNbLine() > 0_lcount;

    if ( !presentationActive_ ) {
        presentationSelectionRestorePending_
            = presentationSelectionRestorePending_ || restoreSelection;
        queuePresentationRefresh( false );
        return;
    }

    nbMatches_ = nbMatches;
    filteredView_->updateData( searchStartLine_, searchEndLine_ );
    overview_.updateData( logData_->getNbLine() );
    ++overviewUpdateCountForTest_;

    update();
    ++bulletRefreshCountForTest_;

    if ( restoreSelection ) {
        const auto currentLineIndex = logFilteredData_->getLineIndexNumber( currentLineNumber_ );
        filteredView_->selectAndDisplayLine( currentLineIndex );
    }
}

void CrawlerWidget::jumpToMatchingLine( LineNumber filteredLineNb, LinesCount nLines,
                                        LineColumn startCol, LineLength nSymbols )
{
    const auto mainViewLine = logFilteredData_->getMatchingLineNumber( filteredLineNb );

    logMainView_->selectPortionAndDisplayLine( mainViewLine, nLines, startCol,
                                               nSymbols ); // FIXME: should be done with a signal.
}

void CrawlerWidget::updateLineNumberHandler( LineNumber line, LinesCount nLines,
                                             LineColumn startCol, LineLength nSymbols )
{
    currentLineNumber_ = line;
    Q_EMIT newSelection( line, nLines, startCol, nSymbols );
}

void CrawlerWidget::markLinesFromMain( const klogg::vector<LineNumber>& lines )
{
    for ( const auto& line : lines ) {
        if ( line >= logData_->getNbLine() ) {
            continue;
        }

        if ( !logFilteredData_->lineTypeByLine( line ).testFlag(
                 AbstractLogData::LineTypeFlags::Mark ) ) {
            logFilteredData_->addMark( line );
        }
    }

    Q_EMIT logFilteredData_->marksChanged();
}

void CrawlerWidget::markLinesFromFiltered( const klogg::vector<LineNumber>& lines )
{
    klogg::vector<LineNumber> linesInMain( lines.size() );
    std::transform( lines.cbegin(), lines.cend(), linesInMain.begin(),
                    [ this ]( const auto& filteredLine ) {
                        if ( filteredLine < logData_->getNbLine() ) {
                            return logFilteredData_->getMatchingLineNumber( filteredLine );
                        }
                        else {
                            return maxValue<LineNumber>();
                        }
                    } );

    markLinesFromMain( linesInMain );
}

void CrawlerWidget::deleteMarkLinesFromMain( const klogg::vector<LineNumber>& lines )
{
    for ( const auto& line : lines ) {
        if ( line >= logData_->getNbLine() ) {
            continue;
        }

        if ( logFilteredData_->lineTypeByLine( line ).testFlag(
                 AbstractLogData::LineTypeFlags::Mark ) ) {
            logFilteredData_->deleteMark( line );
        }
    }

    Q_EMIT logFilteredData_->marksChanged();
}

void CrawlerWidget::deleteMarkLinesFromFiltered( const klogg::vector<LineNumber>& lines )
{
    klogg::vector<LineNumber> linesInMain( lines.size() );
    std::transform( lines.cbegin(), lines.cend(), linesInMain.begin(),
                    [ this ]( const auto& filteredLine ) {
                        if ( filteredLine < logData_->getNbLine() ) {
                            return logFilteredData_->getMatchingLineNumber( filteredLine );
                        }
                        else {
                            return maxValue<LineNumber>();
                        }
                    } );

    deleteMarkLinesFromMain( linesInMain );
}

QFont CrawlerWidget::configuredViewFont() const
{
    const auto& config = Configuration::get();
    QFont font = config.mainFont();
    font.setKerning( false );
    font.setFixedPitch( true );
    if ( config.forceFontAntialiasing() ) {
        font.setStyleStrategy( QFont::PreferAntialias );
    }
    font.setBold( config.useBoldFont() );
    return font;
}

void CrawlerWidget::setFollowAllowedWithoutFileWatch( bool allowed )
{
    if ( followAllowedWithoutFileWatch_ == allowed ) {
        return;
    }
    followAllowedWithoutFileWatch_ = allowed;
    const bool isFollowModeAllowed = followAllowedWithoutFileWatch_
                                     || Configuration::get().anyFileWatchEnabled();
    if ( logMainView_ ) {
        logMainView_->allowFollowMode( isFollowModeAllowed );
    }
    if ( tabbedFilteredView_ ) {
        for ( auto i = 0; i < tabbedFilteredView_->count(); ++i ) {
            if ( auto* filteredView
                 = qobject_cast<FilteredView*>( tabbedFilteredView_->widget( i ) ) ) {
                filteredView->allowFollowMode( isFollowModeAllowed );
            }
        }
    }
}

void CrawlerWidget::configureFilteredView( FilteredView* view ) const
{
    const auto& config = Configuration::get();
    view->setLineNumbersVisible( config.filteredLineNumbersVisible() );
    view->allowFollowMode( followAllowedWithoutFileWatch_ || config.anyFileWatchEnabled() );
    view->updateFont( configuredViewFont() );
    if ( logMainView_ && view->isFollowEnabled() != logMainView_->isFollowEnabled() ) {
        view->followSet( logMainView_->isFollowEnabled() );
    }
}

void CrawlerWidget::applyConfiguration()
{
    const auto& config = Configuration::get();
    const auto font = configuredViewFont();

    LOG_DEBUG << "CrawlerWidget::applyConfiguration";
    registerShortcuts();

    if ( config.renderAnsiColorSequences() ) {
        logData_->setAnsiProcessingMode( AnsiProcessingMode::Render );
    }
    else if ( config.hideAnsiColorSequences() ) {
        logData_->setAnsiProcessingMode( AnsiProcessingMode::Strip );
    }
    else {
        logData_->setAnsiProcessingMode( AnsiProcessingMode::Plain );
    }
    logData_->setPrefilter( {} );

    logMainView_->setLineNumbersVisible( config.mainLineNumbersVisible() );

    const auto isFollowModeAllowed
        = followAllowedWithoutFileWatch_ || config.anyFileWatchEnabled();
    logMainView_->allowFollowMode( isFollowModeAllowed );
    overview_.setVisible( config.isOverviewVisible() );
    logMainView_->refreshOverview();
    logMainView_->updateFont( font );

    for ( auto i = 0; i < tabbedFilteredView_->count(); ++i ) {
        auto fv = qobject_cast<FilteredView*>( tabbedFilteredView_->widget( i ) );
        configureFilteredView( fv );
    }

    // Update the SearchLine (history)
    updateSearchCombo();

    FileWatcher::getFileWatcher().updateConfiguration();

    if ( isFollowEnabled() ) {
        changeDataStatus( DataStatus::OLD_DATA );
    }

    applyEmptyFilterBehavior();
}

void CrawlerWidget::applyEmptyFilterBehavior()
{
    if ( !logFilteredData_ || !filteredView_ || !searchToolbar_ ) {
        return;
    }

    const auto emptyFilterPolicy
        = klogg::emptyLensFilterPolicy( searchToolbar_->currentSearchText().isEmpty(),
                                        Configuration::get().showAllInFilteredViewWhenSearchEmpty() );
    logFilteredData_->setAllLinesVisible( emptyFilterPolicy
                                          == klogg::EmptyFilterPolicy::MirrorAllLines );
    if ( searchToolbar_->currentSearchText().isEmpty() ) {
        if ( presentationActive_ ) {
            filteredView_->updateData();
        }
        else {
            queuePresentationRefresh( false );
        }
    }
}

void CrawlerWidget::enteringQuickFind()
{
    LOG_DEBUG << "CrawlerWidget::enteringQuickFind";

    // Remember who had the focus (only if it is one of our views)
    QWidget* focus_widget = QApplication::focusWidget();

    if ( ( focus_widget == logMainView_ ) || ( focus_widget == filteredView_ ) )
        qfSavedFocus_ = focus_widget;
    else
        qfSavedFocus_ = nullptr;
}

void CrawlerWidget::exitingQuickFind()
{
    // The origin belongs to this interaction only. Retire it before restoring
    // focus so later toolbar commands cannot reuse an old or hidden pane.
    const auto origin = qfSavedFocus_;
    qfSavedFocus_.clear();
    if ( origin != nullptr && ( origin == logMainView_ || origin == filteredView_ ) ) {
        origin->setFocus();
    }
}

void CrawlerWidget::loadingFinishedHandler( LoadingStatus status )
{
    if ( resourcesRetiring_ ) return;
    LOG_INFO << "file loading finished, status " << static_cast<int>( status );

    // The model remains authoritative while hidden, but expensive view work is
    // deferred until this tab becomes presentable again.
    if ( presentationActive_ ) {
        overview_.updateData( logData_->getNbLine() );
        logMainView_->updateData();
    }
    else {
        queuePresentationRefresh( false );
    }
    applyEmptyFilterBehavior();

    // Shall we Forbid starting a search when loading in progress?
    // searchButton_->setEnabled( false );

    // searchButton_->setEnabled( true );

    // See if we need to auto-refresh the search
    const auto newEndLine = LineNumber( logData_->getNbLine().get() );
    if ( searchEndTracksEof_ ) {
        searchEndLine_ = newEndLine;
    }
    else {
        if ( searchStartLine_ > newEndLine ) {
            searchStartLine_ = newEndLine;
        }
        if ( searchEndLine_ > newEndLine ) {
            searchEndLine_ = newEndLine;
        }
    }

    if ( searchState_.isAutorefreshAllowed() ) {
        if ( searchState_.isFileTruncated() ) {
            // We need to restart the search
            searchUpdateThrottleTimer_.stop();
            searchUpdatePending_ = false;
            replaceCurrentSearch( searchToolbar_->currentSearchText() );
        }
        else {
            // Defer incremental search updates through a throttle timer to
            // prevent bursty file appends or live streams from flooding the
            // worker while the tab is actively presented.
            pendingSearchEndLine_ = searchEndLine_;
            searchUpdatePending_ = true;
            if ( presentationActive_ && !searchUpdateThrottleTimer_.isActive() ) {
                searchUpdateThrottleTimer_.start( kSearchThrottleActiveMs );
            }
            else if ( !presentationActive_ ) {
                searchUpdatePending_ = false;
                logFilteredData_->updateSearch( searchStartLine_, pendingSearchEndLine_ );
                queuePresentationRefresh( false );
            }
        }
    }

    // Set the encoding for the views
    updateEncoding();

    if ( presentationActive_ ) {
        logMainView_->setSearchLimits( searchStartLine_, searchEndLine_ );
        filteredView_->setSearchLimits( searchStartLine_, searchEndLine_ );
    }
    else {
        queuePresentationRefresh( false );
    }

    // Also change the data available icon (suppressed while actively following)
    if ( firstLoadDone_ ) {
        if ( !isFollowEnabled() ) {
            changeDataStatus( DataStatus::NEW_DATA );
        }
    }
    else {
        for ( const auto& m : savedMarkedLines_ ) {
            logFilteredData_->addMark( m );
        }
        if ( initialFocusPolicy_ == InitialFocusPolicy::FocusMainView ) {
            if ( presentationActive_ ) {
                logMainView_->setFocus();
            }
            else {
                presentationFocusPending_ = true;
                queuePresentationRefresh( false );
            }
        }
    }

    loadingInProgress_ = false;
    Q_EMIT loadingFinished( status );

    // Set firstLoadDone_ AFTER emitting loadingFinished so that
    // MainWindow::handleLoadingFinished can distinguish the initial load
    // from incremental updates via isFirstLoadDone().
    firstLoadDone_ = true;
}

void CrawlerWidget::fireThrottledSearchUpdate()
{
    if ( resourcesRetiring_ ) return;
    if ( !presentationActive_ ) {
        queuePresentationRefresh( true );
        return;
    }
    if ( !searchUpdatePending_ || !searchState_.isAutorefreshAllowed() ) {
        searchUpdatePending_ = false;
        return;
    }
    searchUpdatePending_ = false;
    // searchStartLine_ is stable here -- it is only modified by
    // setSearchLimits() which resets the throttle timer.
    logFilteredData_->updateSearch( searchStartLine_, pendingSearchEndLine_ );
}

void CrawlerWidget::fileChangedHandler( MonitoredFileStatus status )
{
    // Handle the case where the file has been truncated
    if ( status == MonitoredFileStatus::Truncated ) {
        invalidateMatchSelections();
        searchUpdateThrottleTimer_.stop();
        searchUpdatePending_ = false;
        retireSearchStatusPresentation();

        // Truncation invalidates line-indexed search results and marks across
        // both the active filtered pane and all kept filtered panes.
        constexpr auto DropCache = true;
        for ( const auto& entry : filteredViewsData_ ) {
            entry.second->clearMarks();
            entry.second->clearSearch( DropCache );
            if ( presentationActive_ ) {
                entry.first->updateData();
            }
        }
        lastPublishedMatchCount_ = 0_lcount;
        if ( presentationActive_ ) {
            nbMatches_ = 0_lcount;
        }
        else {
            queuePresentationRefresh( false );
        }
        searchState_.truncateFile();
        printSearchInfoMessage();
    }
}

void CrawlerWidget::invalidateMatchSelections()
{
    logMainView_->invalidateMatchSelection();
    for ( const auto& entry : filteredViewsData_ ) {
        entry.first->invalidateMatchSelection();
    }
}

// Returns a pointer to the window in which the search should be done
AbstractLogView* CrawlerWidget::activeView() const
{
    if ( filteredView_ != nullptr && filteredView_->hasFocus() ) {
        return filteredView_;
    }
    if ( logMainView_->hasFocus() ) {
        return logMainView_;
    }
    // A saved Quick Find origin is usable only during that interaction and
    // while it still names a current view, never a hidden results pane.
    if ( qfSavedFocus_ == filteredView_ && filteredView_ != nullptr ) {
        return filteredView_;
    }
    return logMainView_;
}

void CrawlerWidget::searchForward()
{
    LOG_DEBUG << "CrawlerWidget::searchForward";

    activeView()->searchForward();
}

void CrawlerWidget::searchBackward()
{
    LOG_DEBUG << "CrawlerWidget::searchBackward";

    activeView()->searchBackward();
}

void CrawlerWidget::resetStateOnSearchPatternChanges()
{
    // We suspend auto-refresh

    searchState_.changeExpression();
    printSearchInfoMessage( logFilteredData_->getNbMatches() );
}

void CrawlerWidget::searchRefreshChangedHandler( bool isRefreshing )
{
    searchState_.setAutorefresh( isRefreshing );
    printSearchInfoMessage( logFilteredData_->getNbMatches() );
}

void CrawlerWidget::changeFilteredViewVisibility( int index )
{
    QStandardItem* item = visibilityModel_->item( index );
    auto visibility = item->data().value<FilteredView::Visibility>();
    // Whole-row selection restoration must not replace an accepted operation
    // or its immutable payload when only the displayed row set changes.
    const bool preserveMatchSelection = filteredView_->hasMatchSelection();

    if ( !presentationActive_ ) {
        logFilteredData_->setVisibility( visibility );
        filteredView_->refreshMatchSelection();
        presentationSelectionRestorePending_
            = !preserveMatchSelection && logFilteredData_->getNbLine() > 0_lcount;
        queuePresentationRefresh( false );
        return;
    }

    filteredView_->setVisibility( visibility );
    if ( !preserveMatchSelection && logFilteredData_->getNbLine() > 0_lcount ) {
        const auto lineIndex = logFilteredData_->getLineIndexNumber( currentLineNumber_ );
        filteredView_->selectAndDisplayLine( lineIndex );
    }
}

void CrawlerWidget::setSearchPatternFromPredefinedFilters( const QList<PredefinedFilter>& filters )
{
    if ( filters.isEmpty() ) {
        return;
    }

    const auto& filter = filters.front();
    if ( searchToolbar_->isUseRegexp() != filter.useRegex ) {
        searchToolbar_->setUseRegexp( filter.useRegex );
    }

    searchToolbar_->setSearchPattern(
        searchToolbar_->escapeSearchPattern( filter.pattern, filter.useRegex ) );
}

void CrawlerWidget::activityDetected()
{
    changeDataStatus( DataStatus::OLD_DATA );
}

void CrawlerWidget::setSearchStart( LineNumber startLine )
{
    logMainView_->invalidateMatchSelection();
    filteredView_->invalidateMatchSelection();
    searchStartLine_ = startLine;

    logMainView_->setSearchLimits( searchStartLine_, searchEndLine_ );
    filteredView_->setSearchLimits( searchStartLine_, searchEndLine_ );
}

void CrawlerWidget::setSearchLimits( LineNumber startLine, LineNumber endLine )
{
    // Explicit user range changes replace the snapshot. Automatic append-only
    // end extensions in loadingFinishedHandler bypass this path.
    logMainView_->invalidateMatchSelection();
    filteredView_->invalidateMatchSelection();
    searchStartLine_ = startLine;
    searchEndLine_ = endLine;
    searchEndTracksEof_ = false;

    logMainView_->setSearchLimits( startLine, endLine );
    filteredView_->setSearchLimits( startLine, endLine );
}

void CrawlerWidget::clearSearchLimits()
{
    setSearchLimits( 0_lnum, LineNumber( logData_->getNbLine().get() ) );
    searchEndTracksEof_ = true;
}

void CrawlerWidget::syncFollowModeFromView( bool enabled )
{
    if ( syncingFollowMode_ ) {
        return;
    }
    syncingFollowMode_ = true;
    if ( logMainView_ && logMainView_->isFollowEnabled() != enabled ) {
        logMainView_->followSet( enabled );
    }
    for ( const auto& entry : filteredViewsData_ ) {
        if ( entry.first && entry.first->isFollowEnabled() != enabled ) {
            entry.first->followSet( enabled );
        }
    }
    syncingFollowMode_ = false;
    Q_EMIT followModeChanged( enabled );
}

//
// Private functions
//

// Build the widget and connect all the signals, this must be done once
// the data are attached.
void CrawlerWidget::setup()
{
    LOG_INFO << "Setup crawler widget";
    setOrientation( Qt::Vertical );

    assert( logData_ );
    assert( logFilteredData_ );

    // The views
    auto bottomWindow = new QWidget;
    bottomWindow->setContentsMargins( 2, 0, 2, 0 );

    overviewWidget_ = new OverviewWidget();
    logMainView_
        = new LogMainView( logData_.get(), quickFindPattern_.get(), &overview_, overviewWidget_ );
    logMainView_->setContentsMargins( 2, 0, 2, 0 );

    filteredView_ = new FilteredView( logFilteredData_.get(), quickFindPattern_.get() );
    filteredViewsData_[ filteredView_ ] = logFilteredData_;
    filteredView_->setContentsMargins( 2, 0, 2, 0 );

    overviewWidget_->setOverview( &overview_ );
    overviewWidget_->setParent( logMainView_ );

    // Connect the search to the top view
    logMainView_->useNewFiltering( logFilteredData_.get() );

    // Construct the visibility button
    using VisibilityFlags = LogFilteredData::VisibilityFlags;
    visibilityModel_ = new QStandardItemModel( this );

    QStandardItem* marksAndMatchesItem = new QStandardItem( tr( "Marks and matches" ) );
    marksAndMatchesItem->setData(
        QVariant::fromValue( VisibilityFlags::Marks | VisibilityFlags::Matches ) );
    visibilityModel_->appendRow( marksAndMatchesItem );

    QStandardItem* marksItem = new QStandardItem( tr( "Marks" ) );
    marksItem->setData( QVariant::fromValue<FilteredView::Visibility>( VisibilityFlags::Marks ) );
    visibilityModel_->appendRow( marksItem );

    QStandardItem* matchesItem = new QStandardItem( tr( "Matches" ) );
    matchesItem->setData(
        QVariant::fromValue<FilteredView::Visibility>( VisibilityFlags::Matches ) );
    visibilityModel_->appendRow( matchesItem );

    auto* visibilityView = new QListView( this );
    visibilityView->setMovement( QListView::Static );
    // visibilityView->setMinimumWidth( 170 ); // Only needed with custom style-sheet

    visibilityBox_ = new QComboBox();
    visibilityBox_->setModel( visibilityModel_ );
    visibilityBox_->setView( visibilityView );

    // Select "Marks and matches" by default (same default as the filtered view)
    visibilityBox_->setCurrentIndex( 0 );
    visibilityBox_->setContentsMargins( 2, 2, 2, 2 );

    // TODO: Maybe there is some way to set the popup width to be
    // sized-to-content (as it is when the stylesheet is not overriden) in the
    // stylesheet as opposed to setting a hard min-width on the view above.
    /*visibilityBox_->setStyleSheet( " \
        QComboBox:on {\
            padding: 1px 2px 1px 6px;\
            width: 19px;\
        } \
        QComboBox:!on {\
            padding: 1px 2px 1px 7px;\
            width: 19px;\
            height: 16px;\
            border: 1px solid gray;\
        } \
        QComboBox::drop-down::down-arrow {\
            width: 0px;\
            border-width: 0px;\
        } \
" );*/

    // Construct the Search Info line
    searchInfoLine_ = new InfoLine();
    searchInfoLine_->setFrameStyle( QFrame::StyledPanel );
    searchInfoLine_->setFrameShadow( QFrame::Sunken );
    searchInfoLine_->setLineWidth( 1 );
    searchInfoLine_->setSizePolicy( QSizePolicy::Minimum, QSizePolicy::Minimum );
    auto searchInfoLineSizePolicy = searchInfoLine_->sizePolicy();
    searchInfoLineSizePolicy.setRetainSizeWhenHidden( false );
    searchInfoLine_->setSizePolicy( searchInfoLineSizePolicy );
    searchInfoLineDefaultPalette_ = this->palette();
    searchInfoLine_->setContentsMargins( 2, 2, 2, 2 );

    // Shared search toolbar: owns the search-input QComboBox, option toggles,
    // action buttons, predefined-filters combo and the RegularExpressionPattern
    // construction. CrawlerWidget wires itself to the toolbar's signals below.
    searchToolbar_ = new SearchToolbar( this, savedSearches_ );
    setFocusProxy( searchToolbar_ );

    // Shared view-signal wiring (scratchpad / search composition / splitter /
    // font zoom / exitView / hover) -- the same component
    // FolderCrawlerWidget uses. Hooks adapt the host-specific parts.
    {
        ViewSignalWiring::Hooks hooks;
        hooks.sendToScratchpad
            = [ this ]( const QString& text ) { Q_EMIT sendToScratchpad( text ); };
        hooks.replaceScratchpad
            = [ this ]( const QString& text ) { Q_EMIT replaceDataInScratchpad( text ); };
        hooks.canCopyMatches = [ this ]( AbstractLogView* fromView ) {
            return ( fromView == logMainView_ || fromView == filteredView_ )
                   && canSelectAllMatches();
        };
        hooks.copyMatches = [ this ] { selectAllMatches( false, true ); };
        hooks.saveSplitterSizes = [ this ]() { saveSplitterSizes(); };
        hooks.exitView = [ this ]( AbstractLogView* fromView ) {
            if ( fromView == logMainView_ ) {
                if ( filteredView_ != nullptr ) {
                    filteredView_->setFocus();
                }
            }
            else {
                logMainView_->setFocus();
            }
        };
        hooks.hoveredOverLine = [ this ]( AbstractLogView*, LineNumber line ) {
            overviewWidget_->highlightLine( logFilteredData_->getMatchingLineNumber( line ) );
        };
        hooks.leftHoveringZone = [ this ]() { overviewWidget_->removeHighlight(); };
        viewSignalWiring_
            = std::make_unique<ViewSignalWiring>( this, searchToolbar_, std::move( hooks ) );
    }

    // Context lines controls
    contextLinesSpinBox_ = new QSpinBox();
    contextLinesSpinBox_->setMinimum( 0 );
    contextLinesSpinBox_->setMaximum( 1000 );
    contextLinesSpinBox_->setValue( 0 );
    contextLinesSpinBox_->setToolTip( tr( "Number of context lines" ) );
    contextLinesSpinBox_->setSizePolicy( QSizePolicy::Minimum, QSizePolicy::Minimum );
    const int contextDigitsWidth
        = QFontMetrics( contextLinesSpinBox_->font() ).horizontalAdvance( QStringLiteral( "0000" ) );
    contextLinesSpinBox_->setMinimumWidth( contextDigitsWidth + 32 );

    // Create combobox for context lines mode
    contextLinesComboBox_ = new QComboBox();
    contextLinesComboBox_->setToolTip( tr( "Context lines mode" ) );
    contextLinesComboBox_->setSizePolicy( QSizePolicy::Fixed, QSizePolicy::Fixed );
    contextLinesComboBox_->setContentsMargins( 2, 2, 2, 2 );

    // Add items with user data for mode ID
    contextLinesComboBox_->addItem( tr( "None" ), 0 );
    contextLinesComboBox_->addItem( tr( "Before (-B)" ), 1 );
    contextLinesComboBox_->addItem( tr( "After (-A)" ), 2 );
    contextLinesComboBox_->addItem( tr( "Around (-C)" ), 3 );

    // Set default to None
    contextLinesComboBox_->setCurrentIndex( 0 );

    auto* searchLineLayout = new QHBoxLayout;
    searchLineLayout->setContentsMargins( 2, 2, 2, 2 );

    searchLineLayout->addWidget( visibilityBox_ );
    searchLineLayout->addWidget( searchToolbar_ );
    searchLineLayout->addWidget( contextLinesSpinBox_ );
    searchLineLayout->addWidget( contextLinesComboBox_ );
    searchLineLayout->addWidget( searchInfoLine_ );

    // Construct the bottom window
    tabbedFilteredView_ = new QTabWidget;
    tabbedFilteredView_->setTabsClosable( false );
    tabbedFilteredView_->addTab( filteredView_, "" );
    tabbedFilteredView_->setDocumentMode( true );
    tabbedFilteredView_->setTabBarAutoHide( true );

    auto* bottomMainLayout = new QVBoxLayout;
    bottomMainLayout->addLayout( searchLineLayout );
    bottomMainLayout->addWidget( tabbedFilteredView_ );
    bottomMainLayout->setContentsMargins( 2, 2, 2, 2 );
    bottomWindow->setLayout( bottomMainLayout );

    addWidget( logMainView_ );
    addWidget( bottomWindow );

    // Default search checkboxes (set BEFORE wiring CrawlerWidget to the toolbar
    // signals, matching the original order: the toolbar's internal connections
    // update the completer case sensitivity; the emitted optionsChanged /
    // autoRefreshChanged go nowhere until we connect below).
    auto& config = Configuration::get();
    searchToolbar_->setAutoRefresh( config.isSearchAutoRefreshDefault() );
    searchToolbar_->setMatchCase( !config.isSearchIgnoreCaseDefault() );
    searchToolbar_->setUseRegexp( config.mainRegexpType() == SearchRegexpType::ExtendedRegexp );
    searchToolbar_->setBoolean( config.isSearchLogicalCombiningDefault() );

    // Manually call the handler as it is not called when changing the state programmatically
    searchRefreshChangedHandler( searchToolbar_->isAutoRefresh() );
    resetStateOnSearchPatternChanges();

    // Default splitter position (usually overridden by the config file)
    setSizes( config.splitterSizes() );

    registerShortcuts();
    loadIcons();

    // Wire CrawlerWidget to the shared SearchToolbar's signals.
    // searchRequested (Return / Search clicked, or auto-run from setSearchPattern)
    // -> startNewSearch. Queued so a setSearchPattern-driven auto-run fires on the
    // next event-loop pass (mirrors the original dispatchToMainThread deferral,
    // letting callers like addToSearch/excludeFromSearch unwind first).
    connect( searchToolbar_, &SearchToolbar::searchRequested, this, &CrawlerWidget::startNewSearch,
             Qt::QueuedConnection );
    // stopRequested (Stop clicked) -> stopSearch.
    connect( searchToolbar_, &SearchToolbar::stopRequested, this, &CrawlerWidget::stopSearch );
    // optionsChanged (match case / use regex / boolean toggle) ->
    // resetStateOnSearchPatternChanges (replaces the per-button toggled handlers).
    connect( searchToolbar_, &SearchToolbar::optionsChanged, this,
             &CrawlerWidget::resetStateOnSearchPatternChanges );
    // searchTextChanged (text edited / setSearchPattern) -> resetState + update
    // predefined filters (replaces searchTextChangeHandler).
    connect( searchToolbar_, &SearchToolbar::searchTextChanged, this, [ this ]( QString ) {
        resetStateOnSearchPatternChanges();
        updatePredefinedFiltersWidget();
    } );
    // predefinedFilterActivated (dropdown selection) -> update predefined filters
    // ONLY (must not suspend auto-refresh tracking; restores the original
    // currentIndexChanged -> updatePredefinedFiltersWidget-only split).
    connect( searchToolbar_, &SearchToolbar::predefinedFilterActivated, this,
             [ this ]( QString ) { updatePredefinedFiltersWidget(); } );
    // matchCaseChanged: forwarded to MainWindow (maintains default config).
    connect( searchToolbar_, &SearchToolbar::matchCaseChanged, this, &CrawlerWidget::matchCaseChanged );
    // autoRefreshChanged: run searchRefreshChangedHandler AND forward to MainWindow.
    connect( searchToolbar_, &SearchToolbar::autoRefreshChanged, this,
             &CrawlerWidget::searchRefreshChangedHandler );
    connect( searchToolbar_, &SearchToolbar::autoRefreshChanged, this,
             &CrawlerWidget::searchRefreshChanged );

    // Search-history dialogs remain host-specific.
    connect( searchToolbar_, &SearchToolbar::clearHistoryRequested, this,
             &CrawlerWidget::clearSearchHistory );
    connect( searchToolbar_, &SearchToolbar::editHistoryRequested, this,
             &CrawlerWidget::editSearchHistory );

    // Predefined filters combo is owned by the toolbar; connect its filterChanged.
    connect( searchToolbar_->predefinedFilters(), &PredefinedFiltersComboBox::filterChanged, this,
             &CrawlerWidget::setSearchPatternFromPredefinedFilters );

    // Context lines combo box
    connect( contextLinesComboBox_, QOverload<int>::of( &QComboBox::currentIndexChanged ),
             this, &CrawlerWidget::contextLinesModeChanged );

    // Also connect spinbox changes to update context lines if mode is active
    connect( contextLinesSpinBox_, QOverload<int>::of( &QSpinBox::valueChanged ),
             this, &CrawlerWidget::contextLinesValueChanged );

    connect( visibilityBox_, QOverload<int>::of( &QComboBox::currentIndexChanged ), this,
             &CrawlerWidget::changeFilteredViewVisibility );

    // AbstractLogView self-schedules its viewport repaint on every selection
    // change (mousePressEvent + the keyboard displayLine paths), so the main
    // view no longer needs a host-side connect(newSelection -> update()).
    connect( logMainView_, &LogMainView::newSelection, this,
             &CrawlerWidget::updateLineNumberHandler );

    connect( logMainView_, &LogMainView::markLines, this, &CrawlerWidget::markLinesFromMain );
    connect( logMainView_, &LogMainView::deleteMarkLines, this,
             &CrawlerWidget::deleteMarkLinesFromMain );

    // Shared view-signal wiring: add/exclude/replace-search,
    // saveDefaultSplitterSizes, changeFontSize, scratchpad, exitView.
    viewSignalWiring_->wireView( logMainView_ );

    // Follow option (up and down)
    connect( this, &CrawlerWidget::followSet, logMainView_, &LogMainView::followSet );
    connect( logMainView_, &LogMainView::followModeChanged, this,
             &CrawlerWidget::syncFollowModeFromView );

    connect( this, &CrawlerWidget::textWrapSet, logMainView_, &LogMainView::textWrapSet );

    // Detect activity in the views
    connect( logMainView_, &LogMainView::activity, this, &CrawlerWidget::activityDetected );

    connect( logMainView_, &LogMainView::changeSearchStart, this,
             &CrawlerWidget::setSearchStart );

    connect( logMainView_, &LogMainView::changeSearchLimits, this,
             &CrawlerWidget::setSearchLimits );

    connect( logMainView_, &LogMainView::clearSearchLimits, this,
             &CrawlerWidget::clearSearchLimits );

    connect( tabbedFilteredView_, &QTabWidget::currentChanged, this,
             &CrawlerWidget::changeFilteredView );

    connect( tabbedFilteredView_, &QTabWidget::tabCloseRequested, this,
             &CrawlerWidget::closeFilteredView );

    connectModelPublication( logFilteredData_.get() );

    // Throttle timer for search updates during live streaming
    searchUpdateThrottleTimer_.setSingleShot( true );
    connect( &searchUpdateThrottleTimer_, &QTimer::timeout, this,
             &CrawlerWidget::fireThrottledSearchUpdate );

    // Sent load file update to MainWindow (for status update)
    connect( logData_.get(), &SearchableLogData::loadingProgressed, this,
             &CrawlerWidget::loadingProgressed );
    connect( logData_.get(), &SearchableLogData::loadingFinished, this,
             &CrawlerWidget::loadingFinishedHandler );
    connect( logData_.get(), &SearchableLogData::fileChanged, this,
             &CrawlerWidget::fileChangedHandler );

    // The option-toggle button connections (search auto-refresh / match case /
    // use regex / boolean) now live in SearchToolbar, which re-emits
    // autoRefreshChanged / matchCaseChanged / optionsChanged. Those are wired
    // above (searchToolbar_ -> handlers / MainWindow-facing signals).

    // Switch between views
    // Color labels: the shared controller owns the manager and keeps every
    // watched view's quick highlighters in sync (context-menu signals +
    // digit shortcuts registered in registerShortcuts).
    colorLabelsController_.watchView( logMainView_ );

    connectAllFilteredViewSlots( filteredView_ );

    updatePredefinedFiltersWidget();
}

void CrawlerWidget::changeFilteredView( int tabIndex )
{
    if ( resourcesRetiring_ ) return;
    searchUpdateThrottleTimer_.stop();
    searchUpdatePending_ = false;
    presentationSelectionRestorePending_ = false;
    retireSearchStatusPresentation();
    logFilteredData_->interruptSearch();
    if ( tabIndex >= 0 ) {
        auto* tabFilteredView
            = qobject_cast<FilteredView*>( tabbedFilteredView_->widget( tabIndex ) );

        filteredView_ = tabFilteredView;
        if ( qfSavedFocus_ != logMainView_ && qfSavedFocus_ != filteredView_ ) {
            qfSavedFocus_.clear();
        }
        logFilteredData_ = filteredViewsData_.at( tabFilteredView );
        lastPublishedMatchCount_ = logFilteredData_->getNbMatches();

        Q_EMIT filteredViewChanged();

        logMainView_->useNewFiltering( logFilteredData_.get() );
        changeFilteredViewVisibility( visibilityBox_->currentIndex() );
    }
}

void CrawlerWidget::closeFilteredView( int tabIndex )
{
    if ( resourcesRetiring_ ) return;
    if ( tabIndex < 0 || tabIndex >= tabbedFilteredView_->count()
         || tabbedFilteredView_->count() <= 1 ) {
        return;
    }

    if ( tabIndex == tabbedFilteredView_->currentIndex() ) {
        const auto replacementIndex = tabIndex == 0 ? 1 : tabIndex - 1;
        tabbedFilteredView_->setCurrentIndex( replacementIndex );
    }

    auto* tabFilteredView
        = qobject_cast<FilteredView*>( tabbedFilteredView_->widget( tabIndex ) );
    if ( tabFilteredView == nullptr ) {
        return;
    }
    connect( tabFilteredView, &QObject::destroyed, this,
             [ this, tabFilteredView ] { filteredViewDestroyed( tabFilteredView ); } );
    if ( tabbedFilteredView_->count() == 2 ) {
        tabbedFilteredView_->setTabsClosable( false );
    }
    // Retire membership now, but keep its model in filteredViewsData_ until the
    // view has stopped using it. deleteLater alone leaves a closed pane targetable
    // until the event loop runs, and releasing its model here would race workers.
    tabbedFilteredView_->removeTab( tabIndex );
    tabFilteredView->deleteLater();
}

void CrawlerWidget::filteredViewDestroyed( FilteredView* view )
{
    if ( filteredView_ == view ) {
        filteredView_ = nullptr;
    }
    filteredViewsData_.erase( view );
}

void CrawlerWidget::saveSplitterSizes() const
{
    LOG_INFO << "Saving default splitter size";
    auto& splitterConfig = Configuration::get();
    splitterConfig.setSplitterSizes( sizes() );
    splitterConfig.save();
}

void CrawlerWidget::connectAllFilteredViewSlots( FilteredView* view )
{
    // AbstractLogView self-schedules its viewport repaint on selection change
    // (mousePressEvent), so the filtered view no longer needs a host-side
    // connect(newSelection -> view->update()).
    connect( view, &FilteredView::newSelection, this, &CrawlerWidget::jumpToMatchingLine );

    connect( view, &FilteredView::markLines, this, &CrawlerWidget::markLinesFromFiltered );
    connect( view, &FilteredView::deleteMarkLines, this,
             &CrawlerWidget::deleteMarkLinesFromFiltered );

    connect( this, &CrawlerWidget::followSet, view, &FilteredView::followSet );

    connect( view, &FilteredView::followModeChanged, this, &CrawlerWidget::syncFollowModeFromView );

    connect( this, &CrawlerWidget::textWrapSet, view, &FilteredView::textWrapSet );

    connect( view, &FilteredView::activity, this, &CrawlerWidget::activityDetected );

    connect( view, &FilteredView::changeSearchStart, this, &CrawlerWidget::setSearchStart );

    connect( view, &FilteredView::changeSearchLimits, this, &CrawlerWidget::setSearchLimits );

    connect( view, &FilteredView::clearSearchLimits, this, &CrawlerWidget::clearSearchLimits );

    // Color labels for this (possibly keep-results) filtered view: shared
    // controller, seeded with any labels already set on the other views.
    colorLabelsController_.watchView( view );

    // Shared view-signal wiring (search composition /
    // splitter / font zoom / scratchpad / exitView) + hover -> minimap
    // highlight (single-file wires hover on the filtered view only).
    viewSignalWiring_->wireView( view );
    viewSignalWiring_->wireHover( view );
}

void CrawlerWidget::registerShortcuts()
{
    LOG_INFO << "registering shortcuts for crawler widget";

    for ( auto& shortcut : shortcuts_ ) {
        shortcut.second->deleteLater();
    }

    shortcuts_.clear();

    // Widget-level crawler family (visibility cycling, option toggles,
    // keep-results, auto-refresh, top-view resize, Esc refocus): shared with
    // FolderCrawlerWidget via klogg::registerCrawlerShortcuts.
    klogg::CrawlerShortcutHooks hooks;
    hooks.visibilityBox = [ this ]() { return visibilityBox_; };
    hooks.searchToolbar = [ this ]() { return searchToolbar_; };
    hooks.changeTopViewSize = [ this ]( int delta ) { changeTopViewSize( delta ); };
    hooks.activeView = [ this ]() { return activeView(); };
    klogg::registerCrawlerShortcuts( this, shortcuts_, hooks );

    // Color-label shortcuts (1..9 add, 0 remove, Cmd+D next, Cmd+Shift+0 clear)
    // are owned by the shared controller (same actions, same widget-level
    // context as before; also used by FolderCrawlerWidget).
    colorLabelsController_.registerShortcuts();

    logMainView_->registerShortcuts();
    filteredView_->registerShortcuts();
}

void CrawlerWidget::loadIcons()
{
    // All migrated button icons are owned by the SearchToolbar (which has its
    // own IconLoader and reloads on StyleChange via its own changeEvent path).
    searchToolbar_->loadIcons();
}

void CrawlerWidget::setAppliedSearchPattern( const RegularExpressionPattern& pattern,
                                              bool updateHiddenViews )
{
    currentSearchPattern_ = pattern;
    if ( presentationActive_ || updateHiddenViews ) {
        presentationSearchPatternPending_ = false;
        logMainView_->setSearchPattern( currentSearchPattern_ );
        filteredView_->setSearchPattern( currentSearchPattern_ );
    }
    else {
        presentationSearchPatternPending_ = true;
        queuePresentationRefresh( false );
    }
}

// Create a new search using the text passed, replace the currently
// used one and destroy the old one.
void CrawlerWidget::replaceCurrentSearch( const QString& searchText )
{
    if ( resourcesRetiring_ ) return;
    LOG_INFO << "replacing current search with " << searchText;
    searchUpdateThrottleTimer_.stop();
    searchUpdatePending_ = false;
    presentationSelectionRestorePending_ = false;
    retireSearchStatusPresentation();

    // Advance the generation counter BEFORE interrupting.  Every code path
    // out of this function abandons the prior search results (clearSearch()
    // is called below regardless of whether the user typed empty text, an
    // invalid regex, or a valid one); progress signals already queued from
    // the prior search must therefore be treated as stale.
    //
    // The follow-up runSearch() on the valid-regex path will advance the
    // counter again, which is harmless -- only equality matters for the
    // staleness gate.  The bump must NOT live inside interruptSearch():
    // CrawlerWidget::stopSearch also calls interruptSearch() and depends
    // on the final status signal reaching updateSearchStatus() to run the
    // Stop-button UI cleanup.
    logMainView_->invalidateMatchSelection();
    filteredView_->invalidateMatchSelection();
    logFilteredData_->bumpSearchGeneration();
    logFilteredData_->interruptSearch();

    lastPublishedMatchCount_ = 0_lcount;
    if ( presentationActive_ ) {
        nbMatches_ = 0_lcount;
    }

    // Switch to "Marks and matches" view when in "Marks" view
    using VisibilityFlags = LogFilteredData::VisibilityFlags;
    if ( !filteredView_->visibility().testFlag( VisibilityFlags::Matches ) ) {
        visibilityBox_->setCurrentIndex( 0 );
    }

    // Clear and recompute the content of the filtered window.
    logFilteredData_->clearSearch();
    if ( klogg::emptyLensFilterPolicy(
             searchText.isEmpty(),
             Configuration::get().showAllInFilteredViewWhenSearchEmpty() )
         == klogg::EmptyFilterPolicy::MirrorAllLines ) {
        logFilteredData_->setAllLinesVisible( true );
    }
    if ( presentationActive_ ) {
        filteredView_->updateData();
        overview_.updateData( logData_->getNbLine() );
    }
    else {
        queuePresentationRefresh( false );
    }

    if ( !searchText.isEmpty() ) {

        // Constructs the regexp (verbatim construction now lives in
        // SearchToolbar::currentRegularExpressionPattern()).
        auto regexpPattern = searchToolbar_->currentRegularExpressionPattern();

        RegularExpression hsExpression{ regexpPattern };
        auto isValidExpression = hsExpression.isValid();

        if ( isValidExpression ) {
            // Activate the stop button
            searchToolbar_->setSearchInProgress( true );
            // Start a new asynchronous search
            logFilteredData_->runSearch( regexpPattern, searchStartLine_, searchEndLine_ );
            // Accept auto-refresh of the search
            searchState_.startSearch();
            searchInfoLine_->hide();
            setAppliedSearchPattern( regexpPattern );
        }
        else {
            // The regexp is wrong
            logFilteredData_->clearSearch();
            if ( presentationActive_ ) {
                filteredView_->updateData();
            }
            else {
                queuePresentationRefresh( false );
            }
            searchState_.resetState();

            // Inform the user
            QString errorString = hsExpression.errorString();
            QString errorMessage = tr( "Error in expression" );
            // const int offset = regexp.patternErrorOffset();
            // if ( offset != -1 ) {
            //     errorMessage += " at position ";
            //     errorMessage += QString::number( offset );
            // }
            errorMessage += ": ";
            errorMessage += errorString;
            searchInfoLine_->setPalette( ErrorPalette );
            searchInfoLine_->setText( errorMessage );
            searchInfoLine_->show();

            setAppliedSearchPattern( {} );
        }
    }
    else {
        setAppliedSearchPattern( {} );
        searchState_.resetState();
        printSearchInfoMessage();
    }
}

// Updates the content of the drop down list for the saved searches,
// called when the SavedSearch has been changed.
void CrawlerWidget::updateSearchCombo()
{
    auto searchHistory = savedSearches_->recentSearches();
    searchToolbar_->setItems( searchHistory );
}

// Print the search info message.
void CrawlerWidget::printSearchInfoMessage( LinesCount nbMatches )
{
    QString text;

    switch ( searchState_.getState() ) {
    case SearchState::NoSearch:
        // Blank text is fine
        break;
    case SearchState::Static:
    case SearchState::Autorefreshing:
        // Some languages translate the plural the same as the singular, so use the full string
        text = nbMatches.get() > 1 ? tr( "%1 matches found" ).arg( nbMatches.get() )
                                   : tr( "%1 match found" ).arg( nbMatches.get() );
        break;
    case SearchState::FileTruncated:
    case SearchState::TruncatedAutorefreshing:
        text = tr( "File truncated on disk" );
        break;
    }

    searchInfoLine_->setPalette( searchInfoLineDefaultPalette_ );
    searchInfoLine_->setText( text );
    searchInfoLine_->setVisible( !text.isEmpty() );
}

// Change the data status and, if needed, advise upstream.
void CrawlerWidget::changeDataStatus( DataStatus status )
{
    if ( ( status != dataStatus_ )
         && ( !( dataStatus_ == DataStatus::NEW_FILTERED_DATA
                 && status == DataStatus::NEW_DATA ) ) ) {
        dataStatus_ = status;
        Q_EMIT dataStatusChanged( dataStatus_ );
    }
}

// Determine the right encoding and set the views.
void CrawlerWidget::updateEncoding()
{
    const QTextCodec* textCodec = [ this ]() {
        QTextCodec* codec = nullptr;
        if ( !encodingMib_ ) {
            codec = logData_->getDetectedEncoding();
        }
        else {
            codec = QTextCodec::codecForMib( *encodingMib_ );
        }

        if ( codec ) {
            return codec;
        }

        const auto defaultEncodingMib = Configuration::get().defaultEncodingMib();
        if ( defaultEncodingMib >= 0 ) {
            codec = QTextCodec::codecForMib( defaultEncodingMib );
        }

        return codec ? codec : QTextCodec::codecForName( "UTF-8" );
    }();

    QString encodingPrefix = encodingMib_ ? tr( "Displayed as %1" ) : tr( "Detected as %1" );
    encodingText_ = encodingPrefix.arg( textCodec->name().constData() );

    const auto encodingName = textCodec->name();
    const auto usesEncoding = [ &encodingName ]( const AbstractLogData* logData ) {
        const auto* const current = logData != nullptr ? logData->getDisplayEncoding() : nullptr;
        return current != nullptr
            && current->name().compare( encodingName, Qt::CaseInsensitive ) == 0;
    };

    const bool sourceEncodingChanged = !usesEncoding( logData_.get() );
    const bool filteredEncodingChanged = !usesEncoding( logFilteredData_.get() );
    if ( !sourceEncodingChanged && !filteredEncodingChanged ) {
        return;
    }

    invalidateMatchSelections();
    if ( sourceEncodingChanged ) {
        // Repeated live append notifications normally retain the same decoder;
        // interrupt loading only for a real encoding transition.
        logData_->interruptLoading();
        logData_->setDisplayEncoding( encodingName.constData() );
    }
    if ( filteredEncodingChanged ) {
        logFilteredData_->setDisplayEncoding( encodingName.constData() );
    }
    if ( presentationActive_ ) {
        logMainView_->forceRefresh();
        filteredView_->forceRefresh();
    }
    else {
        queuePresentationRefresh( false );
    }
}

// Change the respective size of the two views
void CrawlerWidget::changeTopViewSize( int32_t delta )
{
    int min, max;
    getRange( 1, &min, &max );
    LOG_DEBUG << "CrawlerWidget::changeTopViewSize " << sizes().at( 0 ) << " " << min << " " << max;
    moveSplitter( closestLegalPosition( sizes().at( 0 ) + ( delta * 10 ), 1 ), 1 );
    LOG_DEBUG << "CrawlerWidget::changeTopViewSize " << sizes().at( 0 );
}

//
// SearchState implementation
//
void CrawlerWidget::SearchState::resetState()
{
    state_ = NoSearch;
}

void CrawlerWidget::SearchState::setAutorefresh( bool refresh )
{
    autoRefreshRequested_ = refresh;

    if ( refresh ) {
        if ( state_ == Static )
            state_ = Autorefreshing;
        /*
        else if ( state_ == FileTruncated )
            state_ = TruncatedAutorefreshing;
        */
    }
    else {
        if ( state_ == Autorefreshing )
            state_ = Static;
        else if ( state_ == TruncatedAutorefreshing )
            state_ = FileTruncated;
    }
}

void CrawlerWidget::SearchState::truncateFile()
{
    if ( state_ == Autorefreshing || state_ == TruncatedAutorefreshing ) {
        state_ = TruncatedAutorefreshing;
    }
    else {
        state_ = FileTruncated;
    }
}

void CrawlerWidget::SearchState::changeExpression()
{
    if ( state_ == Autorefreshing )
        state_ = Static;
}

void CrawlerWidget::SearchState::stopSearch()
{
    if ( state_ == Autorefreshing )
        state_ = Static;
}

void CrawlerWidget::SearchState::startSearch()
{
    if ( autoRefreshRequested_ )
        state_ = Autorefreshing;
    else
        state_ = Static;
}

/*
 * CrawlerWidgetContext
 */
CrawlerWidgetContext::CrawlerWidgetContext( const QString& string )
{
    if ( string.startsWith( '{' ) ) {
        loadFromJson( string );
    }
    else {
        loadFromString( string );
    }
}

void CrawlerWidgetContext::loadFromString( const QString& string )
{
    QRegularExpression regex( "S(\\d+):(\\d+)" );
    QRegularExpressionMatch match = regex.match( string );
    if ( match.hasMatch() ) {
        sizes_ = { match.captured( 1 ).toInt(), match.captured( 2 ).toInt() };
        LOG_DEBUG << "sizes_: " << sizes_[ 0 ] << " " << sizes_[ 1 ];
    }
    else {
        LOG_WARNING << "Unrecognised view size: " << string.toLocal8Bit().data();

        // Default values;
        sizes_ = { 400, 100 };
    }

    QRegularExpression case_refresh_regex( "IC(\\d+):AR(\\d+)" );
    match = case_refresh_regex.match( string );
    if ( match.hasMatch() ) {
        ignoreCase_ = ( match.captured( 1 ).toInt() == 1 );
        autoRefresh_ = ( match.captured( 2 ).toInt() == 1 );

        LOG_DEBUG << "ignore_case_: " << ignoreCase_ << " auto_refresh_: " << autoRefresh_;
    }
    else {
        LOG_WARNING << "Unrecognised case/refresh: " << string.toLocal8Bit().data();
        ignoreCase_ = false;
        autoRefresh_ = false;
    }

    QRegularExpression follow_regex( "AR(\\d+):FF(\\d+)" );
    match = follow_regex.match( string );
    if ( match.hasMatch() ) {
        followFile_ = ( match.captured( 2 ).toInt() == 1 );

        LOG_DEBUG << "follow_file_: " << followFile_;
    }
    else {
        LOG_WARNING << "Unrecognised follow file " << string.toLocal8Bit().data();
        followFile_ = false;
    }

    useRegexp_ = Configuration::get().mainRegexpType() == SearchRegexpType::ExtendedRegexp;
}

void CrawlerWidgetContext::loadFromJson( const QString& json )
{
    const auto properties = QJsonDocument::fromJson( json.toLatin1() ).toVariant().toMap();

    if ( properties.contains( "S" ) ) {
        const auto sizes = properties.value( "S" ).toList();
        for ( const auto& s : sizes ) {
            sizes_.append( s.toInt() );
        }
    }

    ignoreCase_ = properties.value( "IC" ).toBool();
    autoRefresh_ = properties.value( "AR" ).toBool();
    followFile_ = properties.value( "FF" ).toBool();
    if ( properties.contains( "RE" ) ) {
        useRegexp_ = properties.value( "RE" ).toBool();
    }
    else {
        useRegexp_ = Configuration::get().mainRegexpType() == SearchRegexpType::ExtendedRegexp;
    }

    if ( properties.contains( "IR" ) ) {
        inverseRegexp_ = properties.value( "IR" ).toBool();
    }
    else {
        inverseRegexp_ = false;
    }

    if ( properties.contains( "BC" ) ) {
        useBooleanCombination_ = properties.value( "BC" ).toBool();
    }
    else {
        useBooleanCombination_ = false;
    }

    if ( properties.contains( "M" ) ) {
        const auto marks = properties.value( "M" ).toList();
        for ( const auto& m : marks ) {
            marks_.append( m.toUInt() );
        }
    }
}

QString CrawlerWidgetContext::toString() const
{
    const auto toVariantList = []( const auto& list ) -> QVariantList {
        QVariantList variantList;
        for ( const auto& item : list ) {
            variantList.append( static_cast<qulonglong>( item ) );
        }
        return variantList;
    };

    QVariantMap properies;

    properies[ "S" ] = toVariantList( sizes_ );
    properies[ "IC" ] = ignoreCase_;
    properies[ "AR" ] = autoRefresh_;
    properies[ "FF" ] = followFile_;
    properies[ "RE" ] = useRegexp_;
    properies[ "IR" ] = inverseRegexp_;
    properies[ "BC" ] = useBooleanCombination_;
    properies[ "M" ] = toVariantList( marks_ );

    return QJsonDocument::fromVariant( properies ).toJson( QJsonDocument::Compact );
}

void CrawlerWidget::contextLinesModeChanged( int index )
{
    // Get mode from user data
    const int mode = contextLinesComboBox_->itemData( index ).toInt();
    contextLinesMode_ = mode;
    
    // Apply context lines if value is non-zero
    if ( contextLinesSpinBox_->value() > 0 ) {
        applyContextLines();
    }
    else {
        // If value is 0, clear context lines
        logFilteredData_->setContextLines( 0, 0 );
        if ( presentationActive_ ) {
            filteredView_->updateData();
        }
        else {
            filteredView_->refreshMatchSelection();
            queuePresentationRefresh( false );
        }
    }
}

void CrawlerWidget::contextLinesValueChanged( int value )
{
    // Apply context lines if mode is active
    if ( contextLinesMode_ > 0 && value > 0 ) {
        applyContextLines();
    }
    else {
        // Clear context lines if value is 0 or no mode selected
        logFilteredData_->setContextLines( 0, 0 );
        // Note: We intentionally don't reset contextLinesMode_ here when value becomes 0,
        // so that the user's selection (-A/-B/-C) persists for future value changes.
        if ( presentationActive_ ) {
            filteredView_->updateData();
        }
        else {
            filteredView_->refreshMatchSelection();
            queuePresentationRefresh( false );
        }
    }
}

void CrawlerWidget::updateContextLinesModel()
{
    if ( !logFilteredData_ ) {
        return;
    }

    const int count = contextLinesSpinBox_->value();
    switch ( contextLinesMode_ ) {
        case 1:
            logFilteredData_->setContextLines( count, 0 );
            break;
        case 2:
            logFilteredData_->setContextLines( 0, count );
            break;
        case 3:
            logFilteredData_->setContextLines( count, count );
            break;
        default:
            logFilteredData_->setContextLines( 0, 0 );
            break;
    }
    if ( !presentationActive_ ) {
        filteredView_->refreshMatchSelection();
    }
}

void CrawlerWidget::applyContextLines()
{
    if ( !logFilteredData_ || contextLinesMode_ == 0 || contextLinesSpinBox_->value() == 0 ) {
        return;
    }

    updateContextLinesModel();
    if ( presentationActive_ ) {
        filteredView_->updateData();
    }
    else {
        queuePresentationRefresh( false );
    }
}
