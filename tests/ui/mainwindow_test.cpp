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

#include <catch2/catch.hpp>

#include <cstdio>
#include <ctime>
#include <utility>

#include <QAction>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QPointer>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileDialog>

#include <QClipboard>
#include <QLineEdit>
#include <QMap>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QProgressDialog>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTabBar>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimerEvent>
#include <QToolButton>
#include <QUuid>
#include <QVariant>

#include <QToolBar>

#include "test_utils.h"

#include "adblogcatsource.h"
#include "crawlerwidget.h"
#include "favoritefiles.h"
#include "filterfavoritesmodel.h"
#include "foldercrawlerwidget.h"
#include "folderfilteredview.h"
#include "livelogcontroller.h"
#include "livelogsession.h"
#include "livesourcetransport.h"
#include "livestreamfilesink.h"
#include "log.h"
#include "logdata.h"
#include "logfiltereddata.h"
#include "logmainview.h"
#include "searchtoolbar.h"
#include "mainwindow.h"
#include "persistentinfo.h"
#include "pathline.h"
#include "predefinedfilters.h"
#include "predefinedfilterscombobox.h"
#include "session.h"
#include "sessioninfo.h"
#include "tabgroup.h"
#include "uimessage.h"

struct LogDataManagedTimerTestAccess {
    static bool pending( const LogData& data )
    {
        return data.managedLoadingFinishedQueued_ && data.managedLoadingFinishedTimer_.isActive();
    }

    static void deliver( LogData& data )
    {
        REQUIRE( pending( data ) );
        const auto timerId = data.managedLoadingFinishedTimer_.timerId();
        REQUIRE( timerId >= 0 );
        QTimerEvent event{ timerId };
        QCoreApplication::sendEvent( &data.managedLoadingFinishedTimer_, &event );
        REQUIRE_FALSE( data.managedLoadingFinishedTimer_.isActive() );
        REQUIRE_FALSE( data.managedLoadingFinishedQueued_ );
    }
};

namespace klogg {
struct LiveStreamFileSinkTestAccess {
    static void failOutputForClose( LiveStreamFileSink& sink, CaptureOutputError error )
    {
        sink.closeFlushErrorForTesting_ = error;
    }

    static void recoverOutputForClose( LiveStreamFileSink& sink )
    {
        sink.closeFlushErrorForTesting_.reset();
        sink.lastOutputError_.reset();
    }

    static void degradeStrippedOutputBinding( LiveStreamFileSink& sink, CaptureOutputError error )
    {
        sink.stripMirror_.close();
        sink.lastOutputError_ = error;
    }
};
} // namespace klogg

namespace klogg::livelog {

// Keep the production-owned runtime and MainWindow callback intact. Substitute
// time before any retry is registered, so no real retry timer can race the UI
// assertions or tab switch. All scheduled callbacks remain owned by this scope.
struct LiveLogControllerTimeTestAccess {
    class ManualClock final : public LiveLogClock {
    public:
        livecapture::Timestamp now() const noexcept override { return value; }
        livecapture::Timestamp value{ 0 };
    } clock;

    class ManualScheduler final : public LiveLogScheduler {
    public:
        Token schedule( livecapture::Timestamp deadline, std::function<void()> callback ) override
        {
            REQUIRE_FALSE( callback_ );
            deadline_ = deadline;
            callback_ = std::move( callback );
            return ++token_;
        }

        void cancel( Token token ) override
        {
            CHECK( token == token_ );
            callback_ = {};
        }

        void fire( ManualClock& manualClock )
        {
            REQUIRE( callback_ );
            manualClock.value = deadline_;
            auto callback = std::move( callback_ );
            callback_ = {};
            callback();
        }

        bool pending() const { return static_cast<bool>( callback_ ); }
        livecapture::Timestamp deadline() const { return deadline_; }

    private:
        Token token_{ 0 };
        livecapture::Timestamp deadline_{ 0 };
        std::function<void()> callback_;
    } scheduler;

    explicit LiveLogControllerTimeTestAccess( LiveLogController& controller )
        : controller_{ controller }
        , previousClock_{ controller.clock_ }
        , previousScheduler_{ controller.scheduler_ }
    {
        REQUIRE_FALSE( controller.retryToken_.has_value() );
        clock.value = previousClock_->now();
        controller_.clock_ = &clock;
        controller_.scheduler_ = &scheduler;
    }

    ~LiveLogControllerTimeTestAccess()
    {
        // Cancel substituted scheduler tokens before either dependency expires.
        controller_.stopRequested( livecapture::StopDisposition::DiscardPending );
        CHECK_FALSE( scheduler.pending() );
        controller_.clock_ = previousClock_;
        controller_.scheduler_ = previousScheduler_;
    }

    LiveLogControllerTimeTestAccess( const LiveLogControllerTimeTestAccess& ) = delete;
    LiveLogControllerTimeTestAccess& operator=( const LiveLogControllerTimeTestAccess& ) = delete;

private:
    LiveLogController& controller_;
    LiveLogClock* previousClock_;
    LiveLogScheduler* previousScheduler_;
};

} // namespace klogg::livelog

struct MainWindowLiveSaveTestAccess {
    static void closeAllByUser( MainWindow& window )
    {
        window.closeAll( MainWindow::ActionInitiator::User );
    }

    static void closeByApp( MainWindow& window, QWidget* tab )
    {
        window.closeTab( window.mainTabWidget_.indexOf( tab ), MainWindow::ActionInitiator::App );
    }

    static bool batchActive( const MainWindow& window )
    {
        return window.tabCloseBatchInProgress_;
    }

    static bool transactionActive( const MainWindow& window )
    {
        return window.liveCloseTransaction_ != nullptr;
    }

    static bool appAttemptActive( const MainWindow& window )
    {
        return !window.activeAppTabCloseTarget_.isNull();
    }

    static bool shutdownActive( const MainWindow& window )
    {
        return window.shutdownInProgress_;
    }

    static bool windowClosePending( const MainWindow& window )
    {
        return window.deferredWindowClose_;
    }

    static auto pendingAppCloses( const MainWindow& window )
    {
        return window.pendingAppTabCloseTargets_.size();
    }

    static QString selectOutputPath( MainWindow& window,
                                     CrawlerWidget* crawler )
    {
        return window.selectLiveLogOutputPath( crawler );
    }

    static void start( MainWindow& window, CrawlerWidget* crawler,
                       const QString& outputPath, LiveLogSaveAnsiMode ansiMode )
    {
        window.startLiveLogExport( crawler, outputPath, ansiMode );
    }

    static std::optional<bool> startInvalidClose( MainWindow& window,
                                                CrawlerWidget* crawler = nullptr,
                                                bool appSingleRequest = false )
    {
        std::optional<bool> completion;
        const auto mode = appSingleRequest
                              ? klogg::livelog::LiveLogCloseTransaction::Mode::Preserve
                              : klogg::livelog::LiveLogCloseTransaction::Mode::Discard;
        window.startLiveCloseTransaction(
            crawler, mode, MainWindow::DiscardCommit::PerTab,
            [ &completion ]( bool proceed ) { completion = proceed; }, appSingleRequest );
        return completion;
    }
};

struct LivePresentationViewAccess;
template <>
struct AbstractLogView::access_by<LivePresentationViewAccess> {
    static void resetRefreshCounts( AbstractLogView* view )
    {
        view->updateDataCountForTest_ = 0;
        view->forceRefreshCountForTest_ = 0;
    }

    static int updateDataCount( const AbstractLogView* view )
    {
        return view->updateDataCountForTest_;
    }

    static int forceRefreshCount( const AbstractLogView* view )
    {
        return view->forceRefreshCountForTest_;
    }
};

struct LivePresentationCrawlerAccess;
template <>
struct CrawlerWidget::access_by<LivePresentationCrawlerAccess> {
    static LogData* data( CrawlerWidget* crawler )
    {
        return dynamic_cast<LogData*>( crawler->logData_.get() );
    }

    static LinesCount matches( CrawlerWidget* crawler )
    {
        return crawler->logFilteredData_->getNbMatches();
    }

    static LogFilteredData* filteredData( CrawlerWidget* crawler )
    {
        return crawler->logFilteredData_.get();
    }

    static QString mainText( CrawlerWidget* crawler )
    {
        crawler->logMainView_->selectAll();
        return crawler->logMainView_->getSelectedText();
    }

    static bool presentationActive( const CrawlerWidget* crawler )
    {
        return crawler->presentationActive_;
    }

    static void resetPresentationCounts( CrawlerWidget* crawler )
    {
        crawler->overviewUpdateCountForTest_ = 0;
        crawler->bulletRefreshCountForTest_ = 0;
        crawler->presentationRefreshCountForTest_ = 0;
        crawler->searchCatchUpCountForTest_ = 0;
        AbstractLogView::access_by<LivePresentationViewAccess>::resetRefreshCounts(
            crawler->logMainView_ );
        AbstractLogView::access_by<LivePresentationViewAccess>::resetRefreshCounts(
            crawler->filteredView_ );
    }

    static void queuePresentationRefresh( CrawlerWidget* crawler, bool searchCatchUp )
    {
        crawler->queuePresentationRefresh( searchCatchUp );
    }

    static bool presentationCatchUpPending( const CrawlerWidget* crawler )
    {
        return crawler->presentationCatchUpQueued_;
    }

    static void flushPresentationCatchUp( CrawlerWidget* crawler )
    {
        if ( crawler->presentationCatchUpQueued_ ) {
            crawler->deliverPresentationCatchUp();
        }
    }

    static int presentationRefreshCount( const CrawlerWidget* crawler )
    {
        return crawler->presentationRefreshCountForTest_;
    }

    static int searchCatchUpCount( const CrawlerWidget* crawler )
    {
        return crawler->searchCatchUpCountForTest_;
    }

    static int viewRefreshCount( const CrawlerWidget* crawler )
    {
        using Access = AbstractLogView::access_by<LivePresentationViewAccess>;
        return Access::updateDataCount( crawler->logMainView_ )
             + Access::forceRefreshCount( crawler->logMainView_ )
             + Access::updateDataCount( crawler->filteredView_ )
             + Access::forceRefreshCount( crawler->filteredView_ );
    }

    static void startAutoRefreshSearch( CrawlerWidget* crawler, const QString& pattern )
    {
        crawler->searchToolbar_->setAutoRefresh( true );
        crawler->searchToolbar_->searchLineEdit()->setEditText( pattern );
        crawler->searchToolbar_->searchButton()->click();
    }

    static bool searchFinished( CrawlerWidget* crawler )
    {
        return crawler->searchToolbar_->stopButton()->isHidden();
    }

    static bool searchDispatchPending( CrawlerWidget* crawler )
    {
        return crawler->searchUpdateThrottleTimer_.isActive()
               && crawler->searchUpdatePending_;
    }

    static void deliverSearchDispatch( CrawlerWidget* crawler )
    {
        REQUIRE( searchDispatchPending( crawler ) );
        const auto timerId = crawler->searchUpdateThrottleTimer_.timerId();
        REQUIRE( timerId >= 0 );
        QTimerEvent event{ timerId };
        QCoreApplication::sendEvent( &crawler->searchUpdateThrottleTimer_, &event );
    }
};

namespace {
QString makeTestDir( const QString& prefix )
{
    const auto dirPath = QDir::cleanPath(
        QDir::currentPath() + QDir::separator() + QLatin1String( "test_tmp" ) + QDir::separator()
        + prefix + QLatin1Char( '_' ) + QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    QDir{}.mkpath( dirPath );
    return dirPath;
}

void clearPersistedTabGroups()
{
    auto& settings = PersistentInfo::getSettings( app_settings{} );
    settings.remove( "tabGroups" );
    settings.sync();
    TabGroupManager::getSynced();
}

struct TabGroupCleanupGuard {
    TabGroupCleanupGuard()
    {
        clearPersistedTabGroups();
    }

    ~TabGroupCleanupGuard()
    {
        clearPersistedTabGroups();
    }
};

// RAII save/restore of the file-watch flags gating followAction's enabled
// state. MainWindow reads anyFileWatchEnabled() when the action is created
// (and on every tab switch via disableFileSpecificActions), so the guard must
// be installed before the window under test is constructed. Uses the
// in-memory Configuration singleton so nothing leaks to disk or sibling tests.
struct FileWatchConfigGuard {
    FileWatchConfigGuard()
        : config_( Configuration::get() )
        , previousNative_( config_.nativeFileWatchEnabled() )
        , previousPolling_( config_.pollingEnabled() )
    {
        // Force polling (not native): anyFileWatchEnabled() is native||polling,
        // and polling is the watcher the test harness itself keeps enabled on
        // every platform for determinism (qtests_main disables the flaky
        // native efsw watcher on Windows -- re-arming it here would put these
        // scenarios into exactly the configuration the harness avoids).
        config_.setPollingEnabled( true );
    }

    ~FileWatchConfigGuard()
    {
        config_.setNativeFileWatchEnabled( previousNative_ );
        config_.setPollingEnabled( previousPolling_ );
    }

    FileWatchConfigGuard( const FileWatchConfigGuard& ) = delete;
    FileWatchConfigGuard& operator=( const FileWatchConfigGuard& ) = delete;

private:
    Configuration& config_;
    bool previousNative_;
    bool previousPolling_;
};

struct SessionInfoWindowSnapshot {
    QString id;
    QByteArray geometry;
    int currentFileIndex = -1;
    std::vector<SessionInfo::OpenFile> openFiles;
};

class SessionInfoRestoreGuard {
public:
    explicit SessionInfoRestoreGuard( SessionInfo& sessionInfo )
        : sessionInfo_{ sessionInfo }
    {
        for ( const auto& windowId : sessionInfo_.windows() ) {
            snapshots_.push_back( { windowId, sessionInfo_.geometry( windowId ),
                                    sessionInfo_.currentFileIndex( windowId ),
                                    sessionInfo_.openFiles( windowId ) } );
        }
    }

    ~SessionInfoRestoreGuard()
    {
        QStringList originalWindowIds;
        for ( const auto& snapshot : snapshots_ ) {
            originalWindowIds.push_back( snapshot.id );
            sessionInfo_.add( snapshot.id );
            sessionInfo_.setGeometry( snapshot.id, snapshot.geometry );
            sessionInfo_.setCurrentFileIndex( snapshot.id, snapshot.currentFileIndex );
            sessionInfo_.setOpenFiles( snapshot.id, snapshot.openFiles );
        }

        for ( const auto& windowId : sessionInfo_.windows() ) {
            if ( !originalWindowIds.contains( windowId ) ) {
                sessionInfo_.remove( windowId );
            }
        }

        if ( snapshots_.empty() ) {
            for ( const auto& windowId : sessionInfo_.windows() ) {
                sessionInfo_.setGeometry( windowId, {} );
                sessionInfo_.setCurrentFileIndex( windowId, -1 );
                sessionInfo_.setOpenFiles( windowId, {} );
            }
        }

        sessionInfo_.save();
    }

private:
    SessionInfo& sessionInfo_;
    std::vector<SessionInfoWindowSnapshot> snapshots_;
};

// Same direct transport/factory pattern as livelog_restore_arming_test.cpp: no
// device service, native backend, network, or process is activated by this fixture.
class MenuLiveSourceTransport final : public LiveSourceTransport {
public:
    void start( Generation generation ) override { startedGeneration = generation; }
    void stop( Generation generation ) override
    {
        requestStop( generation, klogg::livecapture::StopDisposition::DiscardPending );
    }
    void requestStop( Generation generation,
                      klogg::livecapture::StopDisposition disposition ) override
    {
        stopRequests.emplace_back( generation, disposition );
        const auto acceptedTail = std::exchange( acceptedStopTail, {} );
        quint64 discardedBytes = 0u;
        if ( disposition == klogg::livecapture::StopDisposition::SettleAccepted ) {
            if ( !acceptedTail.isEmpty() ) {
                Q_EMIT bytesReceived( generation, acceptedTail );
            }
        }
        else {
            discardedBytes = static_cast<quint64>( acceptedTail.size() );
        }

        if ( deferStop ) {
            pendingStoppedGeneration = generation;
            pendingDiscardedBytes = discardedBytes;
            return;
        }
        publishStopCompletion( generation, discardedBytes );
    }
    void clearRemoteAsync( Generation, ClearRequestId ) override {}
    QString lastError() const override { return {}; }

    void publishConnected()
    {
        Q_EMIT stateChanged( startedGeneration, State::Connected );
    }
    void publishBytes( const QByteArray& bytes )
    {
        Q_EMIT bytesReceived( startedGeneration, bytes );
    }
    void publishStopped()
    {
        REQUIRE( pendingStoppedGeneration.has_value() );
        const auto generation = *pendingStoppedGeneration;
        pendingStoppedGeneration.reset();
        const auto discardedBytes = std::exchange( pendingDiscardedBytes, 0u );
        publishStopCompletion( generation, discardedBytes );
    }
    Generation startedGeneration{ 0 };
    bool deferStop = false;
    QByteArray acceptedStopTail;
    std::vector<std::pair<Generation, klogg::livecapture::StopDisposition>> stopRequests;
    std::optional<Generation> pendingStoppedGeneration;
    quint64 pendingDiscardedBytes = 0u;

private:
    void publishStopCompletion( Generation generation, quint64 discardedBytes )
    {
        QPointer<MenuLiveSourceTransport> guard{ this };
        Q_EMIT stateChanged( generation, State::Disconnected );
        if ( guard ) {
            Q_EMIT guard->stopped( generation, discardedBytes );
        }
    }
};

class MenuLiveSourceTransportFactory final : public LiveSourceTransportFactory {
public:
    std::unique_ptr<LiveSourceTransport> create( const LiveSourceTransportConfig& ) const override
    {
        auto transport = std::make_unique<MenuLiveSourceTransport>();
        created.push_back( transport.get() );
        return transport;
    }
    mutable std::vector<MenuLiveSourceTransport*> created;
};

class MenuActionChanges final : public QObject {
public:
    int added = 0;
    int removed = 0;

protected:
    bool eventFilter( QObject*, QEvent* event ) override
    {
        if ( event->type() == QEvent::ActionAdded ) {
            ++added;
        }
        else if ( event->type() == QEvent::ActionRemoved ) {
            ++removed;
        }
        return false;
    }
};

QToolButton* findGroupChipButton( QTabBar* tabBar, int tabIndex )
{
    if ( tabBar == nullptr || tabIndex < 0 || tabIndex >= tabBar->count() ) {
        return nullptr;
    }

    for ( const auto side : { QTabBar::LeftSide, QTabBar::RightSide } ) {
        if ( auto* chip = qobject_cast<QToolButton*>( tabBar->tabButton( tabIndex, side ) );
             chip != nullptr && !chip->text().isEmpty() ) {
            return chip;
        }
    }

    return nullptr;
}

class FilterFavoritesRestoreGuard {
public:
    explicit FilterFavoritesRestoreGuard(
        const PredefinedFiltersCollection::Collection& seededFilters )
        : model_( FilterFavoritesModel::instance() )
        , savedStoredFavorites_( PredefinedFiltersCollection::getSynced().getFilters() )
    {
        auto& settings = PersistentInfo::getSettings( app_settings{} );
        settings.sync();
        settings.beginGroup( QStringLiteral( "PredefinedFiltersCollection" ) );
        for ( const auto& key : settings.allKeys() ) {
            savedSettingsValues_.insert( key, settings.value( key ) );
        }
        settings.endGroup();

        PredefinedFiltersCollection::get().saveToStorage( seededFilters );
        model_.synchronizeFromStorage();
    }

    ~FilterFavoritesRestoreGuard()
    {
        auto& settings = PersistentInfo::getSettings( app_settings{} );
        settings.beginGroup( QStringLiteral( "PredefinedFiltersCollection" ) );
        settings.remove( QString{} );
        for ( auto item = savedSettingsValues_.cbegin(); item != savedSettingsValues_.cend();
              ++item ) {
            settings.setValue( item.key(), item.value() );
        }
        settings.endGroup();
        settings.sync();

        auto& collection = PredefinedFiltersCollection::getSynced();
        collection.setFilters( savedStoredFavorites_ );
        model_.synchronizeFromStorage();
    }

    FilterFavoritesRestoreGuard( const FilterFavoritesRestoreGuard& ) = delete;
    FilterFavoritesRestoreGuard& operator=( const FilterFavoritesRestoreGuard& ) = delete;

private:
    FilterFavoritesModel& model_;
    PredefinedFiltersCollection::Collection savedStoredFavorites_;
    QMap<QString, QVariant> savedSettingsValues_;
};

void replaceFavoriteFiles( const QStringList& paths )
{
    auto& favorites = FavoriteFiles::getSynced();
    for ( const auto& favorite : favorites.favorites() ) {
        favorites.remove( favorite.fullPath() );
    }
    for ( const auto& path : paths ) {
        favorites.add( path );
    }
    favorites.save();
}

class FavoriteFilesRestoreGuard {
public:
    explicit FavoriteFilesRestoreGuard( const QStringList& seededPaths )
    {
        for ( const auto& favorite : FavoriteFiles::getSynced().favorites() ) {
            savedPaths_.push_back( favorite.fullPath() );
        }
        replaceFavoriteFiles( seededPaths );
    }

    ~FavoriteFilesRestoreGuard()
    {
        replaceFavoriteFiles( savedPaths_ );
    }

    FavoriteFilesRestoreGuard( const FavoriteFilesRestoreGuard& ) = delete;
    FavoriteFilesRestoreGuard& operator=( const FavoriteFilesRestoreGuard& ) = delete;

private:
    QStringList savedPaths_;
};

QString visibleMenuText( QString text )
{
    const auto escapedAmpersand = QStringLiteral( "\x01" );
    text.replace( QStringLiteral( "&&" ), escapedAmpersand );
    text.remove( QLatin1Char( '&' ) );
    text.replace( escapedAmpersand, QStringLiteral( "&" ) );
    return text;
}

QMenu* findTopLevelMenu( MainWindow* mainWindow, const QString& visibleTitle )
{
    for ( auto* action : mainWindow->menuBar()->actions() ) {
        if ( auto* menu = action->menu();
             menu != nullptr && visibleMenuText( action->text() ) == visibleTitle ) {
            return menu;
        }
    }
    return nullptr;
}

PredefinedFiltersCollection::Collection comboFavoriteRows( const QComboBox* combo )
{
    PredefinedFiltersCollection::Collection favorites;
    if ( combo == nullptr || combo->model() == nullptr ) {
        return favorites;
    }

    for ( int row = 0; row < combo->model()->rowCount(); ++row ) {
        const auto index = combo->model()->index( row, 0 );
        favorites.push_back( { index.data( FilterFavoritesModel::NameRole ).toString(),
                               index.data( FilterFavoritesModel::PatternRole ).toString(),
                               index.data( FilterFavoritesModel::RegexRole ).toBool() } );
    }
    return favorites;
}

QStringList favoriteActionPaths( const QMenu* menu )
{
    QStringList paths;
    if ( menu == nullptr ) {
        return paths;
    }
    for ( auto* action : menu->actions() ) {
        if ( action->data().isValid() && !action->data().toString().isEmpty() ) {
            paths.push_back( action->data().toString() );
        }
    }
    return paths;
}
} // namespace

namespace {
void writeInventoryFixture( const QTemporaryDir& dir )
{
    QFile file( dir.filePath( QStringLiteral( "inventory.log" ) ) );
    REQUIRE( file.open( QIODevice::WriteOnly ) );
    REQUIRE( file.write( "line\n" ) == 5 );
}
} // namespace

TEST_CASE( "Window inventory identities belong to runtime objects not persisted window indices",
           "[ui][tab-inventory]" )
{
    auto session = std::make_shared<Session>();
    MainWindow first{ WindowSession{ session, "Inventory", 0 } };
    MainWindow second{ WindowSession{ session, "Inventory", 0 } };
    const auto initial = first.inventorySnapshot();
    REQUIRE_FALSE( initial.windowId.isEmpty() );
    REQUIRE( initial.windowId == first.runtimeWindowId() );
    REQUIRE( initial.windowId != second.runtimeWindowId() );
    REQUIRE( initial.currentTabId.isEmpty() );
    REQUIRE( initial.tabs.empty() );
    REQUIRE( initial.revision == 0 );
    REQUIRE( first.inventorySnapshot().windowId == initial.windowId );
    REQUIRE( first.inventorySnapshot().revision == initial.revision );
}

TEST_CASE( "Window inventory distinguishes duplicate folders and expires closed weak widgets",
           "[ui][tab-inventory]" )
{
    TabGroupCleanupGuard groups;
    QTemporaryDir dir;
    REQUIRE( dir.isValid() );
    writeInventoryFixture( dir );
    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "InventoryDuplicates", 0 } };
    const auto empty = window.inventorySnapshot();
    window.openFolderByPath( dir.path() );
    window.openFolderByPath( dir.path() );
    auto* const tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( tabs->count() == 2 );
    const auto opened = window.inventorySnapshot();
    REQUIRE( opened.tabs.size() == 2 );
    REQUIRE( opened.revision > empty.revision );
    REQUIRE( opened.tabs[ 0 ].tabId != opened.tabs[ 1 ].tabId );
    REQUIRE( opened.tabs[ 0 ].documentId == opened.tabs[ 1 ].documentId );
    REQUIRE( opened.currentTabId == opened.tabs[ 1 ].tabId );
    for ( int index = 0; index < tabs->count(); ++index ) {
        const auto& entry = opened.tabs[ static_cast<size_t>( index ) ];
        const auto* const document = dynamic_cast<AbstractCrawlerWidget*>( tabs->widget( index ) );
        REQUIRE( document != nullptr );
        REQUIRE( entry.widget == tabs->widget( index ) );
        REQUIRE( entry.tabId == document->runtimeTabId() );
        REQUIRE( entry.kind == DocumentKind::Folder );
        REQUIRE( entry.documentId == session->getDocumentId( document ) );
        REQUIRE( entry.displayName == session->getDisplayName( document ) );
        REQUIRE( entry.associatedPath == session->getAssociatedPath( document ) );
    }
    MainWindowLiveSaveTestAccess::closeByApp( window, opened.tabs[ 0 ].widget );
    const auto closed = window.inventorySnapshot();
    REQUIRE( closed.tabs.size() == 1 );
    REQUIRE( closed.tabs.front().tabId == opened.tabs[ 1 ].tabId );
    REQUIRE( closed.revision > opened.revision );
    QCoreApplication::sendPostedEvents( nullptr, QEvent::DeferredDelete );
    REQUIRE( opened.tabs[ 0 ].widget.isNull() );
    REQUIRE_FALSE( opened.tabs[ 1 ].widget.isNull() );
    window.openFolderByPath( dir.path() );
    const auto reopened = window.inventorySnapshot();
    REQUIRE( reopened.tabs.size() == 2 );
    REQUIRE( reopened.tabs.back().tabId != opened.tabs.front().tabId );
    REQUIRE( reopened.tabs.back().tabId != opened.tabs.back().tabId );
    REQUIRE( reopened.revision > closed.revision );
    REQUIRE( opened.tabs.size() == 2 );
}

TEST_CASE( "Window inventory tracks selection and immediate drag reorder ABA without reads",
           "[ui][tab-inventory]" )
{
    TabGroupCleanupGuard groups;
    QTemporaryDir dir;
    REQUIRE( dir.isValid() );
    writeInventoryFixture( dir );
    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "InventoryOrder", 0 } };
    window.openFolderByPath( dir.path() );
    window.openFolderByPath( dir.path() );
    window.openFolderByPath( dir.path() );
    auto* const tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    const auto before = window.inventorySnapshot();
    tabs->setCurrentIndex( 0 );
    tabs->setCurrentIndex( 2 );
    const auto selected = window.inventorySnapshot();
    REQUIRE( selected.currentTabId == before.currentTabId );
    REQUIRE( selected.revision >= before.revision + 2 );
    tabs->setCurrentIndex( 2 );
    REQUIRE( window.inventorySnapshot().revision == selected.revision );

    auto* const bar = qobject_cast<CrawlerTabBar*>( tabs->tabBar() );
    REQUIRE( bar != nullptr );
    Q_EMIT bar->tabDragStarted();
    bar->moveTab( 0, 1 );
    bar->moveTab( 1, 0 );
    const auto returned = window.inventorySnapshot();
    REQUIRE( returned.tabs == selected.tabs );
    REQUIRE( returned.currentTabId == selected.currentTabId );
    REQUIRE( returned.revision >= selected.revision + 2 );
    Q_EMIT bar->tabDragFinished();
    const auto settled = window.inventorySnapshot();
    bar->moveTab( 0, 2 );
    const auto moved = window.inventorySnapshot();
    REQUIRE( moved.tabs[ 2 ].tabId == settled.tabs[ 0 ].tabId );
    REQUIRE( moved.tabs[ 0 ].tabId == settled.tabs[ 1 ].tabId );
    REQUIRE( moved.revision > settled.revision );
}

