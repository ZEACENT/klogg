#include "abstractcrawlerwidget.h"

#include <QFont>

#include "abstractlogview.h"
#include "configuration.h"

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
