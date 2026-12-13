/*
 * Copyright (C) 2026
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

#ifndef LIVESTREAMTYPES_H
#define LIVESTREAMTYPES_H

#include <cstdint>

enum class LiveLogSaveAnsiMode : std::uint8_t {
    Strip,
    Preserve,
};

enum class CaptureOutputError : std::uint8_t {
    Open,
    Write,
    Flush,
    Reopen,
};

// How bindOutputFile treats an existing destination file.
enum class OutputBindMode : std::uint8_t {
    // User-initiated "Save Live Log As": truncate the destination and rewrite
    // it from the current capture.
    FreshSave,
    // Session restore: preserve prior destination content and only append new
    // data arriving after restore.
    Restore,
};

#endif // LIVESTREAMTYPES_H