TEST_CASE( "Window inventory includes collapsed tabs and deduplicates metadata updates",
           "[ui][tab-inventory]" )
{
    TabGroupCleanupGuard groups;
    QTemporaryDir firstDir;
    QTemporaryDir secondDir;
    REQUIRE( firstDir.isValid() );
    REQUIRE( secondDir.isValid() );
    writeInventoryFixture( firstDir );
    writeInventoryFixture( secondDir );
    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "InventoryMetadata", 0 } };
    window.openFolderByPath( firstDir.path() );
    window.openFolderByPath( secondDir.path() );
    auto* const tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    const auto before = window.inventorySnapshot();
    tabs->updateCrawler( 0, QStringLiteral( "Edited title" ), firstDir.path() );
    const auto changed = window.inventorySnapshot();
    REQUIRE( changed.tabs.front().tabTitle == QStringLiteral( "Edited title" ) );
    REQUIRE( changed.tabs.front().displayName == before.tabs.front().displayName );
    REQUIRE( changed.revision > before.revision );
    tabs->updateCrawler( 0, QStringLiteral( "Edited title" ), QStringLiteral( "tooltip only" ) );
    tabs->setTabDataStatus( 0, DataStatus::NEW_DATA );
    REQUIRE( window.inventorySnapshot().revision == changed.revision );
    tabs->updateCrawler( 0, before.tabs.front().tabTitle, firstDir.path() );
    REQUIRE( window.inventorySnapshot().revision > changed.revision );

    auto& manager = TabGroupManager::get();
    manager.createGroup( QStringLiteral( "Inventory group" ), QColor( Qt::blue ) );
    REQUIRE( manager.groups().size() == 1 );
    const auto groupId = manager.groups().front().id;
    manager.addTabToGroup( groupId, firstDir.path() );
    manager.addTabToGroup( groupId, secondDir.path() );
    manager.toggleCollapsed( groupId );
    const auto collapsed = window.inventorySnapshot();
    REQUIRE( collapsed.tabs.size() == 2 );
    REQUIRE( collapsed.tabs[ 0 ].tabId == before.tabs[ 0 ].tabId );
    REQUIRE( collapsed.tabs[ 1 ].tabId == before.tabs[ 1 ].tabId );
    REQUIRE( collapsed.tabs[ 1 ].tabTitle == tabs->tabText( 1 ) );
    REQUIRE( collapsed.revision > changed.revision );
    tabs->onGroupsChanged();
    REQUIRE( window.inventorySnapshot().revision == collapsed.revision );
}

TEST_CASE( "Window inventory reads are detached and leave focus selection search and settings alone",
           "[ui][tab-inventory]" )
{
    TabGroupCleanupGuard groups;
    QTemporaryDir dir;
    REQUIRE( dir.isValid() );
    writeInventoryFixture( dir );
    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "InventoryReads", 0 } };
    window.openFolderByPath( dir.path() );
    auto* const tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    auto* const folder = qobject_cast<FolderCrawlerWidget*>( tabs->currentWidget() );
    REQUIRE( folder != nullptr );
    const auto before = window.inventorySnapshot();
    auto* const focus = QApplication::focusWidget();
    const auto filter = folder->searchToolbar()->filterDraftSnapshot();
    QSignalSpy selection( tabs, &QTabWidget::currentChanged );
    QSignalSpy focusChanges( qApp, &QApplication::focusChanged );
    QSignalSpy searches( folder->searchToolbar(), &SearchToolbar::searchRequested );
    QMap<QString, QVariant> settingsBefore;
    auto& settings = PersistentInfo::getSettings( app_settings{} );
    for ( const auto& key : settings.allKeys() ) {
        settingsBefore.insert( key, settings.value( key ) );
    }
    const MainWindow& readOnly = window;
    auto detached = readOnly.inventorySnapshot();
    detached.tabs.clear();
    detached.currentTabId.clear();
    REQUIRE( readOnly.inventorySnapshot().tabs == before.tabs );
    REQUIRE( readOnly.inventorySnapshot().currentTabId == before.currentTabId );
    REQUIRE( readOnly.inventorySnapshot().revision == before.revision );
    REQUIRE( QApplication::focusWidget() == focus );
    REQUIRE( selection.isEmpty() );
    REQUIRE( focusChanges.isEmpty() );
    REQUIRE( searches.isEmpty() );
    REQUIRE( folder->searchToolbar()->filterDraftSnapshot().revision == filter.revision );
    REQUIRE( folder->currentMainFilePath().isEmpty() );
    QMap<QString, QVariant> settingsAfter;
    for ( const auto& key : settings.allKeys() ) {
        settingsAfter.insert( key, settings.value( key ) );
    }
    REQUIRE( settingsAfter == settingsBefore );
}

TEST_CASE( "Window inventory observes file and live metadata through existing output publication",
           "[ui][tab-inventory]" )
{
    TabGroupCleanupGuard groups;
    QTemporaryDir dir;
    REQUIRE( dir.isValid() );
    writeInventoryFixture( dir );
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard restore{ sessionInfo };
    const auto previousWindows = sessionInfo.windows();
    const auto persistedId = QStringLiteral( "InventoryLive" );
    sessionInfo.add( persistedId );
    for ( const auto& id : previousWindows ) {
        if ( id != persistedId ) {
            sessionInfo.remove( id );
        }
    }
    const AdbLogcatSessionData sourceData{
        QStringLiteral( "adb" ), QStringLiteral( "inventory-device" ),
        QStringLiteral( "Inventory device" ), {},
        QUuid::createUuid().toString( QUuid::WithoutBraces ), {} };
    sessionInfo.setOpenFiles( persistedId,
        { SessionInfo::OpenFile( sourceData.documentId(), 0, {}, sourceData.persistedSourceType(),
                                sourceData.displayName(), klogg::livelog::serializeSpec(
                                    klogg::livelog::sessionSpecFromSessionData( sourceData ) ) ) } );
    sessionInfo.setCurrentFileIndex( persistedId, 0 );
    sessionInfo.save();
    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, persistedId, 0 } };
    window.reloadSession();
    auto* const tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( tabs->count() == 1 );
    auto* const live = qobject_cast<CrawlerWidget*>( tabs->widget( 0 ) );
    REQUIRE( live != nullptr );
    const auto initial = window.inventorySnapshot();
    REQUIRE( initial.tabs.front().kind == DocumentKind::AdbLogcat );
    REQUIRE( initial.tabs.front().documentId == sourceData.documentId() );
    REQUIRE( initial.tabs.front().displayName == sourceData.displayName() );
    REQUIRE( initial.tabs.front().associatedPath == sourceData.associatedPath() );

    const auto outputPath = dir.filePath( QStringLiteral( "saved-live.log" ) );
    MainWindowLiveSaveTestAccess::start( window, live, outputPath, LiveLogSaveAnsiMode::Strip );
    QElapsedTimer deadline;
    deadline.start();
    auto* const source = session->getAdbLogcatSource( live );
    REQUIRE( source != nullptr );
    while ( source->sessionData().associatedPath() != outputPath && deadline.elapsed() < 10000 ) {
        QCoreApplication::processEvents( QEventLoop::AllEvents, 20 );
    }
    REQUIRE( source->sessionData().associatedPath() == outputPath );
    const auto saved = window.inventorySnapshot();
    REQUIRE( saved.tabs.front().associatedPath == outputPath );
    REQUIRE( saved.tabs.front().tabId == initial.tabs.front().tabId );
    REQUIRE( saved.revision > initial.revision );
    MainWindowLiveSaveTestAccess::start( window, live, outputPath, LiveLogSaveAnsiMode::Strip );
    REQUIRE( window.inventorySnapshot().revision == saved.revision );

    const auto filePath = dir.filePath( QStringLiteral( "inventory.log" ) );
    window.loadInitialFile( filePath, false );
    REQUIRE( tabs->count() == 2 );
    const auto withFile = window.inventorySnapshot();
    const auto& entry = withFile.tabs.back();
    auto* const file = qobject_cast<CrawlerWidget*>( entry.widget.data() );
    REQUIRE( file != nullptr );
    REQUIRE( entry.kind == DocumentKind::File );
    REQUIRE( entry.documentId == session->getDocumentId( file ) );
    REQUIRE( entry.displayName == QStringLiteral( "inventory.log" ) );
    REQUIRE( entry.associatedPath == filePath );
    REQUIRE( withFile.currentTabId == entry.tabId );
    deadline.restart();
    while ( !file->isFirstLoadDone() && deadline.elapsed() < 10000 ) {
        QCoreApplication::processEvents( QEventLoop::AllEvents, 20 );
    }
    REQUIRE( file->isFirstLoadDone() );
}

SCENARIO( "Main window tests", "[ui]" )
{
    auto appSession = std::make_shared<Session>();
    WindowSession windowSession{ appSession, "Main", 0 };

    std::unique_ptr<MainWindow> mainWindow;
    std::unique_ptr<SafeQSignalSpy> activateSpy;
    std::unique_ptr<SafeQSignalSpy> exitSpy;
    QTimer::singleShot( 0, [ & ] {
        LOG_INFO << "Initialize main window";
        mainWindow.reset( new MainWindow( windowSession ) );
        exitSpy.reset( new SafeQSignalSpy( mainWindow.get(), SIGNAL( exitRequested() ) ) );
        activateSpy.reset( new SafeQSignalSpy( mainWindow.get(), SIGNAL( windowActivated() ) ) );
    } );

    QTest::qWait( 100 );
    mainWindow->show();
    QTest::qWait( 100 );
    REQUIRE( activateSpy->safeWait() );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    GIVEN( "Opened main window" )
    {
        auto toolBar = mainWindow->findChild<QToolBar*>();
        REQUIRE( toolBar != nullptr );

        auto filePathLabel = toolBar->findChild<PathLine*>();
        REQUIRE( filePathLabel != nullptr );

        auto tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
        REQUIRE( tabArea != nullptr );

        auto* saveLiveLogMenu
            = mainWindow->findChild<QMenu*>( QStringLiteral( "saveCurrentLiveLogMenu" ) );
        REQUIRE( saveLiveLogMenu != nullptr );
        REQUIRE_FALSE( saveLiveLogMenu->isEnabled() );
        REQUIRE(
            mainWindow->findChild<QAction*>( QStringLiteral( "saveCurrentLiveLogStripAnsiAction" ) )
            != nullptr );
        REQUIRE( mainWindow->findChild<QAction*>(
                     QStringLiteral( "saveCurrentLiveLogPreserveAnsiAction" ) )
                 != nullptr );

        const auto tempDirPath = makeTestDir( "mainwindow" );
        REQUIRE( QDir{ tempDirPath }.exists() );
        const auto testFilePath = QDir{ tempDirPath }.filePath( "klogg.conf" );
        {
            QFile testFile( testFilePath );
            REQUIRE( testFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
            testFile.write( "test\n" );
        }

        THEN( "Has no tabs" )
        {
            REQUIRE( tabArea->count() == 0 );
            AND_THEN( "Path label empty" )
            {
                REQUIRE( filePathLabel->text().isEmpty() );
            }
        }

        QAction* closeAction = mainWindow->findChild<QAction*>( QStringLiteral( "closeAction" ) );
        REQUIRE( closeAction != nullptr );

        // Find exitAction: it's the last action in the File menu (first menu in menu bar)
        auto* fileMenu = mainWindow->menuBar()->actions().constFirst()->menu();
        REQUIRE( fileMenu != nullptr );
        const auto fileActions = fileMenu->actions();
        REQUIRE_FALSE( fileActions.isEmpty() );
        auto* exitAction = fileActions.constLast();
        REQUIRE( exitAction != nullptr );

        WHEN( "Exit hotkey pressed" )
        {
            runInUiThread( [ exitAction ] {
                LOG_INFO << "ExitFromMainMenu";
                exitAction->trigger();
            } );

            THEN( "Exit signalled" )
            {
                REQUIRE( exitSpy->safeWait() );
            }
        }

        WHEN( "Load file" )
        {
            runInUiThread( [ &mainWindow, testFilePath ] {
                LOG_INFO << "Load file";
                mainWindow->loadInitialFile( testFilePath, false );
            } );

            THEN( "Path line has file name" )
            {
                REQUIRE( waitUiState(
                    [ & ] { return filePathLabel->text().contains( "klogg.conf" ); } ) );

                AND_THEN( "Has one tab" )
                {
                    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
                }
            }

            AND_WHEN( "Close tab hotkey pressed" )
            {
                // Wait for the background loading thread to finish before
                // closing the tab.  stopLoading() only sets an interrupt flag
                // -- it does not synchronously join the thread.  On Windows
                // runners the worker thread may still hold heap references or
                // unwind simdutf-internal state after isFirstLoadDone() returns
                // true, corrupting malloc and causing SIGSEGV on teardown.
                REQUIRE( waitUiState( [ & ] {
                    auto* crawler = qobject_cast<CrawlerWidget*>( tabArea->currentWidget() );
                    return crawler != nullptr && crawler->isFirstLoadDone();
                } ) );

                // Let the worker thread fully unwind before destroying the
                // tab.  Even after isFirstLoadDone() returns true, the
                // background thread may still be cleaning up — closing the
                // tab during that window causes use-after-free.
                QTest::qWait( 200 );

                runInUiThread( [ closeAction ] {
                    LOG_INFO << "Close tab";
                    closeAction->trigger();
                } );

                THEN( "Has no tabs" )
                {
                    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 0; } ) );

                    AND_THEN( "Path label empty" )
                    {
                        REQUIRE( waitUiState( [ & ] { return filePathLabel->text().isEmpty(); } ) );
                    }
                }
            }
        }
    }
}

TEST_CASE( "Close All can retry after a file close confirmation is declined",
           "[ui][session][close-all-cancel]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    const auto filePath = root.filePath( QStringLiteral( "close-all.log" ) );
    {
        QFile file( filePath );
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( "record\n" ) == 7 );
    }

    auto session = std::make_shared<Session>();
    WindowSession windowSession{ session, "CloseAllRetry", 0 };
    MainWindow window{ windowSession };
    window.show();
    window.loadInitialFile( filePath, false );
    auto* tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( waitUiState( [ & ] {
        auto* crawler = qobject_cast<CrawlerWidget*>( tabs->currentWidget() );
        return crawler != nullptr && crawler->isFirstLoadDone();
    } ) );
    QTest::qWait( 200 );

    auto& config = Configuration::get();
    const auto previousConfirm = config.confirmTabClose();
    config.setConfirmTabClose( true );
    bool declined = false;
    const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
        declined = true;
        // QDialogButtonBox::No shares QMessageBox::StandardButton::No's value;
        // naming QDialogButtonBox keeps the lint's modal-dialog ban literal.
        return static_cast<int>( QDialogButtonBox::No );
    } };
    MainWindowLiveSaveTestAccess::closeAllByUser( window );
    const auto retainedTabs = tabs->count();
    config.setConfirmTabClose( false );
    MainWindowLiveSaveTestAccess::closeAllByUser( window );
    const auto closedOnRetry = waitUiState( [ & ] { return tabs->count() == 0; } );
    config.setConfirmTabClose( previousConfirm );

    CHECK( declined );
    CHECK( retainedTabs == 1 );
    CHECK( closedOnRetry );
}

TEST_CASE( "Tab context batch closes live and file tabs safely",
           "[ui][tab-batch][live-close]" )
{
    constexpr auto ChildEnvironment = "KLOGG_CLOSE_LEFT_REPRO_CHILD";
    if ( !qEnvironmentVariableIsSet( ChildEnvironment ) ) {
        for ( const auto& mode : { QStringLiteral( "confirm" ),
                                  QStringLiteral( "no-confirm" ),
                                  QStringLiteral( "cancel" ),
                                  QStringLiteral( "shutdown" ),
                                  QStringLiteral( "unrelated" ),
                                  QStringLiteral( "others" ),
                                  QStringLiteral( "right" ),
                                  QStringLiteral( "all" ) } ) {
            QTemporaryDir childTempDirectory(
                QDir( QCoreApplication::applicationDirPath() )
                    .filePath( QStringLiteral( "test_tmp/close-left-XXXXXX" ) ) );
            REQUIRE( childTempDirectory.isValid() );
            QProcess child;
            auto environment = QProcessEnvironment::systemEnvironment();
            environment.insert( QString::fromLatin1( ChildEnvironment ), mode );
            environment.insert( QStringLiteral( "KLOGG_UI_TEST_CHILD_TEMP_DIR" ),
                                childTempDirectory.path() );
            environment.insert( QStringLiteral( "KLOGG_PORTABLE_CONFIG_DIR" ),
                                childTempDirectory.path() );
            child.setProcessEnvironment( environment );
            child.start( QCoreApplication::applicationFilePath(),
                         { QStringLiteral( "-platform" ), QStringLiteral( "offscreen" ),
                           QStringLiteral( "Tab context batch closes live and file tabs safely" ) } );
            REQUIRE( child.waitForStarted( -1 ) );
            const bool finished = child.waitForFinished( -1 );
            const auto childError = child.readAllStandardError();
            const auto childOutput = child.readAllStandardOutput();
            CAPTURE( mode.toStdString() );
            INFO( childError.constData() );
            INFO( childOutput.constData() );
            CHECK( finished );
            if ( finished ) {
                CHECK( child.exitStatus() == QProcess::NormalExit );
                CHECK( child.exitCode() == 0 );
            }
        }
        return;
    }
    const auto mode = qEnvironmentVariable( ChildEnvironment );
    const bool confirm = mode != QLatin1String( "no-confirm" )
                         && mode != QLatin1String( "shutdown" );
    const bool cancel = mode == QLatin1String( "cancel" );
    const bool shutdown = mode == QLatin1String( "shutdown" );
    const bool closeRight = mode == QLatin1String( "right" );
    const bool closeAllTabs = mode == QLatin1String( "all" );

    QTemporaryDir files;
    REQUIRE( files.isValid() );
    const auto makeFile = [ &files ]( const QString& name ) {
        const auto path = files.filePath( name );
        QFile file( path );
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( "line\n" ) == 5 );
        return path;
    };
    const auto leftFile = makeFile( QStringLiteral( "left.log" ) );
    const auto retainedFile = makeFile( QStringLiteral( "retained.log" ) );

    MenuLiveSourceTransportFactory factory;
    auto appSession = std::make_shared<Session>( factory );
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard restoreGuard{ sessionInfo };
    const auto windowId = QStringLiteral( "close-left-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    const auto existingWindows = sessionInfo.windows();
    sessionInfo.add( windowId );
    for ( const auto& id : existingWindows ) {
        sessionInfo.remove( id );
    }
    AdbLogcatSessionData liveData{
        QStringLiteral( "unused-test-backend" ), QStringLiteral( "close-left-device" ),
        QStringLiteral( "Close left device" ), QString{},
        QUuid::createUuid().toString( QUuid::WithoutBraces ), QString{},
        LiveLogSourceType::AdbLogcat,
    };
    liveData.autoReconnectEnabled = true;
    liveData.adbBackend = AdbTransportBackend::SmartSocket;
    sessionInfo.setOpenFiles(
        windowId,
        { SessionInfo::OpenFile( liveData.documentId(), 0, {}, liveData.persistedSourceType(),
                                 liveData.displayName(),
                                 klogg::livelog::serializeSpec(
                                     klogg::livelog::sessionSpecFromSessionData( liveData ) ) ),
          SessionInfo::OpenFile( leftFile, 0, {}, {}, QFileInfo( leftFile ).fileName(), {} ),
          SessionInfo::OpenFile( retainedFile, 0, {}, {}, QFileInfo( retainedFile ).fileName(), {} ) } );
    sessionInfo.setCurrentFileIndex( windowId, 2 );
    sessionInfo.save();

    auto mainWindow = std::make_unique<MainWindow>( WindowSession{ appSession, windowId, 0 } );
    mainWindow->resize( 900, 600 );
    mainWindow->show();
    mainWindow->reloadSession();
    auto* tabs = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 3; } ) );
    auto* liveTab = qobject_cast<CrawlerWidget*>( tabs->widget( 0 ) );
    REQUIRE( liveTab != nullptr );
    REQUIRE( waitUiState( [ & ] { return liveTab->isFirstLoadDone(); } ) );
    REQUIRE( appSession->getAdbLogcatSource( liveTab )->reconnectSource() );
    REQUIRE( factory.created.size() == 1u );
    auto* transport = factory.created.front();
    transport->publishConnected();
    transport->deferStop = true;
    if ( closeRight ) {
        auto* tabBar = tabs->findChild<QTabBar*>();
        REQUIRE( tabBar != nullptr );
        tabBar->moveTab( 0, 1 );
    }
    const int targetIndex = closeRight ? 0 : 2;
    auto* retainedTab = tabs->widget( targetIndex );
    tabs->setCurrentIndex( targetIndex );

    auto& config = Configuration::get();
    const auto previousConfirm = config.confirmTabClose();
    const auto previousMinimizeToTray = config.minimizeToTray();
    config.setConfirmTabClose( confirm );
    config.setMinimizeToTray( false );
    int confirmations = 0;
    const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
        ++confirmations;
        if ( cancel ) {
            return static_cast<int>( QDialogButtonBox::No );
        }
        if ( confirmations == 1 ) {
            QTimer::singleShot( 0, Qt::PreciseTimer, tabs, [ transport ] {
                if ( transport->pendingStoppedGeneration ) {
                    transport->publishStopped();
                }
            } );
        }
        else if ( mode == QLatin1String( "unrelated" ) && tabs->indexOf( liveTab ) >= 0 ) {
            return static_cast<int>( QDialogButtonBox::No );
        }
        else if ( tabs->indexOf( liveTab ) >= 0 ) {
            REQUIRE( waitUiState( [ & ] { return tabs->indexOf( liveTab ) < 0; } ) );
        }
        return static_cast<int>( QDialogButtonBox::Yes );
    } };

    const auto actionText = closeAllTabs ? QStringLiteral( "Close All" )
                            : closeRight  ? QStringLiteral( "Close to the Right" )
                            : mode == QLatin1String( "others" )
                                ? QStringLiteral( "Close Others" )
                                : QStringLiteral( "Close to the Left" );
    QTimer::singleShot( 0, Qt::PreciseTimer, tabs, [ & ] {
        auto* menu = qobject_cast<QMenu*>( QApplication::activePopupWidget() );
        REQUIRE( menu != nullptr );
        for ( auto* action : menu->actions() ) {
            if ( action->text() == actionText ) {
                action->trigger();
                if ( mode == QLatin1String( "unrelated" ) ) {
                    Q_EMIT tabs->tabCloseRequested( tabs->indexOf( retainedTab ) );
                }
                if ( shutdown ) {
                    mainWindow->close();
                }
                if ( !confirm && transport->pendingStoppedGeneration ) {
                    transport->publishStopped();
                }
                menu->close();
                return;
            }
        }
        FAIL( "Tab close action is missing" );
    } );
    REQUIRE( QMetaObject::invokeMethod(
        tabs, "showContextMenu", Qt::DirectConnection, Q_ARG( int, targetIndex ),
        Q_ARG( QPoint, tabs->mapToGlobal( QPoint( 20, 20 ) ) ) ) );
    if ( cancel ) {
        CHECK( tabs->count() == 3 );
        CHECK( appSession->openedDocuments().size() == 3u );
        CHECK( confirmations == 1 );
    }
    else if ( shutdown ) {
        REQUIRE( waitUiState( [ & ] {
            return tabs->count() == 0 && !mainWindow->isVisible();
        } ) );
        CHECK( confirmations == 0 );
    }
    else if ( closeAllTabs ) {
        REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
        CHECK( appSession->openedDocuments().empty() );
        CHECK( confirmations == 3 );
    }
    else {
        REQUIRE( waitUiState( [ & ] { return tabs->count() == 1; } ) );
        CHECK( tabs->widget( 0 ) == retainedTab );
        CHECK( appSession->openedDocuments().size() == 1u );
        CHECK( confirmations == ( confirm ? 2 : 0 ) );
    }
    config.setConfirmTabClose( false );
    if ( cancel ) {
        transport->deferStop = false;
        MainWindowLiveSaveTestAccess::closeAllByUser( *mainWindow );
        REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
    }
    if ( !shutdown ) {
        mainWindow->close();
        REQUIRE( waitUiState( [ & ] {
            return tabs->count() == 0 && !mainWindow->isVisible();
        } ) );
    }
    config.setConfirmTabClose( previousConfirm );
    config.setMinimizeToTray( previousMinimizeToTray );
}

TEST_CASE( "Automatic current loading failure survives a tab close batch",
           "[ui][tab-batch][app-close]" )
{
    const bool cancel = GENERATE( false, true );
    CAPTURE( cancel );
    QTemporaryDir files;
    REQUIRE( files.isValid() );
    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "AutomaticBatchClose", 0 } };
    window.show();
    for ( const auto& name : { "first.log", "second.log", "retained.log" } ) {
        const auto path = files.filePath( QString::fromLatin1( name ) );
        QFile file( path );
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( "line\n" ) == 5 );
        file.close();
        window.loadInitialFile( path, false );
    }
    auto* tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( tabs->count() == 3 );
    auto* first = tabs->widget( 0 );
    auto* second = tabs->widget( 1 );
    QPointer<CrawlerWidget> retained = qobject_cast<CrawlerWidget*>( tabs->widget( 2 ) );
    REQUIRE( retained );
    REQUIRE( waitUiState( [ & ] { return retained->isFirstLoadDone(); } ) );
    tabs->setCurrentWidget( retained );

    auto& config = Configuration::get();
    const auto previousConfirm = config.confirmTabClose();
    config.setConfirmTabClose( true );
    int confirmations = 0;
    const auto failCurrent = [ & ] {
        REQUIRE( tabs->currentWidget() == retained );
        Q_EMIT retained->loadingFinished( LoadingStatus::Interrupted );
        Q_EMIT retained->loadingFinished( LoadingStatus::Interrupted );
        Q_EMIT tabs->tabCloseRequested( tabs->indexOf( retained ) );
        CHECK( tabs->indexOf( retained ) >= 0 );
    };
    const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
        ++confirmations;
        if ( cancel ) {
            failCurrent();
            return static_cast<int>( QDialogButtonBox::No );
        }
        return static_cast<int>( QDialogButtonBox::Yes );
    } };
    Q_EMIT tabs->tabsCloseRequested( QList<QWidget*>{ first, second } );
    if ( !cancel ) {
        failCurrent();
        tabs->setCurrentWidget( second );
    }
    // Neither modal cancellation nor synchronous batch progress may replay App work.
    CHECK( tabs->indexOf( retained ) >= 0 );
    REQUIRE( waitUiState( [ & ] { return !retained || tabs->indexOf( retained ) < 0; } ) );
    CHECK( tabs->count() == ( cancel ? 2 : 0 ) );
    CHECK( confirmations == ( cancel ? 1 : 2 ) );
    CHECK( session->openedDocuments().size() == ( cancel ? 2u : 0u ) );

    config.setConfirmTabClose( false );
    MainWindowLiveSaveTestAccess::closeAllByUser( window );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
    config.setConfirmTabClose( previousConfirm );
}

TEST_CASE( "Pending automatic closes follow objects across queued dispatch",
           "[ui][tab-batch][app-close]" )
{
    const auto mode = QString::fromLatin1(
        GENERATE( "file", "folder", "detached", "destroyed", "new-batch" ) );
    CAPTURE( mode.toStdString() );
    QTemporaryDir files;
    REQUIRE( files.isValid() );
    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "AutomaticCloseIdentity", 0 } };
    window.show();
    for ( const auto& name : { "first.log", "retained.log", "replacement.log" } ) {
        const auto path = files.filePath( QString::fromLatin1( name ) );
        QFile file( path );
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( "line\n" ) == 5 );
        file.close();
        window.loadInitialFile( path, false );
    }
    auto* tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    auto* first = tabs->widget( 0 );
    QPointer<QWidget> target = tabs->widget( 1 );
    QPointer<QWidget> replacement = tabs->widget( 2 );
    if ( mode == QLatin1String( "folder" ) ) {
        window.openFolderByPath( files.path() );
        target = tabs->currentWidget();
        REQUIRE( qobject_cast<FolderCrawlerWidget*>( target ) != nullptr );
    }
    tabs->setCurrentWidget( target );
    auto& config = Configuration::get();
    const auto previousConfirm = config.confirmTabClose();
    config.setConfirmTabClose( true );
    int confirmations = 0;
    const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
        ++confirmations;
        if ( confirmations == 1 ) {
            MainWindowLiveSaveTestAccess::closeByApp( window, target );
            MainWindowLiveSaveTestAccess::closeByApp( window, target );
            CHECK( MainWindowLiveSaveTestAccess::pendingAppCloses( window ) == 1 );
            Q_EMIT tabs->tabCloseRequested( tabs->indexOf( replacement ) );
        }
        else {
            // The earlier App callback is ready, but a new real batch owns the
            // nested confirmation frame. Dispatch must recheck that blocker.
            QCoreApplication::processEvents();
            CHECK( MainWindowLiveSaveTestAccess::batchActive( window ) );
            CHECK( tabs->indexOf( target ) >= 0 );
            CHECK( MainWindowLiveSaveTestAccess::pendingAppCloses( window ) == 1 );
        }
        return static_cast<int>( QDialogButtonBox::No );
    } };
    Q_EMIT tabs->tabsCloseRequested( QList<QWidget*>{ first } );
    CHECK_FALSE( MainWindowLiveSaveTestAccess::batchActive( window ) );
    CHECK( tabs->indexOf( target ) >= 0 );
    tabs->setCurrentWidget( replacement );
    auto* tabBar = tabs->findChild<QTabBar*>();
    REQUIRE( tabBar != nullptr );
    tabBar->moveTab( tabs->indexOf( replacement ), 0 );
    config.setConfirmTabClose( false );
    if ( mode == QLatin1String( "detached" )
         || mode == QLatin1String( "destroyed" ) ) {
        Q_EMIT tabs->tabCloseRequested( tabs->indexOf( target ) );
        CHECK( target );
        CHECK( tabs->indexOf( target ) < 0 );
        if ( mode == QLatin1String( "destroyed" ) ) {
            QCoreApplication::sendPostedEvents( target, QEvent::DeferredDelete );
            CHECK_FALSE( target );
        }
    }
    else if ( mode == QLatin1String( "new-batch" ) ) {
        config.setConfirmTabClose( true );
        Q_EMIT tabs->tabsCloseRequested( QList<QWidget*>{ replacement } );
        config.setConfirmTabClose( false );
    }
    REQUIRE( waitUiState( [ & ] {
        return MainWindowLiveSaveTestAccess::pendingAppCloses( window ) == 0;
    } ) );
    CHECK( ( !target || tabs->indexOf( target ) < 0 ) );
    CHECK( replacement );
    CHECK( tabs->indexOf( replacement ) == 0 );
    CHECK( confirmations == ( mode == QLatin1String( "new-batch" )
                                 ? 2 : 1 ) );
    MainWindowLiveSaveTestAccess::closeAllByUser( window );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
    config.setConfirmTabClose( previousConfirm );
}

