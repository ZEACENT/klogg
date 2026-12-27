#include <catch2/catch.hpp>
#include <memory>
#include <variant>

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTextCodec>
#if !defined( Q_OS_WIN )
#include <sys/stat.h>
#endif

#include "configuration.h"
#include "logdataworker.h"

namespace {
class RestoreDefaultEncoding {
public:
    RestoreDefaultEncoding() : original_( Configuration::get().defaultEncodingMib() ) {}
    ~RestoreDefaultEncoding() { Configuration::get().setDefaultEncodingMib( original_ ); }
    RestoreDefaultEncoding( const RestoreDefaultEncoding& ) = delete;
    RestoreDefaultEncoding& operator=( const RestoreDefaultEncoding& ) = delete;
private:
    int original_;
};
}

TEST_CASE( "Native indexing uses captured defaults without overwriting later GUI preferences",
           "[indexing-preparation]" )
{
    RestoreDefaultEncoding restore;
    auto& config = Configuration::get();
    const auto* originalCodec = QTextCodec::codecForName( "ISO-8859-1" );
    const auto* laterCodec = QTextCodec::codecForName( "UTF-8" );
    REQUIRE( originalCodec );
    REQUIRE( laterCodec );
    config.setDefaultEncodingMib( originalCodec->mibEnum() );
    const auto settings = IndexingSettings::capture();
    QTemporaryFile file;
    REQUIRE( file.open() );
    auto data = std::make_shared<IndexingData>();
    AtomicFlag interrupted;
    FullIndexOperation operation{ file.fileName(), data, interrupted, nullptr, settings };
    config.setDefaultEncodingMib( laterCodec->mibEnum() );
    REQUIRE( std::get<bool>( operation.run() ) );
    IndexingData::ConstAccessor indexed{ data.get() };
    REQUIRE( indexed.getEncodingGuess() );
    CHECK( indexed.getEncodingGuess()->mibEnum() == originalCodec->mibEnum() );
    REQUIRE( indexed.getContentSnapshot() );
    CHECK( indexed.getContentSnapshot()->lineCount() == 0_lcount );
    CHECK( config.defaultEncodingMib() == laterCodec->mibEnum() );
}

TEST_CASE( "Encoding detection honors an explicit fallback without consulting current preferences",
           "[indexing-preparation]" )
{
    RestoreDefaultEncoding restore;
    const auto* fallback = QTextCodec::codecForName( "ISO-8859-1" );
    const auto* current = QTextCodec::codecForName( "UTF-8" );
    REQUIRE( fallback );
    REQUIRE( current );
    Configuration::get().setDefaultEncodingMib( current->mibEnum() );
    const klogg::vector<char> empty;
    const auto* detected = EncodingDetector::getInstance().detectEncoding( empty, fallback->mibEnum() );
    REQUIRE( detected );
    CHECK( detected->mibEnum() == fallback->mibEnum() );
    CHECK( Configuration::get().defaultEncodingMib() == current->mibEnum() );
}

TEST_CASE( "FullIndexOperation safely handles non-regular and non-seekable paths",
           "[indexing-preparation][non-seekable]" )
{
    QTemporaryDir dir;
    REQUIRE( dir.isValid() );

    const auto assertHandledAsEmpty = []( const QString& path ) {
        auto data = std::make_shared<IndexingData>();
        AtomicFlag interrupted;
        FullIndexOperation operation{ path, data, interrupted };
        QSignalSpy progressSpy{ &operation, &IndexOperation::indexingProgressed };
        QSignalSpy finishedSpy{ &operation, &IndexOperation::indexingFinished };

        const auto result = operation.run();
        REQUIRE( std::holds_alternative<bool>( result ) );
        CHECK( std::get<bool>( result ) );
        REQUIRE( finishedSpy.count() == 1 );
        CHECK( finishedSpy.at( 0 ).at( 0 ).toBool() );
        REQUIRE( progressSpy.count() >= 1 );
        CHECK( progressSpy.last().at( 0 ).toInt() == 100 );

        IndexingData::ConstAccessor indexed{ data.get() };
        const auto snapshot = indexed.getContentSnapshot();
        REQUIRE( snapshot );
        CHECK( snapshot->lineCount() == 0_lcount );
        CHECK( snapshot->byteSize() == 0 );
        CHECK_FALSE( snapshot->isFileBacked() );
    };

    SECTION( "directory path is rejected as non-regular" ) {
        assertHandledAsEmpty( dir.path() );

        auto data = std::make_shared<IndexingData>();
        AtomicFlag interrupted;
        CheckFileChangesOperation checkOp{ dir.path(), data, interrupted };
        const auto status = checkOp.run();
        REQUIRE( std::holds_alternative<MonitoredFileStatus>( status ) );
        CHECK( std::get<MonitoredFileStatus>( status ) == MonitoredFileStatus::Truncated );
    }

    SECTION( "character device is rejected as non-seekable" ) {
#if defined( Q_OS_WIN )
        assertHandledAsEmpty( QStringLiteral( "\\\\.\\NUL" ) );
#else
        assertHandledAsEmpty( QStringLiteral( "/dev/null" ) );
#endif
    }

#if !defined( Q_OS_WIN )
    SECTION( "POSIX FIFO is rejected without blocking on a writer" ) {
        const auto fifoPath = dir.filePath( QStringLiteral( "live.fifo" ) );
        const auto nativeFifo = QFile::encodeName( fifoPath );
        REQUIRE( ::mkfifo( nativeFifo.constData(), 0600 ) == 0 );
        assertHandledAsEmpty( fifoPath );

        auto data = std::make_shared<IndexingData>();
        AtomicFlag interrupted;
        CheckFileChangesOperation checkOp{ fifoPath, data, interrupted };
        const auto status = checkOp.run();
        REQUIRE( std::holds_alternative<MonitoredFileStatus>( status ) );
        CHECK( std::get<MonitoredFileStatus>( status ) == MonitoredFileStatus::Truncated );
    }
#endif
}
