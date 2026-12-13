/*
 * Copyright (C) 2026
 *
 * This file is part of klogg.
 */

#include "livelogclosetransaction.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "livelogcontroller.h"

namespace klogg::livelog {

LiveLogCloseTransaction::LiveLogCloseTransaction(
    LiveLogController& controller, AdbLogcatSource& source,
    LiveLogExportService& exportService, Mode mode, QObject* parent )
    : LiveLogCloseTransaction( controller, source, exportService, mode, Config{}, parent )
{
}

LiveLogCloseTransaction::LiveLogCloseTransaction(
    LiveLogController& controller, AdbLogcatSource& source,
    LiveLogExportService& exportService, Mode mode, Config config, QObject* parent )
    : QObject( parent )
    , controller_( controller )
    , source_( source )
    , exportService_( exportService )
    , config_( config )
{
    Q_UNUSED( mode );
    config_.stopTimeoutMs = std::max( 0, config_.stopTimeoutMs );
    timer_.setParent( this );
    timer_.setSingleShot( true );
    timer_.setTimerType( Qt::PreciseTimer );
    QObject::connect( &timer_, &QTimer::timeout, this, &LiveLogCloseTransaction::advance );
}

void LiveLogCloseTransaction::setCallbacks( FailureCallback failure,
                                            FinishedCallback finished )
{
    failureCallback_ = std::move( failure );
    finishedCallback_ = std::move( finished );
}

void LiveLogCloseTransaction::start()
{
    if ( stage_ != Stage::Idle ) {
        return;
    }
    stage_ = Stage::AwaitingStop;
    stopWait_.start();
    controller_.stopRequested( klogg::livecapture::StopDisposition::SettleAccepted );
    scheduleAdvance();
}

void LiveLogCloseTransaction::retry()
{
    if ( stage_ != Stage::AwaitingDecision ) {
        return;
    }
    const auto failureKind = lastFailureKind_;
    lastFailureKind_.reset();
    if ( failureKind == FailureKind::StopTimeout ) {
        stage_ = Stage::AwaitingStop;
        stopWait_.restart();
        scheduleAdvance();
        return;
    }
    stage_ = Stage::Flushing;
    scheduleAdvance();
}

void LiveLogCloseTransaction::cancel()
{
    if ( stage_ == Stage::Finished || stage_ == Stage::Idle ) {
        return;
    }
    timer_.stop();
    finish( Result::Cancelled );
}

void LiveLogCloseTransaction::closeAnywayPossibleLoss()
{
    if ( stage_ != Stage::AwaitingDecision ) {
        return;
    }
    finish( Result::CloseAnywayPossibleLoss );
}

bool LiveLogCloseTransaction::isRunning() const noexcept
{
    return stage_ != Stage::Idle && stage_ != Stage::Finished;
}

void LiveLogCloseTransaction::scheduleAdvance( int delayMs )
{
    timer_.start( std::max( 1, delayMs ) );
}

void LiveLogCloseTransaction::advance()
{
    switch ( stage_ ) {
    case Stage::Idle:
    case Stage::AwaitingDecision:
    case Stage::Finished:
        return;
    case Stage::AwaitingStop:
        if ( !source_.isInputTerminated() ) {
            if ( stopWait_.isValid() && stopWait_.elapsed() >= config_.stopTimeoutMs ) {
                stage_ = Stage::AwaitingDecision;
                lastFailureKind_ = FailureKind::StopTimeout;
                if ( failureCallback_ ) {
                    failureCallback_( Failure{ FailureKind::StopTimeout, std::nullopt } );
                }
                return;
            }
            scheduleAdvance();
            return;
        }
        if ( const auto job = exportService_.activeJob(); job ) {
            if ( !job->isFinished() ) {
                job->cancel();
                stage_ = Stage::AwaitingExport;
                scheduleAdvance();
                return;
            }
            job->waitForFinished();
        }
        stage_ = Stage::Flushing;
        advance();
        return;
    case Stage::AwaitingExport:
        if ( const auto job = exportService_.activeJob(); job ) {
            if ( !job->isFinished() ) {
                scheduleAdvance();
                return;
            }
            job->waitForFinished();
        }
        stage_ = Stage::Flushing;
        advance();
        return;
    case Stage::Flushing:
        flushAndFinish();
        return;
    }
}

void LiveLogCloseTransaction::flushAndFinish()
{
    if ( !source_.isInputTerminated() ) {
        stage_ = Stage::AwaitingStop;
        stopWait_.restart();
        scheduleAdvance();
        return;
    }
    const auto outputError = source_.flushOutputForClose();
    if ( outputError.has_value() ) {
        stage_ = Stage::AwaitingDecision;
        lastFailureKind_ = FailureKind::OutputFlush;
        if ( failureCallback_ ) {
            failureCallback_( Failure{ FailureKind::OutputFlush, outputError } );
        }
        return;
    }
    finish( Result::ReadyToRemove );
}

void LiveLogCloseTransaction::finish( Result result )
{
    if ( stage_ == Stage::Finished ) {
        return;
    }
    stage_ = Stage::Finished;
    timer_.stop();
    if ( finishedCallback_ ) {
        finishedCallback_( result );
    }
}

} // namespace klogg::livelog
