/*
 * Copyright (C) 2021 Anton Filimonov and other contributors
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

#ifndef KLOGG_CPU_INFO_H
#define KLOGG_CPU_INFO_H

enum class CpuInstructions : unsigned {
    /// Indicates that no SIMD instructions are supported
    NONE = 0,
    SSE2 = 1u << 1,
    SSE3 = 1u << 2,
    SSSE3 = 1u << 3,
    SSE41 = 1u << 4,
    POPCNT = 1u << 5,
    AVX = 1u << 6,
    AVX2 = 1u << 7,
    AVX512F = 1u << 8,
    AVX512VBMI = 1u << 9,
    NEON = 1u << 10,
};

inline CpuInstructions& operator|=( CpuInstructions& lhs, const CpuInstructions& rhs )
{
    lhs = static_cast<CpuInstructions>( static_cast<unsigned>( lhs )
                                        | static_cast<unsigned>( rhs ) );
    return lhs;
}

inline CpuInstructions operator&( const CpuInstructions& lhs, const CpuInstructions& rhs )
{
    return static_cast<CpuInstructions>( static_cast<unsigned>( lhs )
                                         & static_cast<unsigned>( rhs ) );
}

inline CpuInstructions operator~( const CpuInstructions& value )
{
    return static_cast<CpuInstructions>( ~static_cast<unsigned>( value ) );
}

inline bool hasRequiredInstructions( CpuInstructions current, CpuInstructions required )
{
    return ( current & required ) == required;
}

CpuInstructions supportedCpuInstructions();
CpuInstructions requiredVectorscanCpuInstructions() noexcept;

#endif