TEST_CASE( "Out of memory alert keeps the failing current crawler identity",
           "[ui][app-close]" )
{
    const bool removeDuringAlert = GENERATE( false, true );
    CAPTURE( removeDuringAlert );
    QTemporaryDir files;
    REQUIRE( files.isValid() );
    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "LoadingFailureIdentity", 0 } };
    window.show();
    for ( const auto& name : { "failed.log", "survivor.log" } ) {
        const auto path = files.filePath( QString::fromLatin1( name ) );
        QFile file( path );
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( "line\n" ) == 5 );
        file.close();
        window.loadInitialFile( path, false );
    }
    auto* tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    QPointer<CrawlerWidget> failed = qobject_cast<CrawlerWidget*>( tabs->widget( 0 ) );
    auto* survivor = tabs->widget( 1 );
    REQUIRE( failed );
    REQUIRE( waitUiState( [ & ] { return failed->isFirstLoadDone(); } ) );
    tabs->setCurrentWidget( failed );
    auto& config = Configuration::get();
    const auto previousConfirm = config.confirmTabClose();
    config.setConfirmTabClose( false );
    int alerts = 0;
    const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& dialog ) {
        auto* message = qobject_cast<QMessageBox*>( &dialog ); // lint-allow: platform-fragile -- inspect the injected production alert without executing a modal.
        REQUIRE( message != nullptr );
        CHECK( message->text() == QStringLiteral( "Not enough memory." ) );
        ++alerts;
        tabs->setCurrentWidget( survivor );
        if ( removeDuringAlert ) {
            Q_EMIT tabs->tabCloseRequested( tabs->indexOf( failed ) );
        }
        return static_cast<int>( QDialog::Accepted );
    } };
    Q_EMIT failed->loadingFinished( LoadingStatus::NoMemory );
    CHECK( alerts == 1 );
    CHECK( tabs->count() == 1 );
    CHECK( tabs->widget( 0 ) == survivor );
    CHECK( session->openedDocuments().size() == 1u );
    CHECK( ( !failed || tabs->indexOf( failed ) < 0 ) );
    MainWindowLiveSaveTestAccess::closeAllByUser( window );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
    config.setConfirmTabClose( previousConfirm );
}

TEST_CASE( "Queued tab and window close callbacks are cancelled with their context",
           "[ui][tab-batch][app-close][lifetime]" )
{
    QTemporaryDir files;
    REQUIRE( files.isValid() );
    const auto path = files.filePath( QStringLiteral( "retained.log" ) );
    QFile file( path );
    REQUIRE( file.open( QIODevice::WriteOnly ) );
    REQUIRE( file.write( "line\n" ) == 5 );
    file.close();
    auto session = std::make_shared<Session>();
    auto window = std::make_unique<MainWindow>( WindowSession{ session, "QueuedCloseLifetime", 0 } );
    window->show();
    window->loadInitialFile( path, false );
    auto* tabs = window->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    auto* target = tabs->widget( 0 );
    auto& config = Configuration::get();
    const auto previousConfirm = config.confirmTabClose();
    config.setConfirmTabClose( true );
    const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
        MainWindowLiveSaveTestAccess::closeByApp( *window, target );
        window->close();
        CHECK( MainWindowLiveSaveTestAccess::windowClosePending( *window ) );
        return static_cast<int>( QDialogButtonBox::No );
    } };
    Q_EMIT tabs->tabsCloseRequested( QList<QWidget*>{ target } );
    QPointer<MainWindow> guard( window.get() );
    window.release()->deleteLater();
    QCoreApplication::sendPostedEvents( guard, QEvent::DeferredDelete );
    CHECK_FALSE( guard );
    QCoreApplication::processEvents();
    config.setConfirmTabClose( previousConfirm );
}

TEST_CASE( "Close All in Group stops when a tab close is declined", "[ui][tabgroup][tab-batch]" )
{
    TabGroupCleanupGuard groupCleanup;
    QTemporaryDir files;
    REQUIRE( files.isValid() );
    const auto firstPath = files.filePath( QStringLiteral( "group-first.log" ) );
    const auto secondPath = files.filePath( QStringLiteral( "group-second.log" ) );
    for ( const auto& path : { firstPath, secondPath } ) {
        QFile file( path );
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( "line\n" ) == 5 );
    }

    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "GroupCloseCancel", 0 } };
    window.show();
    window.loadInitialFile( firstPath, false );
    window.loadInitialFile( secondPath, false );
    auto* tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 2; } ) );
    auto* firstCrawler = qobject_cast<CrawlerWidget*>( tabs->widget( 0 ) );
    auto* secondCrawler = qobject_cast<CrawlerWidget*>( tabs->widget( 1 ) );
    REQUIRE( firstCrawler != nullptr );
    REQUIRE( secondCrawler != nullptr );
    REQUIRE( waitUiState( [ & ] {
        return firstCrawler->isFirstLoadDone() && secondCrawler->isFirstLoadDone();
    } ) );

    auto& groups = TabGroupManager::get();
    groups.createGroup( QStringLiteral( "Close group" ), QColor( "#D96C1A" ) );
    const auto groupId = groups.groups().back().id;
    groups.addTabToGroup( groupId, firstPath );
    groups.addTabToGroup( groupId, secondPath );
    groups.save();

    auto& config = Configuration::get();
    const auto previousConfirm = config.confirmTabClose();
    config.setConfirmTabClose( true );
    int confirmations = 0;
    const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
        return static_cast<int>( ++confirmations == 1 ? QDialogButtonBox::No
                                                       : QDialogButtonBox::Yes );
    } };
    bool triggered = false;
    QTimer::singleShot( 0, Qt::PreciseTimer, tabs, [ & ] {
        auto* menu = qobject_cast<QMenu*>( QApplication::activePopupWidget() );
        REQUIRE( menu != nullptr );
        for ( auto* parentAction : menu->actions() ) {
            if ( auto* submenu = parentAction->menu() ) {
                for ( auto* action : submenu->actions() ) {
                    if ( action->text() == QStringLiteral( "Close All in Group" ) ) {
                        triggered = true;
                        action->trigger();
                        menu->close();
                        return;
                    }
                }
            }
        }
        FAIL( "Close All in Group action is missing" );
    } );
    REQUIRE( QMetaObject::invokeMethod(
        tabs, "showContextMenu", Qt::DirectConnection, Q_ARG( int, 1 ),
        Q_ARG( QPoint, tabs->mapToGlobal( QPoint( 20, 20 ) ) ) ) );
    CHECK( triggered );
    CHECK( confirmations == 1 );
    CHECK( tabs->count() == 2 );
    CHECK( session->openedDocuments().size() == 2u );

    config.setConfirmTabClose( false );
    MainWindowLiveSaveTestAccess::closeAllByUser( window );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
    config.setConfirmTabClose( previousConfirm );
}

TEST_CASE( "A folder close confirmation cannot retire another tab after reentry",
           "[ui][folder][tab-batch]" )
{
    QTemporaryDir folder;
    REQUIRE( folder.isValid() );
    const auto filePath = folder.filePath( QStringLiteral( "remaining.log" ) );
    QFile file( filePath );
    REQUIRE( file.open( QIODevice::WriteOnly ) );
    REQUIRE( file.write( "line\n" ) == 5 );
    file.close();

    auto session = std::make_shared<Session>();
    MainWindow window{ WindowSession{ session, "ReentrantFolderClose", 0 } };
    window.show();
    window.openFolderByPath( folder.path() );
    window.loadInitialFile( filePath, false );
    auto* tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 2; } ) );
    auto* remainingTab = tabs->widget( 1 );
    REQUIRE( qobject_cast<FolderCrawlerWidget*>( tabs->widget( 0 ) ) != nullptr );

    auto& config = Configuration::get();
    const auto previousConfirm = config.confirmTabClose();
    config.setConfirmTabClose( true );
    int confirmations = 0;
    const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
        if ( ++confirmations == 1 ) {
            config.setConfirmTabClose( false );
            Q_EMIT tabs->tabCloseRequested( 0 );
            config.setConfirmTabClose( true );
        }
        return static_cast<int>( QDialogButtonBox::Yes );
    } };
    Q_EMIT tabs->tabCloseRequested( 0 );
    CHECK( confirmations == 1 );
    CHECK( tabs->count() == 1 );
    CHECK( tabs->widget( 0 ) == remainingTab );
    CHECK( session->openedDocuments().size() == 1u );

    config.setConfirmTabClose( false );
    MainWindowLiveSaveTestAccess::closeAllByUser( window );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
    config.setConfirmTabClose( previousConfirm );
}

SCENARIO( "Tab group chip shows the full group name", "[ui][tabgroup]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "tab-group-chip-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );
    auto* tabBar = tabArea->findChild<QTabBar*>();
    REQUIRE( tabBar != nullptr );

    const auto tempDirPath = makeTestDir( "tabgroup_chip" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    const auto firstFilePath = QDir{ tempDirPath }.filePath( "group_a.log" );
    const auto secondFilePath = QDir{ tempDirPath }.filePath( "group_b.log" );
    for ( const auto& filePath : { firstFilePath, secondFilePath } ) {
        QFile testFile( filePath );
        REQUIRE( testFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        testFile.write( "line\n" );
    }

    runInUiThread( [ &mainWindow, firstFilePath, secondFilePath ] {
        mainWindow->loadInitialFile( firstFilePath, false );
        mainWindow->loadInitialFile( secondFilePath, false );
    } );

    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 2; } ) );
    REQUIRE( waitUiState( [ & ] { return tabBar->count() == 2 && tabBar->isVisible(); } ) );

    QString groupId;
    runInUiThread( [ &groupId, firstFilePath ] {
        auto& groupManager = TabGroupManager::get();
        groupManager.createGroup( "C", QColor( "#D96C1A" ) );
        groupId = groupManager.groups().back().id;
        groupManager.addTabToGroup( groupId, firstFilePath );
        groupManager.save();
    } );

    // runInUiThread dispatches synchronously (PreciseTimer → qWait flushes
    // the event queue), but GroupManager::save() inside the dispatched lambda
    // may write via QSettings which syncs asynchronously on some platforms.
    // waitUiState polls up to 10 s, so the assertion either succeeds quickly
    // or fails with a clear timeout instead of a misleading empty-groupid
    // diagnostic.
    REQUIRE( waitUiState( [ & ] { return !groupId.isEmpty(); } ) );

    auto verifyGroupChipName = [ tabBar ]( const QString& expectedName ) -> int {
        REQUIRE( waitUiState( [ tabBar, &expectedName ] {
            auto* chip = findGroupChipButton( tabBar, 0 );
            return chip != nullptr && chip->text() == expectedName
                   && chip->width() >= chip->sizeHint().width() - 4;
        } ) );

        auto* chip = findGroupChipButton( tabBar, 0 );
        REQUIRE( chip != nullptr );
        const int sizeHintWidth = chip->sizeHint().width();
        REQUIRE( sizeHintWidth > chip->iconSize().width() + 8 );
        REQUIRE( chip->width() >= sizeHintWidth - 4 );
        return sizeHintWidth;
    };

    const int singleLetterWidth = verifyGroupChipName( "C" );

    const auto renameGroupAndVerify
        = [ &runInUiThread, &groupId, &verifyGroupChipName ]( const QString& groupName ) -> int {
        runInUiThread( [ &groupId, groupName ] {
            auto& groupManager = TabGroupManager::get();
            groupManager.renameGroup( groupId, groupName );
            groupManager.save();
        } );
        return verifyGroupChipName( groupName );
    };

    const int coreWidth = renameGroupAndVerify( "Core" );
    const int compileGroupWidth = renameGroupAndVerify( "Compile Group" );
    const int daemonLogsWidth = renameGroupAndVerify( "Compile Core Daemon Logs" );

    REQUIRE( coreWidth > singleLetterWidth );
    REQUIRE( compileGroupWidth > coreWidth );
    REQUIRE( daemonLogsWidth > compileGroupWidth );
}

// Helper: write raw bytes to a temp file and return its path
static QString writeTestFile( const QString& dirPath, const QString& name,
                              const QByteArray& content )
{
    const auto path = QDir{ dirPath }.filePath( name );
    QFile f( path );
    REQUIRE( f.open( QIODevice::WriteOnly ) );
    f.write( content );
    f.close();
    return path;
}

// Helper: read the merged temp file produced by openMerged
static QByteArray readMergedFile( Session& session, const std::vector<QString>& sources,
                                  const QString& tempDir )
{
    auto* view = session.openMerged( sources, []() { return new CrawlerWidget(); }, tempDir );
    REQUIRE( view != nullptr );

    const auto mergedPath = session.getFilename( view );
    QFile mergedFile( mergedPath );
    REQUIRE( mergedFile.open( QIODevice::ReadOnly ) );
    const auto result = mergedFile.readAll();

    session.close( view );
    return result;
}

SCENARIO( "Session::openMerged produces correct merged file", "[session][merge]" )
{
    auto appSession = std::make_shared<Session>();
    const auto tempDirPath = makeTestDir( "session_merge" );
    REQUIRE( QDir{ tempDirPath }.exists() );

    GIVEN( "Two files that both end with newlines" )
    {
        const auto file1 = writeTestFile( tempDirPath, "a.log", "line1\nline2\n" );
        const auto file2 = writeTestFile( tempDirPath, "b.log", "line3\nline4\n" );

        WHEN( "They are merged" )
        {
            const auto merged = readMergedFile( *appSession, { file1, file2 }, tempDirPath );

            THEN( "Content is concatenated without extra separator lines" )
            {
                REQUIRE( merged == QByteArray( "line1\nline2\nline3\nline4\n" ) );
            }
        }
    }

    GIVEN( "First file does not end with newline" )
    {
        const auto file1 = writeTestFile( tempDirPath, "no_nl.log", "line1\nline2" );
        const auto file2 = writeTestFile( tempDirPath, "with_nl.log", "line3\n" );

        WHEN( "They are merged" )
        {
            const auto merged = readMergedFile( *appSession, { file1, file2 }, tempDirPath );

            THEN( "A newline is inserted between files" )
            {
                REQUIRE( merged == QByteArray( "line1\nline2\nline3\n" ) );
            }
        }
    }

    GIVEN( "Last file does not end with newline" )
    {
        const auto file1 = writeTestFile( tempDirPath, "first.log", "line1\n" );
        const auto file2 = writeTestFile( tempDirPath, "last.log", "line2" );

        WHEN( "They are merged" )
        {
            const auto merged = readMergedFile( *appSession, { file1, file2 }, tempDirPath );

            THEN( "No trailing newline is appended to the last file" )
            {
                REQUIRE( merged == QByteArray( "line1\nline2" ) );
            }
        }
    }

    GIVEN( "Files containing non-UTF-8 bytes (Latin-1)" )
    {
        // Latin-1 bytes: 0xE9 = 'e with acute', 0xF1 = 'n with tilde'
        const QByteArray latin1Content = QByteArray( "caf\xe9\n", 5 );
        const QByteArray latin1Content2 = QByteArray( "ni\xf1o\n", 5 );
        const auto file1 = writeTestFile( tempDirPath, "latin1_a.log", latin1Content );
        const auto file2 = writeTestFile( tempDirPath, "latin1_b.log", latin1Content2 );

        WHEN( "They are merged" )
        {
            const auto merged = readMergedFile( *appSession, { file1, file2 }, tempDirPath );

            THEN( "Raw bytes are preserved exactly" )
            {
                REQUIRE( merged == latin1Content + latin1Content2 );
            }
        }
    }

    GIVEN( "Files containing binary-like content with null bytes" )
    {
        const QByteArray binaryContent = QByteArray( "abc\x00\x01\x02\n", 7 );
        const QByteArray textContent = QByteArray( "text\n", 5 );
        const auto file1 = writeTestFile( tempDirPath, "binary.log", binaryContent );
        const auto file2 = writeTestFile( tempDirPath, "text.log", textContent );

        WHEN( "They are merged" )
        {
            const auto merged = readMergedFile( *appSession, { file1, file2 }, tempDirPath );

            THEN( "Binary bytes including nulls are preserved" )
            {
                REQUIRE( merged == binaryContent + textContent );
            }
        }
    }

    GIVEN( "An empty file merged with a non-empty file" )
    {
        const auto file1 = writeTestFile( tempDirPath, "empty.log", QByteArray() );
        const auto file2 = writeTestFile( tempDirPath, "nonempty.log", "content\n" );

        WHEN( "They are merged" )
        {
            const auto merged = readMergedFile( *appSession, { file1, file2 }, tempDirPath );

            THEN( "Only the non-empty content appears, no extra newlines" )
            {
                REQUIRE( merged == QByteArray( "content\n" ) );
            }
        }
    }

    GIVEN( "Three files with mixed newline endings" )
    {
        const auto file1 = writeTestFile( tempDirPath, "f1.log", "a\n" );
        const auto file2 = writeTestFile( tempDirPath, "f2.log", "b" );
        const auto file3 = writeTestFile( tempDirPath, "f3.log", "c\n" );

        WHEN( "They are merged" )
        {
            const auto merged = readMergedFile( *appSession, { file1, file2, file3 }, tempDirPath );

            THEN( "Separator newline added only between f2 and f3" )
            {
                REQUIRE( merged == QByteArray( "a\nb\nc\n" ) );
            }
        }
    }

    GIVEN( "Merged file path is a valid file in tempDir" )
    {
        const auto file1 = writeTestFile( tempDirPath, "p1.log", "hello\n" );
        const auto file2 = writeTestFile( tempDirPath, "p2.log", "world\n" );

        WHEN( "openMerged is called" )
        {
            auto* view = appSession->openMerged(
                { file1, file2 }, []() { return new CrawlerWidget(); }, tempDirPath );
            REQUIRE( view != nullptr );

            THEN( "getFilename returns a real file path inside tempDir" )
            {
                const auto mergedPath = appSession->getFilename( view );
                REQUIRE( QFileInfo::exists( mergedPath ) );
                REQUIRE( mergedPath.startsWith( tempDirPath ) );
                REQUIRE( mergedPath.contains( "klogg_merged_" ) );
            }

            appSession->close( view );
        }
    }
}

