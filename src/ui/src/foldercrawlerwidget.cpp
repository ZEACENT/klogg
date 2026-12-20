/*
 * Copyright (C) 2026 Anton Filimonov and other contributors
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

#include "foldercrawlerwidget.h"

#include <QApplication>
#include <QCoreApplication>
#include <QEvent>
#include <QSet>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFontMetrics>
#include <QInputDialog>
#include <QSpinBox>
#include <QStringListModel>
#include <QTextCodec>
#include <QFont>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QShortcut>
#include <QSplitter>
#include <QToolButton>
#include <QTabWidget>
#include <QTimer>
#include <QThread>
#include <QVBoxLayout>

#include "qtcompat/qtcompat.h"

#include <algorithm>

#include "abstractlogview.h"
#include "configuration.h"
#include "crawlershortcuts.h"
#include "folderenumeration.h"
#include "folderfilteredview.h"
#include "foldersearchengine.h"
#include "foldersearchresults.h"
#include "loadingstatus.h"
#include "log.h"
#include "logdata.h"
#include "logmainview.h"
#include "overviewwidget.h"
#include "predefinedfilters.h"
#include "predefinedfilterscombobox.h"
#include "quickfindpattern.h"
#include "regularexpression.h"
#include "regularexpressionpattern.h"
#include "savedsearches.h"
#include "searchablelogdata.h"
#include "searchsettings.h"
#include "searchtoolbar.h"

namespace {
constexpr int kSearchStatusPresentationIntervalMs = 100;
}

// Implementation of the view context for FolderCrawlerWidget (mirrors
// CrawlerWidgetContext in crawlerwidget.cpp:96-170). Serializes the search
// pattern text + option toggles (+ optional splitter sizes) so folder tabs can
// be persisted and restored across sessions. doSetViewContext restores the
// pattern + toggles WITHOUT auto-running a search (one Enter re-runs), matching
// the requirement that restoring a session does not kick off heavy work.
class FolderCrawlerContext : public ViewContextInterface {
  public:
    // Construct from the stored JSON string (forwarded by setViewContext).
    explicit FolderCrawlerContext( const QString& json )
    {
        loadFromJson( json );
    }

    // Construct from the live widget state (used by doGetViewContext).
    FolderCrawlerContext( QString pattern, bool ignoreCase, bool useRegexp, bool inverse,
                          bool boolean, QList<int> sizes, QVariantMap marks )
        : pattern_{ std::move( pattern ) }
        , ignoreCase_{ ignoreCase }
        , useRegexp_{ useRegexp }
        , inverse_{ inverse }
        , boolean_{ boolean }
        , sizes_{ std::move( sizes ) }
        , marks_{ std::move( marks ) }
    {
    }

    QString toString() const override
    {
        QVariantMap properties;
        properties[ "P" ] = pattern_;
        properties[ "IC" ] = ignoreCase_;
        properties[ "RE" ] = useRegexp_;
        properties[ "IR" ] = inverse_;
        properties[ "BC" ] = boolean_;

        QVariantList sizeVariants;
        for ( const auto s : sizes_ ) {
            sizeVariants.append( s );
        }
        properties[ "S" ] = sizeVariants;

        // Marks: { relativeFilePath: [line, ...] } -- relative so a moved
        // folder still restores (single-file CrawlerWidgetContext persists
        // marks too; folder mode has one list per file).
        if ( !marks_.isEmpty() ) {
            properties[ "M" ] = marks_;
        }

        return QJsonDocument::fromVariant( properties ).toJson( QJsonDocument::Compact );
    }

    const QString& pattern() const
    {
        return pattern_;
    }
    bool ignoreCase() const
    {
        return ignoreCase_;
    }
    bool useRegexp() const
    {
        return useRegexp_;
    }
    bool inverse() const
    {
        return inverse_;
    }
    bool boolean() const
    {
        return boolean_;
    }
    QList<int> sizes() const
    {
        return sizes_;
    }
    const QVariantMap& marks() const
    {
        return marks_;
    }

  private:
    void loadFromJson( const QString& json )
    {
        const auto properties = QJsonDocument::fromJson( json.toLatin1() ).toVariant().toMap();

        pattern_ = properties.value( "P" ).toString();
        ignoreCase_ = properties.value( "IC" ).toBool();
        useRegexp_ = properties.value( "RE" ).toBool();
        inverse_ = properties.value( "IR" ).toBool();
        boolean_ = properties.value( "BC" ).toBool();

        if ( properties.contains( "S" ) ) {
            const auto sizes = properties.value( "S" ).toList();
            for ( const auto& s : sizes ) {
                sizes_.append( s.toInt() );
            }
        }

        marks_ = properties.value( "M" ).toMap();
    }

    QString pattern_;
    bool ignoreCase_ = false;
    bool useRegexp_ = false;
    bool inverse_ = false;
    bool boolean_ = false;
    QList<int> sizes_;
    QVariantMap marks_;
};

// Defined out-of-line so the unique_ptr<FolderFilteredMarkProvider> member
// (incomplete in the header) destroys where the provider type is complete.
FolderCrawlerWidget::ResultPane::ResultPane() = default;
FolderCrawlerWidget::ResultPane::~ResultPane() = default;

QStringList FolderCrawlerWidget::enumerateSearchFolder( const QString& path,
    const FolderSearchEngine::StopPredicate& shouldStop )
{
    const auto files = enumerateFolderFiles( path, {}, shouldStop );
    QStringList snapshot;
    snapshot.reserve( static_cast<int>( files.size() ) );
    for ( const auto& file : files ) snapshot.append( file );
    return snapshot;
}

FolderCrawlerWidget::FolderCrawlerWidget( QWidget* parent )
    : QWidget( parent )
    , colorLabelsController_( this, [ this ]() { return activeView(); } )
    , presentationRefreshTimer_( klogg::kIncrementalPresentationIntervalMs,
                                 [ this ] { deliverFolderPresentationRefresh(); } )
    , statusRefreshTimer_( kSearchStatusPresentationIntervalMs,
                           [ this ] { deliverFolderStatusRefresh(); } )
{
    placeholderData_ = std::make_shared<LogData>();
    currentMainData_ = placeholderData_;
    quickFindPattern_ = std::make_shared<QuickFindPattern>();
    // QObject ownership is transferred to this widget.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    engine_ = new FolderSearchEngine( enumerateSearchFolder, this );

    // --- toolbar ---
    // SearchToolbar (shared with CrawlerWidget) owns the search input + option
    // toggles + Search/Stop buttons. Folder mode passes null SavedSearches
    // (no history). Collapse/expand + status label sit alongside it.
    searchToolbar_ = new SearchToolbar( this, nullptr );

    // Shared view-signal wiring (scratchpad / search composition / splitter
    // save / font zoom / exitView / hover-highlight) --
    // the same component CrawlerWidget uses, so folder views cannot drift from
    // single-file behavior again. Hooks adapt the host-specific parts.
    {
        ViewSignalWiring::Hooks hooks;
        hooks.sendToScratchpad
            = [ this ]( const QString& text ) { Q_EMIT sendToScratchpad( text ); };
        hooks.replaceScratchpad
            = [ this ]( const QString& text ) { Q_EMIT replaceDataInScratchpad( text ); };
        hooks.canCopyMatches = [ this ]( AbstractLogView* fromView ) {
            return ( fromView == mainView_ || fromView == activeFilteredView() )
                   && canSelectAllMatches();
        };
        hooks.copyMatches = [ this ] { selectAllMatches( false, true ); };
        hooks.saveSplitterSizes = [ this ]() {
            auto& splitterConfig = Configuration::get();
            splitterConfig.setSplitterSizes( splitter_->sizes() );
            splitterConfig.save();
        };
        hooks.exitView = [ this ]( AbstractLogView* fromView ) {
            if ( fromView == mainView_ ) {
                if ( auto* const fv = activeFilteredView() ) {
                    fv->setFocus();
                }
            }
            else {
                mainView_->setFocus();
            }
        };
        hooks.hoveredOverLine
            = [ this ]( AbstractLogView* view, LineNumber row ) { highlightOverviewForRow( view, row ); };
        hooks.leftHoveringZone = [ this ]() { overviewWidget_->removeHighlight(); };
        viewSignalWiring_
            = std::make_unique<ViewSignalWiring>( this, searchToolbar_, std::move( hooks ) );
    }
    // Folder search is a one-shot grep (no file watching) with no notion of
    // predefined filters, favorites, keep-results, or auto-refresh -- hide
    // those file-search-only controls so the toolbar is not littered with
    // inert buttons. The toggles that matter for grep (case / regex / inverse
    // / boolean) and the search-history dropdown stay.
    searchToolbar_->searchRefreshButton()->hide();
    // keepSearchResultsButton stays VISIBLE: folder search supports Keep results
    // (snapshot the current pane, start the next search in a new tab).
    // Predefined filters + favorites are shared global pattern stores; they
    // apply to folder search the same way as single-file (wired below).
    collapseAllButton_ = new QToolButton( this );
    collapseAllButton_->setText( tr( "Collapse all" ) );
    expandAllButton_ = new QToolButton( this );
    expandAllButton_->setText( tr( "Expand all" ) );
    statusLabel_ = new QLabel( this );
    statusLabelDefaultPalette_ = statusLabel_->palette();
    // Results-view visibility filter (parity with CrawlerWidget). Index order
    // maps to FolderSearchResults::Visibility in changeFilteredViewVisibility.
    visibilityBox_ = new QComboBox( this );
    visibilityBox_->addItem( tr( "Marks and matches" ) );
    visibilityBox_->addItem( tr( "Marks" ) );
    visibilityBox_->addItem( tr( "Matches" ) );
    visibilityBox_->setCurrentIndex( 0 );
    // grep -A/-B/-C context controls (mirrors CrawlerWidget's
    // contextLinesSpinBox_ + contextLinesComboBox_). Combo itemData encodes the
    // mode: 0=None, 1=Before(-B), 2=After(-A), 3=Around(-C).
    contextLinesSpinBox_ = new QSpinBox( this );
    contextLinesSpinBox_->setMinimum( 0 );
    contextLinesSpinBox_->setMaximum( 1000 );
    contextLinesSpinBox_->setValue( 0 );
    contextLinesSpinBox_->setToolTip( tr( "Number of context lines" ) );
    contextLinesSpinBox_->setSizePolicy( QSizePolicy::Minimum, QSizePolicy::Minimum );
    contextLinesSpinBox_->setMinimumWidth(
        QFontMetrics( contextLinesSpinBox_->font() ).horizontalAdvance( QStringLiteral( "0000" ) )
        + 32 );
    contextLinesComboBox_ = new QComboBox( this );
    contextLinesComboBox_->setToolTip( tr( "Context lines mode" ) );
    contextLinesComboBox_->setSizePolicy( QSizePolicy::Fixed, QSizePolicy::Fixed );
    contextLinesComboBox_->setContentsMargins( 2, 2, 2, 2 );
    contextLinesComboBox_->addItem( tr( "None" ), 0 );
    contextLinesComboBox_->addItem( tr( "Before (-B)" ), 1 );
    contextLinesComboBox_->addItem( tr( "After (-A)" ), 2 );
    contextLinesComboBox_->addItem( tr( "Around (-C)" ), 3 );
    contextLinesComboBox_->setCurrentIndex( 0 );

    auto* toolbar = new QHBoxLayout;
    // visibilityBox_ ("Marks and matches") is added FIRST, matching single-file
    // CrawlerWidget (crawlerwidget.cpp:1287) where it sits at the far left of the
    // results toolbar, ahead of the search bar. The folder-only collapse/expand
    // buttons follow the search bar so they no longer displace the shared combo.
    toolbar->addWidget( visibilityBox_ );
    toolbar->addWidget( searchToolbar_, 1 );
    toolbar->addSpacing( 12 );
    toolbar->addWidget( collapseAllButton_ );
    toolbar->addWidget( expandAllButton_ );
    toolbar->addWidget( contextLinesSpinBox_ );
    toolbar->addWidget( contextLinesComboBox_ );
    toolbar->addSpacing( 12 );
    toolbar->addWidget( statusLabel_ );

    // --- views ---
    // Overview pair is constructed up-front because LogMainView's ctor needs
    // non-null Overview + OverviewWidget (refreshOverview derefs them). The
    // widget is re-parented to mainView_ below so AbstractLogView owns its
    // placement (geometry set in resizeEvent), exactly like CrawlerWidget.
    overviewWidget_ = new OverviewWidget( this );
    overviewWidget_->setOverview( &overview_ );
    mainView_ = new LogMainView( placeholderData_.get(), quickFindPattern_.get(), &overview_,
                                 overviewWidget_, this );
    overviewWidget_->setParent( mainView_ );
    overview_.setVisible( Configuration::get().isOverviewVisible() );
    mainView_->refreshOverview();

    // Color labels: route the view's context-menu signals to the shared
    // controller so labels highlight in every view (single-file parity).
    colorLabelsController_.watchView( mainView_ );

    // Shared view-signal wiring (scratchpad / search composition / splitter /
    // font zoom / exitView). Folder search cannot honor
    // line-range limits, so those menu entries are hidden instead of
    // misleadingly graying the view.
    viewSignalWiring_->wireView( mainView_ );
    mainView_->setControlsSearchLimits( false );

    // Folder-mode marks: inject a per-file MarkProvider so the main view's mark
    // bullet + Next/Prev-mark navigation work without LogFilteredData. The
    // provider reads folderMarks_ + currentMainFilePath_ by pointer, so it stays
    // correct as files are swapped.
    mainViewMarkProvider_.marks = &folderMarks_;
    mainViewMarkProvider_.currentFile = &currentMainFilePath_;
    mainView_->setMarkProvider( &mainViewMarkProvider_ );

    // Seed view config + search toggles from Configuration, mirroring CrawlerWidget.
    const auto& config = Configuration::get();
    mainView_->setLineNumbersVisible( config.mainLineNumbersVisible() );
    searchToolbar_->setAutoRefresh( config.isSearchAutoRefreshDefault() );
    searchToolbar_->setMatchCase( !config.isSearchIgnoreCaseDefault() );
    searchToolbar_->setUseRegexp( config.mainRegexpType() == SearchRegexpType::ExtendedRegexp );
    searchToolbar_->setBoolean( config.isSearchLogicalCombiningDefault() );

    // Results are shown in a tabbed set of panes (Keep results in a new window).
    // Each pane owns its own FolderSearchResults + FolderFilteredView + mark
    // provider; the main view is shared. createPane wires per-pane signals.
    resultsTabs_ = new QTabWidget( this );
    resultsTabs_->setDocumentMode( true );
    resultsTabs_->setTabsClosable( true );
    resultsTabs_->setTabBarAutoHide( true );
    connect( resultsTabs_, &QTabWidget::currentChanged, this,
             &FolderCrawlerWidget::onActivePaneChanged );
    connect( resultsTabs_, &QTabWidget::tabCloseRequested, this,
             &FolderCrawlerWidget::onClosePane );

    // Composite "bottom window" mirroring CrawlerWidget: pane 1 is the main
    // view, pane 2 packs the search-toolbar row above the results tabs, so the
    // toolbar renders BETWEEN the two views (as in single-file tabs) rather than
    // pinned above the splitter. bottomWindow->setLayout reparents the toolbar
    // widgets into the bottom pane, exactly like CrawlerWidget.
    auto* bottomWindow = new QWidget;
    bottomWindow->setContentsMargins( 2, 0, 2, 0 );
    auto* bottomLayout = new QVBoxLayout;
    bottomLayout->setContentsMargins( 2, 2, 2, 2 );
    bottomLayout->addLayout( toolbar );
    bottomLayout->addWidget( resultsTabs_ );
    bottomWindow->setLayout( bottomLayout );

    splitter_ = new QSplitter( Qt::Vertical, this );
    splitter_->addWidget( mainView_ );
    splitter_->addWidget( bottomWindow );
    // Watched for its first Resize to seed the default proportions (see
    // eventFilter): any earlier setSizes is discarded by the initial layout.
    splitter_->installEventFilter( this );

    // Seed the first pane AFTER resultsTabs_ is laid out + mainView_ exists.
    // Block currentChanged so the seed addTab does not fire onActivePaneChanged
    // while panes_ is empty.
    {
        QSignalBlocker blocker( resultsTabs_ );
        createPane();
    }

    auto* root = new QVBoxLayout( this );
    root->addWidget( splitter_, 1 );

    // --- signals ---
    connect( searchToolbar_, &SearchToolbar::searchRequested, this,
             &FolderCrawlerWidget::startSearch );
    connect( searchToolbar_, &SearchToolbar::stopRequested, this,
             &FolderCrawlerWidget::stopSearch );
    connect( searchToolbar_, &SearchToolbar::optionsChanged, this, [ this ]() {
        // An option that affects the search changed (case/regex/inverse/
        // boolean); the existing result is stale until the user re-runs. Surface
        // it so the toggle is not silently ignored (the search only re-runs on
        // Enter / Search) -- but keep the last match count visible alongside
        // the hint instead of wiping it. Also clears the invalid-pattern error
        // styling: the hint replaces the error text.
        if ( statusLabel_ != nullptr ) {
            statusErrorActive_ = false;
            statusLabel_->setPalette( statusLabelDefaultPalette_ );
            statusLabel_->setAutoFillBackground( false );
            if ( !lastResultStatusText_.isEmpty() ) {
                statusLabel_->setText(
                    tr( "%1 - options changed, press Enter to re-run" )
                        .arg( lastResultStatusText_ ) );
            }
            else {
                statusLabel_->setText( tr( "Options changed - press Enter to re-run" ) );
            }
        }
    } );
    // Selecting a predefined filter applies its pattern (+regex) to the toolbar
    // so the next search uses it.
    // Predefined-filter dropdown selection: update the predefined-filters state
    // only (must NOT toggle auto-refresh tracking). Mirrors
    // crawlerwidget.cpp:1348-1349; without this the combo's currentIndex is not
    // reset after a selection.
    connect( searchToolbar_, &SearchToolbar::predefinedFilterActivated, this,
             [ this ]( QString ) { updatePredefinedFiltersWidget(); } );
    // Search-history context-menu actions: the host owns the shared
    // SavedSearches + dialogs (parity with CrawlerWidget). Without these the
    // toolbar's clear/edit-history actions are silent no-ops in folder mode.
    connect( searchToolbar_, &SearchToolbar::clearHistoryRequested, this,
             &FolderCrawlerWidget::clearSearchHistory );
    connect( searchToolbar_, &SearchToolbar::editHistoryRequested, this,
             &FolderCrawlerWidget::editSearchHistory );
    connect( searchToolbar_->predefinedFilters(), &PredefinedFiltersComboBox::filterChanged, this,
             [ this ]( const QList<PredefinedFilter>& filters ) {
                 if ( filters.isEmpty() ) {
                     return;
                 }
                 const auto& filter = filters.front();
                 if ( searchToolbar_->isUseRegexp() != filter.useRegex ) {
                     searchToolbar_->setUseRegexp( filter.useRegex );
                 }
                 searchToolbar_->setSearchPattern(
                     searchToolbar_->escapeSearchPattern( filter.pattern, filter.useRegex ) );
             } );
    connect( searchToolbar_, &SearchToolbar::searchTextChanged, this,
             [ this ]( QString ) { updatePredefinedFiltersWidget(); } );
    connect( collapseAllButton_, &QToolButton::clicked, this, &FolderCrawlerWidget::collapseAll );
    connect( expandAllButton_, &QToolButton::clicked, this, &FolderCrawlerWidget::expandAll );
    connect( visibilityBox_, qOverload<int>( &QComboBox::currentIndexChanged ), this,
             &FolderCrawlerWidget::changeFilteredViewVisibility );
    connect( contextLinesComboBox_, qOverload<int>( &QComboBox::currentIndexChanged ), this,
             &FolderCrawlerWidget::onContextControlsChanged );
    connect( contextLinesSpinBox_, qOverload<int>( &QSpinBox::valueChanged ), this,
             &FolderCrawlerWidget::onContextControlsChanged );

    connect( engine_, &FolderSearchEngine::folderSnapshotReady, this,
             &FolderCrawlerWidget::onFolderSnapshotReady, Qt::QueuedConnection );
    connect( engine_, &FolderSearchEngine::searchStarted, this, &FolderCrawlerWidget::onSearchStarted );
    connect( engine_, &FolderSearchEngine::searchProgressed, this,
             &FolderCrawlerWidget::onSearchProgressed );
    connect( engine_, &FolderSearchEngine::searchFinished, this,
             &FolderCrawlerWidget::onSearchFinished );
    connect( engine_, &FolderSearchEngine::fileGroupReady, this,
             &FolderCrawlerWidget::onFileGroupReady );

    // Per-pane view/result connections (newSelection/headerClicked/markLines/
    // deleteMarkLines + the pane's own results::layoutChanged) are wired in
    // createPane, so every pane -- including Keep-results snapshots -- is
    // self-contained.

    // Mark toggles from the main view (M shortcut / left-margin click): record
    // the line against the file currently shown, then fan out a refresh to every
    // pane (marks live in the shared per-file store, so a main-view mark must
    // repaint in all result panes, frozen ones too).
    connect( mainView_, &AbstractLogView::markLines, this,
             [ this ]( const klogg::vector<LineNumber>& lines ) {
                 for ( const auto& l : lines ) {
                     addMark( currentMainFilePath_, l );
                 }
                 refreshAllPanesForMarks();
             } );
    connect( mainView_, &AbstractLogView::deleteMarkLines, this,
             [ this ]( const klogg::vector<LineNumber>& lines ) {
                 for ( const auto& l : lines ) {
                     removeMark( currentMainFilePath_, l );
                 }
                 refreshAllPanesForMarks();
             } );

    // Follow-mode uplink (single-file parity with CrawlerWidget relaying its
    // main view's followModeChanged, crawlerwidget.cpp:1409-1410): the view's
    // follow-state changes (elastic-hook disengage on scroll-up, re-engage at
    // the bottom) surface at widget level so MainWindow can keep the Follow
    // action's checked state in sync.
    connect( mainView_, &AbstractLogView::followModeChanged, this,
             &FolderCrawlerWidget::followModeChanged );

    // Apply Configuration (font, line numbers, overview, view shortcuts) now
    // that both views + the toolbar exist. Also re-applied on every
    // MainWindow::optionsChanged (the folder's applyConfiguration is connected
    // to optionsChanged by MainWindow::currentTabChanged).
    applyConfiguration();
}

FolderCrawlerWidget::~FolderCrawlerWidget()
{
    // Interrupt the folder search engine BEFORE member destruction begins.
    // engine_ is QObject-owned, so ~FolderSearchEngine (which joins the worker
    // thread) only runs later, inside ~QObject -- AFTER our members have been
    // destroyed. Joining alone would let an in-flight scan run to completion
    // against half-destroyed state: the worker streams fileGroupReady/
    // searchProgressed signals whose slots read panes_ and the results models.
    // interrupt() makes the scan wind down between files instead, so the
    // eventual join returns promptly with the widget's state still intact.
    // Same discipline as the QuickFind join below: stop the background work
    // before the members it reads are released.
    if ( engine_ != nullptr ) {
        engine_->interrupt();
    }

    // Join every view's in-flight QuickFind worker BEFORE the data-source members
    // are released. A FolderFilteredView's QuickFind worker is a QThreadPool task
    // that holds a `const AbstractLogData&` into the pane's FolderSearchResults
    // (and mainView_'s worker reads the LogData members); the default
    // member-destruction order frees panes_ / currentMainData_ / placeholderData_
    // before ~QObject deletes the child views, whose ~AbstractLogView is the only
    // place that joins the worker. Without joining here the worker reads
    // already-freed memory (AddressSanitizer: heap-use-after-free in
    // FolderSearchResults::doGetLineString, read by QuickFind::doSearchForward on
    // a QThreadPool thread, freed by ~FolderCrawlerWidget) -> heap corruption that
    // surfaces later as a flaky SIGSEGV (the Windows-x86 CI crash that passed on
    // the PR run and failed on merged master). stopSearchAndWait only joins the
    // worker; it must NOT delete or reparent the views, which would trigger Qt's
    // tab/child-removal signal cascade and re-enter the half-destroyed widget.
    // The views themselves are deleted later by ~QObject, with the workers idle.
    for ( auto& pane : panes_ ) {
        if ( pane != nullptr && pane->view != nullptr ) {
            pane->view->stopSearchAndWait();
        }
    }
    if ( mainView_ != nullptr ) {
        mainView_->stopSearchAndWait();
    }
}

std::vector<QFuture<void>> FolderCrawlerWidget::retireResources()
{
    std::vector<std::shared_ptr<LogData>> sources;
    QSet<LogData*> seen;
    const auto addSource = [&]( const std::shared_ptr<LogData>& source ) {
        if ( source && !seen.contains( source.get() ) ) {
            seen.insert( source.get() );
            sources.push_back( source );
        }
    };
    addSource( placeholderData_ );
    addSource( currentMainData_ );
    addSource( pendingMainData_ );
    for ( auto it = mainViewCache_.cbegin(); it != mainViewCache_.cend(); ++it ) {
        addSource( it.value().first );
    }
    std::vector<QPointer<AbstractLogView>> views;
    views.reserve( panes_.size() + 1 );
    views.emplace_back( mainView_ );
    for ( const auto& pane : panes_ ) {
        if ( pane ) views.emplace_back( pane->view );
    }
    std::vector<QFuture<void>> completions;
    completions.reserve( views.size() + sources.size() + 1 );

    resourcesRetiring_ = true;
    searchActive_ = false;
    presentationActive_ = false;
    presentationDirty_ = false;
    presentationCatchUpQueued_ = false;
    mainViewPresentationRefreshPending_ = false;
    overviewPresentationRefreshPending_ = false;
    overviewLineCountPresentationPending_ = false;
    searchPatternPresentationPending_ = false;
    pendingProgressStatusText_.clear();
    presentationRefreshTimer_.cancel();
    statusRefreshTimer_.cancel();
    searchTargetResults_ = nullptr;
    for ( const auto& pane : panes_ ) {
        if ( pane ) pane->presentationRefreshPending = false;
    }
    disconnect( pendingMainDataConn_ );
    disconnect( mainDataLoadingFinishedConn_ );
    disconnect( mainDataLoadingProgressedConn_ );
    disconnect( mainDataFileChangedConn_ );
    if ( engine_ ) {
        completions.push_back( engine_->retire() );
        currentSearchGeneration_ = engine_->currentGeneration();
    }
    for ( const auto& view : views ) {
        if ( view ) QCoreApplication::removePostedEvents( view.data(), QEvent::DeferredDelete );
    }
    setEnabled( false );

    // No widget members below this boundary: cancellation can notify observers.
    for ( const auto& view : views ) {
        if ( !view ) continue;
        const auto pending = view->retireSearches();
        completions.insert( completions.end(), pending.begin(), pending.end() );
    }
    for ( const auto& source : sources ) completions.push_back( source->retire() );
    return completions;
}

bool FolderCrawlerWidget::eventFilter( QObject* obj, QEvent* event )
{
    // Splitter proportions, mirroring CrawlerWidget::setup: a session-restored
    // per-tab context wins; NEW folder tabs seed from the saved global default
    // ("Save splitter position" in any tab). Applied on the splitter's first
    // Resize -- the first moment it has real geometry; setSizes any earlier
    // (ctor / showEvent / zero-delay timer) is discarded by the splitter's
    // initial layout, which clamps the bottom pane to its minimum size.
    if ( obj == splitter_ && event->type() == QEvent::Resize && !splitterSeedApplied_ ) {
        splitterSeedApplied_ = true;
        splitter_->setSizes( !pendingSplitterSizes_.isEmpty()
                                 ? pendingSplitterSizes_
                                 : Configuration::get().splitterSizes() );
    }
    return QWidget::eventFilter( obj, event );
}

void FolderCrawlerWidget::changeEvent( QEvent* event )
{
    if ( event->type() == QEvent::StyleChange && !statusErrorActive_
         && statusLabel_ != nullptr ) {
        // Track runtime theme/style switches (mirrors CrawlerWidget's
        // changeEvent) so the error-state restore does not re-apply a stale
        // palette. Skipped while the error highlight is up: the label's
        // current palette IS the error palette then.
        statusLabelDefaultPalette_ = statusLabel_->palette();
    }
    QWidget::changeEvent( event );
}

void FolderCrawlerWidget::setFolder( const QString& folderPath, const QStringList& filePaths )
{
    if ( resourcesRetiring_ ) return;
    ++filterStateRevision_;
    folderPath_ = folderPath;
    filePaths_ = filePaths;
    // Seed every pane's membership before session marks are restored. setFolder
    // normally initializes the first pane, but resetting an existing widget must
    // not leave historical panes scoped to the previous folder.
    for ( auto& pane : panes_ ) {
        if ( pane != nullptr && pane->results != nullptr ) {
            pane->searchComplete = false;
            pane->appliedPattern = {};
            pane->view->invalidateMatchSelection();
            pane->results->beginSearch( filePaths_ );
        }
    }
    lastResultStatusText_.clear();
    updateReadyStatus();
}

void FolderCrawlerWidget::updateReadyStatus()
{
    // The folder path itself is shown in MainWindow's info line (status bar);
    // the toolbar status surfaces only the file count.
    statusLabel_->setText( tr( "Ready  (%n file(s))", "", static_cast<int>( filePaths_.size() ) ) );
}

QString FolderCrawlerWidget::statusText() const
{
    return statusLabel_ != nullptr ? statusLabel_->text() : QString();
}

std::vector<AbstractCrawlerWidget::PaneReference> FolderCrawlerWidget::reviewPanes() const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    std::vector<PaneReference> result;
    if ( mainView_ ) result.push_back( { mainView_, Pane::Main, tr( "Main view" ),
        currentMainData_ != nullptr && currentMainData_ != placeholderData_, reviewMarksId() } );
    for ( int index = 0; resultsTabs_ && index < resultsTabs_->count(); ++index ) {
        auto* view = qobject_cast<FolderFilteredView*>( resultsTabs_->widget( index ) );
        if ( !view ) continue;
        // removeTab emits synchronously before panes_ erases its old entry.
        // Resolve ownership by view identity even during that transient order.
        const auto owner = std::find_if( panes_.begin(), panes_.end(), [view]( const auto& pane ) {
            return pane && pane->view == view;
        } );
        std::optional<klogg::ReviewAppliedFilter> appliedFilter;
        if ( owner != panes_.end() ) {
            appliedFilter = klogg::ReviewAppliedFilter{ ( *owner )->appliedPattern,
                                                       ( *owner )->searchComplete };
        }
        result.push_back( { view, Pane::Results, resultsTabs_->tabText( index ), true, reviewMarksId(),
                            std::move( appliedFilter ) } );
    }
    return result;
}

const AbstractLogView* FolderCrawlerWidget::reviewPane( Pane pane ) const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    switch ( pane ) {
    case Pane::Main:
        return currentMainData_ != nullptr && currentMainData_ != placeholderData_
                   ? mainView_ : nullptr;
    case Pane::Results:
        return activeFilteredView();
    }
    return nullptr;
}

std::optional<AbstractCrawlerWidget::MainViewInfo>
FolderCrawlerWidget::currentMainViewInfo() const
{
    // No real file loaded (still the empty placeholder) -> nullopt so MainWindow
    // falls back to the folder path in the info line.
    if ( currentMainData_ == nullptr || currentMainData_ == placeholderData_ ) {
        return {};
    }
    MainViewInfo info;
    info.path = currentMainFilePath_;
    info.size = static_cast<uint64_t>( currentMainData_->getFileSize() );
    info.lastModified = currentMainData_->getLastModifiedDate();
    info.nbLines = currentMainData_->getNbLine().get();
    if ( auto* codec = currentMainData_->getDisplayEncoding() ) {
        info.encodingText = QString::fromLatin1( codec->name() );
    }
    return info;
}

std::optional<klogg::ReviewMarkLocation>
FolderCrawlerWidget::resolveReviewMark( const klogg::LogRowId& identity ) const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    if ( currentMainData_ && currentMainData_ != placeholderData_ ) {
        if ( const auto row = currentMainData_->rowForIdentity( identity ) )
            return klogg::ReviewMarkLocation{ currentMainFilePath_, *row };
    }
    // A page switch is not a source replacement. Consult the actual retained
    // indexed members without refreshing LRU order or reopening their paths.
    for ( auto it = mainViewCache_.cbegin(); it != mainViewCache_.cend(); ++it ) {
        const auto& sourceData = it.value().first;
        if ( sourceData && sourceData != currentMainData_ ) {
            if ( const auto row = sourceData->rowForIdentity( identity ) )
                return klogg::ReviewMarkLocation{ it.key(), *row };
        }
    }
    for ( const auto& pane : panes_ ) {
        if ( !pane || !pane->results || !resultsTabs_ || resultsTabs_->indexOf( pane->view ) < 0 ) continue;
        if ( const auto source = pane->results->sourceForIdentity( identity ) )
            return klogg::ReviewMarkLocation{ source->filePath, source->localLine };
    }
    return {};
}

std::optional<klogg::ReviewMarksSnapshot> FolderCrawlerWidget::reviewMarksSnapshot() const
{
    Q_ASSERT( QThread::currentThread() == thread() );
    if ( static_cast<size_t>( folderMarks_.size() ) > MaxMembers ) return {};
    size_t count = 0;
    size_t textUnits = 0;
    for ( auto it = folderMarks_.cbegin(); it != folderMarks_.cend(); ++it ) {
        const auto units = static_cast<size_t>( it.key().size() );
        if ( it.value().size() > MaxMarks - count || units > MaxTextUnits - textUnits ) return {};
        count += it.value().size();
        textUnits += units;
    }
    klogg::ReviewMarksSnapshot result;
    result.scope = klogg::ReviewMarksSnapshot::Scope::FolderTab;
    result.revision = marksRevision_;
    for ( auto it = folderMarks_.cbegin(); it != folderMarks_.cend(); ++it ) {
        if ( it.value().empty() ) continue;
        klogg::ReviewMarksSnapshot::Group group;
        group.memberPath = it.key();
        for ( const auto row : it.value() ) group.rows.append( LineNumber( row ) );
        result.groups.push_back( std::move( group ) );
    }
    std::sort( result.groups.begin(), result.groups.end(), []( const auto& left, const auto& right ) {
        return left.memberPath < right.memberPath;
    } );
    return result;
}

FolderCrawlerWidget::MarksSnapshot FolderCrawlerWidget::marksSnapshot() const
{
    return { marksRevision_, folderMarks_ };
}

void FolderCrawlerWidget::addMark( const QString& file, LineNumber line )
{
    if ( file.isEmpty() ) {
        return;
    }
    if ( folderMarks_[ file ].insert( line.get() ).second ) {
        ++marksRevision_;
    }
}

void FolderCrawlerWidget::removeMark( const QString& file, LineNumber line )
{
    const auto it = folderMarks_.find( file );
    if ( it == folderMarks_.end() ) {
        return;
    }
    if ( it->erase( line.get() ) != 0 ) {
        ++marksRevision_;
    }
    if ( it->empty() ) {
        folderMarks_.erase( it );
    }
}

void FolderCrawlerWidget::onFilteredViewMarkLines( const klogg::vector<LineNumber>& rows )
{
    // Each row is a result-view line; resolve it to (file, localLine) and mark
    // it in the shared per-file store. Skip headers (no source line). Only the
    // active/visible tab can be clicked, so activeResults() is the right model.
    auto* results = activeResults();
    if ( results == nullptr ) {
        return;
    }
    bool changed = false;
    for ( const auto& row : rows ) {
        if ( results->lineKind( row ) != LineKind::Data ) {
            continue;
        }
        const auto src = results->sourceForLine( row );
        addMark( src.filePath, src.localLine );
        changed = true;
    }
    if ( changed ) {
        // Marks are shared: refresh every pane (frozen ones too).
        refreshAllPanesForMarks();
    }
}

void FolderCrawlerWidget::onFilteredViewDeleteMarkLines( const klogg::vector<LineNumber>& rows )
{
    auto* results = activeResults();
    if ( results == nullptr ) {
        return;
    }
    bool changed = false;
    for ( const auto& row : rows ) {
        if ( results->lineKind( row ) != LineKind::Data ) {
            continue;
        }
        const auto src = results->sourceForLine( row );
        removeMark( src.filePath, src.localLine );
        changed = true;
    }
    if ( changed ) {
        refreshAllPanesForMarks();
    }
}

void FolderCrawlerWidget::changeFilteredViewVisibility( int index )
{
    // visibilityBox_ index order: 0 = Marks and matches, 1 = Marks, 2 = Matches.
    using V = FolderSearchResults::Visibility;
    auto* results = activeResults();
    if ( results == nullptr ) {
        return;
    }
    const auto v = [ index ]() -> V {
        switch ( index ) {
            case 1:
                return V::Marks;
            case 2:
                return V::Matches;
            default:
                return V::MarksAndMatches;
        }
    }();
    if ( results->visibility() != v ) {
        results->setVisibility( v ); // emits layoutChanged -> active view remaps
    }
}

void FolderCrawlerWidget::updateContextFromControls()
{
    // Mirrors CrawlerWidget::applyContextLines (crawlerwidget.cpp ~2177): combo
    // itemData encodes the mode (0 None, 1 -B, 2 -A, 3 -C); value 0 clears the
    // window but preserves the user's chosen mode for the next edit.
    const int mode = contextLinesComboBox_ ? contextLinesComboBox_->currentData().toInt() : 0;
    const int n = contextLinesSpinBox_ ? contextLinesSpinBox_->value() : 0;
    switch ( mode ) {
        case 1:
            contextBefore_ = n;
            contextAfter_ = 0;
            break; // -B
        case 2:
            contextBefore_ = 0;
            contextAfter_ = n;
            break; // -A
        case 3:
            contextBefore_ = n;
            contextAfter_ = n;
            break; // -C
        default:
            contextBefore_ = 0;
            contextAfter_ = 0;
            break; // None
    }
}

void FolderCrawlerWidget::onContextControlsChanged()
{
    ++filterStateRevision_;
    // grep semantics: context is selected at scan time, so a control change must
    // re-scan (the engine captures context offsets while streaming). Re-run only
    // when a pattern is present so tweaking the controls before the first search
    // does not flash the "Searching..." status.
    updateContextFromControls();
    if ( !searchToolbar_->currentSearchText().isEmpty() ) {
        startSearch(); // bumps generation -> supersedes any in-flight scan
    }
}

void FolderCrawlerWidget::setResultsVisibility( FolderSearchResults::Visibility visibility )
{
    if ( visibilityBox_ == nullptr || activeResults() == nullptr ) {
        return;
    }
    using V = FolderSearchResults::Visibility;
    const int index = visibility == V::Marks ? 1 : visibility == V::Matches ? 2 : 0;
    // setCurrentIndex fires changeFilteredViewVisibility when it changes; set
    // the model directly too so it holds even if the index was already current.
    visibilityBox_->setCurrentIndex( index );
    if ( activeResults()->visibility() != visibility ) {
        activeResults()->setVisibility( visibility );
    }
}

class FolderCrawlerWidget::ReviewMarksUpdate final : public klogg::PreparedReviewMarks {
  public:
    struct Pane {
        QPointer<FolderSearchResults> owner;
        std::shared_ptr<const FolderSearchResults::MarksLayoutCapture> captured;
        std::shared_ptr<FolderSearchResults::PreparedMarksLayout> prepared;
    };
    ReviewMarksUpdate( QPointer<FolderCrawlerWidget> owner, uint64_t revision,
                      FolderSearchResults::MarksStore candidate, std::vector<Pane> panes, bool changed )
        : state_( std::make_shared<State>( State{ std::move( owner ), revision,
              std::move( candidate ), std::move( panes ), changed, false, false } ) ) {}
    std::unique_ptr<klogg::ReviewMarksPublication> acquire() override
    {
        const auto owner = state_->owner;
        if ( !owner || state_->claimed || state_->consumed ) return {};
        Q_ASSERT( QThread::currentThread() == owner->thread() );
        if ( owner->marksRevision_ != state_->revision ) return {};
        Guards guards;
        if ( state_->changed ) {
            if ( owner->panes_.size() != state_->panes.size() ) return {};
            for ( size_t index = 0; index < state_->panes.size(); ++index ) {
                const auto& pane = owner->panes_[ index ];
                if ( !pane || pane->results.get() != state_->panes[ index ].owner.data()
                     || owner->resultsTabs_->indexOf( pane->view ) < 0 ) return {};
            }
            guards.reserve( state_->panes.size() );
            for ( const auto& pane : state_->panes ) {
                auto guard = pane.owner->lockMarksLayout( pane.prepared );
                if ( !guard ) return {};
                guards.push_back( std::move( guard ) );
            }
        }
        auto publication = std::make_unique<Publication>( state_, std::move( guards ) );
        state_->claimed = true;
        return publication;
    }
  private:
    struct State {
        QPointer<FolderCrawlerWidget> owner;
        uint64_t revision;
        FolderSearchResults::MarksStore candidate;
        std::vector<Pane> panes;
        bool changed;
        bool claimed;
        bool consumed;
    };
    using Guards = std::vector<std::unique_ptr<FolderSearchResults::MarksLayoutPublication>>;
    class Publication final : public klogg::ReviewMarksPublication {
      public:
        Publication( std::shared_ptr<State> state, Guards guards )
            : state_( std::move( state ) ), guards_( std::move( guards ) ) {}
        ~Publication() override { release(); }
        void install() noexcept override
        {
            if ( released_ || state_->consumed || !state_->owner ) return;
            if ( state_->changed ) {
                state_->owner->folderMarks_.swap( state_->candidate );
                ++state_->owner->marksRevision_;
                for ( const auto& guard : guards_ ) {
                    const bool applied = guard->install();
                    Q_ASSERT( applied );
                    Q_UNUSED( applied );
                }
            }
            state_->consumed = true;
            installed_ = true;
        }
        void release() noexcept override
        {
            if ( released_ ) return;
            guards_.clear();
            state_->claimed = false;
            released_ = true;
        }
        void notify() override
        {
            if ( !released_ || !installed_ || notified_ || !state_->changed || !state_->owner ) return;
            notified_ = true;
            state_->owner->publishPreparedMarks();
        }
      private:
        std::shared_ptr<State> state_;
        Guards guards_;
        bool installed_ = false;
        bool released_ = false;
        bool notified_ = false;
    };
    std::shared_ptr<State> state_;
};

klogg::ReviewMarksPreparer FolderCrawlerWidget::prepareReviewMarks(
    const klogg::ReviewMarksSnapshot& candidate, klogg::ReviewMarksBudget& budget )
{
    Q_ASSERT( QThread::currentThread() == thread() );
    if ( candidate.scope != klogg::ReviewMarksSnapshot::Scope::FolderTab
         || candidate.revision != marksRevision_ || candidate.groups.size() > MaxMembers ) return {};
    FolderSearchResults::MarksStore marks;
    QSet<QString> members;
    size_t rows = 0;
    size_t text = 0;
    for ( const auto& group : candidate.groups ) {
        if ( group.memberPath.isEmpty() || members.contains( group.memberPath )
             || static_cast<size_t>( group.rows.size() ) > MaxMarks - rows
             || static_cast<size_t>( group.memberPath.size() ) > MaxTextUnits - text ) return {};
        members.insert( group.memberPath );
        rows += static_cast<size_t>( group.rows.size() );
        text += static_cast<size_t>( group.memberPath.size() );
        if ( !group.rows.isEmpty() ) {
            auto& target = marks[ group.memberPath ];
            for ( const auto row : group.rows ) target.insert( row.get() );
        }
    }
    const bool changed = marks != folderMarks_;
    if ( changed && marksRevision_ == std::numeric_limits<uint64_t>::max() ) return {};
    auto available = budget;
    std::vector<ReviewMarksUpdate::Pane> panes;
    if ( changed ) {
        if ( !available.charge( rows * 128 + text * sizeof( QChar ) ) ) return {};
        panes.reserve( panes_.size() );
        for ( const auto& pane : panes_ ) {
            if ( !pane || !pane->results || resultsTabs_->indexOf( pane->view ) < 0 ) return {};
            auto captured = pane->results->captureMarksLayout( marks, &available );
            if ( !captured ) return {};
            panes.push_back( { pane->results.get(), std::move( captured ), {} } );
        }
    }
    budget = available;
    const QPointer<FolderCrawlerWidget> owner{ this };
    const auto revision = marksRevision_;
    return [owner, revision, marks = std::move( marks ), panes = std::move( panes ), changed]
        ( const std::atomic<bool>& cancelled ) -> std::shared_ptr<klogg::PreparedReviewMarks> {
        if ( cancelled ) return {};
        auto ready = panes;
        for ( auto& pane : ready ) {
            if ( cancelled ) return {};
            pane.prepared = FolderSearchResults::prepareMarksLayout( pane.captured );
            if ( !pane.prepared ) return {};
        }
        if ( cancelled ) return {};
        return std::make_shared<ReviewMarksUpdate>( owner, revision, marks, std::move( ready ), changed );
    };
}

void FolderCrawlerWidget::publishPreparedMarks()
{
    std::vector<QPointer<FolderSearchResults>> changed;
    changed.reserve( panes_.size() );
    for ( const auto& pane : panes_ ) {
        if ( !pane ) continue;
        if ( pane->results ) changed.emplace_back( pane->results.get() );
        schedulePanePresentationRefresh( pane.get() );
    }
    scheduleMainViewPresentationRefresh( true );
    const QPointer<FolderCrawlerWidget> lifetime{ this };
    for ( const auto& results : changed ) {
        if ( !lifetime ) return;
        if ( results ) Q_EMIT results->layoutChanged();
    }
}

void FolderCrawlerWidget::refreshAllPanesForMarks()
{
    // Marks live in the shared folderMarks_ store; every pane's mark query +
    // mark provider read it live, so a mark change must repaint/rebuild ALL
    // panes (frozen ones too), not just the active one. refreshForMarksChange
    // rebuilds any mark-dependent row set immediately; each pane then presents
    // the latest layout and bullets through the common coalesced refresh path.
    for ( auto& pane : panes_ ) {
        if ( pane == nullptr ) {
            continue;
        }
        if ( pane->results != nullptr ) {
            pane->results->refreshForMarksChange();
        }
        schedulePanePresentationRefresh( pane.get() );
    }
    scheduleMainViewPresentationRefresh( true );
}

void FolderCrawlerWidget::createPane()
{
    auto results = std::make_shared<FolderSearchResults>();
    results->setMarksStore( &folderMarks_ );
    results->setAnsiProcessingMode( configuredAnsiProcessingMode( Configuration::get() ) );
    appendPane( makePane( results ) );
}

std::unique_ptr<FolderCrawlerWidget::ResultPane> FolderCrawlerWidget::makePane(
    const std::shared_ptr<FolderSearchResults>& results )
{
    auto pane = std::make_unique<ResultPane>();
    pane->results = results;
    // Leave the view unparented until the pane is published in the tab stack.
    pane->unpublishedView = std::make_unique<FolderFilteredView>( results.get(), quickFindPattern_.get() );
    auto* const view = pane->unpublishedView.get();
    pane->view = view;

    pane->markProvider = std::make_unique<FolderFilteredMarkProvider>();
    pane->markProvider->marks = &folderMarks_;
    pane->markProvider->results = pane->results.get();
    view->setMarkProvider( pane->markProvider.get() );

    // Seed config so a pane created mid-session (Keep) matches the others.
    const auto& config = Configuration::get();
    view->setLineNumbersVisible( config.filteredLineNumbersVisible() );
    QFont font = config.mainFont();
    font.setKerning( false );
    font.setFixedPitch( true );
    if ( config.forceFontAntialiasing() ) {
        font.setStyleStrategy( QFont::PreferAntialias );
    }
    font.setBold( config.useBoldFont() );
    view->updateFont( font );
    view->registerShortcuts();
    if ( quickFindPattern_ != nullptr ) {
        view->setQuickFindPattern( quickFindPattern_.get() );
    }
    view->setSearchPattern( currentSearchPattern_ );

    return pane;
}

void FolderCrawlerWidget::appendPane( std::unique_ptr<ResultPane> pane, const QString& title )
{
    auto* const view = pane->view;
    // Color labels: every pane's results view joins the tab's shared label set
    // (seeded with any labels already set before the pane existed).
    colorLabelsController_.watchView( view );

    // Shared view-signal wiring + hover -> minimap highlight for the results
    // view (single-file wires hover on the filtered view only).
    viewSignalWiring_->wireView( view );
    viewSignalWiring_->wireHover( view );
    view->setControlsSearchLimits( false );

    FolderSearchResults* const sourceResults = pane->results.get();

    // Per-pane signal wiring (self-contained: switching tabs needs no re-wiring).
    connect( view, &FolderFilteredView::newSelection, this, &FolderCrawlerWidget::onResultSelected );
    connect( view, &FolderFilteredView::headerClicked, this, &FolderCrawlerWidget::onHeaderClicked );
    connect( view, &AbstractLogView::markLines, this,
             &FolderCrawlerWidget::onFilteredViewMarkLines );
    connect( view, &AbstractLogView::deleteMarkLines, this,
             &FolderCrawlerWidget::onFilteredViewDeleteMarkLines );
    // Resolve the emitting model back to its live pane instead of retaining a
    // pane pointer in a queued functor. A closed pane can leave queued metacalls
    // behind, but comparing the old model address never dereferences it.
    connect( sourceResults, &FolderSearchResults::layoutChanged, this,
             [ this, sourceResults ]() {
                 const auto paneIt = std::find_if(
                     panes_.begin(), panes_.end(), [ sourceResults ]( const auto& item ) {
                         return item != nullptr && item->results.get() == sourceResults;
                     } );
                 if ( paneIt == panes_.end() ) {
                     return;
                 }
                 auto* const sourcePane = paneIt->get();
                 if ( sourceResults == activeResults() ) ++filterStateRevision_;
                 // The new layout is committed. Remap stable identities now,
                 // preserving the owned payload and any pending Copy; painting
                 // still follows the existing coalesced presentation cadence.
                 sourcePane->view->refreshMatchSelection();
                 if ( sourceResults->getNbLine() == 0_lcount ) {
                     refreshPaneImmediately( sourcePane );
                 }
                 else {
                     schedulePanePresentationRefresh( sourcePane );
                 }
             } );

    const int tabIndex = resultsTabs_->addTab( pane->unpublishedView.release(), title );
    panes_.push_back( std::move( pane ) );
    activePaneIndex_ = static_cast<int>( panes_.size() ) - 1;
    // Keep tab index == pane index (append-only; close erases same index).
    resultsTabs_->setCurrentIndex( tabIndex );
}

void FolderCrawlerWidget::schedulePanePresentationRefresh( ResultPane* pane )
{
    if ( pane == nullptr || pane->view == nullptr ) {
        return;
    }

    pane->presentationRefreshPending = true;
    presentationDirty_ = true;
    if ( presentationActive_ ) {
        presentationRefreshTimer_.request();
    }
}

void FolderCrawlerWidget::scheduleMainViewPresentationRefresh( bool refreshOverview,
                                                               bool updateOverviewLineCount )
{
    mainViewPresentationRefreshPending_ = true;
    overviewPresentationRefreshPending_
        = overviewPresentationRefreshPending_ || refreshOverview;
    overviewLineCountPresentationPending_
        = overviewLineCountPresentationPending_ || updateOverviewLineCount;
    presentationDirty_ = true;
    if ( presentationActive_ ) {
        presentationRefreshTimer_.request();
    }
}

void FolderCrawlerWidget::setCurrentSearchPattern( const RegularExpressionPattern& pattern )
{
    currentSearchPattern_ = pattern;
    if ( presentationActive_ ) {
        presentCurrentSearchPattern();
    }
    else {
        searchPatternPresentationPending_ = true;
        presentationDirty_ = true;
    }
}

void FolderCrawlerWidget::presentCurrentSearchPattern()
{
    if ( activeFilteredView() != nullptr ) {
        activeFilteredView()->setSearchPattern( currentSearchPattern_ );
    }
    if ( mainView_ != nullptr ) {
        mainView_->setSearchPattern( currentSearchPattern_ );
    }
    searchPatternPresentationPending_ = false;
}

void FolderCrawlerWidget::recomputePresentationDirty()
{
    presentationDirty_ = mainViewPresentationRefreshPending_
                      || overviewPresentationRefreshPending_
                      || overviewLineCountPresentationPending_
                      || searchPatternPresentationPending_
                      || !pendingProgressStatusText_.isEmpty()
                      || std::any_of( panes_.cbegin(), panes_.cend(), []( const auto& item ) {
                             return item != nullptr && item->presentationRefreshPending;
                         } );
    if ( !presentationDirty_ ) {
        presentationRefreshTimer_.cancel();
        statusRefreshTimer_.cancel();
        presentationCatchUpQueued_ = false;
    }
}

void FolderCrawlerWidget::refreshPaneImmediately( ResultPane* pane )
{
    if ( pane == nullptr || pane->view == nullptr ) {
        return;
    }

    if ( !presentationActive_ ) {
        pane->presentationRefreshPending = true;
        presentationDirty_ = true;
        return;
    }

    pane->presentationRefreshPending = false;
    pane->view->updateData();
    recomputePresentationDirty();
}

void FolderCrawlerWidget::deliverFolderPresentationRefresh()
{
    if ( resourcesRetiring_ ) return;
    if ( !presentationActive_ ) {
        presentationDirty_ = true;
        return;
    }

    const bool activationCatchUp = presentationCatchUpQueued_;
    if ( searchPatternPresentationPending_ ) {
        presentCurrentSearchPattern();
    }
    if ( activationCatchUp && !pendingProgressStatusText_.isEmpty() ) {
        statusLabel_->setText( pendingProgressStatusText_ );
        pendingProgressStatusText_.clear();
        statusRefreshTimer_.cancel();
    }

    for ( auto& pane : panes_ ) {
        if ( pane != nullptr && pane->presentationRefreshPending && pane->view != nullptr ) {
            pane->presentationRefreshPending = false;
            pane->view->updateData();
        }
    }
    if ( mainViewPresentationRefreshPending_ && mainView_ != nullptr ) {
        mainViewPresentationRefreshPending_ = false;
        mainView_->updateData();
    }
    if ( overviewPresentationRefreshPending_ ) {
        overviewPresentationRefreshPending_ = false;
        overviewLineCountPresentationPending_ = false;
        refreshFileOverview( currentMainFilePath_ );
    }
    else if ( overviewLineCountPresentationPending_ && currentMainData_ != nullptr ) {
        overviewLineCountPresentationPending_ = false;
        if ( overview_.isVisible() ) {
            overview_.updateData( currentMainData_->getNbLine() );
            mainView_->refreshOverview();
        }
    }
    presentationCatchUpQueued_ = false;
    recomputePresentationDirty();
}

void FolderCrawlerWidget::flushFolderPresentation()
{
    presentationRefreshTimer_.cancel();
    if ( presentationActive_ && presentationDirty_ ) {
        deliverFolderPresentationRefresh();
    }
}

void FolderCrawlerWidget::deliverFolderStatusRefresh()
{
    if ( resourcesRetiring_ ) return;
    if ( !presentationActive_ || pendingProgressStatusText_.isEmpty() ) {
        return;
    }

    statusLabel_->setText( pendingProgressStatusText_ );
    pendingProgressStatusText_.clear();
    recomputePresentationDirty();
}

void FolderCrawlerWidget::queuePresentationCatchUp()
{
    if ( resourcesRetiring_ ) return;
    if ( presentationCatchUpQueued_ || !presentationActive_ || !presentationDirty_ ) {
        return;
    }

    presentationCatchUpQueued_ = true;
    QTimer::singleShot( 0, this, [ this ] {
        if ( presentationCatchUpQueued_ && presentationActive_ ) {
            deliverFolderPresentationRefresh();
        }
    } );
}

void FolderCrawlerWidget::setPresentationActive( bool active )
{
    if ( resourcesRetiring_ ) return;
    if ( presentationActive_ == active ) {
        return;
    }

    presentationActive_ = active;
    if ( !presentationActive_ ) {
        presentationRefreshTimer_.cancel();
        statusRefreshTimer_.cancel();
        presentationCatchUpQueued_ = false;
        return;
    }

    queuePresentationCatchUp();
}

void FolderCrawlerWidget::onActivePaneChanged( int tabIndex )
{
    if ( resourcesRetiring_ ) return;
    ++filterStateRevision_;
    // tab index == pane index (append-only + same-index erase). Re-apply the
    // global visibility combo to the now-active pane (all panes share the one
    // toolbar combo).
    if ( panes_.empty() || tabIndex < 0 || tabIndex >= static_cast<int>( panes_.size() ) ) {
        return;
    }
    activePaneIndex_ = tabIndex;
    if ( qfSavedFocus_ != mainView_ && qfSavedFocus_ != activeFilteredView() ) {
        qfSavedFocus_.clear();
    }
    if ( visibilityBox_ != nullptr ) {
        changeFilteredViewVisibility( visibilityBox_->currentIndex() );
    }
    // The active QuickFind-searchable changed (pane create/switch): MainWindow
    // re-registers the mux (also fires on createPane's setCurrentIndex).
    Q_EMIT searchablesChanged();
}

void FolderCrawlerWidget::onClosePane( int tabIndex )
{
    if ( resourcesRetiring_ ) return;
    ++filterStateRevision_;
    if ( panes_.empty() || tabIndex < 0 || tabIndex >= static_cast<int>( panes_.size() ) ) {
        return;
    }
    // Always keep one results surface.
    if ( panes_.size() == 1 ) {
        return;
    }
    // Capture the raw results pointer BEFORE erase so we can clear
    // searchTargetResults_ if the closed pane was the search target.
    const auto* const erased = panes_[ static_cast<size_t>( tabIndex ) ]->results.get();
    FolderFilteredView* const view = panes_[ static_cast<size_t>( tabIndex ) ]->view;

    // Delete the view SYNCHRONOUSLY before its results + mark provider are
    // destroyed: the view holds raw pointers to both (results_ in
    // FolderFilteredView, markProvider_ in AbstractLogView), and erase frees
    // them via the unique_ptr. Safe because this slot runs from
    // tabCloseRequested, not from inside the view's own event handling.
    resultsTabs_->removeTab( tabIndex );
    delete view;
    panes_.erase( panes_.begin() + tabIndex );
    recomputePresentationDirty();

    activePaneIndex_ = resultsTabs_->currentIndex();
    if ( searchTargetResults_ == erased ) {
        if ( searchActive_ ) {
            stopSearch();
        }
        searchTargetResults_ = nullptr;
    }
    // The destroyed view may still sit in the QuickFindMux registry
    // (QPointer-guarded): MainWindow re-registers the surviving panes.
    Q_EMIT searchablesChanged();
}

bool FolderCrawlerWidget::isMainViewLineMarked( LineNumber line ) const
{
    return mainViewMarkProvider_.isMarked( line );
}

bool FolderCrawlerWidget::isLineMarkedInFile( const QString& filePath, LineNumber line ) const
{
    const auto it = folderMarks_.find( filePath );
    return it != folderMarks_.end() && it->count( line.get() ) > 0;
}

bool FolderCrawlerWidget::isFilteredResultRowMarked( LineNumber row ) const
{
    // Resolves a filtered-view row to (file, localLine) and checks the shared
    // per-file mark store -- the source of truth both the main view and the
    // filtered view render from. Uses the active pane's results.
    auto* results = activeResults();
    if ( results == nullptr ) {
        return false;
    }
    const auto src = results->sourceForLine( row );
    const auto it = folderMarks_.find( src.filePath );
    return it != folderMarks_.end() && it->count( src.localLine.get() ) > 0;
}

void FolderCrawlerWidget::markMainViewLine( LineNumber line )
{
    addMark( currentMainFilePath_, line );
    // Same refresh path as the production markLines signal handler.
    refreshAllPanesForMarks();
}

void FolderCrawlerWidget::unmarkMainViewLine( LineNumber line )
{
    removeMark( currentMainFilePath_, line );
    refreshAllPanesForMarks();
}

void FolderCrawlerWidget::updatePredefinedFiltersWidget()
{
    searchToolbar_->predefinedFilters()->clearCurrentSelection();
}

void FolderCrawlerWidget::applyConfiguration()
{
    // Mirrors CrawlerWidget::applyConfiguration (crawlerwidget.cpp:811-855) for
    // the subset relevant to folder mode: re-apply line-number visibility, font,
    // and overview to both views, and (re-)register view shortcuts. Called on
    // construction and whenever MainWindow emits optionsChanged (the View-menu
    // toggles), via a direct, deduplicated connection -- the folder is
    // intentionally NOT a signalMux document (it lacks the file/live-source
    // slots the mux routes), so optionsChanged is delivered directly.
    const auto& config = Configuration::get();

    QFont font = config.mainFont();
    font.setKerning( false );
    font.setFixedPitch( true );
    if ( config.forceFontAntialiasing() ) {
        font.setStyleStrategy( QFont::PreferAntialias );
    }
    font.setBold( config.useBoldFont() );

    mainView_->setLineNumbersVisible( config.mainLineNumbersVisible() );
    const auto ansiMode = configuredAnsiProcessingMode( config );
    if ( placeholderData_ != nullptr ) {
        placeholderData_->setAnsiProcessingMode( ansiMode );
    }
    if ( currentMainData_ != nullptr ) {
        currentMainData_->setAnsiProcessingMode( ansiMode );
    }
    if ( pendingMainData_ != nullptr ) {
        pendingMainData_->setAnsiProcessingMode( ansiMode );
    }
    for ( auto& entry : mainViewCache_ ) {
        if ( entry.first != nullptr ) {
            entry.first->setAnsiProcessingMode( ansiMode );
        }
    }
    // Follow-mode parity with CrawlerWidget (crawlerwidget.cpp:866-867): the
    // elastic pull-to-follow hook is only armed while file watching is on.
    mainView_->allowFollowMode( config.anyFileWatchEnabled() );
    overview_.setVisible( config.isOverviewVisible() );
    mainView_->refreshOverview();
    // Re-feed the minimap when it just became visible: marks/matches changed
    // while it was hidden never reached the Overview model (refreshFileOverview
    // no-ops while hidden), so a re-shown overview would draw stale ticks.
    refreshFileOverview( currentMainFilePath_ );
    mainView_->updateFont( font );
    // Apply font + line-numbers to EVERY pane (Keep-results snapshots included),
    // mirroring CrawlerWidget looping over all result tabs.
    for ( auto& pane : panes_ ) {
        if ( pane != nullptr && pane->results != nullptr ) {
            pane->results->setAnsiProcessingMode( ansiMode );
        }
        if ( pane != nullptr && pane->view != nullptr ) {
            pane->view->setLineNumbersVisible( config.filteredLineNumbersVisible() );
            pane->view->updateFont( font );
        }
    }

    registerShortcuts();
}

void FolderCrawlerWidget::registerShortcuts()
{
    for ( auto& shortcut : shortcuts_ ) {
        shortcut.second->deleteLater();
    }
    shortcuts_.clear();

    // Widget-level crawler family (visibility cycling, option toggles,
    // keep-results, top-view resize, Esc refocus): shared with CrawlerWidget
    // via klogg::registerCrawlerShortcuts. Auto-refresh is excluded because
    // the folder toolbar hides that button.
    klogg::CrawlerShortcutHooks hooks;
    hooks.visibilityBox = [ this ]() { return visibilityBox_; };
    hooks.searchToolbar = [ this ]() { return searchToolbar_; };
    hooks.changeTopViewSize = [ this ]( int delta ) { changeTopViewSize( delta ); };
    hooks.activeView = [ this ]() { return activeView(); };
    hooks.includeAutoRefresh = false;
    klogg::registerCrawlerShortcuts( this, shortcuts_, hooks );

    // Register view-level keyboard shortcuts on both views, mirroring
    // CrawlerWidget (crawlerwidget.cpp:1725-1726). Without this, arrow keys,
    // PgUp/PgDn, jump-to-top/bottom, and the other AbstractLogView shortcuts are
    // not active in folder views.
    mainView_->registerShortcuts();
    for ( auto& pane : panes_ ) {
        if ( pane != nullptr && pane->view != nullptr ) {
            pane->view->registerShortcuts();
        }
    }

    // Widget-level color-label shortcuts (1..9 add, 0 remove, Cmd+D next,
    // Cmd+Shift+0 clear) — the single-file CrawlerWidget registers these on
    // itself; the shared controller does the same for this tab.
    colorLabelsController_.registerShortcuts();
}

void FolderCrawlerWidget::changeTopViewSize( int delta )
{
    if ( splitter_ == nullptr ) {
        return;
    }

    // CrawlerWidget uses QSplitter::moveSplitter (it IS the splitter); here the
    // splitter is a child, so adjust sizes directly. QSplitter clamps to the
    // children's minimum sizes, mirroring closestLegalPosition.
    auto sizes = splitter_->sizes();
    if ( sizes.size() != 2 ) {
        return;
    }

    const int step = delta * 10;
    const int total = sizes.at( 0 ) + sizes.at( 1 );
    int newTop = sizes.at( 0 ) + step;
    newTop = qBound( 0, newTop, total );
    splitter_->setSizes( { newTop, total - newTop } );
}

AbstractLogView* FolderCrawlerWidget::activeView() const
{
    auto* const fv = activeFilteredView();
    if ( mainView_ != nullptr && mainView_->hasFocus() ) {
        return mainView_;
    }
    if ( fv != nullptr && fv->hasFocus() ) {
        return fv;
    }
    // Only the current Quick Find interaction may retain the main-view origin.
    // An old results-pane origin must never override the active folder surface.
    if ( qfSavedFocus_ == mainView_ && mainView_ != nullptr ) {
        return mainView_;
    }
    return fv;
}

SearchableWidgetInterface* FolderCrawlerWidget::doGetActiveSearchable() const
{
    // activeView() is an AbstractLogView, which IS-A SearchableWidgetInterface.
    return activeView();
}

std::vector<QObject*> FolderCrawlerWidget::doGetAllSearchables() const
{
    // Both views are QObjects; the QuickFindMux registers pattern listeners on
    // each so incremental search works in whichever the user is focused on. Only
    // the active (visible) results pane can hold focus / be searched.
    return { mainView_, activeFilteredView() };
}

QString FolderCrawlerWidget::getSelectedText() const
{
    auto* view = activeView();
    return view != nullptr ? view->getSelectedText() : QString{};
}

bool FolderCrawlerWidget::canUseSelectionAsSearchOperand() const
{
    auto* view = activeView();
    return view != nullptr ? view->canUseSelectionAsSearchOperand() : false;
}

void FolderCrawlerWidget::selectAll()
{
    if ( auto* view = activeView() ) {
        view->selectAll();
    }
}

bool FolderCrawlerWidget::canSelectAllMatches( bool quickFind ) const
{
    if ( quickFind ) {
        auto* const view = activeView();
        return view != nullptr && view->canSelectAllMatches( true );
    }
    if ( activeResults() == nullptr || activeResults()->groupCount() == 0
         || ( searchActive_ && searchTargetResults_ == activeResults() ) ) {
        return false;
    }
    return panes_[ static_cast<size_t>( activePaneIndex_ ) ]->searchComplete
           && activeFilteredView()->canSelectAllMatches();
}

bool FolderCrawlerWidget::selectAllMatches( bool quickFind, bool copy )
{
    if ( !canSelectAllMatches( quickFind ) ) {
        return false;
    }
    // Extraction uses canonical matches from the source snapshot. Folding and
    // visibility remain presentation choices and must not change at acceptance.
    auto* const view = quickFind ? activeView() : activeFilteredView();
    view->setFocus();
    return view->selectAllMatches( quickFind, copy );
}

bool FolderCrawlerWidget::deferCopyUntilMatchSelection()
{
    auto* const view = activeView();
    return view != nullptr && view->deferCopyUntilMatchSelection();
}

void FolderCrawlerWidget::setEncoding( std::optional<int> mib )
{
    // Apply the chosen encoding to the file currently shown in the main view
    // (mirrors CrawlerWidget::updateEncoding for the opened-file case). No-op
    // until a file is opened (currentMainData_ is the placeholder). The folder
    // results view decodes via its own per-file detected codec
    // (FileGroup::sourceCodec) and is unaffected.
    if ( currentMainData_ == nullptr || currentMainData_ == placeholderData_ ) {
        return;
    }
    encodingMibOverride_ = mib;
    QTextCodec* codec = nullptr;
    if ( mib.has_value() ) {
        codec = QTextCodec::codecForMib( *mib );
    }
    else {
        codec = currentMainData_->getDetectedEncoding();
    }
    if ( codec == nullptr ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }
    mainView_->invalidateMatchSelection();
    currentMainData_->setDisplayEncoding( codec->name() );
    // Apply the override to the RESULTS view too: rows of this file must
    // decode with the same codec (single-file parity, where one codec drives
    // both views). Clearing (auto-detect) drops the row-level override.
    for ( auto& pane : panes_ ) {
        if ( pane != nullptr && pane->results != nullptr ) {
            pane->view->invalidateMatchSelection();
            if ( mib.has_value() ) {
                pane->results->setEncodingOverrideForFile( currentMainFilePath_, codec->name() );
            }
            else {
                pane->results->clearEncodingOverrideForFile( currentMainFilePath_ );
            }
        }
    }
    scheduleMainViewPresentationRefresh( false );
    Q_EMIT mainViewFileChanged();
}

std::optional<int> FolderCrawlerWidget::encodingMib() const
{
    return encodingMibOverride_;
}

void FolderCrawlerWidget::focusSearchEdit()
{
    // Mirrors CrawlerWidget::focusSearchEdit.
    searchToolbar_->searchLineEdit()->lineEdit()->setFocus( Qt::ShortcutFocusReason );
}

void FolderCrawlerWidget::goToLine()
{
    // Mirrors CrawlerWidget::goToLine, main view only: the results view is a
    // cross-file grep listing whose rows do not map to source line numbers.
    bool isLineSelected = true;
    const auto newLine = QInputDialog::getText( this, "Jump to line", "Line number" )
                             .toULongLong( &isLineSelected );

    if ( isLineSelected ) {
        const auto selectedLine = LineNumber(
            static_cast<LineNumber::UnderlyingType>( newLine > 0 ? newLine - 1 : 0 ) );
        mainView_->trySelectLine( selectedLine );
    }
}

void FolderCrawlerWidget::textWrapSet( bool checked )
{
    // Fan out to the main view and every results pane (including frozen
    // keep-results panes), mirroring CrawlerWidget's signal relay to its views.
    mainView_->textWrapSet( checked );
    for ( auto& pane : panes_ ) {
        if ( pane != nullptr && pane->view != nullptr ) {
            pane->view->textWrapSet( checked );
        }
    }
}

bool FolderCrawlerWidget::isTextWrapEnabled() const
{
    return mainView_->isTextWrapEnabled();
}

void FolderCrawlerWidget::jumpToTop()
{
    // Folder variation of CrawlerWidget::jumpToTop (crawlerwidget.cpp:352):
    // top ONLY the main view. The results view is a cross-file static snapshot
    // whose rows do not map to one document, so topping it is meaningless.
    mainView_->selectAndDisplayLine( 0_lnum );
}

void FolderCrawlerWidget::followSet( bool checked )
{
    // Main view only (same rationale as jumpToTop): the results view is a
    // static cross-file snapshot, follow mode does not apply to it.
    mainView_->followSet( checked );
}

bool FolderCrawlerWidget::isFollowEnabled() const
{
    return mainView_ != nullptr && mainView_->isFollowEnabled();
}

void FolderCrawlerWidget::bindMainViewDataSignals()
{
    // Disconnect-before-rebind invariant: LRU-cached LogDatas keep their
    // FileWatcher registration and keep re-indexing in the background as those
    // files change on disk; without dropping the old connections, a hidden
    // cached file's growth would still call mainView_->updateData() (and the
    // truncation handler below would wipe marks for a file that is not shown).
    disconnect( mainDataLoadingFinishedConn_ );
    disconnect( mainDataLoadingProgressedConn_ );
    disconnect( mainDataFileChangedConn_ );

    if ( currentMainData_ == nullptr ) {
        return;
    }

    // The per-file LogData re-indexes itself on file growth (FileWatcher ->
    // LogData::fileChangedOnDisk), but unlike CrawlerWidget
    // (crawlerwidget.cpp:1438-1444) nothing forwarded those notifications to
    // the view -- follow mode set the flag yet the view never tracked the
    // tail. Mirror the single-file wiring minimally: refresh/track on (re)index
    // progress + finish, and on truncation clear that file's marks (mirrors
    // CrawlerWidget::fileChangedHandler clearing all marks on Truncated).
    mainDataLoadingFinishedConn_
        = connect( currentMainData_.get(), &SearchableLogData::loadingFinished, this,
                   [ this ]( LoadingStatus ) {
                       scheduleMainViewPresentationRefresh( false, true );
                       // Single-file parity (CrawlerWidget::loadingFinishedHandler,
                       // crawlerwidget.cpp:934 refreshes overview_ on every
                       // loadingFinished): when the followed file grows, the
                       // Overview's linesInFile_ must track the new total or
                       // every mapping that divides by it (viewport box,
                       // click-to-jump, match/mark tick positions) compresses
                       // into the pre-growth range. Visibility-guarded like
                       // refreshFileOverview; the finished-only cadence matches
                       // single-file, and append-only growth does not change
                       // match/mark ticks, so the heavier refreshFileOverview
                       // (re-collecting matches + marks) is unnecessary here.
                   } );
    mainDataLoadingProgressedConn_
        = connect( currentMainData_.get(), &SearchableLogData::loadingProgressed, this,
                   [ this ]( int ) { scheduleMainViewPresentationRefresh( false ); } );
    mainDataFileChangedConn_
        = connect( currentMainData_.get(), &SearchableLogData::fileChanged, this,
                   [ this ]( MonitoredFileStatus status ) {
                       if ( status == MonitoredFileStatus::Truncated ) {
                           mainView_->invalidateMatchSelection();
                           for ( const auto& pane : panes_ ) {
                               pane->view->invalidateMatchSelection();
                           }
                           if ( folderMarks_.remove( currentMainFilePath_ ) != 0 ) {
                               ++marksRevision_;
                           }
                           refreshAllPanesForMarks();
                       }
                   } );
}

void FolderCrawlerWidget::enteringQuickFind()
{
    QWidget* const focusWidget = QApplication::focusWidget();
    qfSavedFocus_ = ( focusWidget == mainView_ || focusWidget == activeFilteredView() )
                       ? focusWidget
                       : nullptr;
}

void FolderCrawlerWidget::exitingQuickFind()
{
    // Retire the interaction before restoring focus. Later toolbar commands
    // must resolve the current pane rather than this saved origin.
    const auto origin = qfSavedFocus_;
    qfSavedFocus_.clear();
    if ( origin != nullptr && ( origin == mainView_ || origin == activeFilteredView() ) ) {
        origin->setFocus();
    }
}

void FolderCrawlerWidget::applyDetectedEncoding()
{
    // Mirror CrawlerWidget::updateEncoding (crawlerwidget.cpp:1873) for the
    // auto-open path: bridge the indexer-detected encoding
    // (IndexingData::encodingGuess_, exposed via getDetectedEncoding) into the
    // display decoder (LogData::codec_). Without this bridge a non-UTF-8 file is
    // indexed with correct line positions but displayed decoded as UTF-8
    // (mojibake) and the info line reports the wrong codec. doSetDisplayEncoding
    // short-circuits (no re-index) when the display codec already equals the
    // detected guess, so this is a no-op for UTF-8 files.
    if ( currentMainData_ == nullptr || currentMainData_ == placeholderData_ ) {
        return;
    }
    auto* codec = currentMainData_->getDetectedEncoding();
    if ( codec == nullptr ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }
    mainView_->invalidateMatchSelection();
    currentMainData_->setDisplayEncoding( codec->name() );
}

void FolderCrawlerWidget::clearSearchHistory()
{
    // Mirrors CrawlerWidget::clearSearchHistory (crawlerwidget.cpp:478).
    searchToolbar_->searchLineEdit()->clear();
    if ( savedSearches_ != nullptr ) {
        auto& searches = SavedSearches::getSynced();
        savedSearches_->clear();
        searches.save();
    }
    searchToolbar_->setItems( {} );
}

void FolderCrawlerWidget::editSearchHistory()
{
    // Mirrors CrawlerWidget::editSearchHistory (crawlerwidget.cpp:492). The host
    // owns the shared SavedSearches; the toolbar owns the dropdown model.
    if ( savedSearches_ == nullptr ) {
        return;
    }
    auto& searches = SavedSearches::getSynced();

    const auto history = savedSearches_->recentSearches().join( QChar::LineFeed );
    bool ok = false;
    const auto newHistory = QInputDialog::getMultiLineText( this, tr( "klogg" ),
                                                            tr( "Search history:" ), history, &ok );

    if ( ok ) {
        savedSearches_->clear();
        const auto items = newHistory.split( QChar::LineFeed, klogg::qtcompat::skipEmptyParts() );
        std::for_each( items.rbegin(), items.rend(), [ this ]( const auto& item ) {
            savedSearches_->addRecent( item );
        } );
    }
    searches.save();
    searchToolbar_->setItems( savedSearches_->recentSearches() );
}

void FolderCrawlerWidget::searchFor( const QString& pattern )
{
    if ( resourcesRetiring_ ) return;
    // Set the pattern text WITHOUT triggering setSearchPattern's auto-run /
    // reset side effects (which would double-fire startSearch when
    // autoRunSearchOnPatternChange is on), then start exactly one search.
    auto* combo = searchToolbar_->searchLineEdit();
    const bool wasBlocked = combo->blockSignals( true );
    combo->setEditText( pattern );
    combo->blockSignals( wasBlocked );
    startSearch();
}

void FolderCrawlerWidget::selectResultRow( LineNumber line )
{
    if ( resourcesRetiring_ ) return;
    onResultSelected( line, 1_lcount, 0_lcol, 0_length );
}

void FolderCrawlerWidget::clickHeaderRow( LineNumber line )
{
    onHeaderClicked( line );
}

void FolderCrawlerWidget::doSetData( std::shared_ptr<SearchableLogData>,
                                     std::shared_ptr<LogFilteredData> )
{
    // Single-file data injection does not apply to folder mode.
}

void FolderCrawlerWidget::doSetQuickFindPattern( std::shared_ptr<QuickFindPattern> qfp )
{
    // Accept the session-wide QuickFindPattern and RE-POINT both views to it
    // (AbstractLogView::setQuickFindPattern), so the app-wide QuickFindMux --
    // which drives this pattern -- actually drives the folder's views. Without
    // the rebind the views keep the ctor-local pattern the mux never updates,
    // and the Ctrl+F QuickFind bar is inert on folder tabs.
    //
    // Re-point the views BEFORE replacing quickFindPattern_: the views hold RAW
    // pointers into the current pattern, and AbstractLogView::setQuickFindPattern
    // disconnects that pattern's patternUpdated signal. Reassigning the member
    // first would drop the last shared_ptr (the views don't own one), freeing
    // the pattern mid-disconnect -- a use-after-free. Keeping the member alive
    // until after the rebind avoids that.
    if ( qfp != nullptr ) {
        if ( mainView_ != nullptr ) {
            mainView_->setQuickFindPattern( qfp.get() );
        }
        // Re-point EVERY pane so QuickFind works on frozen tabs too.
        for ( auto& pane : panes_ ) {
            if ( pane != nullptr && pane->view != nullptr ) {
                pane->view->setQuickFindPattern( qfp.get() );
            }
        }
        quickFindPattern_ = std::move( qfp );
    }
}

void FolderCrawlerWidget::doSetSavedSearches( SavedSearches* saved_searches )
{
    // Wire the session-wide search history into the toolbar so the folder's
    // recent grep patterns appear in the dropdown (and startSearch records into
    // it). The toolbar was constructed with null SavedSearches (no history);
    // setSearchHistory + setItems populate it post-construction.
    savedSearches_ = saved_searches;
    if ( searchToolbar_ != nullptr ) {
        searchToolbar_->setSearchHistory( saved_searches );
        if ( saved_searches != nullptr ) {
            searchToolbar_->setItems( saved_searches->recentSearches() );
        }
    }
}

void FolderCrawlerWidget::doSetViewContext( const QString& view_context )
{
    // Parse the stored context and restore the pattern text + option toggles
    // WITHOUT auto-running a search (one Enter re-runs). Mirrors searchFor's
    // blockSignals+setEditText pattern (foldercrawlerwidget.cpp) minus the
    // startSearch() call, and CrawlerWidget::doSetViewContext's toggle restore.
    const FolderCrawlerContext context{ view_context };

    // Restore the per-file mark store (paths serialized relative to the folder
    // root, resolved against the current root) and repaint every view that
    // renders marks -- the mark providers and the results views read this
    // store live. Independent of whether a search is restored. Marks whose
    // file is currently absent from the folder are KEPT (not pruned): folder
    // contents change over time, and the marks re-render if the file returns
    // (single-file sessions restore marks just as blindly).
    decltype( folderMarks_ ) restoredMarks;
    const QDir root( folderPath_ );
    const auto& contextMarks = context.marks();
    for ( auto it = contextMarks.begin(); it != contextMarks.end(); ++it ) {
        const auto absolutePath = root.absoluteFilePath( it.key() );
        for ( const auto& lineVariant : it.value().toList() ) {
            restoredMarks[ absolutePath ].insert( lineVariant.toULongLong() );
        }
    }
    if ( restoredMarks != folderMarks_ ) {
        folderMarks_.swap( restoredMarks );
        ++marksRevision_;
    }
    refreshAllPanesForMarks();

    if ( splitter_ != nullptr && !context.sizes().isEmpty() ) {
        // Per-tab session sizes beat the global default seeded on first
        // geometry. Restore can run while the tab is still hidden (pre-layout
        // setSizes is discarded), so the sizes are stashed and applied by the
        // event filter on the splitter's first Resize; if the splitter already
        // has real geometry, apply immediately.
        pendingSplitterSizes_ = context.sizes();
        if ( splitterSeedApplied_ ) {
            splitter_->setSizes( pendingSplitterSizes_ );
        }
    }

    // Restore toggles first (idempotent; optionsChanged is not wired to a
    // search in folder mode, so no search is triggered).
    searchToolbar_->setMatchCase( !context.ignoreCase() );
    searchToolbar_->setUseRegexp( context.useRegexp() );
    searchToolbar_->setInverse( context.inverse() );
    searchToolbar_->setBoolean( context.boolean() );

    // Restore the pattern text into the combo without emitting searchRequested
    // (blockSignals so setEditText does not fire auto-run on pattern change).
    if ( !context.pattern().isNull() ) {
        auto* combo = searchToolbar_->searchLineEdit();
        const bool wasBlocked = combo->blockSignals( true );
        combo->setEditText( context.pattern() );
        combo->blockSignals( wasBlocked );
    }
}

std::shared_ptr<const ViewContextInterface> FolderCrawlerWidget::doGetViewContext() const
{
    // Build the context from the live toolbar state. NEVER return null: the
    // session save path dereferences this (WindowSession::save calls
    // view_context->toString()), and a null shared_ptr crashes it.
    QList<int> sizes;
    if ( splitter_ != nullptr ) {
        sizes = splitter_->sizes();
    }

    // searchToolbar_ is constructed unconditionally in the ctor and never
    // reset, so it is always non-null here -- no null-guard needed (mirrors
    // CrawlerWidget, which derefs searchToolbar_ unconditionally throughout).
    // Marks are serialized per file, keyed RELATIVE to the folder root so a
    // moved folder still restores them.
    QVariantMap marks;
    const QDir root( folderPath_ );
    for ( auto it = folderMarks_.cbegin(); it != folderMarks_.cend(); ++it ) {
        QVariantList lines;
        for ( const auto l : it.value() ) {
            lines.append( static_cast<qulonglong>( l ) );
        }
        if ( !lines.isEmpty() ) {
            marks.insert( root.relativeFilePath( it.key() ), lines );
        }
    }

    auto context = std::make_shared<const FolderCrawlerContext>(
        searchToolbar_->currentSearchText(),
        !searchToolbar_->isMatchCase(),
        searchToolbar_->isUseRegexp(),
        searchToolbar_->isInverse(),
        searchToolbar_->isBoolean(), sizes, marks );

    return static_cast<std::shared_ptr<const ViewContextInterface>>( context );
}

void FolderCrawlerWidget::supersedeSearch()
{
    // Progress text belongs to the superseded generation, but pane refreshes do
    // not: a Keep-results pane may still owe one presentation of model data that
    // was committed before this search started.
    statusRefreshTimer_.cancel();
    pendingProgressStatusText_.clear();
    recomputePresentationDirty();

    // Supersede the old generation before submitting the next complete
    // enumerate-and-scan operation. Queued old signals are rejected immediately.
    engine_->interrupt();
    searchTargetResults_ = nullptr;

    // A new search clears a previous invalid-pattern error state.
    statusErrorActive_ = false;
    statusLabel_->setPalette( statusLabelDefaultPalette_ );
    statusLabel_->setAutoFillBackground( false );
}

void FolderCrawlerWidget::startSearch()
{
    if ( resourcesRetiring_ ) return;
    supersedeSearch();
    // Parity with CrawlerWidget::replaceCurrentSearch: a new search returns a
    // marks-only view to "Marks and matches" so the fresh matches are visible.
    if ( visibilityBox_->currentIndex() == 1 ) {
        visibilityBox_->setCurrentIndex( 0 );
    }

    const auto pattern = searchToolbar_->currentSearchText();
    if ( pattern.isEmpty() ) {
        currentSearchGeneration_ = engine_->bumpGeneration();
        // Parity with CrawlerWidget::replaceCurrentSearch(""): an empty search
        // clears the results pane instead of leaving stale results behind.
        // Folder results panes always use EmptyFilterPolicy::ClearResults --
        // the showAllInFilteredViewWhenSearchEmpty preference (mirror mode)
        // only applies to single-document lens views; "every line of every
        // file" is not a meaningful cross-file result set.
        // See emptyfilterpolicy.h for the per-pane-kind policy split.
        searchToolbar_->setSearchInProgress( false );
        searchActive_ = false;
        setCurrentSearchPattern( {} );
        lastResultStatusText_.clear();
        if ( auto* const results = activeResults() ) {
            auto& pane = *panes_[ static_cast<size_t>( activePaneIndex_ ) ];
            pane.searchComplete = false;
            pane.appliedPattern = {};
            activeFilteredView()->invalidateMatchSelection();
            results->beginSearch( filePaths_ );
        }
        updateReadyStatus();
        return;
    }

    // Record the search into the shared history (persisted to disk, parity
    // with single-file search; the toolbar no-ops without an injected
    // SavedSearches).
    searchToolbar_->recordSearch();

    searchToolbar_->setSearchInProgress( true );
    searchActive_ = true;

    // Keep results: if checked AND the current pane already has results,
    // snapshot it (it becomes a frozen tab) and start the new search in a fresh
    // pane. Mirrors CrawlerWidget::startNewSearch. Reset the toggle so the next
    // search defaults to overwriting the active pane (parity with single-file).
    if ( searchToolbar_->isKeepResultsChecked() ) {
        searchToolbar_->setKeepResultsChecked( false );
        const bool hasResults
            = activeResults() != nullptr && activeResults()->getNbLine().get() > 0;
        if ( hasResults ) {
            if ( resultsTabs_ != nullptr && !currentSearchPattern_.pattern.isEmpty() ) {
                resultsTabs_->setTabText(
                    resultsTabs_->currentIndex(),
                    QStringLiteral( "Find \"%1\"" ).arg( currentSearchPattern_.pattern ) );
            }
            createPane();
        }
    }

    // The pane the new search streams into. Set BEFORE engine_->startSearch so
    // the first queued signal cannot arrive before the target is pinned.
    searchTargetResults_ = activeResults();
    auto& targetPane = *panes_[ static_cast<size_t>( activePaneIndex_ ) ];
    targetPane.searchComplete = false;
    targetPane.appliedPattern = {};
    activeFilteredView()->invalidateMatchSelection();
    // Reset the view for streaming: beginSearch sizes the pending buffer and
    // clears any prior result set so file groups stream into a clean view. This
    // also covers the invalid-pattern path (which never emits searchStarted).
    if ( searchTargetResults_ != nullptr ) {
        searchTargetResults_->beginSearch( filePaths_ );
    }

    // Validate before submitting any filesystem work. Keep Results and history
    // are already applied so invalid non-empty submissions preserve parity with
    // the single-file search lifecycle.
    const auto regexpPattern = searchToolbar_->currentRegularExpressionPattern();
    const RegularExpression validation{ regexpPattern };
    if ( !validation.isValid() ) {
        currentSearchGeneration_ = engine_->bumpGeneration();
        searchTargetResults_ = nullptr;
        searchToolbar_->setSearchInProgress( false );
        searchActive_ = false;
        setCurrentSearchPattern( {} );
        lastResultStatusText_.clear();
        statusErrorActive_ = true;
        statusLabel_->setPalette( QPalette( Qt::darkYellow ) );
        statusLabel_->setAutoFillBackground( true );
        statusLabel_->setText( tr( "Error in expression: %1" ).arg( validation.errorString() ) );
        return;
    }

    // Context is a scan-time property: resolve the current -A/-B/-C window from
    // the toolbar so programmatic startSearch (searchFor, session restore) also
    // honors it, not just direct control edits.
    updateContextFromControls();
    targetPane.appliedPattern = regexpPattern;
    currentSearchGeneration_ = engine_->startFolderSearch(
        folderPath_, regexpPattern,
        klogg::folder::ContextOptions{ contextBefore_, contextAfter_ } );
    // Store + forward the pattern to BOTH views so that the matched substring
    // is highlighted in the filtered results AND in any file already open in
    // the main view (single-file parity: crawlerwidget.cpp forwards to both
    // logMainView_ and filteredView_). Storing here also lets openFileInMainView
    // re-apply the pattern right after each setDataSource swap.
    setCurrentSearchPattern( regexpPattern );
    if ( resultsTabs_ != nullptr ) {
        resultsTabs_->setTabText( resultsTabs_->currentIndex(),
                                  QStringLiteral( "Find \"%1\"" ).arg( pattern ) );
    }
}

void FolderCrawlerWidget::stopSearch()
{
    if ( resourcesRetiring_ ) return;
    ++filterStateRevision_;
    engine_->interrupt();
    flushFolderPresentation();
    statusRefreshTimer_.cancel();
    pendingProgressStatusText_.clear();
    recomputePresentationDirty();
    searchToolbar_->setSearchInProgress( false );
    searchActive_ = false;
    updateReadyStatus();
}

void FolderCrawlerWidget::onFolderSnapshotReady( QStringList filePaths, quint64 generation )
{
    if ( resourcesRetiring_ || generation != currentSearchGeneration_ ) {
        return;
    }
    ++filterStateRevision_;
    filePaths_ = std::move( filePaths );
    if ( searchTargetResults_ != nullptr ) {
        searchTargetResults_->beginSearch( filePaths_ );
    }
}

void FolderCrawlerWidget::onSearchStarted( quint64 generation )
{
    if ( resourcesRetiring_ || generation != currentSearchGeneration_ ) {
        return; // stale: a superseded scan (empty/invalid pattern replaced it)
    }
    ++filterStateRevision_;
    statusLabel_->setText( tr( "Searching..." ) );
}

void FolderCrawlerWidget::onSearchProgressed( quint64 nbMatches, int percent, quint64 generation )
{
    if ( resourcesRetiring_ || generation != currentSearchGeneration_ ) {
        return; // stale: a superseded scan (empty/invalid pattern replaced it)
    }
    ++filterStateRevision_;
    pendingProgressStatusText_
        = tr( "%1 match(es)  %2%" ).arg( static_cast<qulonglong>( nbMatches ) ).arg( percent );
    presentationDirty_ = true;
    if ( presentationActive_ ) {
        statusRefreshTimer_.request();
    }
}

void FolderCrawlerWidget::onSearchFinished( quint64 generation )
{
    if ( resourcesRetiring_ || generation != currentSearchGeneration_ ) {
        return; // stale: superseded by a newer search
    }

    ++filterStateRevision_;
    // Defensive safety net: commit any groups still buffered (interrupted
    // scans may leave a predecessor that never arrived). Under normal
    // completion all per-file groups were already committed incrementally via
    // onFileGroupReady before searchFinished was emitted. Stream into the pane
    // the search targets (NOT necessarily the active one if the user switched
    // tabs mid-search).
    if ( searchTargetResults_ != nullptr ) {
        searchTargetResults_->flushPending();
        for ( auto& pane : panes_ ) {
            // Stop clears searchActive_ before the worker's terminal signal;
            // that signal settles partial results, not a completed search.
            if ( pane->results.get() == searchTargetResults_ && searchActive_ ) {
                pane->searchComplete = true;
            }
        }
    }
    flushFolderPresentation();
    statusRefreshTimer_.cancel();
    pendingProgressStatusText_.clear();
    recomputePresentationDirty();

    searchToolbar_->setSearchInProgress( false );
    searchActive_ = false;

    setFinishedStatus( engine_->matchCount() );
}

void FolderCrawlerWidget::setFinishedStatus( quint64 total )
{
    if ( total == 0 ) {
        lastResultStatusText_ = tr( "No matches" );
    }
    else {
        lastResultStatusText_ = tr( "%1 match(es)" ).arg( static_cast<qulonglong>( total ) );
    }
    statusLabel_->setText( lastResultStatusText_ );
}

void FolderCrawlerWidget::onFileGroupReady( int fileIndex, quint64 generation )
{
    if ( resourcesRetiring_ || generation != currentSearchGeneration_ ) {
        return; // stale: superseded by a newer search
    }
    auto group = engine_->takeCompletedGroup( fileIndex );
    if ( group.has_value() && searchTargetResults_ != nullptr ) {
        searchTargetResults_->addFileGroup( fileIndex, std::move( *group ) );
    }
}

void FolderCrawlerWidget::onResultSelected( LineNumber line, LinesCount nLines,
                                            LineColumn startCol, LineLength nSymbols )
{
    auto* results = activeResults();
    if ( results == nullptr || line >= results->getNbLine() ) {
        return;
    }
    if ( results->lineKind( line ) != LineKind::Data ) {
        return;
    }
    const auto source = results->sourceForLine( line );

    // Single-file parity (CrawlerWidget::jumpToMatchingLine): `line` is the
    // drag's moving end; the range/portion payload is forwarded unchanged --
    // the main view selects that source line and re-emits the payload for the
    // status bar. Recomputing a span from neighboring rows would inflate the
    // payload for non-contiguous matches (and mis-handle upward drags).
    openFileInMainView( source.filePath, source.localLine, nLines, startCol, nSymbols );
}

void FolderCrawlerWidget::selectInMainView( LineNumber line, LinesCount nLines,
                                            LineColumn startCol, LineLength nSymbols )
{
    if ( nSymbols.get() > 0 || nLines.get() > 1 ) {
        mainView_->selectPortionAndDisplayLine( line, nLines, startCol, nSymbols );
    }
    else {
        mainView_->selectAndDisplayLine( line );
    }
}

void FolderCrawlerWidget::highlightOverviewForRow( const AbstractLogView* view, LineNumber row )
{
    // The hovered results row resolves to (file, localLine) via the pane that
    // owns the view; highlight it in the overview only when that file is the
    // one currently open in the main view (the overview is per-file). Any row
    // that does not resolve to the open file CLEARS the previous highlight --
    // otherwise a stale marker lingers while hovering header/foreign rows
    // (single-file's hover hook re-targets or clears on every hover).
    for ( const auto& pane : panes_ ) {
        if ( pane == nullptr || pane->view != view || pane->results == nullptr ) {
            continue;
        }
        if ( row < pane->results->getNbLine()
             && pane->results->lineKind( row ) == LineKind::Data ) {
            const auto source = pane->results->sourceForLine( row );
            if ( source.filePath == currentMainFilePath_ && overviewWidget_ != nullptr ) {
                overviewWidget_->highlightLine( source.localLine );
                return;
            }
        }
        if ( overviewWidget_ != nullptr ) {
            overviewWidget_->removeHighlight();
        }
        return;
    }
}

void FolderCrawlerWidget::onHeaderClicked( LineNumber line )
{
    auto* results = activeResults();
    if ( results == nullptr ) {
        return;
    }
    const auto fileId = results->fileIdForLine( line );
    if ( fileId < 0 ) {
        return;
    }
    results->toggleCollapse( fileId ); // emits layoutChanged -> view remaps
}

void FolderCrawlerWidget::collapseAll()
{
    if ( activeResults() != nullptr ) {
        activeResults()->collapseAll();
    }
}

void FolderCrawlerWidget::expandAll()
{
    if ( activeResults() != nullptr ) {
        activeResults()->expandAll();
    }
}

void FolderCrawlerWidget::setPendingJumpPayload( LineNumber line, LinesCount nLines,
                                                  LineColumn startCol, LineLength nSymbols )
{
    pendingJump_ = PendingJumpPayload{ line, nLines, startCol, nSymbols };
}

void FolderCrawlerWidget::openFileInMainView( const QString& filePath, LineNumber localLine,
                                              LinesCount nLines, LineColumn startCol,
                                              LineLength nSymbols )
{
    if ( resourcesRetiring_ || filePath.isEmpty() ) {
        return;
    }

    ++mainViewOpenRequestRevision_;
    if ( mainViewOpenRequestRevision_ == 0u ) {
        ++mainViewOpenRequestRevision_;
    }

    // Already showing this file -> just jump.
    if ( filePath == currentMainFilePath_ && currentMainData_ != nullptr ) {
        // Re-selecting the CURRENT file supersedes any in-flight async open of
        // a different file (the newest open request wins): abandon it like the
        // async path below does, so its late completion cannot yank the view
        // away from the file the user just re-confirmed.
        disconnect( pendingMainDataConn_ );
        pendingMainData_.reset();
        pendingMainFilePath_.clear();
        lastMainViewLine_ = localLine;
        // select+announce (not just scroll) so the Ln: field and the selection
        // highlight track the clicked result -- parity with single-file, whose
        // main view selects the line a filtered-view click jumps to.
        selectInMainView( localLine, nLines, startCol, nSymbols );
        return;
    }

    // Cached (recently opened) -> swap instantly. Promote to most-recently-used
    // so the LRU eviction policy keeps it resident.
    const auto it = mainViewCache_.find( filePath );
    if ( it != mainViewCache_.end() ) {
        // This swap supersedes any in-flight async open of a different file:
        // abandon it exactly like the async path below does (disconnect the
        // one-shot connection FIRST, then drop the shared_ptr), so the
        // abandoned load's late completion cannot clobber this swap.
        disconnect( pendingMainDataConn_ );
        pendingMainData_.reset();
        pendingMainFilePath_.clear();
        mainViewCacheOrder_.splice( mainViewCacheOrder_.begin(), mainViewCacheOrder_,
                                    it.value().second );
        currentMainData_ = it.value().first;
        currentMainFilePath_ = filePath;
        // The encoding override belongs to the DISPLAYED file and dies at the
        // swap point: now that the cached file has replaced it, reset to
        // auto-detect (the swapped-in file keeps the codec it was cached
        // with). Mirrors single-file, where the override lives and dies with
        // the one document in the tab. This must NOT happen any earlier (e.g.
        // at open-request time): an async open leaves the previously opened
        // file on screen for the whole load window, and canceling that open
        // (re-clicking the displayed file's row) must find its override still
        // pinned -- an early reset would silently drop it to auto-detect.
        encodingMibOverride_.reset();
        lastMainViewLine_ = localLine;
        mainView_->setDataSource( currentMainData_.get() );
        // Re-point the follow/refresh data-flow at the swapped-in file (the
        // cached file's LogData keeps watching + re-indexing on disk changes).
        bindMainViewDataSignals();
        // Re-apply the current search pattern so the swapped-in (cached) file
        // highlights its matches at first paint (idempotent: setDataSource does
        // not reset searchPattern_, this is the explicit parity guarantee).
        mainView_->setSearchPattern( currentSearchPattern_ );
        // A cached file already had its display codec synced on first load, so
        // no applyDetectedEncoding() here.
        selectInMainView( localLine, nLines, startCol, nSymbols );
        refreshFileOverview( filePath );
        Q_EMIT mainViewFileChanged();
        return;
    }

    // A second synchronous selection in the same uncached file arrives while
    // its LogData is still indexing. Keep that one in-flight open intact and
    // only replace the selection it will consume on completion. Different-file,
    // current-file, and cache-hit requests remain true supersession paths above
    // or below this branch.
    if ( pendingMainData_ != nullptr && filePath == pendingMainFilePath_ ) {
        setPendingJumpPayload( localLine, nLines, startCol, nSymbols );
        return;
    }

    // Not loaded yet -> index the file asynchronously, then swap + jump.
    // Supersede any in-flight async open FIRST: disconnect its one-shot
    // loadingFinished connection so the abandoned LogData can never run the
    // completion lambda against THIS open's pending state, then overwrite the
    // shared_ptr. The abandoned LogData is destroyed by the overwrite (nothing
    // else retains it); its destructor unhooks it from the FileWatcher
    // (logdata.cpp:102-115), so no re-index of the abandoned file can fire a
    // stale completion either.
    disconnect( pendingMainDataConn_ );
    pendingMainFilePath_ = filePath;
    setPendingJumpPayload( localLine, nLines, startCol, nSymbols );
    pendingMainData_ = std::make_shared<LogData>();
    pendingMainData_->setAnsiProcessingMode( configuredAnsiProcessingMode( Configuration::get() ) );
    pendingLoadStartRevision_ = mainViewOpenRequestRevision_;

    // Store the connection so its lifetime is tied to the open it serves: the
    // lambda self-disconnects on completion, and the supersede paths above
    // disconnect it when a newer open replaces this one. A bare connect()
    // would outlive the open -- the completed LogData goes into the LRU cache
    // and keeps re-indexing on disk changes (self-registered FileWatcher), so
    // its stale lambda would fire while ANOTHER file's open is in flight
    // (pendingMainData_ non-null) and complete that open with this file's
    // half-indexed state.
    pendingMainDataConn_
        = connect( pendingMainData_.get(), &SearchableLogData::loadingFinished, this,
                   [ this ]( LoadingStatus status ) {
                       if ( resourcesRetiring_ || pendingMainData_ == nullptr ) {
                           return;
                       }
                       // Self-disconnect: the open this connection served is
                       // completing right now, so its lifetime ends here
                       // (disconnecting the currently-executing connection is
                       // legal -- the slot runs to completion). From here on,
                       // the only loadingFinished connections on this LogData
                       // are the long-lived ones bindMainViewDataSignals
                       // installs below.
                       disconnect( pendingMainDataConn_ );
                       if ( status != LoadingStatus::Successful ) {
                           LOG_WARNING << "FolderCrawlerWidget: open of "
                                       << pendingMainFilePath_ << " finished with status "
                                       << static_cast<int>( status ) << "; keeping the "
                                          "previously displayed file";

                           const auto retryLatestRequest
                               = mainViewOpenRequestRevision_ != pendingLoadStartRevision_;
                           const auto retryRevision = mainViewOpenRequestRevision_;
                           const auto retryPath = pendingMainFilePath_;
                           const auto retryJump = pendingJump_;

                           // Defer destruction past LogData::indexingFinished's
                           // signal stack. If a newer same-file click arrived
                           // after this load became terminal, start one fresh
                           // load for its latest jump. Any still-newer request
                           // advances the revision and suppresses this retry.
                           auto abandonedData = std::move( pendingMainData_ );
                           // The indexing worker has completed, but another
                           // owner's watcher could still queue follow-up work.
                           // Close that admission before hiding ownership inside
                           // the deferred-release closure.
                           abandonedData->retire();
                           pendingMainFilePath_.clear();
                           QTimer::singleShot(
                               0, this,
                               [ this, abandonedData = std::move( abandonedData ),
                                 retryLatestRequest, retryRevision, retryPath,
                                 retryJump ]() mutable {
                                   abandonedData.reset();
                                   if ( retryLatestRequest && pendingMainData_ == nullptr
                                        && mainViewOpenRequestRevision_ == retryRevision ) {
                                       openFileInMainView( retryPath, retryJump.line,
                                                           retryJump.lineCount, retryJump.column,
                                                           retryJump.length );
                                   }
                               } );
                           return;
                       }
                       currentMainData_ = pendingMainData_;
                       currentMainFilePath_ = pendingMainFilePath_;
                       lastMainViewLine_ = pendingJump_.line;
                       cacheMainViewData( currentMainFilePath_, currentMainData_ );

                       // Sync the display codec to the indexer-detected encoding
                       // BEFORE setDataSource renders, so a non-UTF-8 file decodes
                       // correctly at first paint and the info line reports the right
                       // encoding (parity with CrawlerWidget::updateEncoding, which
                       // single-file calls from its own loadingFinished). Idempotent
                       // for UTF-8 (detected == default codec -> no reload).
                       applyDetectedEncoding();
                       // Any override the user picked while this load was in flight
                       // belonged to the previously displayed file: drop it so the
                       // encoding menu does not check a codec the new file does not
                       // actually use.
                       encodingMibOverride_.reset();

                       mainView_->setDataSource( currentMainData_.get() );
                       // Re-point the follow/refresh data-flow at the freshly indexed
                       // file (its LogData keeps watching + re-indexing on growth).
                       bindMainViewDataSignals();
                       // Re-apply the current search pattern so the freshly-indexed
                       // file highlights its matches at first paint. Runs on the main
                       // thread (loadingFinished is a queued signal), so threading is
                       // correct.
                       mainView_->setSearchPattern( currentSearchPattern_ );
                       selectInMainView( pendingJump_.line, pendingJump_.lineCount,
                                         pendingJump_.column, pendingJump_.length );
                       // getNbLine() is only valid now that indexing finished: the
                       // overview repoint MUST happen here, not at attachFile time.
                       refreshFileOverview( pendingMainFilePath_ );
                       Q_EMIT mainViewFileChanged();

                       pendingMainData_.reset();
                       pendingMainFilePath_.clear();
                   } );

    // The opened file's path/size/date surface in MainWindow's info line; keep
    // the toolbar status focused on search state (no path leak here).
    pendingMainData_->attachFile( filePath );
}

void FolderCrawlerWidget::refreshFileOverview( const QString& filePath )
{
    ++overviewRebuildCountForTest_;
    // No-op until a real file is loaded and the overview is user-visible. Uses
    // the active pane's matches (the overview belongs to whatever results the
    // user is browsing).
    auto* results = activeResults();
    if ( !overview_.isVisible() || currentMainData_ == nullptr || results == nullptr ) {
        return;
    }
    const auto matchLines = results->matchLinesForFile( filePath );
    overview_.setMatchLines( matchLines );
    // Marks for the same file from the shared per-file store, so the minimap
    // shows mark ticks exactly like single-file (Overview::getMarkLines).
    // Single-file precedence: a line that is BOTH a match and a mark is drawn
    // as a match (Overview classifies by lineType, Match first), so marked
    // lines that are also matches are excluded from the mark list.
    std::vector<LineNumber> marks;
    const auto marksIt = folderMarks_.constFind( filePath );
    if ( marksIt != folderMarks_.cend() ) {
        std::set<uint64_t> matchSet;
        for ( const auto& matchLine : matchLines ) {
            matchSet.insert( matchLine.get() );
        }
        marks.reserve( marksIt->size() );
        for ( const auto l : marksIt.value() ) {
            if ( matchSet.count( l ) == 0 ) {
                marks.emplace_back( LineNumber( static_cast<LineNumber::UnderlyingType>( l ) ) );
            }
        }
    }
    overview_.setMarkLines( marks );
    overview_.updateData( currentMainData_->getNbLine() );
    mainView_->refreshOverview();
}

void FolderCrawlerWidget::cacheMainViewData( const QString& filePath, std::shared_ptr<LogData> logData )
{
    if ( resourcesRetiring_ ) return;
    if ( filePath.isEmpty() ) {
        return;
    }
    // Insert at the front (most-recently-used). If the file was already cached,
    // drop its prior order entry first so we do not leak stale list nodes.
    const auto existing = mainViewCache_.find( filePath );
    if ( existing != mainViewCache_.end() ) {
        mainViewCacheOrder_.erase( existing.value().second );
    }
    mainViewCacheOrder_.push_front( filePath );
    mainViewCache_[ filePath ] = { std::move( logData ), mainViewCacheOrder_.begin() };

    // Evict least-recently-used entries (back of the order list) to bound memory.
    while ( mainViewCache_.size() > static_cast<qsizetype>( MainViewCacheLimit ) ) {
        const auto lru = mainViewCacheOrder_.back();
        // The evicted file's LogData (carrying its codec override) is
        // destroyed: drop the results-side override with it, so a later
        // re-open (fresh index, detected codec) cannot leave the two views
        // decoding the same file with different encodings.
        for ( auto& pane : panes_ ) {
            if ( pane != nullptr && pane->results != nullptr ) {
                pane->results->clearEncodingOverrideForFile( lru );
            }
        }
        mainViewCache_.remove( lru );
        mainViewCacheOrder_.pop_back();
    }
}
