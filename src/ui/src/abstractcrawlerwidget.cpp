#include "abstractcrawlerwidget.h"

#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QFont>
#include <QFontMetrics>
#include <QLineEdit>
#include <QSpinBox>
#include <QTabWidget>
#include <QWidget>

#include "abstractlogview.h"
#include "configuration.h"
#include "quickfindpattern.h"
#include "regularexpressionpattern.h"
#include "searchtoolbar.h"

std::vector<AbstractCrawlerWidget::PaneInventoryEntry> AbstractCrawlerWidget::paneInventory() const
{
    std::vector<PaneInventoryEntry> result;
    for ( const auto& pane : reviewPanes() ) {
        if ( !pane.view ) continue;
        result.push_back( { pane.view->runtimePaneId(), pane.kind, pane.title,
            pane.kind == Pane::Main || pane.view == reviewPane( Pane::Results ),
            pane.available ? pane.view->paneMetadata() : PaneMetadata{},
            pane.marksOwnerId, pane.appliedFilter } );
    }
    return result;
}

std::optional<AbstractCrawlerWidget::PaneReference> AbstractCrawlerWidget::findReviewPane( const QString& paneId ) const
{
    for ( const auto& pane : reviewPanes() ) {
        if ( pane.view && pane.view->runtimePaneId() == paneId ) return pane;
    }
    return {};
}

klogg::ReviewNavigation AbstractCrawlerWidget::navigateReviewPane( const QString& paneId,
                                                                   const klogg::LogRowId& identity )
{
    const auto pane = findReviewPane( paneId );
    if ( !pane ) return NavigationError::PaneNotFound;
    if ( !pane->available ) return NavigationError::NotAvailable;
    return pane->view->navigateReviewRow( identity );
}

AbstractCrawlerWidget::PaneMetadata AbstractCrawlerWidget::paneMetadata( const QString& paneId ) const
{
    const auto pane = findReviewPane( paneId );
    return pane && pane->available ? pane->view->paneMetadata() : PaneMetadata{};
}

klogg::LogSnapshot::Ptr AbstractCrawlerWidget::createPaneSnapshot( const QString& paneId,
                                                                klogg::SnapshotScope scope ) const
{
    const auto pane = findReviewPane( paneId );
    return pane && pane->available ? pane->view->createPaneSnapshot( scope ) : klogg::LogSnapshot::Ptr{};
}

AbstractCrawlerWidget::PaneMetadata AbstractCrawlerWidget::paneMetadata( Pane pane ) const
{
    const auto* view = reviewPane( pane );
    return view ? view->paneMetadata() : PaneMetadata{};
}

klogg::LogSnapshot::Ptr
AbstractCrawlerWidget::createPaneSnapshot( Pane pane, klogg::SnapshotScope scope ) const
{
    const auto* view = reviewPane( pane );
    return view ? view->createPaneSnapshot( scope ) : klogg::LogSnapshot::Ptr{};
}

QFont AbstractCrawlerWidget::configuredViewFont( const Configuration& config )
{
    QFont font = config.mainFont();
    font.setKerning( false );
    font.setFixedPitch( true );
    if ( config.forceFontAntialiasing() ) {
        font.setStyleStrategy( QFont::PreferAntialias );
    }
    font.setBold( config.useBoldFont() );
    return font;
}

void AbstractCrawlerWidget::applyMainViewConfiguration( AbstractLogView* view,
                                                        const Configuration& config,
                                                        bool followAllowedWithoutFileWatch )
{
    if ( view == nullptr ) {
        return;
    }
    view->setLineNumbersVisible( config.mainLineNumbersVisible() );
    view->allowFollowMode( followAllowedWithoutFileWatch || config.anyFileWatchEnabled() );
    view->updateFont( configuredViewFont( config ) );
}

void AbstractCrawlerWidget::applyFilteredViewConfiguration( AbstractLogView* view,
                                                            const Configuration& config,
                                                            std::optional<bool> followAllowed )
{
    if ( view == nullptr ) {
        return;
    }
    view->setLineNumbersVisible( config.filteredLineNumbersVisible() );
    if ( followAllowed.has_value() ) {
        view->allowFollowMode( *followAllowed );
    }
    view->updateFont( configuredViewFont( config ) );
}

QString AbstractCrawlerWidget::getSelectedText() const
{
    auto* const view = activeLogView();
    return view != nullptr ? view->getSelectedText() : QString{};
}