SCENARIO( "MainWindow close keeps persisted open files for session restore", "[ui][session]" )
{
    auto appSession = std::make_shared<Session>();
    auto& sessionInfo = SessionInfo::getSynced();
    auto windowIds = sessionInfo.windows();
    const auto windowId = windowIds.isEmpty()
                              ? QString( "close-session-%1" )
                                    .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) )
                              : windowIds.front();

    if ( windowIds.isEmpty() ) {
        sessionInfo.add( windowId );
    }
    else {
        for ( auto i = windowIds.size() - 1; i > 0; --i ) {
            sessionInfo.remove( windowIds.at( i ) );
        }
    }
    sessionInfo.setOpenFiles( windowId, {} );
    sessionInfo.setCurrentFileIndex( windowId, -1 );
    sessionInfo.save();

    WindowSession windowSession{ appSession, windowId, 0 };

    auto& config = Configuration::get();
    const auto previousMinimizeToTray = config.minimizeToTray();
    config.setMinimizeToTray( false );
    config.save();

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    const auto tempDirPath = makeTestDir( "restore_session" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    const auto testFilePath = QDir{ tempDirPath }.filePath( "restore.log" );
    {
        QFile testFile( testFilePath );
        REQUIRE( testFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        testFile.write( "line\n" );
    }

    runInUiThread(
        [ &mainWindow, testFilePath ] { mainWindow->loadInitialFile( testFilePath, false ); } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
    REQUIRE( waitUiState(
        [ & ] { return SessionInfo::getSynced().openFiles( windowId ).size() == 1; } ) );

    runInUiThread( [ &mainWindow ] { mainWindow->close(); } );
    REQUIRE( waitUiState( [ & ] { return !mainWindow->isVisible(); } ) );

    const auto persistedOpenFiles = SessionInfo::getSynced().openFiles( windowId );
    REQUIRE( persistedOpenFiles.size() == 1 );
    REQUIRE( persistedOpenFiles.front().fileName == testFilePath );

    config.setMinimizeToTray( previousMinimizeToTray );
    config.save();
}

SCENARIO( "MainWindow close preserves restored ADB capture files", "[ui][session][adb]" )
{
    auto appSession = std::make_shared<Session>();
    auto& sessionInfo = SessionInfo::getSynced();
    auto windowIds = sessionInfo.windows();
    const auto windowId = windowIds.isEmpty()
                              ? QString( "close-adb-session-%1" )
                                    .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) )
                              : windowIds.front();

    if ( windowIds.isEmpty() ) {
        sessionInfo.add( windowId );
    }
    else {
        for ( auto i = windowIds.size() - 1; i > 0; --i ) {
            sessionInfo.remove( windowIds.at( i ) );
        }
    }

    const auto captureId
        = QString( "adb_capture_%1" ).arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    QString capturePath;
    {
        auto seedLogData = std::make_shared<LogData>();
        klogg::LiveStreamFileSink seedSink( captureId, seedLogData );
        seedSink.appendUtf8( QByteArray( "line\n" ) );
        seedSink.finishInput();
        capturePath = seedSink.captureDirectory();
    }
    REQUIRE( QDir{ capturePath }.exists() );

    const AdbLogcatSessionData adbSessionData{
        QStringLiteral( "adb" ),
        QStringLiteral( "serial-1" ),
        QStringLiteral( "Pixel Test" ),
        QString{},
        captureId,
        QString{},
    };
    // Persisted through the typed session spec, exactly what current klogg
    // writes. The default process backend persists as the transitional
    // legacy_process discriminator (without any raw command fields), which
    // must keep restoring during the Task 6 migration.
    const auto sourceSpec = klogg::livelog::serializeSpec(
        klogg::livelog::sessionSpecFromSessionData( adbSessionData ) );

    sessionInfo.setOpenFiles(
        windowId, { SessionInfo::OpenFile( adbSessionData.documentId(), 0, {}, "adb_logcat",
                                           adbSessionData.displayName(), sourceSpec ) } );
    sessionInfo.setCurrentFileIndex( windowId, 0 );
    sessionInfo.save();

    WindowSession windowSession{ appSession, windowId, 0 };

    auto& config = Configuration::get();
    const auto previousMinimizeToTray = config.minimizeToTray();
    config.setMinimizeToTray( false );
    config.save();

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    runInUiThread( [ &mainWindow ] { mainWindow->reloadSession(); } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
    auto* disconnectAction
        = mainWindow->findChild<QAction*>( QStringLiteral( "disconnectSourceAction" ) );
    auto* reconnectAction
        = mainWindow->findChild<QAction*>( QStringLiteral( "reconnectSourceAction" ) );
    REQUIRE( disconnectAction != nullptr );
    REQUIRE( reconnectAction != nullptr );
    CHECK_FALSE( disconnectAction->isEnabled() );
    CHECK_FALSE( reconnectAction->isEnabled() );

    runInUiThread( [ &mainWindow ] { mainWindow->close(); } );
    REQUIRE( waitUiState( [ & ] { return !mainWindow->isVisible(); } ) );

    REQUIRE( QDir{ capturePath }.exists() );
    const auto persistedOpenFiles = SessionInfo::getSynced().openFiles( windowId );
    REQUIRE( persistedOpenFiles.size() == 1 );
    REQUIRE( persistedOpenFiles.front().sourceType == QStringLiteral( "adb_logcat" ) );

    config.setMinimizeToTray( previousMinimizeToTray );
    config.save();
}

SCENARIO( "Closing one of several windows deletes its discarded live capture",
          "[ui][session][adb][capture-cleanup]" )
{
    auto appSession = std::make_shared<Session>();
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard sessionInfoRestoreGuard{ sessionInfo };
    const auto existingWindowIds = sessionInfo.windows();
    const auto targetWindowId
        = QString( "discard-adb-session-%1" )
              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    const auto survivorWindowId
        = QString( "survivor-session-%1" )
              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    for ( const auto& windowId : existingWindowIds ) {
        sessionInfo.remove( windowId );
    }
    sessionInfo.add( targetWindowId );
    sessionInfo.add( survivorWindowId );

    const auto captureId = QString( "discard_capture_%1" )
                               .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    QString capturePath;
    {
        auto seedLogData = std::make_shared<LogData>();
        klogg::LiveStreamFileSink seedSink( captureId, seedLogData );
        seedSink.appendUtf8( QByteArrayLiteral( "line\n" ) );
        seedSink.finishInput();
        capturePath = seedSink.captureDirectory();
    }
    REQUIRE( QDir{ capturePath }.exists() );

    const AdbLogcatSessionData sessionData{
        QStringLiteral( "adb" ),
        QStringLiteral( "serial-discard" ),
        QStringLiteral( "Discarded Pixel" ),
        QString{},
        captureId,
        QString{},
    };
    const auto sourceSpec = klogg::livelog::serializeSpec(
        klogg::livelog::sessionSpecFromSessionData( sessionData ) );
    sessionInfo.setOpenFiles(
        targetWindowId,
        { SessionInfo::OpenFile( sessionData.documentId(), 0, {}, "adb_logcat",
                                 sessionData.displayName(), sourceSpec ) } );
    sessionInfo.setCurrentFileIndex( targetWindowId, 0 );
    sessionInfo.save();

    WindowSession windowSession{ appSession, targetWindowId, 0 };
    auto& config = Configuration::get();
    const auto previousMinimizeToTray = config.minimizeToTray();
    config.setMinimizeToTray( false );
    config.save();

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );
    QTest::qWait( 100 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );
    QTimer::singleShot( 0, Qt::PreciseTimer, mainWindow.get(),
                        [ &mainWindow ] { mainWindow->reloadSession(); } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
    REQUIRE( waitUiState( [ & ] {
        auto* crawler = qobject_cast<CrawlerWidget*>( tabArea->currentWidget() );
        return crawler != nullptr && crawler->isFirstLoadDone();
    } ) );
    QTest::qWait( 200 );

    QTimer::singleShot( 0, Qt::PreciseTimer, mainWindow.get(),
                        [ &mainWindow ] { mainWindow->close(); } );
    REQUIRE( waitUiState( [ & ] { return !mainWindow->isVisible(); } ) );

    CHECK_FALSE( QDir{ capturePath }.exists() );
    const auto remainingWindows = SessionInfo::getSynced().windows();
    CHECK_FALSE( remainingWindows.contains( targetWindowId ) );
    CHECK( remainingWindows.contains( survivorWindowId ) );

    config.setMinimizeToTray( previousMinimizeToTray );
    config.save();
}

namespace {
class LiveSaveDialogDriver final : public QObject {
public:
    explicit LiveSaveDialogDriver( QString chosenPath )
        : chosenPath_( std::move( chosenPath ) )
    {
        QApplication::instance()->installEventFilter( this );
    }

    ~LiveSaveDialogDriver() override
    {
        QApplication::instance()->removeEventFilter( this );
    }

    const QStringList& suggestions() const { return suggestions_; }
    const QStringList& warnings() const { return warnings_; }
    bool closed() const { return closed_; }

protected:
    bool eventFilter( QObject* watched, QEvent* event ) override
    {
        if ( event->type() != QEvent::Show ) {
            return false;
        }

        auto* modal = qobject_cast<QWidget*>( watched );
        if ( modal == nullptr || scheduledModal_ == modal ) {
            return false;
        }

        if ( auto* dialog = qobject_cast<QFileDialog*>( modal ) ) {
            scheduledModal_ = dialog;
            suggestions_ = dialog->selectedFiles();
            const QPointer<QFileDialog> guard( dialog );
            QTimer::singleShot( 0, Qt::PreciseTimer, dialog, [ this, guard, dialog ] {
                if ( scheduledModal_ == dialog ) {
                    scheduledModal_.clear();
                }
                if ( guard.isNull() ) {
                    return;
                }
                if ( chosenPath_.isEmpty() ) {
                    guard->reject();
                    closed_ = true;
                }
                else {
                    guard->selectFile( chosenPath_ );
                    closed_ = QMetaObject::invokeMethod( guard, "accept", Qt::DirectConnection );
                }
            } );
        }
        else if ( auto* warning = qobject_cast<QMessageBox*>( modal ) ) { // lint-allow: platform-fragile -- filename-only saves must never need a second modal.
            scheduledModal_ = warning;
            warnings_.append( warning->windowTitle() + QLatin1Char( ':' )
                              + warning->text() + QLatin1Char( ':' )
                              + warning->informativeText() );
            const QPointer<QMessageBox> guard( warning ); // lint-allow: platform-fragile -- queued rejection avoids entering the modal during showEvent.
            QTimer::singleShot( 0, Qt::PreciseTimer, warning, [ this, guard, warning ] {
                if ( scheduledModal_ == warning ) {
                    scheduledModal_.clear();
                }
                if ( !guard.isNull() ) {
                    guard->reject();
                }
            } );
        }
        return false;
    }

private:
    QString chosenPath_;
    QStringList suggestions_;
    QStringList warnings_;
    QPointer<QWidget> scheduledModal_;
    bool closed_ = false;
};

QString exerciseLiveSaveDialog( MainWindow& window, CrawlerWidget* crawler,
                                const QString& expectedSuggestion,
                                const QString& chosenPath = {} )
{
    const auto nativeDialogsDisabled = QCoreApplication::testAttribute( Qt::AA_DontUseNativeDialogs );
    QCoreApplication::setAttribute( Qt::AA_DontUseNativeDialogs, true );
    LiveSaveDialogDriver dialogDriver( chosenPath );
    const auto selectedPath = MainWindowLiveSaveTestAccess::selectOutputPath(
        window, crawler );
    QCoreApplication::setAttribute( Qt::AA_DontUseNativeDialogs, nativeDialogsDisabled );
    INFO( "Unexpected live-save warnings: "
          << dialogDriver.warnings().join( QStringLiteral( " | " ) ).toStdString() );
    REQUIRE( dialogDriver.warnings().isEmpty() );
    REQUIRE( dialogDriver.closed() );
    REQUIRE( dialogDriver.suggestions().size() == 1 );
    CHECK( dialogDriver.suggestions().front().toStdString()
           == expectedSuggestion.toStdString() );
    CHECK( selectedPath == chosenPath );
    return selectedPath;
}

void exerciseLiveCountdownRouting( MainWindow& window, Session& session,
                                   TabbedCrawlerWidget& tabs, CrawlerWidget* crawler,
                                   QMenu& menu, MenuActionChanges& changes )
{
    namespace live = klogg::livecapture;
    auto* controller = session.getLiveLogController( crawler );
    REQUIRE( controller != nullptr );
    auto* info = window.findChild<PathLine*>();
    auto* disconnect = window.findChild<QAction*>( QStringLiteral( "disconnectSourceAction" ) );
    REQUIRE( info != nullptr );
    REQUIRE( disconnect != nullptr );
    const auto current = tabs.currentWidget() == crawler;
    const auto tabIndex = tabs.indexOf( crawler );
    REQUIRE( tabIndex >= 0 );
    klogg::livelog::LiveLogControllerTimeTestAccess time{ *controller };
    const auto failStream = [ & ] {
        controller->streamFailed(
            controller->snapshot().generation,
            live::LiveSourceError{ live::ErrorCategory::Stream, "countdown-route-retry",
                                   live::ErrorScope::Stream, live::RetryPolicy::Backoff,
                                   "Deterministic countdown interruption", {} } );
        REQUIRE( controller->snapshot().source.status == live::SourceStatus::RetryWait );
        REQUIRE( time.scheduler.pending() );
    };
    // Real retry transitions establish a four-second backoff, leaving room for
    // multiple delivered second boundaries before switching into the countdown.
    for ( int attempt = 0; attempt < 2; ++attempt ) {
        failStream();
        time.scheduler.fire( time.clock );
        REQUIRE( controller->snapshot().source.status == live::SourceStatus::OpeningStream );
    }
    failStream();
    REQUIRE( controller->controlPresentation().retryCountdownSeconds == 4 );
    const auto before = controller->controlPresentation();
    const auto deadline = time.scheduler.deadline();
    const auto entries = menu.actions();
    const auto sentinel = QStringLiteral( "countdown-route-sentinel" );
    const auto seedRouteProbes = [ & ] {
        info->setText( sentinel );
        disconnect->setEnabled( !before.disconnectEnabled );
        tabs.setTabToolTip( tabIndex, sentinel );
        changes.added = 0;
        changes.removed = 0;
    };
    const auto checkNoControlWrites = [ & ] {
        CHECK( disconnect->isEnabled() == !before.disconnectEnabled );
        CHECK( tabs.tabToolTip( tabIndex ) == sentinel );
        CHECK( changes.added == 0 );
        CHECK( changes.removed == 0 );
        CHECK( menu.actions() == entries );
        CHECK( time.scheduler.pending() );
        CHECK( time.scheduler.deadline() == deadline );
    };
    const auto countdownText = [ & ]( int seconds ) {
        return QDir::toNativeSeparators( session.getDisplayName( crawler ) )
               + QCoreApplication::translate( "MainWindow", " - Reconnect in %1 seconds..." )
                     .arg( seconds );
    };
    seedRouteProbes();
    time.clock.value = deadline - std::chrono::milliseconds{ 3001 };
    controller->refreshPresentationTime();
    REQUIRE( controller->controlPresentation().retryCountdownSeconds == 4 );
    CHECK( info->text() == sentinel );
    checkNoControlWrites();

    time.clock.value += std::chrono::milliseconds{ 1 };
    controller->refreshPresentationTime(); // Genuine CountdownOnly through the registered route.
    const auto after = controller->controlPresentation();
    REQUIRE( after.sameControlState( before ) );
    REQUIRE( after.retryCountdownSeconds == 3 );
    CHECK( info->text() == ( current ? countdownText( 3 ) : sentinel ) );
    checkNoControlWrites();

    if ( !current ) {
        // Another background tick advances controller state without touching
        // the UI. Switching in must render that current two-second projection.
        time.clock.value += std::chrono::seconds{ 1 };
        controller->refreshPresentationTime();
        REQUIRE( controller->controlPresentation().retryCountdownSeconds == 2 );
        CHECK( info->text() == sentinel );
        checkNoControlWrites();
        tabs.setCurrentWidget( crawler );
        CHECK( info->text() == countdownText( 2 ) );
        CHECK( disconnect->isEnabled() == before.disconnectEnabled );
        CHECK( controller->snapshot().source.status == live::SourceStatus::RetryWait );
        CHECK( time.scheduler.pending() );
        CHECK( time.scheduler.deadline() == deadline );
    }
}

LiveTabStatus liveTabStatus( const TabbedCrawlerWidget& tabs, int index )
{
    const auto* tabBar = tabs.findChild<QTabBar*>();
    REQUIRE( tabBar != nullptr );
    const auto value = tabBar->tabData( index ).toMap().value( QStringLiteral( "liveStatus" ) );
    REQUIRE( value.isValid() );
    return static_cast<LiveTabStatus>( value.toInt() );
}

void exerciseLivePresentation( bool useIos, bool background, int preservationScenario = -1,
                               bool countdown = false )
{
    namespace live = klogg::livecapture;
    CAPTURE( useIos, background, preservationScenario );
    MenuLiveSourceTransportFactory factory;
    auto appSession = std::make_shared<Session>( factory );
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard restoreGuard{ sessionInfo };
    const auto windowIds = sessionInfo.windows();
    const auto windowId = QStringLiteral( "menu-live-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    const auto survivorWindowId = QStringLiteral( "menu-live-survivor-%1" )
                                      .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    sessionInfo.add( windowId );
    for ( const auto& id : windowIds ) {
        sessionInfo.remove( id );
    }
    if ( preservationScenario == 12 ) {
        sessionInfo.add( survivorWindowId );
    }

    std::vector<SessionInfo::OpenFile> files;
    for ( int index = 0; index < 2; ++index ) {
        AdbLogcatSessionData data{
            QStringLiteral( "unused-test-backend" ),
            QStringLiteral( "menu-device-%1" ).arg( index ),
            QStringLiteral( "Menu device %1" ).arg( index ),
            QString{},
            QUuid::createUuid().toString( QUuid::WithoutBraces ),
            QString{},
            useIos ? LiveLogSourceType::IosLogStream : LiveLogSourceType::AdbLogcat,
        };
        if ( preservationScenario == 4 ) {
            data.deviceDescription = useIos ? QStringLiteral( "iPhone 15 Pro (USB)" )
                                            : QStringLiteral( "Pixel 8 (ABC123)" );
        }
        data.autoReconnectEnabled = true;
        data.adbBackend = AdbTransportBackend::SmartSocket;
        if ( preservationScenario == 7 ) {
            data.integrity.gapPossible = true;
            data.integrity.replayPossible = true;
            data.integrity.discardedBytes = 17;
            data.integrity.record( "restored-host-gap", 17 );
        }
        files.emplace_back( data.documentId(), 0, QString{}, data.persistedSourceType(),
                            data.displayName(), klogg::livelog::serializeSpec(
                                                    klogg::livelog::sessionSpecFromSessionData( data ) ) );
    }
    sessionInfo.setOpenFiles( windowId, files );
    sessionInfo.setCurrentFileIndex( windowId, background ? 1 : 0 );
    sessionInfo.save();

    WindowSession windowSession{ appSession, windowId, 0 };
    auto mainWindow = std::make_unique<MainWindow>( windowSession );
    mainWindow->resize( 900, 600 );
    mainWindow->show();
    mainWindow->reloadSession();
    auto* tabs = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( tabs->count() == 2 );
    auto* crawler = qobject_cast<CrawlerWidget*>( tabs->widget( 0 ) );
    auto* otherCrawler = qobject_cast<CrawlerWidget*>( tabs->widget( 1 ) );
    REQUIRE( crawler != nullptr );
    REQUIRE( otherCrawler != nullptr );
    REQUIRE( waitUiState( [ & ] {
        return crawler->isFirstLoadDone() && otherCrawler->isFirstLoadDone();
    } ) );
    QTest::qWait( 200 ); // Retire initial load callbacks before observing the menu.
    tabs->setCurrentIndex( background ? 1 : 0 );
    REQUIRE( tabs->currentWidget() == ( background ? otherCrawler : crawler ) );
    REQUIRE( factory.created.empty() ); // Restore is inert.
    auto* source = appSession->getAdbLogcatSource( crawler );
    auto* controller = appSession->getLiveLogController( crawler );
    REQUIRE( source != nullptr );
    REQUIRE( controller != nullptr );
    REQUIRE( source->reconnectSource() );
    REQUIRE( factory.created.size() == 1u );
    auto* transport = factory.created.front();
    transport->publishConnected();
    REQUIRE( controller->snapshot().source.status == live::SourceStatus::Streaming );
    REQUIRE( transport->startedGeneration == controller->snapshot().generation );

    if ( preservationScenario >= 17 && preservationScenario <= 22 ) {
        using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
        const bool duplicateWhileActive = preservationScenario == 22;
        const bool duplicateBeforeDispatch = preservationScenario == 21 || duplicateWhileActive;
        const bool windowPriority = preservationScenario == 19 || preservationScenario == 20;
        const bool cancelApp = preservationScenario == 18 || preservationScenario == 20
                               || duplicateBeforeDispatch;
        auto* otherSource = appSession->getAdbLogcatSource( otherCrawler );
        auto* otherController = appSession->getLiveLogController( otherCrawler );
        auto* otherData = Access::data( otherCrawler );
        REQUIRE( otherSource != nullptr );
        REQUIRE( otherController != nullptr );
        REQUIRE( otherData != nullptr );
        auto otherSink = otherSource->liveSink();
        REQUIRE( otherSink != nullptr );
        REQUIRE( otherSource->reconnectSource() );
        REQUIRE( factory.created.size() == 2u );
        QPointer<MenuLiveSourceTransport> otherTransport( factory.created.back() );
        otherTransport->publishConnected();
        otherTransport->publishBytes( QByteArrayLiteral( "automatic-preserved\n" ) );
        const auto capturePath = otherSink->captureDirectory();
        REQUIRE( QDir( capturePath ).exists() );
        QTemporaryDir documents;
        REQUIRE( documents.isValid() );
        const auto outputPath = documents.filePath( QStringLiteral( "automatic-output.log" ) );
        REQUIRE( otherSource->bindOutputFile( outputPath, LiveLogSaveAnsiMode::Preserve ) );
        if ( cancelApp || windowPriority ) {
            klogg::LiveStreamFileSinkTestAccess::failOutputForClose( *otherSink,
                                                                     CaptureOutputError::Flush );
        }
        transport->deferStop = true;
        otherTransport->deferStop = !windowPriority;
        auto& config = Configuration::get();
        const auto previousConfirm = config.confirmTabClose();
        const auto previousMinimizeToTray = config.minimizeToTray();
        config.setConfirmTabClose( windowPriority || duplicateBeforeDispatch );
        config.setMinimizeToTray( false );
        int confirmations = 0;
        int failures = 0;
        SafeQSignalSpy windowClosed( mainWindow.get(), &MainWindow::windowClosed );
        const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& dialog ) {
            auto* message = qobject_cast<QMessageBox*>( &dialog ); // lint-allow: platform-fragile -- inspect the injected production dialog; no modal is executed.
            REQUIRE( message != nullptr );
            if ( message->standardButtons() == ( QMessageBox::Yes | QMessageBox::No ) ) { // lint-allow: platform-fragile -- button enums identify the injected confirmation as data.
                ++confirmations;
                MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, otherCrawler );
                MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, otherCrawler );
                if ( windowPriority ) {
                    mainWindow->close();
                    CHECK( MainWindowLiveSaveTestAccess::windowClosePending( *mainWindow ) );
                }
                return static_cast<int>( QDialogButtonBox::No );
            }
            ++failures;
            if ( windowPriority && failures == 1 ) {
                CHECK( MainWindowLiveSaveTestAccess::shutdownActive( *mainWindow ) );
                CHECK_FALSE( MainWindowLiveSaveTestAccess::appAttemptActive( *mainWindow ) );
                CHECK( MainWindowLiveSaveTestAccess::pendingAppCloses( *mainWindow ) == 1 );
                if ( !cancelApp ) {
                    klogg::LiveStreamFileSinkTestAccess::recoverOutputForClose( *otherSink );
                }
            }
            else {
                CHECK_FALSE( MainWindowLiveSaveTestAccess::shutdownActive( *mainWindow ) );
                CHECK( MainWindowLiveSaveTestAccess::appAttemptActive( *mainWindow ) );
            }
            return 2; // Cancel the window or App Preserve attempt, never retry it.
        } };
        if ( duplicateBeforeDispatch ) {
            if ( duplicateWhileActive ) {
                const auto filePath = documents.filePath( QStringLiteral( "unsupported.log" ) );
                QFile file( filePath );
                REQUIRE( file.open( QIODevice::WriteOnly ) );
                REQUIRE( file.write( "line\n" ) == 5 );
                file.close();
                mainWindow->loadFileNonInteractive( filePath );
                auto* fileCrawler = qobject_cast<CrawlerWidget*>( tabs->currentWidget() );
                REQUIRE( fileCrawler != nullptr );
                REQUIRE( waitUiState( [ & ] { return fileCrawler->isFirstLoadDone(); } ) );
                // An early refusal for a document without live services must
                // not stamp an active App identity before a transaction exists.
                CHECK( MainWindowLiveSaveTestAccess::startInvalidClose(
                           *mainWindow, fileCrawler, true ) == std::optional<bool>{ false } );
                CHECK_FALSE( MainWindowLiveSaveTestAccess::appAttemptActive( *mainWindow ) );
                MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, fileCrawler );
                CHECK( tabs->count() == 2 );
            }
            Q_EMIT tabs->tabsCloseRequested( QList<QWidget*>{ crawler } );
            REQUIRE( confirmations == 1 );
            REQUIRE_FALSE( MainWindowLiveSaveTestAccess::batchActive( *mainWindow ) );
            REQUIRE_FALSE( MainWindowLiveSaveTestAccess::transactionActive( *mainWindow ) );
            REQUIRE( MainWindowLiveSaveTestAccess::pendingAppCloses( *mainWindow ) == 1 );
            // No event-loop turn has dispatched the retained request. A new
            // unblocked App request for that same object is the same attempt.
            config.setConfirmTabClose( false );
            MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, otherCrawler );
            REQUIRE( otherTransport->pendingStoppedGeneration );
            if ( duplicateWhileActive ) {
                // Private App-close contract characterization, not a native
                // Interrupted/NoMemory reproduction: the accepted Preserve is
                // held in its actual stop interval while duplicates arrive.
                REQUIRE( MainWindowLiveSaveTestAccess::transactionActive( *mainWindow ) );
                REQUIRE( MainWindowLiveSaveTestAccess::appAttemptActive( *mainWindow ) );
                REQUIRE( otherTransport->stopRequests.size() == 1u );
                // Refusing another startup must leave the existing owner intact.
                CHECK( MainWindowLiveSaveTestAccess::startInvalidClose(
                           *mainWindow, nullptr, true ) == std::optional<bool>{ false } );
                MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, otherCrawler );
                MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, otherCrawler );
                CHECK( MainWindowLiveSaveTestAccess::transactionActive( *mainWindow ) );
                CHECK( otherTransport->pendingStoppedGeneration.has_value() );
                CHECK( otherTransport->stopRequests.size() == 1u );
                MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, crawler );
                CHECK( MainWindowLiveSaveTestAccess::pendingAppCloses( *mainWindow ) == 1 );
            }
            otherTransport->publishStopped();
            if ( duplicateWhileActive ) {
                // A different target's first App request still survives while
                // B's own duplicates coalesce. Reset/completion transfers ownership.
                REQUIRE( waitUiState( [ & ] { return transport->pendingStoppedGeneration.has_value(); } ) );
                CHECK( MainWindowLiveSaveTestAccess::appAttemptActive( *mainWindow ) );
                REQUIRE( transport->stopRequests.size() == 1u );
                CHECK( transport->stopRequests.front().second == live::StopDisposition::SettleAccepted );
                transport->publishStopped();
            }
            REQUIRE( waitUiState( [ & ] {
                return !MainWindowLiveSaveTestAccess::transactionActive( *mainWindow )
                       && MainWindowLiveSaveTestAccess::pendingAppCloses( *mainWindow ) == 0;
            } ) );
            CHECK( failures == 1 );
            CHECK_FALSE( MainWindowLiveSaveTestAccess::appAttemptActive( *mainWindow ) );
            CHECK( tabs->count() == ( duplicateWhileActive ? 1 : 2 ) );
            CHECK( QDir( capturePath ).exists() );
            CHECK( windowClosed.count() == 0 );
            klogg::LiveStreamFileSinkTestAccess::recoverOutputForClose( *otherSink );
            if ( !duplicateWhileActive ) {
                transport->deferStop = false;
            }
            MainWindowLiveSaveTestAccess::closeAllByUser( *mainWindow );
            REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
            mainWindow->close();
            REQUIRE( waitUiState( [ & ] { return !mainWindow->isVisible(); } ) );
            config.setConfirmTabClose( previousConfirm );
            config.setMinimizeToTray( previousMinimizeToTray );
            return;
        }
        if ( windowPriority ) {
            Q_EMIT tabs->tabsCloseRequested( QList<QWidget*>{ crawler } );
            CHECK( confirmations == 1 );
            CHECK( MainWindowLiveSaveTestAccess::windowClosePending( *mainWindow ) );
            config.setConfirmTabClose( false );
            // Before the queued window callback runs, a new real batch takes
            // ownership. The pending window flag must survive that callback.
            Q_EMIT tabs->tabsCloseRequested( QList<QWidget*>{ crawler } );
            REQUIRE( transport->pendingStoppedGeneration );
            QCoreApplication::processEvents();
            CHECK( MainWindowLiveSaveTestAccess::windowClosePending( *mainWindow ) );
            CHECK( MainWindowLiveSaveTestAccess::batchActive( *mainWindow ) );
            CHECK( otherTransport->stopRequests.empty() );
        }
        else {
            Q_EMIT tabs->tabCloseRequested( tabs->indexOf( crawler ) );
            REQUIRE( transport->pendingStoppedGeneration );
            CHECK_FALSE( MainWindowLiveSaveTestAccess::appAttemptActive( *mainWindow ) );
            MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, otherCrawler );
            MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, otherCrawler );
            // The active transaction's own tab will be detached by completion;
            // its queued identity must not close a shifted index afterward.
            MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, crawler );
            CHECK( MainWindowLiveSaveTestAccess::pendingAppCloses( *mainWindow ) == 2 );
            config.setConfirmTabClose( true );
            Q_EMIT tabs->tabCloseRequested( tabs->indexOf( otherCrawler ) );
            CHECK( confirmations == 0 );
            const auto filePath = documents.filePath( QStringLiteral( "immediate.log" ) );
            QFile file( filePath );
            REQUIRE( file.open( QIODevice::WriteOnly ) );
            REQUIRE( file.write( "line\n" ) == 5 );
            file.close();
            mainWindow->loadFileNonInteractive( filePath );
            QPointer<QWidget> fileTab( tabs->currentWidget() );
            MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, fileTab );
            CHECK( tabs->indexOf( fileTab ) < 0 );
            mainWindow->openFolderByPath( documents.path() );
            QPointer<QWidget> folderTab( tabs->currentWidget() );
            REQUIRE( qobject_cast<FolderCrawlerWidget*>( folderTab ) != nullptr );
            MainWindowLiveSaveTestAccess::closeByApp( *mainWindow, folderTab );
            CHECK( tabs->indexOf( folderTab ) < 0 );
            CHECK( tabs->count() == 2 );
            CHECK( confirmations == 0 );
        }
        transport->publishStopped();
        if ( !windowPriority ) {
            REQUIRE( waitUiState( [ & ] { return otherTransport->pendingStoppedGeneration.has_value(); } ) );
            REQUIRE( otherTransport->stopRequests.size() == 1u );
            CHECK( otherTransport->stopRequests.front().second == live::StopDisposition::SettleAccepted );
            CHECK( MainWindowLiveSaveTestAccess::pendingAppCloses( *mainWindow ) == 1 );
            CHECK( MainWindowLiveSaveTestAccess::transactionActive( *mainWindow ) );
            otherTransport->publishStopped();
        }
        REQUIRE( waitUiState( [ & ] {
            return !MainWindowLiveSaveTestAccess::transactionActive( *mainWindow )
                   && !MainWindowLiveSaveTestAccess::batchActive( *mainWindow )
                   && !MainWindowLiveSaveTestAccess::shutdownActive( *mainWindow )
                   && MainWindowLiveSaveTestAccess::pendingAppCloses( *mainWindow ) == 0;
        } ) );
        CHECK( failures == ( windowPriority ? ( cancelApp ? 2 : 1 ) : ( cancelApp ? 1 : 0 ) ) );
        CHECK( tabs->count() == ( cancelApp ? 1 : 0 ) );
        CHECK( QDir( capturePath ).exists() ); // App never commits User Discard.
        CHECK( windowClosed.count() == 0 );
        CHECK( mainWindow->isVisible() );
        if ( cancelApp ) {
            config.setConfirmTabClose( false );
            klogg::LiveStreamFileSinkTestAccess::recoverOutputForClose( *otherSink );
            // Cancellation resumed a fresh transport. A later User close is a
            // distinct request, not an automatically repeated Preserve attempt.
            Q_EMIT tabs->tabCloseRequested( tabs->indexOf( otherCrawler ) );
            REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
        }
        config.setConfirmTabClose( false );
        mainWindow->close();
        REQUIRE( waitUiState( [ & ] { return !mainWindow->isVisible(); } ) );
        config.setConfirmTabClose( previousConfirm );
        config.setMinimizeToTray( previousMinimizeToTray );
        return;
    }

    if ( preservationScenario == 16 ) {
        using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
        auto* data = Access::data( crawler );
        auto* info = mainWindow->findChild<PathLine*>();
        auto* disconnect
            = mainWindow->findChild<QAction*>( QStringLiteral( "disconnectSourceAction" ) );
        REQUIRE( data != nullptr );
        REQUIRE( info != nullptr );
        REQUIRE( disconnect != nullptr );

        transport->publishBytes( QByteArrayLiteral( "partial" ) );
        transport->acceptedStopTail = QByteArrayLiteral( " tail\n" );
        disconnect->trigger();

        REQUIRE( waitUiState( [ & ] {
            return controller->snapshot().source.status == live::SourceStatus::Stopped;
        } ) );
        REQUIRE( transport->stopRequests.size() == 1u );
        CHECK( transport->stopRequests.front().second == live::StopDisposition::SettleAccepted );
        CHECK( data->getLineString( 0_lnum ) == QStringLiteral( "partial tail" ) );
        const auto presentation = controller->controlPresentation();
        CHECK( presentation.integrity.discardedBytes == 0u );
        CHECK_FALSE( presentation.integrity.gapPossible );
        CHECK_FALSE( presentation.integrity.replayPossible );
        CHECK_FALSE( info->text().contains( QStringLiteral( "Capture integrity warning:" ) ) );
        CHECK_FALSE( tabs->tabToolTip( 0 ).contains( QStringLiteral( "Capture integrity:" ) ) );

        mainWindow->close();
        return;
    }

    if ( preservationScenario == 15 ) {
        using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
        auto* data = Access::data( crawler );
        REQUIRE( data != nullptr );
        auto sink = source->liveSink();
        REQUIRE( sink != nullptr );
        if ( LogDataManagedTimerTestAccess::pending( *data ) ) {
            LogDataManagedTimerTestAccess::deliver( *data );
        }
        Access::resetPresentationCounts( crawler );

        if ( background ) {
            REQUIRE_FALSE( Access::presentationActive( crawler ) );
            const auto linesBefore = data->getNbLine();
            transport->publishBytes( QByteArrayLiteral( "background-old\n" ) );
            REQUIRE( data->getNbLine() == linesBefore + 1_lcount );
            LogDataManagedTimerTestAccess::deliver( *data );
            CHECK( Access::presentationRefreshCount( crawler ) == 0 );
            CHECK( Access::viewRefreshCount( crawler ) == 0 );

            auto* search = crawler->findChild<SearchToolbar*>();
            REQUIRE( search != nullptr );
            search->setAutoRefresh( true );
            search->searchLineEdit()->setEditText( QStringLiteral( "needle" ) );
            search->searchButton()->click();
            REQUIRE( waitUiState( [ & ] { return search->stopButton()->isHidden(); } ) );
            Access::resetPresentationCounts( crawler );

            transport->publishBytes( QByteArrayLiteral( "needle-in-background\n" ) );
            LogDataManagedTimerTestAccess::deliver( *data );
            REQUIRE( waitUiState( [ & ] { return Access::matches( crawler ) == 1_lcount; } ) );
            CHECK( Access::presentationRefreshCount( crawler ) == 0 );
            CHECK( Access::viewRefreshCount( crawler ) == 0 );

            sink->setRollingLimits( 16, 1 );
            transport->publishBytes( QByteArrayLiteral( "truncated-a\n" ) );
            transport->publishBytes( QByteArrayLiteral( "truncated-b\n" ) );
            CHECK( data->getNbLine() == 1_lcount );
            LogDataManagedTimerTestAccess::deliver( *data );
            CHECK( Access::presentationRefreshCount( crawler ) == 0 );
            CHECK( Access::viewRefreshCount( crawler ) == 0 );

            Access::queuePresentationRefresh( crawler, false );
            Access::queuePresentationRefresh( crawler, false );
            Access::queuePresentationRefresh( crawler, true );
            Access::queuePresentationRefresh( crawler, true );
            tabs->setCurrentWidget( crawler );
            REQUIRE( Access::presentationActive( crawler ) );
            REQUIRE( Access::presentationCatchUpPending( crawler ) );
            Access::flushPresentationCatchUp( crawler );
            CHECK( Access::presentationRefreshCount( crawler ) == 1 );
            CHECK( Access::searchCatchUpCount( crawler ) <= 1 );
        }
        else {
            REQUIRE( Access::presentationActive( crawler ) );
            QWidget focusSink;
            focusSink.show();
            focusSink.activateWindow();
            QCoreApplication::processEvents();
            CHECK( Access::presentationActive( crawler ) );

            mainWindow->hide();
            QCoreApplication::processEvents();
            REQUIRE_FALSE( Access::presentationActive( crawler ) );
            const auto hiddenLinesBefore = data->getNbLine();
            transport->publishBytes( QByteArrayLiteral( "hidden-model-update\n" ) );
            REQUIRE( data->getNbLine() == hiddenLinesBefore + 1_lcount );
            LogDataManagedTimerTestAccess::deliver( *data );
            Access::queuePresentationRefresh( crawler, false );
            Access::queuePresentationRefresh( crawler, false );
            CHECK( Access::presentationRefreshCount( crawler ) == 0 );
            CHECK( Access::viewRefreshCount( crawler ) == 0 );
            mainWindow->show();
            QCoreApplication::processEvents();
            REQUIRE( Access::presentationActive( crawler ) );
            REQUIRE( Access::presentationCatchUpPending( crawler ) );
            Access::flushPresentationCatchUp( crawler );
            CHECK( Access::presentationRefreshCount( crawler ) == 1 );

            Access::resetPresentationCounts( crawler );
            mainWindow->setWindowState( Qt::WindowMinimized );
            QCoreApplication::processEvents();
            REQUIRE_FALSE( Access::presentationActive( crawler ) );
            const auto minimizedLinesBefore = data->getNbLine();
            transport->publishBytes( QByteArrayLiteral( "minimized-model-update\n" ) );
            REQUIRE( data->getNbLine() == minimizedLinesBefore + 1_lcount );
            LogDataManagedTimerTestAccess::deliver( *data );
            Access::queuePresentationRefresh( crawler, false );
            Access::queuePresentationRefresh( crawler, true );
            CHECK( Access::presentationRefreshCount( crawler ) == 0 );
            CHECK( Access::viewRefreshCount( crawler ) == 0 );
            mainWindow->setWindowState( Qt::WindowNoState );
            mainWindow->show();
            QCoreApplication::processEvents();
            REQUIRE( Access::presentationActive( crawler ) );
            REQUIRE( Access::presentationCatchUpPending( crawler ) );
            Access::flushPresentationCatchUp( crawler );
            CHECK( Access::presentationRefreshCount( crawler ) == 1 );
            CHECK( Access::searchCatchUpCount( crawler ) <= 1 );
        }

        controller->stopRequested( live::StopDisposition::DiscardPending );
        mainWindow->close();
        return;
    }

    if ( preservationScenario == 12 ) {
        CHECK( MainWindowLiveSaveTestAccess::startInvalidClose( *mainWindow )
               == std::optional<bool>{ false } );
        using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
        auto* firstData = Access::data( crawler );
        auto* secondData = Access::data( otherCrawler );
        auto* secondSource = appSession->getAdbLogcatSource( otherCrawler );
        auto* secondController = appSession->getLiveLogController( otherCrawler );
        REQUIRE( firstData != nullptr );
        REQUIRE( secondData != nullptr );
        REQUIRE( secondSource != nullptr );
        REQUIRE( secondController != nullptr );
        REQUIRE( secondSource->reconnectSource() );
        REQUIRE( factory.created.size() == 2u );
        auto* secondTransport = factory.created.back();
        secondTransport->publishConnected();
        REQUIRE( secondController->snapshot().source.status == live::SourceStatus::Streaming );

        auto firstSink = source->liveSink();
        auto secondSink = secondSource->liveSink();
        REQUIRE( firstSink != nullptr );
        REQUIRE( secondSink != nullptr );
        transport->publishBytes( QByteArrayLiteral( "first-must-survive-cancel\n" ) );
        secondTransport->publishBytes( QByteArrayLiteral( "second-must-survive-cancel\n" ) );
        const auto firstCapturePath = firstSink->captureDirectory();
        const auto secondCapturePath = secondSink->captureDirectory();
        REQUIRE( QDir( firstCapturePath ).exists() );
        REQUIRE( QDir( secondCapturePath ).exists() );
        QTemporaryDir outputs;
        REQUIRE( outputs.isValid() );
        const auto secondOutputPath = outputs.filePath( QStringLiteral( "second-output.log" ) );
        REQUIRE( secondSource->bindOutputFile( secondOutputPath, LiveLogSaveAnsiMode::Strip ) );
        klogg::LiveStreamFileSinkTestAccess::failOutputForClose( *secondSink,
                                                                 CaptureOutputError::Flush );

        auto& config = Configuration::get();
        const auto previousMinimizeToTray = config.minimizeToTray();
        config.setMinimizeToTray( false );
        bool cancelled = false;
        // Decide through the injectable dialog boundary (Retry=1, Cancel=2,
        // Close Anyway=3): no real modal is shown, so the decision cannot
        // race QMessageBox::showEvent on slow 32-bit offscreen runners.
        const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
            cancelled = true;
            return 2; // Cancel
        } };
        mainWindow->close();
        REQUIRE( waitUiState( [ & ] { return cancelled; } ) );
        REQUIRE( waitUiState( [ & ] {
            return controller->snapshot().runIntent == live::RunIntent::Running
                   && secondController->snapshot().runIntent == live::RunIntent::Running
                   && factory.created.size() >= 4u;
        } ) );
        REQUIRE( tabs->count() == 2 );
        CHECK( firstData->getNbLine() > 0_lcount );
        CHECK( secondData->getNbLine() > 0_lcount );
        CHECK( QDir( firstCapturePath ).exists() );
        CHECK( QDir( secondCapturePath ).exists() );

        klogg::LiveStreamFileSinkTestAccess::recoverOutputForClose( *secondSink );
        mainWindow->close();
        REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
        CHECK_FALSE( QDir( firstCapturePath ).exists() );
        CHECK_FALSE( QDir( secondCapturePath ).exists() );
        config.setMinimizeToTray( previousMinimizeToTray );
        return;
    }

    auto* menu = mainWindow->findChild<QMenu*>( QStringLiteral( "openedFilesMenu" ) );
    REQUIRE( menu != nullptr );
    REQUIRE( menu->actions().size() == 4 ); // Selector, separator, two live documents.
    MenuActionChanges changes;
    menu->installEventFilter( &changes );
    QPointer<QAction> firstEntry{ menu->actions().at( 2 ) };
    QPointer<QAction> secondEntry{ menu->actions().at( 3 ) };
    REQUIRE( firstEntry != nullptr );
    REQUIRE( secondEntry != nullptr );

    if ( preservationScenario >= 0 ) {
        QTemporaryDir documents;
        REQUIRE( documents.isValid() );
        const auto filePath = documents.filePath( "visible.log" );
        QFile file{ filePath };
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( "current file\n" ) == 13 );
        file.close();
        if ( preservationScenario == 2 ) {
            mainWindow->loadFileNonInteractive( filePath );
            auto* fileCrawler = qobject_cast<CrawlerWidget*>( tabs->currentWidget() );
            REQUIRE( fileCrawler != nullptr );
            REQUIRE( waitUiState( [ & ] { return fileCrawler->isFirstLoadDone(); } ) );
            QTest::qWait( 200 );
        }
        else if ( preservationScenario == 3 ) {
            mainWindow->openFolderByPath( documents.path() );
            REQUIRE( qobject_cast<FolderCrawlerWidget*>( tabs->currentWidget() ) != nullptr );
            QTest::qWait( 200 );
        }
        else {
            tabs->setCurrentIndex( preservationScenario == 1 ? 1 : 0 );
        }
        if ( countdown ) {
            exerciseLiveCountdownRouting( *mainWindow, *appSession, *tabs, crawler, *menu, changes );
            menu->removeEventFilter( &changes );
            mainWindow->close();
            return;
        }
        if ( preservationScenario == 5 ) {
            using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
            auto* data = Access::data( crawler );
            REQUIRE( data != nullptr );
            auto sink = source->liveSink();
            REQUIRE( sink != nullptr );
            if ( LogDataManagedTimerTestAccess::pending( *data ) ) {
                LogDataManagedTimerTestAccess::deliver( *data );
            }
            sink->setRollingLimits( 12, 2 );
            const auto rollingOutputPath = documents.filePath( "rolling-follow.log" );
            REQUIRE( source->bindOutputFile( rollingOutputPath, LiveLogSaveAnsiMode::Preserve ) );
            transport->publishBytes( QByteArrayLiteral( "old-000\n" ) );
            transport->publishBytes( QByteArrayLiteral( "old-001\n" ) );
            LogDataManagedTimerTestAccess::deliver( *data );
            REQUIRE( data->getNbLine() == 1_lcount );
            auto* search = crawler->findChild<SearchToolbar*>();
            REQUIRE( search != nullptr );
            search->setAutoRefresh( true );
            search->searchLineEdit()->setEditText( QStringLiteral( "new" ) );
            search->searchButton()->click();
            REQUIRE( waitUiState( [ & ] { return search->stopButton()->isHidden(); } ) );
            REQUIRE( Access::matches( crawler ) == 0_lcount );
            auto* follow = mainWindow->findChild<QAction*>( QStringLiteral( "followAction" ) );
            REQUIRE( follow != nullptr );
            follow->setChecked( true );
            REQUIRE( crawler->isFollowEnabled() );
            SafeQSignalSpy completed{ crawler, &CrawlerWidget::loadingFinished };
            transport->publishBytes( QByteArrayLiteral( "new-002\n" ) );
            REQUIRE( data->getNbLine() == 1_lcount );
            REQUIRE( LogDataManagedTimerTestAccess::pending( *data ) );
            REQUIRE( completed.count() == 0 );
            LogDataManagedTimerTestAccess::deliver( *data );
            REQUIRE( waitUiState( [ & ] { return Access::matches( crawler ) == 1_lcount; } ) );
            CHECK( completed.count() == 1 );
            CHECK( crawler->isFollowEnabled() );
            CHECK( follow->isChecked() );
            INFO( "Copied main-view text: " << Access::mainText( crawler ).toStdString() );
            CHECK( Access::mainText( crawler )
                       .replace( QStringLiteral( "\r\n" ), QStringLiteral( "\n" ) )
                   == QStringLiteral( "new-002" ) );
            QFile rotatedBackup( rollingOutputPath + QStringLiteral( ".0" ) );
            REQUIRE( rotatedBackup.open( QIODevice::ReadOnly ) );
            CHECK( rotatedBackup.readAll() == QByteArrayLiteral( "old-001\n" ) );
            QTest::qWait( 200 ); // Retire the actual search/load completion before teardown.
            menu->removeEventFilter( &changes );
            controller->stopRequested( live::StopDisposition::DiscardPending );
            mainWindow->close();
            return;
        }

        auto* info = mainWindow->findChild<PathLine*>();
        auto* disconnect = mainWindow->findChild<QAction*>( QStringLiteral( "disconnectSourceAction" ) );
        REQUIRE( info != nullptr );
        REQUIRE( disconnect != nullptr );
        if ( preservationScenario == 14 ) {
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Connected );
            CHECK_FALSE( info->text().contains( QStringLiteral( "Capture integrity warning:" ) ) );
            CHECK_FALSE( tabs->tabToolTip( 0 ).contains( QStringLiteral( "Capture integrity:" ) ) );

            controller->captureHealthChanged(
                false,
                live::LiveSourceError{ live::ErrorCategory::Capture,
                                       "capture-persistence-degraded",
                                       live::ErrorScope::Capture, live::RetryPolicy::Never,
                                       "Capture spool persistence is degraded.", {} } );
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Connected );
            CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "currently degraded" ) ) );
            controller->captureHealthChanged( true );

            controller->outputBindingChanged(
                live::OutputBindingState::Degraded,
                live::LiveSourceError{ live::ErrorCategory::Capture, "output-write-failed",
                                       live::ErrorScope::Capture, live::RetryPolicy::Never,
                                       "The output file could not be written.", {} } );
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Connected );
            CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "Output error:" ) ) );
            controller->outputBindingChanged( live::OutputBindingState::Healthy );

            controller->streamFailed(
                controller->snapshot().generation,
                live::LiveSourceError{ live::ErrorCategory::Stream, "presentation-retry",
                                       live::ErrorScope::Stream, live::RetryPolicy::Backoff,
                                       "Deterministic stream interruption", {} } );
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Reconnecting );
            controller->stopRequested( live::StopDisposition::SettleAccepted );
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Disconnected );

            menu->removeEventFilter( &changes );
            mainWindow->close();
            return;
        }
        if ( preservationScenario == 8 ) {
            using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
            auto* data = Access::data( crawler );
            REQUIRE( data != nullptr );
            auto sink = source->liveSink();
            REQUIRE( sink != nullptr );
            transport->publishBytes( QByteArrayLiteral( "user-close-preserved-until-stop\n" ) );
            const auto capturePath = sink->captureDirectory();
            REQUIRE( QDir( capturePath ).exists() );
            transport->deferStop = true;
            auto& config = Configuration::get();
            const auto previousConfirm = config.confirmTabClose();
            config.setConfirmTabClose( false );
            auto* close = mainWindow->findChild<QAction*>( QStringLiteral( "closeAction" ) );
            REQUIRE( close != nullptr );
            close->trigger();
            CHECK( tabs->count() == 2 );
            CHECK( appSession->openedDocuments().size() == 2 );
            CHECK_FALSE( source->isInputTerminated() );
            CHECK( data->getNbLine() > 0_lcount );
            transport->publishStopped();
            REQUIRE( waitUiState( [ & ] { return tabs->count() == 1; } ) );
            CHECK( appSession->openedDocuments().size() == 1 );
            CHECK_FALSE( QDir( capturePath ).exists() );
            config.setConfirmTabClose( previousConfirm );
            menu->removeEventFilter( &changes );
            mainWindow->close();
            REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
            return;
        }
        if ( preservationScenario >= 9 && preservationScenario <= 11 ) {
            using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
            auto* data = Access::data( crawler );
            REQUIRE( data != nullptr );
            auto sink = source->liveSink();
            REQUIRE( sink != nullptr );
            const auto outputPath = documents.filePath( QStringLiteral( "discard-flush.log" ) );
            REQUIRE( source->bindOutputFile( outputPath, LiveLogSaveAnsiMode::Preserve ) );
            transport->publishBytes( QByteArrayLiteral( "must-survive-safe-decision\n" ) );
            const auto capturePath = sink->captureDirectory();
            REQUIRE( QDir( capturePath ).exists() );
            klogg::LiveStreamFileSinkTestAccess::failOutputForClose( *sink,
                                                                     CaptureOutputError::Flush );

            auto& config = Configuration::get();
            const auto previousConfirm = config.confirmTabClose();
            config.setConfirmTabClose( false );
            bool decisionMade = false;
            // Decide through the injectable dialog boundary: production
            // returns the same explicit decision codes from the real exec(),
            // and no modal is ever shown here. A real offscreen modal on slow
            // 32-bit runners can crash inside QMessageBox::showEvent, so the
            // decision path must not depend on showing it.
            const klogg::ui::ScopedDialogHandler dialogHandler{ [ & ]( QDialog& ) {
                decisionMade = true;
                if ( preservationScenario == 10 ) {
                    klogg::LiveStreamFileSinkTestAccess::recoverOutputForClose( *sink );
                    return 1; // Retry
                }
                return preservationScenario == 9 ? 2 // Cancel
                                                 : 3; // Close Anyway
            } };
            auto* close = mainWindow->findChild<QAction*>( QStringLiteral( "closeAction" ) );
            REQUIRE( close != nullptr );
            close->trigger();
            REQUIRE( waitUiState( [ & ] { return decisionMade; } ) );
            config.setConfirmTabClose( previousConfirm );
            menu->removeEventFilter( &changes );

            if ( preservationScenario == 9 ) {
                REQUIRE( tabs->count() == 2 );
                CHECK( appSession->openedDocuments().size() == 2 );
                CHECK( QDir( capturePath ).exists() );
                CHECK( data->getNbLine() > 0_lcount );
                REQUIRE( waitUiState( [ & ] {
                    return controller->snapshot().runIntent == live::RunIntent::Running
                           && factory.created.size() >= 2;
                } ) );
                klogg::LiveStreamFileSinkTestAccess::recoverOutputForClose( *sink );
                controller->stopRequested( live::StopDisposition::DiscardPending );
            }
            else {
                REQUIRE( waitUiState( [ & ] { return tabs->count() == 1; } ) );
                CHECK( appSession->openedDocuments().size() == 1 );
                CHECK_FALSE( QDir( capturePath ).exists() );
            }
            mainWindow->close();
            return;
        }
        if ( preservationScenario == 7 ) {
            REQUIRE( controller->controlPresentation().integrity.gapPossible );
            REQUIRE( controller->controlPresentation().integrity.replayPossible );
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Connected );
            CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "Capture integrity:" ) ) );
            CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "gaps" ) ) );
            CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "replayed" ) ) );
            CHECK( info->text().contains( QStringLiteral( "Capture integrity warning:" ) ) );

            controller->captureHealthChanged(
                false,
                live::LiveSourceError{ live::ErrorCategory::Capture,
                                       "capture-persistence-degraded",
                                       live::ErrorScope::Capture, live::RetryPolicy::Never,
                                       "Capture spool persistence is degraded.", {} } );
            CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "currently degraded" ) ) );
            controller->captureHealthChanged( true );
            CHECK_FALSE( tabs->tabToolTip( 0 ).contains( QStringLiteral( "currently degraded" ) ) );
            CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "degraded earlier" ) ) );
            CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "gaps" ) ) );
            CHECK( controller->controlPresentation().integrity.discardedBytes == 17 );
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Connected );

            controller->streamFailed(
                controller->snapshot().generation,
                live::LiveSourceError{ live::ErrorCategory::Stream, "integrity-retry",
                                       live::ErrorScope::Stream, live::RetryPolicy::Backoff,
                                       "Deterministic stream interruption", {} } );
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Reconnecting );
            controller->stopRequested( live::StopDisposition::SettleAccepted );
            CHECK( liveTabStatus( *tabs, 0 ) == LiveTabStatus::Disconnected );

            menu->removeEventFilter( &changes );
            mainWindow->close();
            return;
        }
        const auto current = tabs->currentWidget() == crawler;
        const auto sentinel = QStringLiteral( "presentation-route-sentinel" );
        const auto seedRouteProbes = [ & ] {
            // Deliberately diverge the actual widgets from their model. A redundant
            // route would now perform an observable write; idempotent guards cannot
            // hide it behind an unchanged final text/icon/action value.
            info->setText( sentinel );
            disconnect->setEnabled( false ); // The emitting source is streaming (enabled).
            tabs->setTabToolTip( 0, sentinel );
            changes.added = 0;
            changes.removed = 0;
        };
        seedRouteProbes();
        transport->publishBytes( QByteArrayLiteral( "preserved\n" ) );
        CHECK( info->text() == sentinel );
        CHECK_FALSE( disconnect->isEnabled() );
        CHECK( tabs->tabToolTip( 0 ) == sentinel );
        CHECK( changes.added == 0 );
        CHECK( changes.removed == 0 );

        auto error = live::LiveSourceError{ live::ErrorCategory::Capture, "unknown-output",
                                            live::ErrorScope::Capture, live::RetryPolicy::Never,
                                            "first output diagnostic", {} };
        controller->outputBindingChanged( live::OutputBindingState::Degraded, error );
        CHECK( ( current ? info->text().startsWith( appSession->getDisplayName( crawler ) )
                         : info->text() == sentinel ) );
        CHECK( disconnect->isEnabled() == current );
        CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "first output diagnostic" ) ) );
        CHECK( changes.added == 0 );
        CHECK( changes.removed == 0 );
        seedRouteProbes();
        error.message = "replacement diagnostic";
        controller->outputBindingChanged( live::OutputBindingState::Degraded, error );
        CHECK( ( current ? info->text().startsWith( appSession->getDisplayName( crawler ) )
                         : info->text() == sentinel ) );
        CHECK( tabs->tabToolTip( 0 ).contains( QStringLiteral( "replacement diagnostic" ) ) );
        CHECK( disconnect->isEnabled() == current );
        CHECK( changes.added == 0 );
        CHECK( changes.removed == 0 );
        controller->outputBindingChanged( live::OutputBindingState::Healthy );
        CHECK_FALSE( tabs->tabToolTip( 0 ).contains( QStringLiteral( "Output error:" ) ) );

        if ( preservationScenario == 4 ) {
            const auto savedPath = documents.filePath( "chosen log (keep).log" );
            const auto expectedSuggestion = QDir::home().filePath(
                useIos ? QStringLiteral( "iPhone-15-Pro-USB.log" )
                       : QStringLiteral( "Pixel-8-ABC123.log" ) );
            const auto displayName = appSession->getDisplayName( crawler );
            auto* save = mainWindow->findChild<QAction*>( QStringLiteral( "saveCurrentLiveLogPreserveAnsiAction" ) );
            auto* saveStripped = mainWindow->findChild<QAction*>( QStringLiteral( "saveCurrentLiveLogStripAnsiAction" ) );
            REQUIRE( save != nullptr );
            REQUIRE( saveStripped != nullptr );

            // Keep this test at the filename-dialog boundary. Integrity
            // confirmation and existing-file cutovers have independent coverage
            // and must not be combined into one nested-modal stress scenario.
            REQUIRE( save->isEnabled() );
            REQUIRE( saveStripped->isEnabled() );
            exerciseLiveSaveDialog( *mainWindow, crawler, expectedSuggestion );
            CHECK( source->sessionData().boundOutputFile.isEmpty() );
            CHECK_FALSE( QFile::exists( savedPath ) );
            CHECK( appSession->getDisplayName( crawler ) == displayName );
            const auto selectedPath = exerciseLiveSaveDialog(
                *mainWindow, crawler, expectedSuggestion, savedPath );
            REQUIRE( selectedPath == savedPath );
            auto* exportService = appSession->getLiveLogExportService( crawler );
            REQUIRE( exportService != nullptr );
            MainWindowLiveSaveTestAccess::start(
                *mainWindow, crawler, selectedPath,
                LiveLogSaveAnsiMode::Preserve );

            auto* progress = mainWindow->findChild<QProgressDialog*>(
                QStringLiteral( "liveLogExportProgress" ) );
            REQUIRE( progress != nullptr );
            QPointer<QProgressDialog> progressGuard{ progress };
            SafeQSignalSpy progressDestroyed{ progress, &QObject::destroyed };
            const auto job = exportService->activeJob();
            REQUIRE( job != nullptr );
            QObject completionContext;
            std::optional<klogg::livelog::LiveLogExportResult> completion;
            bool bindingWasVisibleAtCompletion = false;
            bool progressWasClosedAtCompletion = false;
            job->onFinished(
                &completionContext,
                [ & ]( klogg::livelog::LiveLogExportResult result ) {
                    completion = result;
                    bindingWasVisibleAtCompletion = source->hasActiveOutputBinding(
                        savedPath, LiveLogSaveAnsiMode::Preserve );
                    progressWasClosedAtCompletion
                        = progressGuard.isNull() || !progressGuard->isVisible();
                } );

            REQUIRE( waitUiState( [ & ] { return completion.has_value(); } ) );
            REQUIRE( *completion == klogg::livelog::LiveLogExportResult::Succeeded );
            REQUIRE( job->isFinished() );
            CHECK( bindingWasVisibleAtCompletion );
            CHECK( progressWasClosedAtCompletion );
            REQUIRE( source->sessionData().boundOutputFile == savedPath );

            if ( !progressGuard.isNull() ) {
                QCoreApplication::sendPostedEvents( progressGuard, QEvent::DeferredDelete );
            }
            if ( !progressGuard.isNull() ) {
                REQUIRE( progressDestroyed.safeWait( 500 ) );
            }
            REQUIRE( progressGuard.isNull() );
            CHECK( mainWindow->findChild<QProgressDialog*>(
                       QStringLiteral( "liveLogExportProgress" ) )
                   == nullptr );

            CHECK( appSession->getAssociatedPath( crawler ) == savedPath );
            CHECK( info->text().startsWith( QDir::toNativeSeparators( savedPath ) ) );
            CHECK( QDir::toNativeSeparators( appSession->getAssociatedPath( crawler ) )
                   == QDir::toNativeSeparators( savedPath ) );
            INFO( "Saved tab tooltip: " << tabs->tabToolTip( 0 ).toStdString() );
            CHECK( tabs->tabToolTip( 0 ) == QDir::toNativeSeparators( savedPath ) );
            REQUIRE( changes.added > 0 );
            REQUIRE( changes.removed > 0 );
            const auto savedEntries = menu->actions();
            CHECK( std::any_of( savedEntries.begin(), savedEntries.end(), [ & ]( const auto* action ) {
                return action->toolTip() == savedPath;
            } ) );
        }
        else if ( preservationScenario == 13 ) {
            const auto savedPath = documents.filePath( "same-path-cutover.log" );
            auto* exportService = appSession->getLiveLogExportService( crawler );
            REQUIRE( exportService != nullptr );
            int exportWarnings = 0;
            [[maybe_unused]] const klogg::ui::ScopedMessageHandler messageHandler{
                [ &exportWarnings ]( klogg::ui::MessageKind kind, QWidget*,
                                     const QString&, const QString& ) {
                    if ( kind == klogg::ui::MessageKind::Warning ) {
                        ++exportWarnings;
                    }
                }
            };
            const auto startExport = [ & ]( LiveLogSaveAnsiMode ansiMode ) {
                const auto previousJob = exportService->activeJob();
                MainWindowLiveSaveTestAccess::start( *mainWindow, crawler,
                                                     savedPath, ansiMode );
                REQUIRE( waitUiState( [ & ] {
                    const auto active = exportService->activeJob();
                    return active != nullptr && active != previousJob
                           && active->isFinished();
                } ) );
                const auto completedJob = exportService->activeJob();
                REQUIRE( completedJob != nullptr );
                REQUIRE( completedJob->result()
                         == klogg::livelog::LiveLogExportResult::Succeeded );
                REQUIRE( waitUiState( [ & ] {
                    return source->hasActiveOutputBinding( savedPath, ansiMode );
                } ) );
                CHECK( exportWarnings == 0 );
                return completedJob;
            };

            auto completedPreserveJob
                = startExport( LiveLogSaveAnsiMode::Preserve );
            REQUIRE( source->hasActiveOutputBinding(
                savedPath, LiveLogSaveAnsiMode::Preserve ) );
            std::weak_ptr<klogg::livelog::LiveLogExportJob> previousJob
                = completedPreserveJob;
            completedPreserveJob.reset();
            auto completedStripJob
                = startExport( LiveLogSaveAnsiMode::Strip );
            REQUIRE( source->hasActiveOutputBinding(
                savedPath, LiveLogSaveAnsiMode::Strip ) );
            REQUIRE( waitUiState( [ &previousJob ] {
                return previousJob.expired();
            } ) );
            completedStripJob.reset();

            auto sink = source->liveSink();
            REQUIRE( sink != nullptr );
            klogg::LiveStreamFileSinkTestAccess::degradeStrippedOutputBinding(
                *sink, CaptureOutputError::Write );
            REQUIRE( sink->outputError() == CaptureOutputError::Write );
            REQUIRE_FALSE( source->hasActiveOutputBinding(
                savedPath, LiveLogSaveAnsiMode::Strip ) );
            startExport( LiveLogSaveAnsiMode::Strip );
            CHECK_FALSE( sink->outputError().has_value() );
            REQUIRE( source->hasActiveOutputBinding(
                savedPath, LiveLogSaveAnsiMode::Strip ) );

            startExport( LiveLogSaveAnsiMode::Preserve );
            REQUIRE( source->hasActiveOutputBinding(
                savedPath, LiveLogSaveAnsiMode::Preserve ) );
            CHECK( source->sessionData().boundOutputFile == savedPath );
            transport->publishBytes( QByteArrayLiteral( "saved tail\n" ) );
            source->disconnectSource();
            QFile saved{ savedPath };
            REQUIRE( saved.open( QIODevice::ReadOnly ) );
            CHECK( saved.readAll()
                   == QByteArrayLiteral( "preserved\nsaved tail\n" ) );
        }
        menu->removeEventFilter( &changes );
        controller->stopRequested( live::StopDisposition::DiscardPending );
        mainWindow->close();
        return;
    }

    uint64_t initialBytes = 0;
    uint64_t initialLines = 0;
    QDateTime modified;
    appSession->getFileInfo( crawler, &initialBytes, &initialLines, &modified );
    REQUIRE_FALSE( logging::needLogging( QtInfoMsg ) );
    REQUIRE_FALSE( logging::needLogging( QtDebugMsg ) );
    constexpr int BatchCount = 64;
    QElapsedTimer elapsed;
    elapsed.start();
    const auto cpuStart = std::clock();
    for ( int batch = 0; batch < BatchCount; ++batch ) {
        transport->publishBytes( QByteArray::number( batch ).rightJustified( 63, '0' ) + '\n' );
    }
    const auto cpuTicks = std::clock() - cpuStart;
    const auto elapsedNs = elapsed.nsecsElapsed();
    uint64_t bytes = 0;
    uint64_t lines = 0;
    appSession->getFileInfo( crawler, &bytes, &lines, &modified );
    REQUIRE( bytes == initialBytes + 4096u );
    REQUIRE( lines == initialLines + 64u );
    REQUIRE( controller->snapshot().source.status == live::SourceStatus::Streaming );
    if ( qEnvironmentVariableIsSet( "KLOGG_MEASURE_LIVE_PRESENTATION" ) ) {
        std::fprintf( stderr,
                      "LIVE_REPLAY ios=%d background=%d batches=64 bytes=4096 lines=64 "
                      "window=900x600 shown=1 output=unbound info_logging=0 debug_logging=0 "
                      "follow=%d added=%d removed=%d cpu_ticks=%lld clocks_per_sec=%lld elapsed_ns=%lld\n",
                      static_cast<int>( useIos ), static_cast<int>( background ),
                      static_cast<int>( crawler->isFollowEnabled() ), changes.added, changes.removed,
                      static_cast<long long>( cpuTicks ), static_cast<long long>( CLOCKS_PER_SEC ),
                      static_cast<long long>( elapsedNs ) );
    }
    CHECK( changes.added == 0 );
    CHECK( changes.removed == 0 );
    CHECK( firstEntry != nullptr );
    CHECK( secondEntry != nullptr );
    CHECK( menu->actions().at( 2 ) == firstEntry.data() );
    CHECK( menu->actions().at( 3 ) == secondEntry.data() );

    controller->streamFailed( controller->snapshot().generation,
                             live::LiveSourceError{ live::ErrorCategory::Stream, "menu-retry",
                                                    live::ErrorScope::Stream, live::RetryPolicy::Backoff,
                                                    "Deterministic stream interruption", {} } );
    REQUIRE( controller->presentation().retryCountdownVisible );
    changes.added = 0;
    changes.removed = 0;
    firstEntry = menu->actions().at( 2 );
    secondEntry = menu->actions().at( 3 );
    controller->refreshPresentationTime();
    REQUIRE( controller->presentation().retryCountdownVisible );
    CHECK( changes.added == 0 );
    CHECK( changes.removed == 0 );
    CHECK( firstEntry != nullptr );
    CHECK( secondEntry != nullptr );
    CHECK( menu->actions().at( 2 ) == firstEntry.data() );
    CHECK( menu->actions().at( 3 ) == secondEntry.data() );

    menu->removeEventFilter( &changes );
    controller->stopRequested( live::StopDisposition::DiscardPending );
    mainWindow->close();
}

} // namespace

