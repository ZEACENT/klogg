#include <catch2/catch.hpp>

#include <limits>

#include <QScrollBar>
#include <QTextCodec>

#include "abstractlogdata.h"
#include "abstractlogview.h"
#include "highlighterset.h"
#include "quickfindpattern.h"

namespace {
class HugeLineCountLogData final : public AbstractLogData {
  public:
    explicit HugeLineCountLogData( LinesCount lines )
        : lineCount_( lines )
    {
    }

    void setLineCount( LinesCount lines ) { lineCount_ = lines; }
    void setLongLine( QString line ) { customLine_ = std::move( line ); }

  private:
    QString doGetLineString( LineNumber line ) const override
    {
        if ( !customLine_.isEmpty() ) {
            return customLine_;
        }
        return QStringLiteral( "line %1" ).arg( line.get() );
    }
    QString doGetExpandedLineString( LineNumber line ) const override
    {
        return doGetLineString( line );
    }
    klogg::vector<QString> doGetLines( LineNumber first, LinesCount count ) const override
    {
        klogg::vector<QString> result;
        result.reserve( static_cast<size_t>( count.get() ) );
        for ( uint64_t i = 0; i < count.get(); ++i ) {
            result.push_back( doGetLineString( first + LinesCount{ i } ) );
        }
        return result;
    }
    klogg::vector<QString> doGetExpandedLines( LineNumber first, LinesCount count ) const override
    {
        return doGetLines( first, count );
    }
    LineNumber doGetLineNumber( LineNumber line ) const override { return line; }
    LinesCount doGetNbLine() const override { return lineCount_; }
    LineLength doGetMaxLength() const override
    {
        return customLine_.isEmpty() ? 32_length : LineLength{ customLine_.size() };
    }
    LineLength doGetLineLength( LineNumber line ) const override
    {
        return LineLength{ doGetLineString( line ).size() };
    }
    void doSetDisplayEncoding( const char* ) override {}
    QTextCodec* doGetDisplayEncoding() const override { return QTextCodec::codecForName( "UTF-8" ); }
    void doAttachReader() const override {}
    void doDetachReader() const override {}

    LinesCount lineCount_;
    QString customLine_;
};

class HugeScrollLogView final : public AbstractLogView {
  public:
    using AbstractLogView::AbstractLogView;

    QScrollBar* vScrollBar() const { return verticalScrollBar(); }
    LineNumber topLine() const { return getTopLine(); }

  protected:
    AbstractLogData::LineType lineType( LineNumber ) const override
    {
        return AbstractLogData::LineTypeFlags::Plain;
    }
};
} // namespace

TEST_CASE( "AbstractLogView clamps vertical scrollbar range to INT_MAX and maps bottom to last viewport",
           "[large-file-scrollbar]" )
{
    HighlighterSetCollection::getSynced();
    constexpr uint64_t WeakpassLines = 8'440'000'000ULL;
    HugeLineCountLogData data{ LinesCount{ 1000 } };
    QuickFindPattern pattern;
    HugeScrollLogView view{ &data, &pattern };
    view.resize( 800, 600 );
    view.show();
    view.updateData();

    const auto visible = static_cast<uint64_t>( view.vScrollBar()->pageStep() );
    REQUIRE( visible > 1 );

    data.setLineCount( LinesCount{ WeakpassLines } );
    view.updateData();

    REQUIRE( view.vScrollBar()->maximum() == std::numeric_limits<int>::max() );
    CHECK( view.vScrollBar()->pageStep() >= 1 );
    CHECK( static_cast<uint64_t>( view.vScrollBar()->pageStep() ) < visible );

    view.vScrollBar()->setValue( std::numeric_limits<int>::max() );
    CHECK( view.topLine().get() == WeakpassLines - visible );
    CHECK( view.topLine().get() < WeakpassLines - 1 );

    // Follow mode must keep advancing the bottom anchor even after the widget
    // scrollbar is already pinned at INT_MAX.
    view.followSet( true );
    constexpr uint64_t AppendedLines = 10'000ULL;
    data.setLineCount( LinesCount{ WeakpassLines + AppendedLines } );
    view.updateData();
    CHECK( view.topLine().get() == WeakpassLines + AppendedLines - visible );
    view.followSet( false );

    data.setLineCount( LinesCount{ WeakpassLines } );
    view.textWrapSet( true );
    view.updateData();
    REQUIRE( view.vScrollBar()->maximum() == std::numeric_limits<int>::max() );
    view.vScrollBar()->setValue( 0 );
    view.vScrollBar()->setValue( std::numeric_limits<int>::max() );
    CHECK( view.topLine().get() == WeakpassLines - visible );

    // Single overflowing wrapped line must stay clamped to valid row index 0
    // even after layout initializes leftMarginPx_ and produces synthetic range 1.
    data.setLongLine( QString( 20'000, QLatin1Char( 'x' ) ) );
    data.setLineCount( 1_lcount );
    view.updateData();
    (void)view.grab();
    view.updateData();
    REQUIRE( view.vScrollBar()->maximum() == 1 );
    view.vScrollBar()->setValue( 1 );
    CHECK( view.topLine() == 0_lnum );
}