void AbstractCrawlerWidget::selectAll()
{
    if ( auto* const view = activeLogView() ) {
        view->selectAll();
    }
}

bool AbstractCrawlerWidget::selectAllMatches( bool quickFind, bool copy )
{
    if ( !canSelectAllMatches( quickFind ) ) {
        return false;
    }
    auto* const view = quickFind ? activeLogView() : activeFilteredLogView();
    if ( view == nullptr ) {
        return false;
    }
    view->setFocus();
    return view->selectAllMatches( quickFind, copy );
}

bool AbstractCrawlerWidget::deferCopyUntilMatchSelection()
{
    auto* const view = activeLogView();
    return view != nullptr && view->deferCopyUntilMatchSelection();
}

bool AbstractCrawlerWidget::canUseSelectionAsSearchOperand() const
{
    auto* const view = activeLogView();
    return view != nullptr && view->canUseSelectionAsSearchOperand();
}

void AbstractCrawlerWidget::focusSearchEdit()
{
    if ( auto* const toolbar = crawlerSearchToolbar() ) {
        if ( auto* const combo = toolbar->searchLineEdit() ) {
            if ( auto* const editor = combo->lineEdit() ) {
                editor->setFocus( Qt::ShortcutFocusReason );
            }
        }
    }
}

bool AbstractCrawlerWidget::isTextWrapEnabled() const
{
    auto* const view = mainLogView();
    return view != nullptr && view->isTextWrapEnabled();
}

bool AbstractCrawlerWidget::isFollowEnabled() const
{
    auto* const view = mainLogView();
    return view != nullptr && view->isFollowEnabled();
}

void AbstractCrawlerWidget::enteringQuickFind()
{
    QWidget* const focusWidget = QApplication::focusWidget();
    auto* const mainView = mainLogView();
    auto* const filteredView = activeFilteredLogView();
    qfSavedFocus_
        = ( focusWidget != nullptr && ( focusWidget == mainView || focusWidget == filteredView ) )
              ? focusWidget
              : nullptr;
}

void AbstractCrawlerWidget::exitingQuickFind()
{
    // Retire the origin before restoring focus so later toolbar commands cannot
    // reuse an old or hidden results pane.
    const auto origin = qfSavedFocus_;
    qfSavedFocus_.clear();
    if ( origin != nullptr && ( origin == mainLogView() || origin == activeFilteredLogView() ) ) {
        origin->setFocus();
    }
}

AbstractLogView* AbstractCrawlerWidget::activeLogView() const
{
    auto* const mainView = mainLogView();
    auto* const filteredView = activeFilteredLogView();
    if ( mainView != nullptr && mainView->hasFocus() ) {
        return mainView;
    }
    if ( filteredView != nullptr && filteredView->hasFocus() ) {
        return filteredView;
    }
    // Only the current Quick Find interaction may retain its origin view, and
    // only while that origin still names one of the active views.
    if ( qfSavedFocus_ != nullptr ) {
        if ( qfSavedFocus_ == mainView ) {
            return mainView;
        }
        if ( qfSavedFocus_ == filteredView ) {
            return filteredView;
        }
    }
    return defaultActiveLogView();
}

void AbstractCrawlerWidget::clearStaleQuickFindFocus()
{
    if ( qfSavedFocus_ != mainLogView() && qfSavedFocus_ != activeFilteredLogView() ) {
        qfSavedFocus_.clear();
    }
}

std::vector<QObject*> AbstractCrawlerWidget::currentQuickFindSearchables() const
{
    return { mainLogView(), activeFilteredLogView() };
}

bool AbstractCrawlerWidget::canSelectAllQuickFindMatches() const
{
    auto* const view = activeLogView();
    return view != nullptr && view->canSelectAllMatches( true );
}

