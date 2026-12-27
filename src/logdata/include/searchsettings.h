#ifndef KLOGG_SEARCHSETTINGS_H
#define KLOGG_SEARCHSETTINGS_H

#include <cstdint>

#include "ansicolorprocessor.h"
#include "configuration.h"
#include "lineinterpretationpolicy.h"

AnsiProcessingMode configuredAnsiProcessingMode( const Configuration& config );
klogg::LineInterpretationPolicy configuredLineInterpretationPolicy( const Configuration& config );

// Capture on the request owner's thread, never in a dispatched operation.
struct SearchSettings {
    int readBufferSizeLines = 10000;
    uint32_t matchingThreads = 1;
    bool useBlockScan = true;
    RegexpEngine backend = RegexpEngine::QRegularExpression;
    klogg::LineInterpretationPolicy interpretation;

    static SearchSettings capture();
};

#endif
