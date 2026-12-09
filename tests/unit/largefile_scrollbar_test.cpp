#include <catch2/catch.hpp>

#include <limits>

#include <QScrollBar>
#include <QTextCodec>

#include "abstractlogdata.h"
#include "abstractlogview.h"
#include "quickfindpattern.h"

namespace {
class HugeLineCountLogData final : public AbstractLogData {
  public:
    explicit HugeLineCountLogData( LinesCount lines )
        : lineCount_( lines )
    {
    }

  private:
    QString doGetLineString( LineNumber line ) const override
    {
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
    LineLength doGetMaxLength() const override { return 32_length; }
    LineLength doGetLineLength( LineNumber line ) const override
    {
        return LineLength{ doGetLineString( line ).size() };
    }
    void doSetDisplayEncoding( const char* ) override {}
    QTextCodec* doGetDisplayEncoding() const override { return QTextCodec::codecForName( "UTF-8" ); }
    void doAttachReader() const override {}
    void doDetachReader() const override {}

    LinesCount lineCount_;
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
    constexpr uint64_t WeakpassLines = 8'440'000'000ULL;
    HugeLineCountLogData data{ LinesCount{ WeakpassLines } };
    QuickFindPattern pattern;
    HugeScrollLogView view{ &data, &pattern };
    view.resize( 800, 600 );
    view.show();
    view.updateData();

    REQUIRE( view.vScrollBar()->maximum() == std::numeric_limits<int>::max() );

    const auto visible = static_cast<uint64_t>( view.vScrollBar()->pageStep() );
    REQUIRE( visible > 1 );
    view.vScrollBar()->setValue( std::numeric_limits<int>::max() );
    CHECK( view.topLine().get() == WeakpassLines - visible );
    CHECK( view.topLine().get() < WeakpassLines - 1 );

    view.textWrapSet( true );
    view.updateData();
    REQUIRE( view.vScrollBar()->maximum() == std::numeric_limits<int>::max() );
    view.vScrollBar()->setValue( 0 );
    view.vScrollBar()->setValue( std::numeric_limits<int>::max() );
    CHECK( view.topLine().get() == WeakpassLines - visible );
}