AbstractCrawlerWidget::ContextLinesControls
AbstractCrawlerWidget::createContextLinesControls( QWidget* parent )
{
    ContextLinesControls controls;
    // QObject ownership is transferred to the parent/layout widget.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    controls.spinBox = new QSpinBox( parent );
    controls.spinBox->setMinimum( 0 );
    controls.spinBox->setMaximum( 1000 );
    controls.spinBox->setValue( 0 );
    controls.spinBox->setToolTip(
        QCoreApplication::translate( "CrawlerWidget", "Number of context lines" ) );
    controls.spinBox->setSizePolicy( QSizePolicy::Minimum, QSizePolicy::Minimum );
    const int digitsWidth
        = QFontMetrics( controls.spinBox->font() ).horizontalAdvance( QStringLiteral( "0000" ) );
    controls.spinBox->setMinimumWidth( digitsWidth + 32 );

    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    controls.comboBox = new QComboBox( parent );
    controls.comboBox->setToolTip(
        QCoreApplication::translate( "CrawlerWidget", "Context lines mode" ) );
    controls.comboBox->setSizePolicy( QSizePolicy::Fixed, QSizePolicy::Fixed );
    controls.comboBox->setContentsMargins( 2, 2, 2, 2 );
    controls.comboBox->addItem( QCoreApplication::translate( "CrawlerWidget", "None" ),
                                static_cast<int>( klogg::search::ContextLinesMode::None ) );
    controls.comboBox->addItem( QCoreApplication::translate( "CrawlerWidget", "Before (-B)" ),
                                static_cast<int>( klogg::search::ContextLinesMode::Before ) );
    controls.comboBox->addItem( QCoreApplication::translate( "CrawlerWidget", "After (-A)" ),
                                static_cast<int>( klogg::search::ContextLinesMode::After ) );
    controls.comboBox->addItem( QCoreApplication::translate( "CrawlerWidget", "Around (-C)" ),
                                static_cast<int>( klogg::search::ContextLinesMode::Around ) );
    controls.comboBox->setCurrentIndex( 0 );
    return controls;
}

klogg::search::ContextOptions AbstractCrawlerWidget::resolveContextControls(
    const QComboBox* modeBox, const QSpinBox* countBox )
{
    const int mode = modeBox != nullptr ? modeBox->currentData().toInt() : 0;
    const int count = countBox != nullptr ? countBox->value() : 0;
    return klogg::search::resolveContextOptions( mode, count );
}

QTabWidget* AbstractCrawlerWidget::createResultsTabWidget( QWidget* parent, bool tabsClosable )
{
    // QObject ownership is transferred to the parent/layout widget.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    auto* const tabs = new QTabWidget( parent );
    tabs->setDocumentMode( true );
    tabs->setTabsClosable( tabsClosable );
    tabs->setTabBarAutoHide( true );
    return tabs;
}

QString AbstractCrawlerWidget::formatResultsTabTitle( const QString& searchText )
{
    return QStringLiteral( "Find \"%1\"" ).arg( searchText );
}

void AbstractCrawlerWidget::updateCurrentResultsTabTitle( QTabWidget* tabs,
                                                          const QString& searchText )
{
    if ( tabs != nullptr && tabs->currentIndex() >= 0 ) {
        tabs->setTabText( tabs->currentIndex(), formatResultsTabTitle( searchText ) );
    }
}

std::optional<int> AbstractCrawlerWidget::prepareResultsTabClose( QTabWidget* tabs, int tabIndex,
                                                                  bool hideCloseOnLastTab )
{
    if ( tabs == nullptr || tabIndex < 0 || tabIndex >= tabs->count() || tabs->count() <= 1 ) {
        return std::nullopt;
    }
    if ( tabIndex == tabs->currentIndex() ) {
        const int replacementIndex = tabIndex == 0 ? 1 : tabIndex - 1;
        tabs->setCurrentIndex( replacementIndex );
    }
    if ( hideCloseOnLastTab && tabs->count() == 2 ) {
        tabs->setTabsClosable( false );
    }
    return tabIndex;
}

void AbstractCrawlerWidget::applySearchPatternToViews( AbstractLogView* mainView,
                                                       AbstractLogView* filteredView,
                                                       const RegularExpressionPattern& pattern )
{
    if ( mainView != nullptr ) {
        mainView->setSearchPattern( pattern );
    }
    if ( filteredView != nullptr ) {
        filteredView->setSearchPattern( pattern );
    }
}

void AbstractCrawlerWidget::applyQuickFindPatternToViews(
    AbstractLogView* mainView, const std::vector<AbstractLogView*>& filteredViews,
    QuickFindPattern* pattern )
{
    if ( pattern == nullptr ) {
        return;
    }
    if ( mainView != nullptr ) {
        mainView->setQuickFindPattern( pattern );
    }
    for ( auto* const view : filteredViews ) {
        if ( view != nullptr ) {
            view->setQuickFindPattern( pattern );
        }
    }
}
