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

#define CATCH_CONFIG_RUNNER
#include <catch2/catch.hpp>

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QThreadPool>

#include <logger.h>

#include "capture_child_observation.h"
#include "configuration.h"
#include "crash_trace.h"
#include "filewatcher.h"
#include "livestreamfilesink.h"
#include <persistentinfo.h>
#include "test_utils.h"
#include "taskschedulerlifetime.h"

const bool PersistentInfo::ForcePortable = true;

namespace {
void configureTestTempDir()
{
    const auto tempDir = QDir::cleanPath( QDir::currentPath() + QDir::separator()
                                          + QLatin1String( "test_tmp" ) );

    QDir tempDirectory{ tempDir };
    const auto preservesParentTempDir
        = qEnvironmentVariableIsSet( "KLOGG_TEST_PRESERVE_TEMP_DIR" );
    if ( tempDirectory.exists() && !preservesParentTempDir ) {
        tempDirectory.removeRecursively();
    }

    QDir{}.mkpath( tempDir );

    const auto tempDirUtf8 = QDir::toNativeSeparators( tempDir ).toUtf8();
    qputenv( "TMP", tempDirUtf8 );
    qputenv( "TEMP", tempDirUtf8 );
    qputenv( "TMPDIR", tempDirUtf8 );
}
} // namespace

int main( int argc, char* argv[] )
{
    using klogg::testing::CaptureChildPhase;
    using klogg::testing::recordCaptureChildPhase;
    recordCaptureChildPhase( CaptureChildPhase::MainEnter );
    klogg::TaskSchedulerLifetime taskScheduler;
    QApplication a( argc, argv );
    recordCaptureChildPhase( CaptureChildPhase::ApplicationReady );

#ifdef _WIN32
    qputenv( "KLOGG_TEST_TRACE_SEARCH_TERMINALS", "1" );
#endif
    klogg::testing::installFirstChanceCrashTrace();
    logging::enableLogging( true, logging::LogLevel::Warning );
    configureTestTempDir();

    auto& config = Configuration::getSynced();
    Q_UNUSED( config );
    configureProductLikeRegexpEngine( config );

    recordCaptureChildPhase( CaptureChildPhase::CatchDispatch );
    const auto result = Catch::Session().run( argc, argv );
    klogg::LiveStreamFileSink::shutdownBackgroundWorkers();
    QCoreApplication::sendPostedEvents( nullptr, QEvent::DeferredDelete );
    QCoreApplication::processEvents();
    QThreadPool::globalInstance()->waitForDone();
#ifdef KLOGG_TESTING
    if ( auto* watcher = FileWatcher::existingInstanceForTest(); watcher != nullptr ) {
        (void) watcher->waitForIdleForTest( 5000 );
    }
#endif
    return result;
}