TEST_CASE( "Live bytes and retry countdown preserve opened-files menu actions",
           "[ui][session][live-presentation-red]" )
{
    const auto useIos = GENERATE( false, true );
    const auto background = GENERATE( false, true );
    exerciseLivePresentation( useIos, background );
}

TEST_CASE( "Automatic live closes survive a competing transaction without discarding capture",
           "[ui][app-close][live-close]" )
{
    const auto scenario = GENERATE( 17, 18 );
    exerciseLivePresentation( false, false, scenario );
}

TEST_CASE( "Duplicate automatic live close before queued dispatch is a single attempt",
           "[ui][tab-batch][app-close][live-close]" )
{
    exerciseLivePresentation( false, false, 21 );
}

TEST_CASE( "Active automatic live close coalesces duplicates through cancellation",
           "[ui][tab-batch][app-close][live-close]" )
{
    // Exercise the existing private App-close seam, without inventing a native
    // live loading failure producer or claiming a reproduced user/CI incident.
    exerciseLivePresentation( false, false, 22 );
}

TEST_CASE( "Deferred window close keeps priority across a new batch and shutdown cancellation",
           "[ui][tab-batch][app-close][live-close]" )
{
    const auto scenario = GENERATE( 19, 20 );
    exerciseLivePresentation( false, false, scenario );
}

