/*
 * Copyright (C) 2009, 2010, 2011, 2013, 2014, 2015 Nicolas Bonnefon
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

#ifndef CRAWLERWIDGET_H
#define CRAWLERWIDGET_H

#include <cstddef>
#include <cstdint>
#include <optional>

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QPointer>
#include <QSpinBox>
#include <QSplitter>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include "colorlabelscontroller.h"
#include "filteredview.h"
#include "viewsignalwiring.h"
#include "iconloader.h"
#include "linetypes.h"
#include "loadingstatus.h"
#include "logfiltereddata.h"
#include "logmainview.h"
#include "overview.h"
#include "predefinedfilterscombobox.h"
#include "searchablelogdata.h"
#include "searchtoolbar.h"
#include "signalmux.h"
#include "abstractcrawlerwidget.h"

class InfoLine;
class QuickFindPattern;
class SavedSearches;
class QStandardItemModel;
class QCompleter;
class OverviewWidget;

// Implements the central widget of the application.
// It includes both windows, the search line, the info
// lines and various buttons.
class CrawlerWidget : public QSplitter,
                      public QuickFindMuxSelectorInterface,
                      public AbstractCrawlerWidget,
                      public MuxableDocumentInterface {
    Q_OBJECT

  public:
    enum class InitialFocusPolicy : std::uint8_t { FocusMainView, Preserve };
    CrawlerWidget( QWidget* parent = nullptr,
                   InitialFocusPolicy initialFocus = InitialFocusPolicy::FocusMainView );
    ~CrawlerWidget() override;
    std::vector<QFuture<void>> retireResources() override;

    // Private query publication. GUI staging owns unpublished pane resources;
    // the low-level capture/lock pair below only replaces the current pane.
    // Preparation must not change focus or emit early presentation signals.
    struct FilterUpdateCapture;
    struct PreparedFilterUpdate;
    struct FilterUpdatePreparation {
        SearchPreparation::Status status = SearchPreparation::Status::InvalidInput;
        std::shared_ptr<PreparedFilterUpdate> update;
    };
    class FilterUpdateStaging;
    class FilterUpdatePublication {
      public:
        ~FilterUpdatePublication();
        bool install();
        QString paneId() const;
        void release();
        void notify();
      private:
        friend class CrawlerWidget;
        friend class FilterUpdateStaging;
        struct State;
        explicit FilterUpdatePublication( std::unique_ptr<State> state );
        std::unique_ptr<State> state_;
    };
    // GUI-owned resources never enter the worker capture or prepared payload.
    // Keep this staging handle on the owner thread through acquisition.
    class FilterUpdateStaging {
      public:
        ~FilterUpdateStaging();
        FilterUpdateStaging( const FilterUpdateStaging& ) = delete;
        FilterUpdateStaging& operator=( const FilterUpdateStaging& ) = delete;
        std::shared_ptr<const FilterUpdateCapture> capture() const;
        SearchToolbar::FilterSpec effectiveFilter() const;
        std::unique_ptr<FilterUpdatePublication> lock(
            const std::shared_ptr<PreparedFilterUpdate>& prepared );
      private:
        friend class CrawlerWidget;
        friend class FilterUpdatePublication;
        struct State;
        explicit FilterUpdateStaging( std::shared_ptr<State> state );
        std::shared_ptr<State> state_;
    };
    std::unique_ptr<FilterUpdateStaging> stageFilterUpdate(
        const SearchToolbar::FilterSpec& candidate );
    std::shared_ptr<const FilterUpdateCapture> captureFilterUpdate(
        const SearchToolbar::FilterSpec& candidate ) const;
    static FilterUpdatePreparation prepareFilterUpdate(
        const std::shared_ptr<const FilterUpdateCapture>& captured, AtomicFlag& cancelled );
    std::unique_ptr<FilterUpdatePublication> lockFilterUpdate(
        const std::shared_ptr<PreparedFilterUpdate>& prepared );

    std::vector<klogg::ReviewMarksOwner*> reviewMarksOwners() override;
    ReviewControls reviewControls() override
    {
        return { searchToolbar_, &colorLabelsController_ };
    }

    // Get the line number of the first line displayed.
    LineNumber getTopLine() const;
    // Get the selected text as a string (from the main window)
    QString getSelectedText() const override;
    // True for a selection usable as one search operand.
    bool canUseSelectionAsSearchOperand() const override;

    // Display the QFB at the bottom, remembering where the focus was
    void displayQuickFindBar( QuickFindMux::QFDirection direction );

    // Instructs the widget to select all the text in the window the user
    // is interacting with
    void selectAll() override;
    bool canSelectAllMatches( bool quickFind = false ) const override;
    bool selectAllMatches( bool quickFind = false, bool copy = false ) override;
    bool deferCopyUntilMatchSelection() override;

    std::optional<int> encodingMib() const override;

    // Get the text description of the encoding effectively used,
    // suitable to display to the user.
    QString encodingText() const;

    // Returns whether follow is enabled in this crawler
    void setFollowAllowedWithoutFileWatch( bool allowed ) override;
    bool isFollowEnabled() const override;

    // Returns whether the initial file load has completed
    bool isFirstLoadDone() const;

    bool isTextWrapEnabled() const override;

    qint64 searchPendingLines() const { return searchPendingLines_; }

    void registerShortcuts() override;
    void setPresentationActive( bool active ) override;

  public Q_SLOTS:
    // Stop the asynchoronous loading of the file if one is in progress
    // The file is identified by the view attached to it.
    void stopLoading();
    // Reload the displayed file
    void reload();
    // Set the encoding
    void setEncoding( std::optional<int> mib ) override;

    void focusSearchEdit() override;
    void goToLine() override;
    void jumpToTop() override;

    // Instructs the widget to reconfigure itself because Config() has changed.
    void applyConfiguration() override;

  public:
    template <class T>
    struct access_by;

  protected:
    const AbstractLogView* reviewPane( Pane pane ) const override;
    std::vector<PaneReference> reviewPanes() const override;

    // Implementation of the ViewInterface functions
    void doSetData( std::shared_ptr<SearchableLogData> logData,
                    std::shared_ptr<LogFilteredData> filteredData ) override;
    void doSetQuickFindPattern( std::shared_ptr<QuickFindPattern> qfp ) override;
    void doSetSavedSearches( SavedSearches* savedSearches ) override;
    void doSetViewContext( const QString& viewContext ) override;
    std::shared_ptr<const ViewContextInterface> doGetViewContext( void ) const override;

    // Implementation of the mux selector interface
    // (for dispatching QuickFind to the right widget)
    SearchableWidgetInterface* doGetActiveSearchable() const override;
    std::vector<QObject*> doGetAllSearchables() const override;

    // Implementation of the MuxableDocumentInterface
    void doSendAllStateSignals() override;

    void changeEvent( QEvent* event ) override;
    bool eventFilter( QObject* watched, QEvent* event ) override;

  Q_SIGNALS:
    // Sent to signal the client load has progressed,
    // passing the completion percentage.
    void loadingProgressed( int progress );
    // Sent to the client when the loading has finished
    // whether successful or not.
    void loadingFinished( LoadingStatus status );
    // Sent when follow mode is enabled/disabled. A signal overriding the
    // AbstractCrawlerWidget virtual (the textWrapSet pattern below): MainWindow
    // dispatches through the virtual, the emission fans out to both views.
    void followSet( bool checked ) override;
    // Sent when text wrap mode is enabled/disabled
    void textWrapSet( bool checked ) override;
    // Sent up to the MainWindow to enable/disable the follow mode
    void followModeChanged( bool follow );
    // Sent up when the current line number is updated
    void newSelection( LineNumber startLine, LinesCount nLines, LineColumn startCol,
                       LineLength nSymbols );

    void sendToScratchpad( QString );
    void replaceDataInScratchpad( QString );

    void searchPendingLinesChanged();

    // "auto-refresh" check has been changed
    void searchRefreshChanged( bool isRefreshing );
    // "ignore case" check has been changed
    void matchCaseChanged( bool matchCase );

    // Sent when the data status (whether new not seen data are
    // available) has changed
    void dataStatusChanged( DataStatus status );

    // Sent up when the current filtered view has been changed
    void filteredViewChanged();

  private Q_SLOTS:
    // Instructs the widget to start a search using the current search line.
    void startNewSearch();
    // Stop the currently ongoing search (if one exists)
    void stopSearch() override;
    void loadIcons();
    // QuickFind is being entered, save the focus for incremental qf.
    void enteringQuickFind() override;
    // QuickFind is being closed.
    void exitingQuickFind() override;
    void updateSearchStatus( LogFilteredData* source, LinesCount nbMatches, int progress,
                             LineNumber initialPosition, quint64 generation );
    void updateFilteredResults( LogFilteredData* source, LinesCount nbMatches,
                                LineNumber initialPosition, bool terminal,
                                quint64 generation );
    // Called when a new line has been selected in the filtered view,
    // to instruct the main view to jump to the matching line.
    void jumpToMatchingLine( LineNumber filteredLineNb, LinesCount nLines, LineColumn startCol,
                             LineLength nSymbols );
    // Called when the main view is on a new line number
    void updateLineNumberHandler( LineNumber line, LinesCount nLines, LineColumn startCol,
                                  LineLength nSymbols );
    // Mark a line that has been clicked on the main (top) view.
    void markLinesFromMain( const klogg::vector<LineNumber>& lines );
    // Remove marks for lines selected in the main (top) view.
    void deleteMarkLinesFromMain( const klogg::vector<LineNumber>& lines );
    // Mark a line that has been clicked on the filtered (bottom) view.
    void markLinesFromFiltered( const klogg::vector<LineNumber>& lines );
    // Remove marks for lines selected in the filtered (bottom) view.
    void deleteMarkLinesFromFiltered( const klogg::vector<LineNumber>& lines );

    void loadingFinishedHandler( LoadingStatus status );
    // Manages the info lines to inform the user the file has changed.
    void fileChangedHandler( MonitoredFileStatus );

    void searchForward();
    void searchBackward();

    // Called when the checkbox for search auto-refresh is changed
    void searchRefreshChangedHandler( bool isRefreshing );

    // Called when the user change the visibility combobox
    void changeFilteredViewVisibility( int index );

    void clearSearchHistory();
    void editSearchHistory();

    void setSearchPatternFromPredefinedFilters( const QList<PredefinedFilter>& filters );

    // Called when there was activity in the views
    void activityDetected();

    void setSearchStart( LineNumber startLine );
    void setSearchLimits( LineNumber startLine, LineNumber endLine );
    void clearSearchLimits();

    void changeFilteredView(int tabIndex);
    void closeFilteredView(int tabIndex);
    void filteredViewDestroyed(FilteredView* view);
    
    // Context lines handlers
    void contextLinesModeChanged(int index);
    void contextLinesValueChanged(int value);
    void applyContextLines();

    void fireThrottledSearchUpdate();
    void syncFollowModeFromView( bool enabled );

  private:
    // State machine holding the state of the search, used to allow/disallow
    // auto-refresh and inform the user via the info line.
    class SearchState {
      public:
        enum State {
            NoSearch,
            Static,
            Autorefreshing,
            FileTruncated,
            TruncatedAutorefreshing,
        };

        SearchState()
        {
            state_ = NoSearch;
            autoRefreshRequested_ = false;
        }

        // Reset the state (no search active)
        void resetState();
        // The user changed auto-refresh request
        void setAutorefresh( bool refresh );
        // The file has been truncated (stops auto-refresh)
        void truncateFile();
        // The expression has been changed (stops auto-refresh)
        void changeExpression();
        // The search has been stopped (stops auto-refresh)
        void stopSearch();
        // The search has been started (enable auto-refresh)
        void startSearch();

        // Get the state in order to display the proper message
        State getState() const
        {
            return state_;
        }
        // Is auto-refresh allowed
        bool isAutorefreshAllowed() const
        {
            return ( state_ == Autorefreshing || state_ == TruncatedAutorefreshing );
        }
        bool isFileTruncated() const
        {
            return ( state_ == FileTruncated || state_ == TruncatedAutorefreshing );
        }

      private:
        State state_;
        bool autoRefreshRequested_;
    };

    // Private functions
    std::shared_ptr<FilterUpdateCapture> captureFilterUpdateState(
        const SearchToolbar::FilterSpec& candidate ) const;
    bool isFilterUpdateCurrent( const PreparedFilterUpdate& prepared ) const;
    QFont configuredViewFont() const;
    void configureFilteredView( FilteredView* view ) const;
    void setAppliedSearchPattern( const RegularExpressionPattern& pattern, bool updateHiddenViews = false );
    void setup();
    void setShortcuts();
    void replaceCurrentSearch( const QString& searchText );
    void updateSearchCombo();
    AbstractLogView* activeView() const;
    void invalidateMatchSelections();
    void printSearchInfoMessage( LinesCount nbMatches = 0_lcount );
    void changeDataStatus( DataStatus status );
    void updateEncoding();
    void changeTopViewSize( int32_t delta );
    void updatePredefinedFiltersWidget();
    void applyEmptyFilterBehavior();

    void resetStateOnSearchPatternChanges();

    void connectAllFilteredViewSlots( FilteredView* view);
    void connectModelPublication( LogFilteredData* source );
    bool acceptsSearchPublication( const LogFilteredData* source, quint64 generation ) const;
    void queuePresentationRefresh( bool searchCatchUp );
    void deliverPresentationCatchUp();
    bool refreshAuthoritativePresentation();
    void startPendingSearchCatchUp();
    void updateContextLinesModel();
    void retireSearchStatusPresentation();

    void saveSplitterSizes() const;

    // Palette for error notification (yellow background)
    static const QPalette ErrorPalette;

    IconLoader iconLoader_;

    SavedSearches* savedSearches_ = nullptr;

    std::shared_ptr<SearchableLogData> logData_;
    std::shared_ptr<LogFilteredData> logFilteredData_;

    // Matches overview
    Overview overview_;

    std::shared_ptr<QuickFindPattern> quickFindPattern_;

    LogMainView* logMainView_ = nullptr;
    FilteredView* filteredView_ = nullptr;
    std::unordered_map<FilteredView*, std::shared_ptr<LogFilteredData>> filteredViewsData_;
    QTabWidget* tabbedFilteredView_ = nullptr;

    OverviewWidget* overviewWidget_;

    // Shared search toolbar: owns the search-input QComboBox, option toggle
    // buttons (match case / regex / inverse / boolean / auto-refresh), the
    // clear / search / keep-results / stop buttons, predefined-filters combo,
    // favorite button, and the RegularExpressionPattern construction.
    SearchToolbar* searchToolbar_ = nullptr;

    QComboBox* visibilityBox_;
    QStandardItemModel* visibilityModel_;

    InfoLine* searchInfoLine_;

    // Context lines controls
    QSpinBox* contextLinesSpinBox_;
    QComboBox* contextLinesComboBox_;
    
    // Context lines mode: 0 = none, 1 = before (-B), 2 = after (-A), 3 = both (-C)
    int contextLinesMode_ = 0;

    std::map<QString, QShortcut*> shortcuts_;

    // Default palette to be remembered
    QPalette searchInfoLineDefaultPalette_;

    // Origin of the current Quick Find interaction; cleared on exit or when
    // its results pane stops being active. Never a general command-routing cache.
    QPointer<QWidget> qfSavedFocus_;

    // Search state (for auto-refresh and truncation)
    SearchState searchState_;

    // the current dataStatus (whether we have new, not seen, data)
    DataStatus dataStatus_ = DataStatus::OLD_DATA;

    // Last main line number received
    LineNumber currentLineNumber_;

    // Current number of presented matches and the last accepted publication count.
    LinesCount nbMatches_;
    LinesCount lastPublishedMatchCount_;

    LineNumber searchStartLine_;
    LineNumber searchEndLine_;

    // Until we have received confirmation loading is finished, we
    // should consider we are loading something.
    bool loadingInProgress_ = true;
    bool firstLoadDone_ = false;
    bool followAllowedWithoutFileWatch_ = false;

    klogg::vector<LineNumber> savedMarkedLines_;

    // Current encoding setting;
    std::optional<int> encodingMib_;
    QString encodingText_;

    // Per-tab color labels: context-menu signals + digit shortcuts -> quick
    // highlighters in every view. Shared with FolderCrawlerWidget so both tab
    // kinds get identical color-label behavior by composition.
    ColorLabelsController colorLabelsController_;

    // Shared view-signal wiring (scratchpad / search composition / splitter /
    // font zoom / exitView / hover) -- unique_ptr because
    // it needs searchToolbar_, created in setup(). Shared with
    // FolderCrawlerWidget so both tab kinds get identical wiring.
    std::unique_ptr<ViewSignalWiring> viewSignalWiring_;

    qint64 searchPendingLines_ = 0;

    // Throttle timer for search update coalescing during live streaming.
    // Prevents the main thread from blocking repeatedly on operationsMutex_
    // inside LogFilteredDataWorker::updateSearch().
    QTimer searchUpdateThrottleTimer_;
    bool searchUpdatePending_ = false;
    LineNumber pendingSearchEndLine_;
    bool searchEndTracksEof_ = true;
    bool syncingFollowMode_ = false;

    const InitialFocusPolicy initialFocusPolicy_;
    bool resourcesRetiring_ = false;
    bool presentationActive_ = true;
    bool presentationDirty_ = false;
    bool presentationCatchUpQueued_ = false;
    bool presentationSearchCatchUpPending_ = false;
    bool presentationFocusPending_ = false;
    bool presentationSelectionRestorePending_ = false;
    bool presentationSearchPatternPending_ = false;
    RegularExpressionPattern currentSearchPattern_;
    int overviewUpdateCountForTest_ = 0;
    int bulletRefreshCountForTest_ = 0;
    int presentationRefreshCountForTest_ = 0;
    int searchCatchUpCountForTest_ = 0;
};

#endif
