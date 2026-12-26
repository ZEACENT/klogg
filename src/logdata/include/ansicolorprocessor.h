#ifndef ANSICOLORPROCESSOR_H
#define ANSICOLORPROCESSOR_H

#include <optional>
#include <string_view>

#include <QString>
#include <QRegularExpression>
#include <QtGlobal>

#include "containers.h"
#include "linetypes.h"

enum class AnsiProcessingMode {
    Plain,
    Strip,
    Render,
};

struct AnsiColorSpan {
    LineColumn startColumn;
    LineLength length;
    std::optional<quint32> foreground;
    std::optional<quint32> background;
};

struct ProcessedAnsiLine {
    QString text;
    klogg::vector<AnsiColorSpan> colorSpans;
};

ProcessedAnsiLine processAnsiSequences( QString line, AnsiProcessingMode mode );
// Byte-level UTF-8 CSI stripping matching processAnsiSequences(Strip/Render)
// without UTF-16 conversion. Caller must supply valid UTF-8 bytes.
void appendStrippedAnsiUtf8( std::string_view line, klogg::vector<char>& output );
// Common decoded-text normalization: ANSI first, then prefilter removal, with
// color coordinates expressed in the resulting text (before Tab expansion).
ProcessedAnsiLine processLogLine( QString line, AnsiProcessingMode mode,
                                  const QRegularExpression& prefilter );

#endif // ANSICOLORPROCESSOR_H