TEST_CASE( "Presentation activity follows tab visibility rather than window focus",
           "[ui][refresh-throttling][visibility][presentation]" )
{
    const auto background = GENERATE( false, true );
    exerciseLivePresentation( false, background, 15 );
}

TEST_CASE( "Concurrent Android and iOS filtered bound-output presentation baseline",
           "[ui][session][live-presentation-measure]" )
{
    if ( !qEnvironmentVariableIsSet( "KLOGG_MEASURE_LIVE_PRESENTATION" ) ) {
        return;
    }

    namespace live = klogg::livecapture;
    using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
    constexpr int SourceCount = 4;
    constexpr int BatchCount = 64;
    constexpr int ExpectedMatchesPerSource = BatchCount / 2;

    MenuLiveSourceTransportFactory factory;
    QTemporaryDir outputs;
    REQUIRE( outputs.isValid() );
    auto appSession = std::make_shared<Session>( factory );
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard restoreGuard{ sessionInfo };
    const auto windowId = QStringLiteral( "live-baseline-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    sessionInfo.add( windowId );
    std::vector<SessionInfo::OpenFile> files;
    for ( int sourceIndex = 0; sourceIndex < SourceCount; ++sourceIndex ) {
        AdbLogcatSessionData data;
        data.deviceSerial = QStringLiteral( "baseline-device-%1" ).arg( sourceIndex );
        data.deviceDescription = QStringLiteral( "Baseline device %1" ).arg( sourceIndex );
        data.captureId = QUuid::createUuid().toString( QUuid::WithoutBraces );
        data.sourceType = sourceIndex == SourceCount - 1
                            ? LiveLogSourceType::IosLogStream
                            : LiveLogSourceType::AdbLogcat;
        data.autoReconnectEnabled = true;
        files.emplace_back(
            data.documentId(), 0, QString{}, data.persistedSourceType(), data.displayName(),
            klogg::livelog::serializeSpec(
                klogg::livelog::sessionSpecFromSessionData( data ) ) );
    }
    sessionInfo.setOpenFiles( windowId, files );
    sessionInfo.setCurrentFileIndex( windowId, 0 );
    sessionInfo.save();

    WindowSession windowSession{ appSession, windowId, 0 };
    auto mainWindow = std::make_unique<MainWindow>( windowSession );
    mainWindow->resize( 900, 600 );
    mainWindow->show();
    mainWindow->reloadSession();
    auto* tabs = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( tabs->count() == SourceCount );

    std::vector<CrawlerWidget*> crawlers;
    std::vector<LogData*> data;
    std::vector<AdbLogcatSource*> sources;
    std::vector<klogg::livelog::LiveLogController*> controllers;
    crawlers.reserve( SourceCount );
    data.reserve( SourceCount );
    sources.reserve( SourceCount );
    controllers.reserve( SourceCount );
    for ( int sourceIndex = 0; sourceIndex < SourceCount; ++sourceIndex ) {
        auto* crawler = qobject_cast<CrawlerWidget*>( tabs->widget( sourceIndex ) );
        REQUIRE( crawler != nullptr );
        crawlers.push_back( crawler );
        data.push_back( Access::data( crawler ) );
        sources.push_back( appSession->getAdbLogcatSource( crawler ) );
        controllers.push_back( appSession->getLiveLogController( crawler ) );
        REQUIRE( data.back() != nullptr );
        REQUIRE( sources.back() != nullptr );
        REQUIRE( controllers.back() != nullptr );
    }
    REQUIRE( waitUiState( [ & ] {
        return std::all_of( crawlers.cbegin(), crawlers.cend(),
                            []( const auto* crawler ) { return crawler->isFirstLoadDone(); } );
    } ) );

    std::vector<QString> outputPaths;
    std::vector<QByteArray> expectedOutput( SourceCount );
    std::vector<std::unique_ptr<SafeQSignalSpy>> initialSearchSpies;
    outputPaths.reserve( SourceCount );
    initialSearchSpies.reserve( SourceCount );
    for ( int sourceIndex = 0; sourceIndex < SourceCount; ++sourceIndex ) {
        REQUIRE( sources[ static_cast<size_t>( sourceIndex ) ]->reconnectSource() );
        REQUIRE( factory.created.size() == static_cast<size_t>( sourceIndex + 1 ) );
        factory.created.back()->publishConnected();
        REQUIRE( controllers[ static_cast<size_t>( sourceIndex ) ]->snapshot().source.status
                 == live::SourceStatus::Streaming );
        outputPaths.push_back(
            outputs.filePath( QStringLiteral( "source-%1.log" ).arg( sourceIndex ) ) );
        REQUIRE( sources[ static_cast<size_t>( sourceIndex ) ]->bindOutputFile(
            outputPaths.back(), LiveLogSaveAnsiMode::Strip ) );
        initialSearchSpies.emplace_back( std::make_unique<SafeQSignalSpy>(
            Access::filteredData( crawlers[ static_cast<size_t>( sourceIndex ) ] ),
            &LogFilteredData::searchProgressed ) );
        Access::startAutoRefreshSearch(
            crawlers[ static_cast<size_t>( sourceIndex ) ], QStringLiteral( "MATCH" ) );
    }
    REQUIRE( waitUiState( [ & ] {
        return std::all_of(
            initialSearchSpies.cbegin(), initialSearchSpies.cend(),
            []( const auto& spy ) {
                for ( int signal = 0; signal < spy->count(); ++signal ) {
                    if ( spy->at( signal ).at( 1 ).toInt() == 100 ) {
                        return true;
                    }
                }
                return false;
            } );
    } ) );
    REQUIRE( std::all_of( crawlers.cbegin(), crawlers.cend(),
                          []( auto* crawler ) { return Access::searchFinished( crawler ); } ) );

    QElapsedTimer elapsed;
    elapsed.start();
    const auto cpuStart = std::clock();
    for ( int batch = 0; batch < BatchCount; ++batch ) {
        for ( int sourceIndex = 0; sourceIndex < SourceCount; ++sourceIndex ) {
            const auto line = QStringLiteral( "%1 source=%2 batch=%3 payload=live-baseline\n" )
                                  .arg( batch % 2 == 0 ? QStringLiteral( "MATCH" )
                                                      : QStringLiteral( "MISS" ) )
                                  .arg( sourceIndex )
                                  .arg( batch )
                                  .toUtf8();
            expectedOutput[ static_cast<size_t>( sourceIndex ) ].append( line );
            factory.created[ static_cast<size_t>( sourceIndex ) ]->publishBytes( line );
        }
    }
    for ( auto* stream : data ) {
        REQUIRE( LogDataManagedTimerTestAccess::pending( *stream ) );
        LogDataManagedTimerTestAccess::deliver( *stream );
    }
    for ( auto* crawler : crawlers ) {
        if ( Access::searchDispatchPending( crawler ) ) {
            Access::deliverSearchDispatch( crawler );
        }
    }
    REQUIRE( waitUiState( [ & ] {
        return std::all_of( crawlers.cbegin(), crawlers.cend(), []( auto* crawler ) {
            return Access::matches( crawler ).get() == ExpectedMatchesPerSource
                   && Access::searchFinished( crawler );
        } );
    } ) );
    const auto cpuTicks = std::clock() - cpuStart;
    const auto elapsedNs = elapsed.nsecsElapsed();

    for ( int sourceIndex = 0; sourceIndex < SourceCount; ++sourceIndex ) {
        const auto index = static_cast<size_t>( sourceIndex );
        REQUIRE( data[ index ]->getNbLine().get() == BatchCount );
        REQUIRE( Access::matches( crawlers[ index ] ).get() == ExpectedMatchesPerSource );
        QFile output{ outputPaths[ index ] };
        REQUIRE( output.open( QIODevice::ReadOnly ) );
        REQUIRE( output.readAll() == expectedOutput[ index ] );
        REQUIRE( sources[ index ]->hasActiveOutputBinding(
            outputPaths[ index ], LiveLogSaveAnsiMode::Strip ) );
        REQUIRE( controllers[ index ]->snapshot().source.status
                 == live::SourceStatus::Streaming );
    }

    std::fprintf(
        stderr,
        "LIVE_CONCURRENT_BASELINE android=3 ios=1 batches_per_source=%d "
        "matches_per_source=%d filtered=1 output=bound correctness=passed "
        "cpu_ticks=%lld clocks_per_sec=%lld elapsed_ns=%lld\n",
        BatchCount, ExpectedMatchesPerSource, static_cast<long long>( cpuTicks ),
        static_cast<long long>( CLOCKS_PER_SEC ), static_cast<long long>( elapsedNs ) );

    for ( auto* controller : controllers ) {
        controller->stopRequested( live::StopDisposition::DiscardPending );
    }
    mainWindow->close();
}

TEST_CASE( "Live countdown boundaries route only current info and tab switches read current time",
           "[ui][session][live-presentation-preservation][live-countdown-routing]" )
{
    const auto useIos = GENERATE( false, true );
    // Current live, other live, file, folder: all use the real controller callback.
    const auto scenario = GENERATE( 0, 1, 2, 3 );
    exerciseLivePresentation( useIos, scenario != 0, scenario, true );
}

TEST_CASE( "Live control routes preserve current file folder live and saved metadata ownership",
           "[ui][session][live-presentation-preservation]" )
{
    const auto useIos = GENERATE( false, true );
    // Current live, other live, file, folder, rolling search/follow.
    const auto scenario = GENERATE( 0, 1, 2, 3, 5 );
    exerciseLivePresentation( useIos, scenario >= 1 && scenario <= 3, scenario );
}

TEST_CASE( "Live save suggests clean filenames and preserves chosen paths",
           "[ui][session][live-save-filename]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 4 );
}

TEST_CASE( "Live save repairs and switches an existing output without reopening its filename dialog",
           "[ui][session][live-save-cutover]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 13 );
}

TEST_CASE( "Disconnect action gracefully settles accepted live tail without integrity warning",
           "[ui][session][live-integrity-policy-red][disconnect]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 16 );
}

TEST_CASE( "Fresh live capture keeps lifecycle status separate from diagnostics",
           "[ui][session][live-integrity-policy-red]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 14 );
}

TEST_CASE( "Restored live integrity history remains visible without replacing lifecycle status",
           "[ui][session][live-integrity]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 7 );
}

TEST_CASE( "User live tab close waits for real stop before deleting its capture owner",
           "[ui][session][live-close-owner]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 8 );
}

TEST_CASE( "Cancelling a live close after output flush failure preserves and resumes its owner",
           "[ui][session][live-close-owner][live-close-red]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 9 );
}

TEST_CASE( "Retrying a live close repeats the failed flush before removing its owner",
           "[ui][session][live-close-owner]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 10 );
}

TEST_CASE( "Closing anyway after a live output failure performs the explicit discard",
           "[ui][session][live-close-owner]" )
{
    const auto useIos = GENERATE( false, true );
    exerciseLivePresentation( useIos, false, 11 );
}

TEST_CASE( "Cancelling multi-tab window shutdown preserves earlier discard candidates",
           "[ui][session][live-close-owner][live-close-red]" )
{
    exerciseLivePresentation( false, false, 12 );
}

TEST_CASE( "Concurrent window close reservations preserve the final session",
           "[ui][session][live-close-owner][review-red]" )
{
    auto appSession = std::make_shared<Session>();
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard restoreGuard{ sessionInfo };
    const auto suffix = QUuid::createUuid().toString( QUuid::WithoutBraces );
    const auto firstId = QStringLiteral( "concurrent-close-a-%1" ).arg( suffix );
    const auto secondId = QStringLiteral( "concurrent-close-b-%1" ).arg( suffix );
    const auto existingWindows = sessionInfo.windows();
    sessionInfo.add( firstId );
    sessionInfo.add( secondId );
    for ( const auto& existing : existingWindows ) {
        sessionInfo.remove( existing );
    }
    REQUIRE( sessionInfo.windows().size() == 2 );
    sessionInfo.save();

    WindowSession first{ appSession, firstId, 0 };
    WindowSession second{ appSession, secondId, 1 };
    const auto firstDisposition = first.beginClose();
    const auto secondDisposition = second.beginClose();
    CHECK( firstDisposition == WindowSession::CloseDisposition::Discard );
    CHECK( secondDisposition == WindowSession::CloseDisposition::Preserve );

    CHECK_FALSE( first.close( firstDisposition ) );
    CHECK( second.close( secondDisposition ) );
    CHECK( sessionInfo.windows() == QStringList{ secondId } );
}

TEST_CASE( "Window close preserves every owner when one live capture cannot persist",
           "[ui][session][live-close-owner]" )
{
    MenuLiveSourceTransportFactory factory;
    auto appSession = std::make_shared<Session>( factory );
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard restoreGuard{ sessionInfo };
    const auto windowId = QStringLiteral( "live-close-owner-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    const auto existingWindows = sessionInfo.windows();
    sessionInfo.add( windowId );
    for ( const auto& existing : existingWindows ) {
        sessionInfo.remove( existing );
    }

    QTemporaryDir files;
    REQUIRE( files.isValid() );
    const auto filePath = files.filePath( QStringLiteral( "ordinary.log" ) );
    QFile ordinary( filePath );
    REQUIRE( ordinary.open( QIODevice::WriteOnly ) );
    REQUIRE( ordinary.write( "ordinary\n" ) == 9 );
    ordinary.close();

    AdbLogcatSessionData liveData{
        QStringLiteral( "unused-test-backend" ), QStringLiteral( "close-device" ),
        QStringLiteral( "Close device" ), QString{},
        QUuid::createUuid().toString( QUuid::WithoutBraces ), QString{},
        LiveLogSourceType::AdbLogcat,
    };
    liveData.adbBackend = AdbTransportBackend::SmartSocket;
    liveData.autoReconnectEnabled = true;
    sessionInfo.setOpenFiles(
        windowId,
        { SessionInfo::OpenFile( liveData.documentId(), 0, {}, liveData.persistedSourceType(),
                                 liveData.displayName(),
                                 klogg::livelog::serializeSpec(
                                     klogg::livelog::sessionSpecFromSessionData( liveData ) ) ),
          SessionInfo::OpenFile( filePath, 0, {}, {}, QFileInfo( filePath ).fileName(), {} ) } );
    sessionInfo.setCurrentFileIndex( windowId, 0 );
    sessionInfo.save();

    auto mainWindow = std::make_unique<MainWindow>( WindowSession{ appSession, windowId, 0 } );
    mainWindow->resize( 900, 600 );
    mainWindow->show();
    mainWindow->reloadSession();
    auto* tabs = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 2; } ) );
    auto* liveCrawler = qobject_cast<CrawlerWidget*>( tabs->widget( 0 ) );
    auto* fileCrawler = qobject_cast<CrawlerWidget*>( tabs->widget( 1 ) );
    REQUIRE( liveCrawler != nullptr );
    REQUIRE( fileCrawler != nullptr );
    REQUIRE( waitUiState( [ & ] {
        return liveCrawler->isFirstLoadDone() && fileCrawler->isFirstLoadDone();
    } ) );
    QTest::qWait( 200 );

    auto* source = appSession->getAdbLogcatSource( liveCrawler );
    auto* controller = appSession->getLiveLogController( liveCrawler );
    using Access = CrawlerWidget::access_by<LivePresentationCrawlerAccess>;
    auto* data = Access::data( liveCrawler );
    REQUIRE( source != nullptr );
    REQUIRE( controller != nullptr );
    REQUIRE( data != nullptr );
    REQUIRE( source->reconnectSource() );
    REQUIRE( factory.created.size() == 1 );
    factory.created.front()->publishConnected();

    auto sink = source->liveSink();
    REQUIRE( sink != nullptr );
    klogg::LiveStreamFileSinkTestAccess::failOutputForClose( *sink, CaptureOutputError::Flush );
    factory.created.front()->publishBytes( QByteArrayLiteral( "a\nb\nc\n" ) );
    REQUIRE( data->getNbLine() > 0_lcount );
    const auto readableBeforeClose = data->getLinesRaw( 0_lnum, data->getNbLine() );
    REQUIRE_FALSE( readableBeforeClose.buffer.empty() );

    bool cancelled = false;
    // Decide through the injectable dialog boundary (Retry=1, Cancel=2,
    // Close Anyway=3): no real modal is shown, so the decision cannot race
    // QMessageBox::showEvent on slow 32-bit offscreen runners.
    const klogg::ui::ScopedDialogHandler cancelHandler{ [ & ]( QDialog& ) {
        cancelled = true;
        return 2; // Cancel
    } };
    mainWindow->close();
    REQUIRE( waitUiState( [ & ] { return cancelled; } ) );
    REQUIRE( waitUiState( [ & ] {
        return controller->snapshot().runIntent == klogg::livecapture::RunIntent::Running
               && factory.created.size() >= 2;
    } ) );
    REQUIRE( tabs->count() == 2 );
    CHECK( tabs->widget( 0 ) == liveCrawler );
    CHECK( tabs->widget( 1 ) == fileCrawler );
    CHECK( appSession->openedDocuments().size() == 2 );
    CHECK( data->getNbLine() > 0_lcount );
    CHECK_FALSE( data->getLinesRaw( 0_lnum, data->getNbLine() ).buffer.empty() );

    klogg::LiveStreamFileSinkTestAccess::recoverOutputForClose( *sink );
    const klogg::ui::ScopedDialogHandler closeAnywayHandler{ []( QDialog& ) {
        return 3; // Close Anyway (Possible Loss)
    } };
    mainWindow->close();
    REQUIRE( waitUiState( [ & ] { return tabs->count() == 0; } ) );
}

SCENARIO( "MainWindow restored iOS live log tabs show disconnected state", "[ui][session][ios]" )
{
    auto appSession = std::make_shared<Session>();
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard sessionInfoRestoreGuard{ sessionInfo };
    const auto windowIds = sessionInfo.windows();
    const auto windowId = QString( "restore-ios-session-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );

    sessionInfo.add( windowId );
    for ( const auto& existingWindowId : windowIds ) {
        sessionInfo.remove( existingWindowId );
    }

    const AdbLogcatSessionData iosSessionData{
        QStringLiteral( "pymobiledevice3" ),
        QStringLiteral( "00008030-001C195E36D8802E" ),
        QStringLiteral( "iPhone Test" ),
        QString{},
        QString( "ios_capture_%1" ).arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) ),
        QString{},
        LiveLogSourceType::IosLogStream,
    };
    // Persisted through the typed session spec (native backend; the recorded
    // pymobiledevice3 executable is deliberately not carried into the new
    // schema). Restores as a disconnected native tab.
    const auto sourceSpec = klogg::livelog::serializeSpec(
        klogg::livelog::sessionSpecFromSessionData( iosSessionData ) );

    sessionInfo.setOpenFiles(
        windowId, { SessionInfo::OpenFile( iosSessionData.documentId(), 0, {},
                                           iosSessionData.persistedSourceType(),
                                           iosSessionData.displayName(), sourceSpec ) } );
    sessionInfo.setCurrentFileIndex( windowId, 0 );
    sessionInfo.save();

    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    runInUiThread( [ &mainWindow ] { mainWindow->reloadSession(); } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
    REQUIRE( tabArea->tabText( 0 ) == QStringLiteral( "iPhone Test" ) );

    const auto disconnectedIconKey = tabArea->tabIcon( 0 ).cacheKey();
    auto* crawler = qobject_cast<CrawlerWidget*>( tabArea->widget( 0 ) );
    REQUIRE( crawler != nullptr );
    auto* source = appSession->getAdbLogcatSource( crawler );
    REQUIRE( source != nullptr );

    runInUiThread(
        [ source ] { Q_EMIT source->captureOutputChanged( false, CaptureOutputError::Write ); } );
    REQUIRE( waitUiState( [ & ] {
        return tabArea->tabToolTip( 0 ).contains( QStringLiteral( "Output error" ) )
               && tabArea->tabToolTip( 0 ).contains(
                   QStringLiteral( "The bound capture output could not be written." ) );
    } ) );
    CHECK( tabArea->tabIcon( 0 ).cacheKey() == disconnectedIconKey );

    runInUiThread(
        [ source ] { Q_EMIT source->captureOutputChanged( true, CaptureOutputError::Write ); } );
    REQUIRE( waitUiState( [ & ] {
        return !tabArea->tabToolTip( 0 ).contains( QStringLiteral( "Output error" ) );
    } ) );
    CHECK( tabArea->tabIcon( 0 ).cacheKey() == disconnectedIconKey );

    mainWindow->close();
    sessionInfo.remove( windowId );
    sessionInfo.save();
}

SCENARIO( "Session restore retains unavailable ADB output bindings as degraded",
          "[ui][session][adb]" )
{
    auto appSession = std::make_shared<Session>();
    const auto tempDirPath = makeTestDir( "restore_adb_output" );
    REQUIRE( QDir{ tempDirPath }.exists() );

    const auto parentAsFile = QDir{ tempDirPath }.filePath( "not_a_directory" );
    {
        QFile parentFile( parentAsFile );
        REQUIRE( parentFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        parentFile.write( "x" );
    }

    const AdbLogcatSessionData adbSessionData{
        QStringLiteral( "adb" ),
        QStringLiteral( "serial-restore" ),
        QStringLiteral( "Restore Device" ),
        QString{},
        QString( "restore_capture_%1" ).arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) ),
        QDir{ parentAsFile }.filePath( "capture.log" ),
    };

    auto* view
        = appSession->openAdbLogcat( adbSessionData, []() { return new CrawlerWidget(); }, false );
    REQUIRE( view != nullptr );

    REQUIRE( appSession->getAssociatedPath( view ) == adbSessionData.boundOutputFile );
    auto* adbSource = appSession->getAdbLogcatSource( view );
    auto* controller = appSession->getLiveLogController( view );
    REQUIRE( adbSource != nullptr );
    REQUIRE( controller != nullptr );
    REQUIRE( adbSource->sessionData().boundOutputFile == adbSessionData.boundOutputFile );
    REQUIRE( controller->snapshot().outputBinding
             == klogg::livecapture::OutputBindingState::Degraded );
    REQUIRE( controller->snapshot().outputBindingError.has_value() );
    CHECK( controller->snapshot().outputBindingError->code == "output-open-failed" );

    const auto validOutputPath = QDir{ tempDirPath }.filePath( "capture.log" );
    REQUIRE( adbSource->bindOutputFile( validOutputPath, LiveLogSaveAnsiMode::Strip ) );
    REQUIRE( controller->snapshot().outputBinding
             == klogg::livecapture::OutputBindingState::Healthy );
    REQUIRE_FALSE(
        adbSource->bindOutputFile( adbSessionData.boundOutputFile, LiveLogSaveAnsiMode::Strip ) );
    CHECK( controller->snapshot().outputBinding
           == klogg::livecapture::OutputBindingState::Healthy );

    appSession->close( view );
}

