/*
 * Copyright (C) 2026
 *
 * This file is part of klogg.
 */

#define CATCH_CONFIG_RUNNER
#include <catch2/catch.hpp>

#include <QCoreApplication>

#include "configuration.h"
#include "livestreamfilesink.h"
#include "persistentinfo.h"
#include "taskschedulerlifetime.h"

const bool PersistentInfo::ForcePortable = true;

int main( int argc, char* argv[] )
{
    klogg::TaskSchedulerLifetime taskScheduler;
    QCoreApplication application( argc, argv );
    Configuration::getSynced();
    const auto result = Catch::Session().run( argc, argv );
    klogg::LiveStreamFileSink::shutdownBackgroundWorkers();
    return result;
}