// Regression gate for the folder-tab crash: opening/switching-to/closing a
// FolderCrawlerWidget tab inside MainWindow used to EXC_BAD_ACCESS because
// currentTabChanged did a static_cast<CrawlerWidget*> on the folder widget and
// dereferenced the garbage pointer. None of the existing itests opened a
// folder tab through MainWindow, so the bug was invisible. This scenario
// drives the real path (Session::openFolder + MainWindow::openFolderByPath +
// TabbedCrawlerWidget::addCrawler, which calls setCurrentIndex -> the crash
// site) and asserts it stays alive.
SCENARIO( "Folder tab in MainWindow does not crash on open/switch/close", "[ui][folder]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;

    auto appSession = std::make_shared<Session>();
    const auto windowId
        = QString( "folder-tab-%1" ).arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    // closeAction triggers the private closeTab(ActionInitiator) slot via the
    // Qt signal/slot mechanism (the slot + ActionInitiator enum are private, so
    // they cannot be named directly from the test).
    QAction* closeAction = mainWindow->findChild<QAction*>( QStringLiteral( "closeAction" ) );
    REQUIRE( closeAction != nullptr );

    // Folder with a couple of readable files (enumerateFolderFiles skips empty
    // dirs by showing a modal message box and returning early).
    const auto tempDirPath = makeTestDir( "foldertab" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    for ( const auto& name : { "a.log", "b.log" } ) {
        QFile f( QDir{ tempDirPath }.filePath( name ) );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        f.write( "hello world\n" );
    }
    // A standalone file to open as a regular CrawlerWidget tab alongside.
    const auto standaloneFile = QDir{ tempDirPath }.filePath( "standalone.log" );
    {
        QFile f( standaloneFile );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        f.write( "single file line\n" );
    }

    GIVEN( "An open MainWindow with no tabs" )
    {
        // Make closes non-interactive: closeAction triggers the User-initiator
        // path, which would otherwise pop a modal confirm dialog
        // (confirmTabClose defaults to true) and block the headless test.
        Configuration::get().setConfirmTabClose( false );

        REQUIRE( tabArea->count() == 0 );

        WHEN( "A folder tab is opened via openFolderByPath" )
        {
            // addCrawler -> setCurrentIndex -> currentTabChanged: the original
            // crash site (static_cast<CrawlerWidget*> on a FolderCrawlerWidget).
            runInUiThread(
                [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );

            THEN( "The folder tab is added without crashing" )
            {
                REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
                // Settle so currentTabChanged fully applies its folder fallback
                // (signal routing is async on some platforms).
                QTest::qWait( 200 );
                REQUIRE( qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() )
                         != nullptr );
                // The tab label is the bare folder basename, matching single-file
                // tabs (no "[Folder]" prefix).
                REQUIRE( tabArea->tabText( 0 ) == QDir( tempDirPath ).dirName() );

                AND_WHEN( "A file tab is also opened" )
                {
                    runInUiThread( [ &mainWindow, standaloneFile ] {
                        mainWindow->loadInitialFile( standaloneFile, false );
                    } );

                    THEN( "Both tabs coexist and file tab is current" )
                    {
                        REQUIRE( waitUiState( [ & ] { return tabArea->count() == 2; } ) );
                        QTest::qWait( 200 );
                        REQUIRE( qobject_cast<CrawlerWidget*>( tabArea->currentWidget() )
                                 != nullptr );

                        AND_WHEN( "Switching back to the folder tab (index 0)" )
                        {
                            runInUiThread( [ tabArea ] { tabArea->setCurrentIndex( 0 ); } );

                            THEN( "No crash and folder tab is current" )
                            {
                                // Settle deterministically: setCurrentIndex fires
                                // currentChanged asynchronously (MainWindow wires
                                // optionsChanged/applyConfiguration on it), and a
                                // fixed delay flaked on the slower ubuntu-20.04 CI.
                                REQUIRE( waitUiState( [ & ] {
                                    return qobject_cast<FolderCrawlerWidget*>(
                                               tabArea->currentWidget() )
                                           != nullptr;
                                } ) );

                                AND_WHEN( "Switching back to the file tab (index 1)" )
                                {
                                    runInUiThread( [ tabArea ] { tabArea->setCurrentIndex( 1 ); } );

                                    THEN( "No crash and file tab is current" )
                                    {
                                        REQUIRE( waitUiState( [ & ] {
                                            return qobject_cast<CrawlerWidget*>(
                                                       tabArea->currentWidget() )
                                                   != nullptr;
                                        } ) );

                                        AND_THEN( "Closing the folder tab does not crash" )
                                        {
                                            // Switch to the folder tab and close
                                            // the current tab via closeAction
                                            // (closeTab is a private slot).
                                            runInUiThread( [ closeAction, tabArea ] {
                                                tabArea->setCurrentIndex( 0 );
                                                closeAction->trigger();
                                            } );

                                            REQUIRE( waitUiState(
                                                [ & ] { return tabArea->count() == 1; } ) );
                                            QTest::qWait( 200 );
                                            // Remaining tab is the file tab.
                                            REQUIRE( qobject_cast<CrawlerWidget*>(
                                                         tabArea->currentWidget() )
                                                     != nullptr );
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        WHEN( "A folder tab is opened as the only tab and then closed" )
        {
            runInUiThread(
                [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );
            REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
            QTest::qWait( 200 );
            REQUIRE( qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() ) != nullptr );

            // closeTab on the folder current tab exercises the folder close
            // branch (BEFORE the CrawlerWidget assert) and then the no-tab-left
            // else branch in currentTabChanged. Triggered via closeAction
            // (closeTab is a private slot).
            runInUiThread( [ closeAction ] { closeAction->trigger(); } );

            THEN( "No assert-abort and no tabs remain" )
            {
                REQUIRE( waitUiState( [ & ] { return tabArea->count() == 0; } ) );
                QTest::qWait( 200 );
            }
        }
    }
}

TEST_CASE( "MainWindow match actions route Filter and unconfirmed QuickFind input",
           "[ui][folder][match-selection]" )
{
    TabGroupCleanupGuard cleanup;
    auto session = std::make_shared<Session>();
    WindowSession windowSession{ session,
        QStringLiteral( "match-actions-%1" ).arg( QUuid::createUuid().toString() ), 0 };
    MainWindow window{ windowSession };
    window.show();
    auto* select = window.findChild<QAction*>( QStringLiteral( "selectAllMatchesAction" ) );
    auto* copy = window.findChild<QAction*>( QStringLiteral( "copyMatchesAction" ) );
    REQUIRE( select != nullptr );
    REQUIRE( copy != nullptr );
    QTemporaryDir dir;
    REQUIRE( dir.isValid() );
    QFile file{ QDir{ dir.path() }.filePath( "a.log" ) };
    REQUIRE( file.open( QIODevice::WriteOnly ) );
    file.write( "ERROR alpha\nERROR beta\nplain gamma\n" );
    file.close();
    window.openFolderByPath( dir.path() );
    auto* tabs = window.findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabs != nullptr );
    auto* folder = qobject_cast<FolderCrawlerWidget*>( tabs->currentWidget() );
    REQUIRE( folder != nullptr );
    folder->searchFor( QStringLiteral( "ERROR" ) );
    REQUIRE( waitUiState( [ & ] { return !folder->isSearchActive(); } ) );
    SafeQSignalSpy filtered( folder->filteredView(), SIGNAL( matchSelectionFinished( bool ) ) );
    folder->searchToolbar()->searchLineEdit()->lineEdit()->setFocus();
    pressConfiguredShortcut( &window, ShortcutAction::MainWindowSelectAllMatches );
    REQUIRE( filtered.safeWait( 5000 ) );
    REQUIRE( folder->getSelectedText().replace( "\r\n", "\n" ) == QStringLiteral( "ERROR\nERROR" ) );

    folder->filteredView()->selectAll();
    QApplication::clipboard()->setText( QStringLiteral( "prior clipboard" ) );
    SafeQSignalSpy copiedAfterSelect( folder->filteredView(),
                                     SIGNAL( matchSelectionFinished( bool ) ) );
    select->trigger();
    // Invoke the same slot as the ordinary Copy action, without pumping events
    // between the two commands. Copy must join the pending match selection.
    REQUIRE( QMetaObject::invokeMethod( &window, "copy", Qt::DirectConnection ) );
    REQUIRE( copiedAfterSelect.safeWait( 5000 ) );
    REQUIRE( QApplication::clipboard()->text().replace( "\r\n", "\n" )
             == QStringLiteral( "ERROR\nERROR" ) );

    QApplication::clipboard()->setText( QStringLiteral( "cancelled copy stays unchanged" ) );
    SafeQSignalSpy cancelledCopy( folder->filteredView(),
                                 SIGNAL( matchSelectionFinished( bool ) ) );
    select->trigger();
    REQUIRE( QMetaObject::invokeMethod( &window, "copy", Qt::DirectConnection ) );
    folder->filteredView()->cancelMatchSelection();
    REQUIRE( cancelledCopy.safeWait( 5000 ) );
    REQUIRE_FALSE( cancelledCopy.at( 0 ).at( 0 ).toBool() );
    QCoreApplication::processEvents();
    REQUIRE( QApplication::clipboard()->text()
             == QStringLiteral( "cancelled copy stays unchanged" ) );

    // Disable incremental search: the command must commit the text currently
    // typed in the bar, rather than reuse the old session pattern.
    const auto incremental = Configuration::get().isQuickfindIncremental();
    Configuration::get().setQuickfindIncremental( false );
    struct RestoreIncremental {
        bool value;
        ~RestoreIncremental() { Configuration::get().setQuickfindIncremental( value ); }
    } restore{ incremental };
    pressConfiguredShortcut( &window, ShortcutAction::MainWindowOpenQf );
    auto* bar = window.findChild<QuickFindWidget*>();
    REQUIRE( bar != nullptr );
    auto* input = bar->findChild<QComboBox*>();
    REQUIRE( input != nullptr );
    input->setEditText( QStringLiteral( "alpha|beta" ) );
    bar->changeDisplayedPattern( QStringLiteral( "alpha|beta" ), false, true, false );
    input->lineEdit()->setFocus();
    REQUIRE( input->lineEdit()->hasFocus() );
    SafeQSignalSpy quickFound( folder->filteredView(), SIGNAL( matchSelectionFinished( bool ) ) );
    copy->trigger();
    REQUIRE( quickFound.safeWait( 5000 ) );
    REQUIRE( QApplication::clipboard()->text().replace( "\r\n", "\n" )
             == QStringLiteral( "alpha\nbeta" ) );
    REQUIRE( folder->filteredView()->hasFocus() );

    Q_EMIT folder->filteredView()->newSelection( 1_lnum, 1_lcount, 0_lcol, 0_length );
    REQUIRE( waitUiState( [ & ] { return !folder->currentMainFilePath().isEmpty(); } ) );
    folder->mainView()->setFocus();
    pressConfiguredShortcut( &window, ShortcutAction::MainWindowOpenQf );
    bar->changeDisplayedPattern( QStringLiteral( "gamma" ), false, false, false );
    input->lineEdit()->setFocus();
    SafeQSignalSpy mainFound( folder->mainView(), SIGNAL( matchSelectionFinished( bool ) ) );
    copy->trigger();
    REQUIRE( mainFound.safeWait( 5000 ) );
    REQUIRE( QApplication::clipboard()->text() == QStringLiteral( "gamma" ) );
    REQUIRE( folder->mainView()->hasFocus() );

    folder->searchToolbar()->setInverse( true );
    folder->searchFor( QStringLiteral( "alpha" ) );
    REQUIRE( waitUiState( [ & ] { return !folder->isSearchActive(); } ) );
    folder->filteredView()->selectAll();
    const auto priorSelection = folder->filteredView()->getSelectedText();
    QApplication::clipboard()->setText( QStringLiteral( "keep clipboard" ) );
    window.statusBar()->clearMessage();
    copy->trigger();
    REQUIRE( QApplication::clipboard()->text() == QStringLiteral( "keep clipboard" ) );
    REQUIRE( folder->filteredView()->getSelectedText() == priorSelection );
    REQUIRE_FALSE( window.statusBar()->currentMessage().isEmpty() );
}

// F5: MainWindow dispatches focus-search / wrap / go-to-line / QuickFind
// lifecycle through AbstractCrawlerWidget so they work on folder tabs too.
SCENARIO( "Folder tab receives the polymorphic MainWindow dispatch", "[ui][folder]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;
    // Deterministic followAction enabled state (must precede MainWindow
    // construction: the action reads anyFileWatchEnabled() at creation).
    FileWatchConfigGuard fileWatchConfigGuard;

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "folder-dispatch-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    const auto tempDirPath = makeTestDir( "folderdispatch" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    {
        QFile f( QDir{ tempDirPath }.filePath( "a.log" ) );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        f.write( "line0\nERROR alpha\nline2\nERROR beta\nline4\n" );
    }

    runInUiThread( [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
    QTest::qWait( 200 );
    auto* folderWidget = qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() );
    REQUIRE( folderWidget != nullptr );

    WHEN( "the wrap action is toggled" )
    {
        auto* wrapAction = mainWindow->findChild<QAction*>( QStringLiteral( "textWrapAction" ) );
        REQUIRE( wrapAction != nullptr );

        // State-agnostic: the default wrap state comes from the machine's
        // saved Configuration, so drive both directions.
        runInUiThread( [ wrapAction ] { wrapAction->setChecked( true ); } );

        THEN( "the folder views wrap and unwrap" )
        {
            REQUIRE( waitUiState( [ & ] { return folderWidget->isTextWrapEnabled(); } ) );
            REQUIRE( folderWidget->mainView()->isTextWrapEnabled() );

            runInUiThread( [ wrapAction ] { wrapAction->setChecked( false ); } );
            REQUIRE( waitUiState( [ & ] { return !folderWidget->isTextWrapEnabled(); } ) );
            REQUIRE_FALSE( folderWidget->mainView()->isTextWrapEnabled() );
        }
    }

    WHEN( "the focus-search shortcut is pressed" )
    {
        THEN( "the folder search input gains focus" )
        {
            pressConfiguredShortcut( mainWindow.get(), ShortcutAction::MainWindowFocusSearchInput );
            REQUIRE( waitUiState( [ & ] {
                return folderWidget->searchToolbar()->searchLineEdit()->lineEdit()->hasFocus();
            } ) );
        }
    }

    WHEN( "menu state is inspected on the folder tab" )
    {
        auto* goToLine = mainWindow->findChild<QAction*>( QStringLiteral( "goToLineAction" ) );
        auto* follow = mainWindow->findChild<QAction*>( QStringLiteral( "followAction" ) );
        auto* wrap = mainWindow->findChild<QAction*>( QStringLiteral( "textWrapAction" ) );

        THEN( "document actions are enabled" )
        {
            // The folder branch of currentTabChanged explicitly re-enables the
            // wrap toggle and syncs its checked state from the folder views.
            REQUIRE( wrap != nullptr );
            REQUIRE( wrap->isEnabled() );
            REQUIRE( wrap->isChecked() == folderWidget->isTextWrapEnabled() );
            // Go-to-line is routed polymorphically and stays available.
            REQUIRE( goToLine != nullptr );
            REQUIRE( goToLine->isEnabled() );
            // Follow applies to the file shown in the folder main view and
            // stays available whenever file watching is enabled.
            REQUIRE( follow != nullptr );
            REQUIRE( follow->isEnabled() );
        }

        AND_WHEN( "follow is toggled on for the folder tab" )
        {
            runInUiThread( [ follow ] { follow->trigger(); } );

            THEN( "the folder main view follows and the action shows it" )
            {
                // RED: today followSet is routed through the signal mux, whose
                // current document is null for folder tabs, so the folder main
                // view never enters follow mode.
                REQUIRE(
                    waitUiState( [ & ] { return folderWidget->mainView()->isFollowEnabled(); } ) );
                REQUIRE( follow->isChecked() );
            }

            AND_WHEN( "switching to a file tab and back to the folder tab" )
            {
                const auto filePath = QDir( tempDirPath ).absoluteFilePath( "a.log" );
                runInUiThread(
                    [ &mainWindow, filePath ] { mainWindow->loadInitialFile( filePath, false ); } );
                REQUIRE( waitUiState( [ & ] { return tabArea->count() == 2; } ) );
                // Let the file tab's background load finish (and its worker
                // thread unwind) before switching away / tearing down.
                REQUIRE( waitUiState( [ & ] {
                    auto* crawler = qobject_cast<CrawlerWidget*>( tabArea->widget( 1 ) );
                    return crawler != nullptr && crawler->isFirstLoadDone();
                } ) );
                QTest::qWait( 200 );

                runInUiThread( [ tabArea ] { tabArea->setCurrentIndex( 0 ); } );
                REQUIRE( waitUiState( [ & ] {
                    return qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() )
                           != nullptr;
                } ) );
                QTest::qWait( 200 );

                THEN( "the follow action still reflects the folder main view" )
                {
                    // RED: today switching to a folder tab forces the action
                    // unchecked (disableFileSpecificActions) instead of syncing
                    // the checked state from the folder main view's follow mode.
                    REQUIRE( waitUiState( [ & ] { return follow->isChecked(); } ) );
                    REQUIRE( folderWidget->mainView()->isFollowEnabled() );
                }
            }
        }
    }

    WHEN( "a result file is open and Copy Path is triggered" )
    {
        // The info line shows the file in the folder main view; Copy Path must
        // agree with it (not blindly copy the folder path).
        auto* copyPath
            = mainWindow->findChild<QAction*>( QStringLiteral( "copyPathToClipboardAction" ) );
        REQUIRE( copyPath != nullptr );

        runInUiThread( [ folderWidget ] { folderWidget->searchFor( "ERROR" ); } );
        REQUIRE( waitUiState( [ & ] { return !folderWidget->isSearchActive(); } ) );

        const auto expectedPath = QDir( tempDirPath ).absoluteFilePath( "a.log" );
        triggerAndWaitForCompletion(
            folderWidget, &FolderCrawlerWidget::mainViewFileChanged,
            [ & ] {
                runInUiThread(
                    [ folderWidget ] { folderWidget->selectResultRow( 1_lnum ); } );
            },
            [ & ] { return folderWidget->currentMainFilePath() == expectedPath; } );
        QTest::qWait( 200 ); // documented post-completion worker-unwind grace

        THEN( "the clipboard holds the main-view file path" )
        {
            runInUiThread( [ copyPath ] { copyPath->trigger(); } );
            REQUIRE( waitUiState( [ & ] {
                return QApplication::clipboard()->text()
                       == QDir::toNativeSeparators( expectedPath );
            } ) );
        }
    }
}

// F9: "Go to top" and "Follow file" are document-level actions: on a folder
// tab they must apply to the file shown in the folder MAIN view. Today both
// are routed through the signal mux, whose current document is null for
// folder tabs (signalMux_.setCurrentDocument( nullptr ) in currentTabChanged),
// so they are silent no-ops there.
SCENARIO( "Folder tab go-to-top and follow actions apply to the main view file", "[ui][folder]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;
    // Deterministic followAction enabled state (must precede MainWindow
    // construction: the action reads anyFileWatchEnabled() at creation).
    FileWatchConfigGuard fileWatchConfigGuard;

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "folder-doc-actions-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    // The singleShot above is queued on the UI event loop; if it has not run
    // by now (starved loop on a loaded CI runner) every subsequent deref is
    // UB, so fail loudly instead of crashing through resize().
    REQUIRE( mainWindow != nullptr );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    auto* goToTopAction = mainWindow->findChild<QAction*>( QStringLiteral( "goToTopAction" ) );
    REQUIRE( goToTopAction != nullptr );
    auto* followAction = mainWindow->findChild<QAction*>( QStringLiteral( "followAction" ) );
    REQUIRE( followAction != nullptr );

    // 200 matching lines so the folder main view is comfortably scrollable
    // once the file is opened from a result row.
    const auto tempDirPath = makeTestDir( "folderdocactions" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    const auto logFilePath = QDir( tempDirPath ).absoluteFilePath( "a.log" );
    {
        QFile f( logFilePath );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        QByteArray payload;
        for ( int i = 0; i < 200; ++i ) {
            payload.append( "ERROR line " + QByteArray::number( i ) + "\n" );
        }
        f.write( payload );
    }

    GIVEN( "a folder tab with a file opened in the main view" )
    {
        runInUiThread(
            [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );
        REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
        QTest::qWait( 200 );
        auto* folderWidget = qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() );
        REQUIRE( folderWidget != nullptr );

        runInUiThread( [ folderWidget ] { folderWidget->searchFor( QStringLiteral( "ERROR" ) ); } );
        REQUIRE( waitUiState( [ & ] { return !folderWidget->isSearchActive(); } ) );
        REQUIRE( folderWidget->filteredView() != nullptr );

        // Results rows: group header at 0, then one data row per match. Row 2
        // is a data row; selecting it in the results view opens its file in
        // the main view (newSelection -> onResultSelected, the same path
        // FolderCrawlerWidget::selectResultRow drives).
        triggerAndWaitForCompletion(
            folderWidget, &FolderCrawlerWidget::mainViewFileChanged,
            [ & ] {
                runInUiThread( [ folderWidget ] {
                    folderWidget->filteredView()->selectAndDisplayLine( 2_lnum );
                } );
            },
            [ & ] { return folderWidget->currentMainFilePath() == logFilePath; } );
        // The on-demand index + layout of the main-view file are async: wait
        // until the 200-line file is actually scrollable, then settle so the
        // worker thread unwinds before the views are driven further.
        REQUIRE( waitUiState(
            [ & ] { return folderWidget->mainView()->verticalScrollBar()->maximum() > 0; } ) );
        QTest::qWait( 200 );

        auto scrollMainViewToBottom = [ & ] {
            runInUiThread( [ folderWidget ] {
                auto* scrollBar = folderWidget->mainView()->verticalScrollBar();
                scrollBar->setValue( scrollBar->maximum() );
            } );
            REQUIRE( waitUiState(
                [ & ] { return folderWidget->mainView()->verticalScrollBar()->value() > 0; } ) );
        };

        WHEN( "the go-to-top action is triggered" )
        {
            scrollMainViewToBottom();

            runInUiThread( [ goToTopAction ] { goToTopAction->trigger(); } );

            THEN( "the folder main view scrolls back to the top" )
            {
                // RED: jumpToTop is mux-routed; the mux document is null on
                // folder tabs, so the main view never scrolls.
                REQUIRE( waitUiState( [ & ] {
                    return folderWidget->mainView()->verticalScrollBar()->value() == 0;
                } ) );
            }
        }

        WHEN( "the go-to-top shortcut is pressed" )
        {
            scrollMainViewToBottom();

            pressConfiguredShortcut( mainWindow.get(), ShortcutAction::MainWindowGoToTop );

            THEN( "the folder main view scrolls back to the top" )
            {
                // RED: the shortcut fires the same mux-routed goToTopAction.
                REQUIRE( waitUiState( [ & ] {
                    return folderWidget->mainView()->verticalScrollBar()->value() == 0;
                } ) );
            }
        }

        WHEN( "the follow action is toggled on" )
        {
            REQUIRE( waitUiState( [ & ] { return followAction->isEnabled(); } ) );

            runInUiThread( [ followAction ] { followAction->trigger(); } );

            THEN( "the folder main view enters follow mode" )
            {
                // RED: followSet is mux-routed; the mux document is null on
                // folder tabs, so the main view's follow mode is never set.
                REQUIRE(
                    waitUiState( [ & ] { return folderWidget->mainView()->isFollowEnabled(); } ) );
                REQUIRE( followAction->isChecked() );
            }
        }

        WHEN( "the results view has focus and go-to-top is triggered" )
        {
            scrollMainViewToBottom();

            runInUiThread( [ folderWidget ] {
                folderWidget->filteredView()->setFocus( Qt::OtherFocusReason );
            } );
            REQUIRE( waitUiState( [ & ] { return folderWidget->filteredView()->hasFocus(); } ) );

            const auto selectedRowsBefore = folderWidget->filteredView()->getSelectedLinesText();
            REQUIRE_FALSE( selectedRowsBefore.isEmpty() );

            runInUiThread( [ goToTopAction ] { goToTopAction->trigger(); } );

            THEN( "the main view scrolls to top and the results selection is untouched" )
            {
                // RED: same null-mux-document no-op regardless of which folder
                // view holds focus.
                REQUIRE( waitUiState( [ & ] {
                    return folderWidget->mainView()->verticalScrollBar()->value() == 0;
                } ) );
                // The action targets the folder MAIN view only: the results
                // (filtered) view's selection must not be moved by it.
                REQUIRE( folderWidget->filteredView()->getSelectedLinesText()
                         == selectedRowsBefore );
            }
        }
    }
}

// Field repro: on a folder tab, clicking a search result whose file lives at a
// very long (deeply nested, non-ASCII) path left the toolbar PathLine blank.
// Pins two observable contracts of updateInfoLine's folder branch:
//   1. the label's text is the main-view file's full path (data layer), and
//   2. the label stays visible in the toolbar (a QLabel without wordWrap has
//      minimumSizeHint == sizeHint == full text width; a path wider than the
//      toolbar can overflow the widget into the toolbar's extension popup,
//      which renders as a blank path bar).
SCENARIO( "Folder tab info line shows the main-view file path for a long nested path",
          "[ui][folder]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;
    FileWatchConfigGuard fileWatchConfigGuard;

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "folder-infoline-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    REQUIRE( mainWindow != nullptr );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    auto* toolBar = mainWindow->findChild<QToolBar*>();
    REQUIRE( toolBar != nullptr );
    auto* filePathLabel = toolBar->findChild<PathLine*>();
    REQUIRE( filePathLabel != nullptr );

    // Field-report shape: an ordinary folder root with the matched file buried
    // in deep non-ASCII directories, so the full path (both byte count and
    // rendered width) far exceeds the toolbar's available label width.
    const auto tempDirPath = makeTestDir( "folderinfoline" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    const auto deepDir
        = QDir( tempDirPath )
              .filePath( QStringLiteral(
                  "测试机进入相册点击快捷翻胶囊测试机已显示有图片但设备空间首页显示未连接且拔插APP"  // lint-allow: repo-hygiene
                  "显示未连接"  // lint-allow: repo-hygiene
                  "/2026-08-15_11-38-20@interconnection/common/ap_log/2026-08-15_11-36-51" ) );
    REQUIRE( QDir{}.mkpath( deepDir ) );
    // Locale guard: under a non-UTF-8 locale (e.g. the CI TSan container's
    // default POSIX), some Qt builds transcode file names via the locale
    // codec and silently DROP the non-ASCII bytes -- mkpath then creates a
    // directory literally named "APP", and every later path comparison fails
    // through a 10s waitUiState timeout (PR #62 TSan leg). Fail here with a
    // message that names the cause instead.
    REQUIRE( QDir( deepDir ).exists() );
    const auto logFilePath = QDir( deepDir ).filePath( "android_log_20260815113820.log" );
    {
        QFile f( logFilePath );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        QByteArray payload;
        for ( int i = 0; i < 20; ++i ) {
            payload.append( "ERROR line " + QByteArray::number( i ) + "\n" );
        }
        f.write( payload );
    }

    GIVEN( "a folder tab where a result click opens the long-path file" )
    {
        runInUiThread(
            [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );
        REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
        QTest::qWait( 200 );
        auto* folderWidget = qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() );
        REQUIRE( folderWidget != nullptr );

        runInUiThread( [ folderWidget ] { folderWidget->searchFor( QStringLiteral( "ERROR" ) ); } );
        REQUIRE( waitUiState( [ & ] { return !folderWidget->isSearchActive(); } ) );
        REQUIRE( folderWidget->filteredView() != nullptr );

        // Row 0 is the group header, row 2 a data row: selecting it opens the
        // file in the main view (newSelection -> onResultSelected).
        triggerAndWaitForCompletion(
            folderWidget, &FolderCrawlerWidget::mainViewFileChanged,
            [ & ] {
                runInUiThread( [ folderWidget ] {
                    folderWidget->filteredView()->selectAndDisplayLine( 2_lnum );
                } );
            },
            [ & ] { return folderWidget->currentMainFilePath() == logFilePath; } );
        // The main-view index completes async; mainViewFileChanged (fired at
        // its completion) is what re-runs updateInfoLine, so settle the event
        // loop before asserting the label.
        QTest::qWait( 200 );

        THEN( "the toolbar path line shows the file path" )
        {
            INFO( "currentMainFilePath: " << folderWidget->currentMainFilePath().toStdString() );
            INFO( "label text: '" << filePathLabel->text().toStdString() << "'" );
            REQUIRE( filePathLabel->text() == QDir::toNativeSeparators( logFilePath ) );
        }

        THEN( "the toolbar path line stays visible" )
        {
            INFO( "label visible: " << filePathLabel->isVisible() );
            REQUIRE( filePathLabel->isVisible() );
        }
    }
}

// Codex P1 (background-follow leak): the direct connection
// FolderCrawlerWidget::followModeChanged -> MainWindow::changeFollowMode
// (mainwindow.cpp:2328) has no currency guard. A HIDDEN folder tab can still
// emit followModeChanged: its main view's selectAndDisplayLine unconditionally
// calls disableFollow() -> followModeChanged(false) (abstractlogview.cpp:1970
// -> 3563, relayed by foldercrawlerwidget.cpp:478). changeFollowMode unchecks
// the shared followAction, and followAction::toggled dispatches followSet to
// the CURRENT document (mainwindow.cpp:802) -- so a background folder event
// silently kills the follow mode of a following file tab. This test pins the
// expected behavior: only the current tab's follow transitions may touch the
// shared action / other tabs' state.
TEST_CASE( "Background folder tab must not change the current tab's follow state", "[ui][folder]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;
    // Deterministic followAction enabled state (must precede MainWindow
    // construction: the action reads anyFileWatchEnabled() at creation).
    FileWatchConfigGuard fileWatchConfigGuard;

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "folder-bg-follow-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    REQUIRE( mainWindow != nullptr );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );
    auto* followAction = mainWindow->findChild<QAction*>( QStringLiteral( "followAction" ) );
    REQUIRE( followAction != nullptr );

    // 200 all-ERROR lines so every line matches the folder search below and
    // the folder main view is comfortably scrollable once a.log is opened
    // from a result row.
    const auto tempDirPath = makeTestDir( "folderbgfollow" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    const auto logFilePath = QDir( tempDirPath ).absoluteFilePath( "a.log" );
    {
        QFile f( logFilePath );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        QByteArray payload;
        for ( int i = 0; i < 200; ++i ) {
            payload.append( "ERROR line " + QByteArray::number( i ) + "\n" );
        }
        f.write( payload );
    }
    // A standalone file to open as the second (file) tab.
    const auto standaloneFile = QDir( tempDirPath ).absoluteFilePath( "standalone.log" );
    {
        QFile f( standaloneFile );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        QByteArray payload;
        for ( int i = 0; i < 200; ++i ) {
            payload.append( "standalone line " + QByteArray::number( i ) + "\n" );
        }
        f.write( payload );
    }

    GIVEN( "a folder tab with follow armed, hidden behind a following file tab" )
    {
        runInUiThread(
            [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );
        REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
        QTest::qWait( 200 );
        auto* folderWidget = qobject_cast<FolderCrawlerWidget*>( tabArea->widget( 0 ) );
        REQUIRE( folderWidget != nullptr );

        // Open a.log in the folder main view from a result row. Results rows:
        // group header at 0, then one data row per match -- row 1 is the
        // first data row.
        runInUiThread( [ folderWidget ] { folderWidget->searchFor( QStringLiteral( "ERROR" ) ); } );
        REQUIRE( waitUiState( [ & ] { return !folderWidget->isSearchActive(); } ) );
        triggerAndWaitForCompletion(
            folderWidget, &FolderCrawlerWidget::mainViewFileChanged,
            [ & ] {
                runInUiThread(
                    [ folderWidget ] { folderWidget->selectResultRow( 1_lnum ); } );
            },
            [ & ] { return folderWidget->currentMainFilePath() == logFilePath; } );
        // The on-demand index + layout of the main-view file are async; wait
        // until it is scrollable, then settle so the worker thread unwinds.
        REQUIRE( waitUiState(
            [ & ] { return folderWidget->mainView()->verticalScrollBar()->maximum() > 0; } ) );
        QTest::qWait( 200 );

        // Arm the folder main view's follow FIRST so the later emission is a
        // genuine "follow turned off" transition from the folder tab, and so
        // the folder->MainWindow uplink (connected when the folder tab was
        // current) has carried a real state before going background.
        runInUiThread( [ folderWidget ] { folderWidget->followSet( true ); } );
        REQUIRE( waitUiState( [ & ] { return folderWidget->mainView()->isFollowEnabled(); } ) );

        // Open the standalone file as the SECOND tab; it becomes current.
        runInUiThread( [ &mainWindow, standaloneFile ] {
            mainWindow->loadInitialFile( standaloneFile, false );
        } );
        REQUIRE( waitUiState( [ & ] { return tabArea->count() == 2; } ) );
        auto* crawler = qobject_cast<CrawlerWidget*>( tabArea->widget( 1 ) );
        REQUIRE( crawler != nullptr );
        // Let the file tab's background load finish (and its worker thread
        // unwind) before driving follow / switching context.
        REQUIRE( waitUiState( [ & ] { return crawler->isFirstLoadDone(); } ) );
        QTest::qWait( 200 );

        // Enable follow on the now-current file tab via the shared action.
        runInUiThread( [ followAction ] { followAction->trigger(); } );
        REQUIRE( waitUiState( [ & ] { return crawler->isFollowEnabled(); } ) );
        REQUIRE( followAction->isChecked() );

        WHEN( "the hidden folder tab emits followModeChanged(false)" )
        {
            // selectAndDisplayLine -> disableFollow -> followModeChanged(false)
            // on the folder main view, relayed to MainWindow over the
            // unguarded direct connection -- all while the file tab is
            // current.
            runInUiThread(
                [ folderWidget ] { folderWidget->mainView()->selectAndDisplayLine( 0_lnum ); } );
            // Pump events so every queued leg of the emission has landed
            // before the state is sampled.
            QTest::qWait( 200 );

            THEN( "the current file tab's follow state is untouched" )
            {
                // Without the currency guard in onFolderFollowModeChanged the
                // hidden folder tab's emission would uncheck the shared
                // followAction and toggled would dispatch followSet(false) to
                // the CURRENT document -- both of these assertions flipped
                // false before the guard existed.
                REQUIRE( waitUiState( [ & ] { return crawler->isFollowEnabled(); } ) );
                REQUIRE( followAction->isChecked() );
            }
        }
    }
}

// F8: the QuickFindMux snapshots the folder's active pane view at tab
// activation; panes created/switched afterwards must be re-registered or
// QuickFind drives a stale (or freed) view.
SCENARIO( "Folder QuickFind re-registers on pane changes", "[ui][folder]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;

    auto appSession = std::make_shared<Session>();
    const auto windowId
        = QString( "folder-qf-%1" ).arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    const auto tempDirPath = makeTestDir( "folderqf" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    {
        QFile f( QDir{ tempDirPath }.filePath( "a.log" ) );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        f.write( "line0\nERROR alpha\nline2\nERROR beta\nline4\n" );
    }

    runInUiThread( [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
    QTest::qWait( 200 );
    auto* folderWidget = qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() );
    REQUIRE( folderWidget != nullptr );

    // Search, snapshot pane 0 (keep-results) and search again in a fresh pane.
    runInUiThread( [ folderWidget ] { folderWidget->searchFor( "ERROR" ); } );
    REQUIRE( waitUiState( [ & ] { return !folderWidget->isSearchActive(); } ) );
    runInUiThread( [ folderWidget ] {
        folderWidget->searchToolbar()->setKeepResultsChecked( true );
        folderWidget->searchFor( "beta" );
    } );
    REQUIRE( waitUiState( [ & ] { return !folderWidget->isSearchActive(); } ) );
    REQUIRE( waitUiState( [ & ] { return folderWidget->paneCount() == 2; } ) );

    WHEN( "the new active pane's view initiates a QuickFind change" )
    {
        THEN( "the session QuickFind pattern follows" )
        {
            // The pane-1 view was never registered at tab activation (only the
            // original pane-0 view was); its changeQuickFind signal must reach
            // the mux after the pane lifecycle re-registration.
            Q_EMIT folderWidget->filteredView()->changeQuickFind( QStringLiteral( "beta" ),
                                                                  QuickFindMux::Forward );
            REQUIRE( waitUiState( [ & ] {
                return appSession->quickFindPattern()->getPattern() == QStringLiteral( "beta" );
            } ) );
        }
    }

    WHEN( "the original (mux-registered) pane is closed" )
    {
        // Closing pane 0 destroys the view the mux registered at activation.
        // The re-registration disconnects the dead view (QPointer guard in
        // QuickFindMux::unregisterAllSearchables) and registers the surviving
        // pane. NOTE: the guard is EXERCISED here (a probe shows the nulled
        // entry at re-registration) but not VERIFIED -- with the guard broken
        // the disconnect on the freed view is benign-in-practice in this run,
        // so only an ASAN build would catch it. The functional assertions
        // below verify QuickFind follows the surviving pane.
        runInUiThread(
            [ folderWidget ] { Q_EMIT folderWidget->resultsTabs()->tabCloseRequested( 0 ); } );
        REQUIRE( waitUiState( [ & ] { return folderWidget->paneCount() == 1; } ) );

        THEN( "QuickFind still follows the surviving pane" )
        {
            Q_EMIT folderWidget->filteredView()->changeQuickFind( QStringLiteral( "gamma" ),
                                                                  QuickFindMux::Forward );
            REQUIRE( waitUiState( [ & ] {
                return appSession->quickFindPattern()->getPattern() == QStringLiteral( "gamma" );
            } ) );
        }
    }

    WHEN( "a background folder tab's panes change" )
    {
        // A second folder tab (now current): the first folder goes to the
        // background. Its pane changes must NOT steal the mux from the
        // foreground document (MainWindow::onFolderSearchablesChanged guards
        // on the sender being the current document).
        const auto tempDirPath2 = makeTestDir( "folderqf2" );
        REQUIRE( QDir{ tempDirPath2 }.exists() );
        {
            QFile f( QDir{ tempDirPath2 }.filePath( "c.log" ) );
            REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
            f.write( "line0\nERROR delta\n" );
        }
        runInUiThread(
            [ &mainWindow, tempDirPath2 ] { mainWindow->openFolderByPath( tempDirPath2 ); } );
        REQUIRE( waitUiState( [ & ] { return tabArea->count() == 2; } ) );
        QTest::qWait( 200 );
        auto* foreground = qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() );
        REQUIRE( foreground != nullptr );
        REQUIRE( foreground != folderWidget );

        // Drive the BACKGROUND folder's pane lifecycle: pane 1 is active from
        // the keep-results setup, so switching to 0 emits searchablesChanged.
        runInUiThread( [ folderWidget ] { folderWidget->resultsTabs()->setCurrentIndex( 0 ); } );
        QTest::qWait( 200 );

        THEN( "the mux stays with the foreground document" )
        {
            Q_EMIT foreground->filteredView()->changeQuickFind( QStringLiteral( "delta" ),
                                                                QuickFindMux::Forward );
            REQUIRE( waitUiState( [ & ] {
                return appSession->quickFindPattern()->getPattern() == QStringLiteral( "delta" );
            } ) );
        }
    }
}

SCENARIO( "Tab switches coalesce session persistence into a debounced write", "[ui][session]" )
{
    // Regression test for the tab-switch stall: currentTabChanged used to end
    // with an unconditional persistSessionState() -- a full session rewrite +
    // QSettings sync (CFPreferencesSynchronize XPC on macOS) per switch, plus
    // a getSynced() re-read. Under preferences-daemon contention each sync can
    // spike to hundreds of ms, which is the "occasional long stall on tab
    // switch". Persistence is now debounced: frequent triggers coalesce into a
    // single write; closeEvent still flushes synchronously.
    auto appSession = std::make_shared<Session>();
    const auto windowId
        = QString( "tab-debounce-%1" ).arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );

    QTest::qWait( 100 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );

    const auto tempDirPath = makeTestDir( "tabdebounce" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    for ( const auto& name : { "a.log", "b.log" } ) {
        QFile f( QDir{ tempDirPath }.filePath( name ) );
        REQUIRE( f.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        f.write( "debounce line\n" );
    }

    runInUiThread( [ &mainWindow, tempDirPath ] {
        mainWindow->loadInitialFile( QDir{ tempDirPath }.filePath( "a.log" ), false );
    } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
    runInUiThread( [ &mainWindow, tempDirPath ] {
        mainWindow->loadInitialFile( QDir{ tempDirPath }.filePath( "b.log" ), false );
    } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 2; } ) );

    // Let any setup-triggered persistence fire and settle (the debounce
    // interval is sub-second), then start counting from a quiet baseline.
    QTest::qWait( 1200 );  // lint-allow: test-timing -- the debounce interval itself is the behavior under test
    auto& saveCount = SessionInfo::saveCountForTesting();
    saveCount.store( 0 );

    runInUiThread( [ tabArea ] { tabArea->setCurrentIndex( 0 ); } );
    runInUiThread( [ tabArea ] { tabArea->setCurrentIndex( 1 ); } );

    // No synchronous session rewrite on the switch path...
    REQUIRE( saveCount.load() == 0 );

    // ...both switches coalesce into exactly one debounced write...
    REQUIRE( waitUiState( [ & ] { return saveCount.load() == 1; } ) );

    // ...and there is no write storm behind it.
    QTest::qWait( 400 );
    REQUIRE( saveCount.load() == 1 );

    runInUiThread( [ &mainWindow ] { mainWindow->close(); } );
    REQUIRE( waitUiState( [ & ] { return !mainWindow->isVisible(); } ) );
}

TEST_CASE( "Shared Filter Favorites model updates real file and folder toolbars synchronously",
           "[ui][filter-favorites]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;
    const PredefinedFiltersCollection::Collection initial{ { QStringLiteral( "Alpha" ),
                                                             QStringLiteral( "ERROR" ), false } };
    FilterFavoritesRestoreGuard filterFavoritesGuard{ initial };
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard sessionInfoRestoreGuard{ sessionInfo };

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "filter-favorites-apply-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, Qt::PreciseTimer,
                        [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );
    QTest::qWait( 100 );
    REQUIRE( mainWindow != nullptr );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    const auto tempDirPath = makeTestDir( "filterfavoritesapply" );
    const auto standaloneFile = QDir( tempDirPath ).absoluteFilePath( "standalone.log" );
    QFile file( standaloneFile );
    REQUIRE( file.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
    REQUIRE( file.write( "ERROR one\n" ) > 0 );
    file.close();

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );
    mainWindow->loadInitialFile( standaloneFile, false );
    REQUIRE( waitUiState( [ tabArea ] { return tabArea->count() == 1; } ) );
    auto* fileCrawler = qobject_cast<CrawlerWidget*>( tabArea->widget( 0 ) );
    REQUIRE( fileCrawler != nullptr );
    REQUIRE( waitUiState( [ fileCrawler ] { return fileCrawler->isFirstLoadDone(); } ) );
    QTest::qWait( 200 );

    mainWindow->openFolderByPath( tempDirPath );
    REQUIRE( waitUiState( [ tabArea ] { return tabArea->count() == 2; } ) );
    auto* folderCrawler = qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() );
    REQUIRE( folderCrawler != nullptr );
    QTest::qWait( 200 );

    auto* fileCombo = fileCrawler->findChild<PredefinedFiltersComboBox*>();
    auto* folderCombo = folderCrawler->findChild<PredefinedFiltersComboBox*>();
    REQUIRE( fileCombo != nullptr );
    REQUIRE( folderCombo != nullptr );
    REQUIRE( comboFavoriteRows( fileCombo ) == initial );
    REQUIRE( comboFavoriteRows( folderCombo ) == initial );

    const PredefinedFiltersCollection::Collection expected{
        initial.at( 0 ), { QStringLiteral( "Beta" ), QStringLiteral( "WARN" ), false }
    };
    const auto commit = FilterFavoritesModel::instance().replaceFavorites( initial, expected );
    REQUIRE( commit.status == PredefinedFiltersCollection::CommitStatus::Success );
    REQUIRE( comboFavoriteRows( fileCombo ) == expected );
    REQUIRE( comboFavoriteRows( folderCombo ) == expected );
    REQUIRE( tabArea->currentWidget() == folderCrawler );
}

TEST_CASE( "Filter Favorites import validates before replacing every document toolbar",
           "[ui][filter-favorites][import]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;
    const PredefinedFiltersCollection::Collection initialFavorites{
        { QStringLiteral( "Alpha" ), QStringLiteral( "ERROR" ), false },
        { QStringLiteral( "Beta" ), QStringLiteral( "WARN.*" ), true },
    };
    FilterFavoritesRestoreGuard filterFavoritesGuard{ initialFavorites };
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard sessionInfoRestoreGuard{ sessionInfo };

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "filter-favorites-import-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, Qt::PreciseTimer,
                        [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );
    QTest::qWait( 100 );
    REQUIRE( mainWindow != nullptr );
    mainWindow->resize( 1600, 900 );
    mainWindow->show();
    QTest::qWait( 100 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };

    const auto tempDirPath = makeTestDir( "filterfavoritesimport" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    const auto standaloneFile = QDir( tempDirPath ).absoluteFilePath( "standalone.log" );
    const auto folderFile = QDir( tempDirPath ).absoluteFilePath( "folder.log" );
    for ( const auto& path : { standaloneFile, folderFile } ) {
        QFile file( path );
        REQUIRE( file.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        file.write( "ERROR one\nWARN two\n" );
    }

    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );
    runInUiThread(
        [ &mainWindow, standaloneFile ] { mainWindow->loadInitialFile( standaloneFile, false ); } );
    REQUIRE( waitUiState( [ tabArea ] { return tabArea->count() == 1; } ) );
    auto* fileCrawler = qobject_cast<CrawlerWidget*>( tabArea->widget( 0 ) );
    REQUIRE( fileCrawler != nullptr );
    REQUIRE( waitUiState( [ fileCrawler ] { return fileCrawler->isFirstLoadDone(); } ) );
    QTest::qWait( 200 );

    runInUiThread( [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );
    REQUIRE( waitUiState( [ tabArea ] { return tabArea->count() == 2; } ) );
    auto* folderCrawler = qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() );
    REQUIRE( folderCrawler != nullptr );
    QTest::qWait( 200 );

    auto* fileCombo = fileCrawler->findChild<PredefinedFiltersComboBox*>();
    auto* folderCombo = folderCrawler->findChild<PredefinedFiltersComboBox*>();
    REQUIRE( fileCombo != nullptr );
    REQUIRE( folderCombo != nullptr );
    REQUIRE( comboFavoriteRows( fileCombo ) == initialFavorites );
    REQUIRE( comboFavoriteRows( folderCombo ) == initialFavorites );

    const PredefinedFiltersCollection::Collection importFileOrder{
        { QStringLiteral( "Gamma" ), QStringLiteral( "INFO|NOTICE" ), true },
        { QStringLiteral( "Delta" ), QStringLiteral( "plain text" ), false },
    };
    // Favorites are always sorted by name at the storage boundary, so every
    // consumer observes the lexicographic order regardless of the file order.
    const PredefinedFiltersCollection::Collection importedFavorites{
        { QStringLiteral( "Delta" ), QStringLiteral( "plain text" ), false },
        { QStringLiteral( "Gamma" ), QStringLiteral( "INFO|NOTICE" ), true },
    };
    const auto importPath = QDir( tempDirPath ).absoluteFilePath( "valid-import.conf" );
    REQUIRE( PredefinedFiltersCollection::saveToFile( importPath, importFileOrder ) );

    // Make storage newer than the shared model. Import must first observe this
    // external state, then replace it authoritatively with the validated file.
    const PredefinedFiltersCollection::Collection externalFavorites{
        { QStringLiteral( "External" ), QStringLiteral( "EXTERNAL" ), false },
    };
    PredefinedFiltersCollection::getSynced().saveToStorage( externalFavorites );
    auto& favoritesModel = FilterFavoritesModel::instance();
    REQUIRE( favoritesModel.favorites() == initialFavorites );
    QSignalSpy resetSpy( &favoritesModel, &QAbstractItemModel::modelReset );

    const bool validImportInvoked
        = QMetaObject::invokeMethod( mainWindow.get(), "importFilterFavoritesFromFile",
                                     Qt::DirectConnection, Q_ARG( QString, importPath ) );
    REQUIRE( validImportInvoked );
    CHECK( resetSpy.count() == 2 );
    CHECK( favoritesModel.favorites() == importedFavorites );
    CHECK( comboFavoriteRows( fileCombo ) == importedFavorites );
    CHECK( comboFavoriteRows( folderCombo ) == importedFavorites );
    CHECK( tabArea->currentWidget() == folderCrawler );

    const auto malformedPath = QDir( tempDirPath ).absoluteFilePath( "invalid-import.conf" );
    {
        QFile malformedFile( malformedPath );
        REQUIRE( malformedFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        malformedFile.write( "not a filter favorites file\n" );
    }

    QStringList warningTexts;
    [[maybe_unused]] const klogg::ui::ScopedMessageHandler messageHandler{
        [ &warningTexts ]( klogg::ui::MessageKind kind, QWidget*, const QString&,
                           const QString& text ) {
            if ( kind == klogg::ui::MessageKind::Warning ) {
                warningTexts.push_back( text );
            }
        }
    };

    const bool invalidImportInvoked
        = QMetaObject::invokeMethod( mainWindow.get(), "importFilterFavoritesFromFile",
                                     Qt::DirectConnection, Q_ARG( QString, malformedPath ) );
    REQUIRE( invalidImportInvoked );
    REQUIRE( warningTexts.size() == 1 );
    CHECK_FALSE( warningTexts.front().isEmpty() );
    CHECK( favoritesModel.favorites() == importedFavorites );
    CHECK( PredefinedFiltersCollection::getSynced().getFilters() == importedFavorites );
    CHECK( comboFavoriteRows( fileCombo ) == importedFavorites );
    CHECK( comboFavoriteRows( folderCombo ) == importedFavorites );

    const auto unwritableExportPath
        = QDir( tempDirPath ).absoluteFilePath( QStringLiteral( "export-destination" ) );
    const auto blockedExportPath = unwritableExportPath + QStringLiteral( ".conf" );
    REQUIRE( QDir{}.mkpath( blockedExportPath ) );
    const bool failedExportInvoked
        = QMetaObject::invokeMethod( mainWindow.get(), "exportFilterFavoritesToFile",
                                     Qt::DirectConnection, Q_ARG( QString, unwritableExportPath ) );
    REQUIRE( failedExportInvoked );
    REQUIRE( warningTexts.size() == 2 );
    CHECK_FALSE( warningTexts.back().isEmpty() );
    CHECK( QFileInfo( blockedExportPath ).isDir() );
}

TEST_CASE( "Filter Favorites import maps every load status to explicit warning behavior",
           "[ui][filter-favorites][import]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;
    FilterFavoritesRestoreGuard filterFavoritesGuard{ {} };
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard sessionInfoRestoreGuard{ sessionInfo };

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "filter-favorites-import-errors-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, Qt::PreciseTimer,
                        [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );
    QTest::qWait( 100 );
    REQUIRE( mainWindow != nullptr );

    const auto tempDirPath = makeTestDir( "filterfavoritesimporterrors" );
    REQUIRE( QDir{ tempDirPath }.exists() );

    const auto validPath = QDir( tempDirPath ).absoluteFilePath( "valid.conf" );
    const PredefinedFiltersCollection::Collection importedFavorites{
        { QStringLiteral( "Imported" ), QStringLiteral( "pattern" ), false }
    };
    REQUIRE( PredefinedFiltersCollection::saveToFile( validPath, importedFavorites ) );

    const auto missingPath = QDir( tempDirPath ).absoluteFilePath( "missing.conf" );
    REQUIRE_FALSE( QFileInfo::exists( missingPath ) );

    const auto malformedPath = QDir( tempDirPath ).absoluteFilePath( "malformed.conf" );
    {
        QFile malformedFile( malformedPath );
        REQUIRE( malformedFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        REQUIRE( malformedFile.write( "not a filter favorites file\n" ) > 0 );
    }

    const auto unsupportedPath = QDir( tempDirPath ).absoluteFilePath( "future.conf" );
    {
        QFile unsupportedFile( unsupportedPath );
        REQUIRE( unsupportedFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        REQUIRE( unsupportedFile.write( "[PredefinedFiltersCollection]\nversion=999\n" ) > 0 );
    }

    QStringList warningTitles;
    QStringList warningTexts;
    [[maybe_unused]] const klogg::ui::ScopedMessageHandler messageHandler{
        [ & ]( klogg::ui::MessageKind kind, QWidget*, const QString& title, const QString& text ) {
            if ( kind == klogg::ui::MessageKind::Warning ) {
                warningTitles.push_back( title );
                warningTexts.push_back( text );
            }
        }
    };

    using LoadStatus = PredefinedFiltersCollection::LoadStatus;
    struct ImportCase {
        QString path;
        LoadStatus expectedStatus;
        QString expectedWarning;
    };
    const QList<ImportCase> cases{
        { validPath, LoadStatus::Success, {} },
        { missingPath, LoadStatus::MissingFile,
          QStringLiteral( "The selected filter favorites file does not exist." ) },
        { malformedPath, LoadStatus::MalformedFile,
          QStringLiteral( "The selected file is not a valid filter favorites file." ) },
        { unsupportedPath, LoadStatus::UnsupportedVersion,
          QStringLiteral(
              "The selected filter favorites file was created by a newer version of klogg." ) },
    };

    for ( const auto& importCase : cases ) {
        CHECK( PredefinedFiltersCollection::tryLoadFromFile( importCase.path ).status
               == importCase.expectedStatus );
        const auto warningCountBefore = warningTexts.size();
        const bool invoked
            = QMetaObject::invokeMethod( mainWindow.get(), "importFilterFavoritesFromFile",
                                         Qt::DirectConnection, Q_ARG( QString, importCase.path ) );
        REQUIRE( invoked );

        if ( importCase.expectedWarning.isEmpty() ) {
            CHECK( warningTexts.size() == warningCountBefore );
        }
        else {
            REQUIRE( warningTexts.size() == warningCountBefore + 1 );
            CHECK( warningTitles.back() == QStringLiteral( "klogg" ) );
            CHECK( warningTexts.back() == importCase.expectedWarning );
        }
    }

    CHECK( FilterFavoritesModel::instance().favorites() == importedFavorites );
}

TEST_CASE( "FavoriteFiles removal is idempotent", "[ui][favorite-files]" )
{
    const auto tempDirPath = makeTestDir( "favoritefilesremove" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    const auto favoritePath = QDir( tempDirPath ).absoluteFilePath( "favorite.log" );
    FavoriteFilesRestoreGuard favoriteFilesGuard{ { favoritePath } };

    auto& favorites = FavoriteFiles::getSynced();
    favorites.remove( QDir( tempDirPath ).absoluteFilePath( "not-a-favorite.log" ) );

    const auto current = favorites.favorites();
    REQUIRE( current.size() == 1 );
    CHECK( current.front().fullPath() == favoritePath );
}

TEST_CASE( "Favorite Files menu has stable commands and refreshes on show", "[ui][menu-text]" )
{
    TabGroupCleanupGuard tabGroupCleanupGuard;
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard sessionInfoRestoreGuard{ sessionInfo };

    const auto tempDirPath = makeTestDir( "favoritefilesmenu" );
    REQUIRE( QDir{ tempDirPath }.exists() );
    const auto firstFavorite = QDir( tempDirPath ).absoluteFilePath( "alpha.log" );
    const auto replacementFavorite = QDir( tempDirPath ).absoluteFilePath( "beta.log" );
    const auto folderFile = QDir( tempDirPath ).absoluteFilePath( "folder.log" );
    for ( const auto& path : { firstFavorite, replacementFavorite, folderFile } ) {
        QFile file( path );
        REQUIRE( file.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        file.write( "line\n" );
    }
    FavoriteFilesRestoreGuard favoriteFilesGuard{ { firstFavorite } };

    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "favorite-files-menu-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, Qt::PreciseTimer,
                        [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );
    QTest::qWait( 100 );
    REQUIRE( mainWindow != nullptr );
    mainWindow->show();
    QTest::qWait( 100 );

    auto* favoritesMenu = mainWindow->findChild<QMenu*>( QStringLiteral( "favoritesMenu" ) );
    auto* addCurrentFileAction
        = mainWindow->findChild<QAction*>( QStringLiteral( "addToFavoritesMenuAction" ) );
    auto* removeFavoriteFileAction
        = mainWindow->findChild<QAction*>( QStringLiteral( "removeFromFavoritesAction" ) );
    auto* toggleCurrentFileFavoriteAction
        = mainWindow->findChild<QAction*>( QStringLiteral( "addToFavoritesAction" ) );
    REQUIRE( favoritesMenu != nullptr );
    REQUIRE( addCurrentFileAction != nullptr );
    REQUIRE( removeFavoriteFileAction != nullptr );
    REQUIRE( toggleCurrentFileFavoriteAction != nullptr );
    CHECK( visibleMenuText( favoritesMenu->title() ) == QStringLiteral( "Favorite Files" ) );

    const auto stableActions = favoritesMenu->actions();
    REQUIRE( stableActions.size() >= 3 );
    CHECK( stableActions.at( 0 ) == addCurrentFileAction );
    CHECK( stableActions.at( 1 ) == removeFavoriteFileAction );
    REQUIRE( stableActions.at( 2 )->isSeparator() );
    CHECK( visibleMenuText( addCurrentFileAction->text() )
           == QStringLiteral( "Add Current File" ) );
    CHECK( visibleMenuText( removeFavoriteFileAction->text() )
           == QStringLiteral( "Remove Favorite File..." ) );
    CHECK( visibleMenuText( toggleCurrentFileFavoriteAction->text() )
           == QStringLiteral( "Add Current File to Favorites" ) );
    CHECK_FALSE( toggleCurrentFileFavoriteAction->text().endsWith( QStringLiteral( "..." ) ) );

    // No file document is active at construction: Add is unavailable, while
    // Remove reflects the seeded persistent collection.
    CHECK_FALSE( addCurrentFileAction->isEnabled() );
    CHECK( removeFavoriteFileAction->isEnabled() );
    CHECK( favoriteActionPaths( favoritesMenu ) == QStringList{ firstFavorite } );
    int dynamicFavoriteActionCount = 0;
    for ( const auto* action : favoritesMenu->actions() ) {
        if ( action->objectName() == QStringLiteral( "favoriteFileAction" ) ) {
            ++dynamicFavoriteActionCount;
            CHECK( action->menuRole() == QAction::NoRole );
        }
    }
    CHECK( dynamicFavoriteActionCount == 1 );

    auto runInUiThread = [ uiObject = mainWindow.get() ]( auto&& func ) {
        QTimer::singleShot( 0, Qt::PreciseTimer, uiObject, std::forward<decltype( func )>( func ) );
        QTest::qWait( 100 );
    };
    auto* tabArea = mainWindow->findChild<TabbedCrawlerWidget*>();
    REQUIRE( tabArea != nullptr );
    runInUiThread( [ &mainWindow, tempDirPath ] { mainWindow->openFolderByPath( tempDirPath ); } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 1; } ) );
    REQUIRE( qobject_cast<FolderCrawlerWidget*>( tabArea->currentWidget() ) != nullptr );
    QTest::qWait( 200 );

    // A folder is not a file document, so showing the menu keeps Add disabled.
    Q_EMIT favoritesMenu->aboutToShow();
    QCoreApplication::processEvents();
    CHECK_FALSE( addCurrentFileAction->isEnabled() );
    CHECK( removeFavoriteFileAction->isEnabled() );

    // Simulate another window/process changing persisted favorites. aboutToShow
    // is the menu's synchronization boundary: stale entries and enabled state
    // must be rebuilt from FavoriteFiles::getSynced() each time.
    replaceFavoriteFiles( { replacementFavorite } );
    Q_EMIT favoritesMenu->aboutToShow();
    QCoreApplication::processEvents();
    CHECK( favoriteActionPaths( favoritesMenu ) == QStringList{ replacementFavorite } );
    CHECK_FALSE( addCurrentFileAction->isEnabled() );
    CHECK( removeFavoriteFileAction->isEnabled() );

    replaceFavoriteFiles( {} );
    Q_EMIT favoritesMenu->aboutToShow();
    QCoreApplication::processEvents();
    CHECK( favoriteActionPaths( favoritesMenu ).isEmpty() );
    CHECK_FALSE( addCurrentFileAction->isEnabled() );
    CHECK_FALSE( removeFavoriteFileAction->isEnabled() );

    // The toolbar action is an immediate toggle, not the chooser command used
    // by the menu. Its text must describe the active-file operation without an
    // ellipsis in both states.
    runInUiThread( [ &mainWindow, replacementFavorite ] {
        mainWindow->loadInitialFile( replacementFavorite, false );
    } );
    REQUIRE( waitUiState( [ & ] { return tabArea->count() == 2; } ) );
    auto* fileCrawler = qobject_cast<CrawlerWidget*>( tabArea->currentWidget() );
    REQUIRE( fileCrawler != nullptr );
    REQUIRE( waitUiState( [ fileCrawler ] { return fileCrawler->isFirstLoadDone(); } ) );
    QTest::qWait( 200 );

    CHECK( toggleCurrentFileFavoriteAction->isEnabled() );
    CHECK( visibleMenuText( toggleCurrentFileFavoriteAction->text() )
           == QStringLiteral( "Add Current File to Favorites" ) );

    // Another window adds the current file after this window rendered its stale
    // "Add" state. Trigger-time synchronization must derive the operation from
    // the fresh collection, not QAction::data: this click removes the favorite.
    replaceFavoriteFiles( { replacementFavorite } );
    CHECK( visibleMenuText( toggleCurrentFileFavoriteAction->text() )
           == QStringLiteral( "Add Current File to Favorites" ) );
    toggleCurrentFileFavoriteAction->trigger();
    CHECK( FavoriteFiles::getSynced().favorites().empty() );
    CHECK( visibleMenuText( toggleCurrentFileFavoriteAction->text() )
           == QStringLiteral( "Add Current File to Favorites" ) );

    // A second click observes the now-empty collection and adds the current file.
    toggleCurrentFileFavoriteAction->trigger();
    const auto currentFavorites = FavoriteFiles::getSynced().favorites();
    REQUIRE( currentFavorites.size() == 1 );
    CHECK( currentFavorites.front().fullPath() == replacementFavorite );
    CHECK( visibleMenuText( toggleCurrentFileFavoriteAction->text() )
           == QStringLiteral( "Remove Current File from Favorites" ) );
    CHECK_FALSE( toggleCurrentFileFavoriteAction->text().endsWith( QStringLiteral( "..." ) ) );
}

TEST_CASE( "File and Help menu labels use the public wording contract", "[ui][menu-text]" )
{
    auto& sessionInfo = SessionInfo::getSynced();
    SessionInfoRestoreGuard sessionInfoRestoreGuard{ sessionInfo };
    auto appSession = std::make_shared<Session>();
    const auto windowId = QString( "main-menu-text-%1" )
                              .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    WindowSession windowSession{ appSession, windowId, 0 };

    std::unique_ptr<MainWindow> mainWindow;
    QTimer::singleShot( 0, Qt::PreciseTimer,
                        [ & ] { mainWindow.reset( new MainWindow( windowSession ) ); } );
    QTest::qWait( 100 );
    REQUIRE( mainWindow != nullptr );

    auto* fileMenu = findTopLevelMenu( mainWindow.get(), QStringLiteral( "File" ) );
    auto* helpMenu = findTopLevelMenu( mainWindow.get(), QStringLiteral( "Help" ) );
    REQUIRE( fileMenu != nullptr );
    REQUIRE( helpMenu != nullptr );

    auto* openFile = mainWindow->findChild<QAction*>( QStringLiteral( "openAction" ) );
    auto* openFolder = mainWindow->findChild<QAction*>( QStringLiteral( "openFolderAction" ) );
    auto* openAdb = mainWindow->findChild<QAction*>( QStringLiteral( "openAdbLogcatAction" ) );
    auto* openClipboard
        = mainWindow->findChild<QAction*>( QStringLiteral( "openClipboardAction" ) );
    auto* openUrl = mainWindow->findChild<QAction*>( QStringLiteral( "openUrlAction" ) );
    auto* documentation
        = mainWindow->findChild<QAction*>( QStringLiteral( "showDocumentationAction" ) );
    auto* reportIssue = mainWindow->findChild<QAction*>( QStringLiteral( "reportIssueAction" ) );
    auto* goToTop = mainWindow->findChild<QAction*>( QStringLiteral( "goToTopAction" ) );
    auto* trayIcon = mainWindow->findChild<QSystemTrayIcon*>();

    REQUIRE( openFile != nullptr );
    REQUIRE( openFolder != nullptr );
    REQUIRE( openAdb != nullptr );
    REQUIRE( openClipboard != nullptr );
    REQUIRE( openUrl != nullptr );
    REQUIRE( documentation != nullptr );
    REQUIRE( reportIssue != nullptr );
    REQUIRE( goToTop != nullptr );
    REQUIRE( trayIcon != nullptr );

    CHECK( visibleMenuText( openFile->text() ) == QStringLiteral( "Open..." ) );
    CHECK( visibleMenuText( openFolder->text() ) == QStringLiteral( "Open Folder..." ) );
    CHECK( visibleMenuText( openAdb->text() ) == QStringLiteral( "Open ADB Logcat..." ) );
    CHECK( visibleMenuText( openClipboard->text() ) == QStringLiteral( "Open from Clipboard" ) );
    CHECK( visibleMenuText( openUrl->text() ) == QStringLiteral( "Open from URL..." ) );
    CHECK( visibleMenuText( documentation->text() ) == QStringLiteral( "Documentation" ) );
    CHECK( visibleMenuText( reportIssue->text() ) == QStringLiteral( "Report Issue" ) );
    CHECK( trayIcon->toolTip() == QStringLiteral( "klogg log viewer" ) );

    goToTop->setText( QStringLiteral( "stale text" ) );
    mainWindow->reTranslateUI();
    CHECK( goToTop->text() == QStringLiteral( "Go to &Top" ) );
}
