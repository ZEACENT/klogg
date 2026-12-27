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

#include "cpu_info.h"

#include <QtGlobal>

#if defined( __aarch64__ ) || defined( _M_ARM64 )

CpuInstructions supportedCpuInstructions()
{
    // ARMv8-A mandates Advanced SIMD (NEON).
    return CpuInstructions::NEON;
}

#elif defined( Q_OS_WIN ) && ( defined( _M_X64 ) || defined( _M_IX86 ) || defined( __x86_64__ ) || defined( __i386__ ) )

#include <array>
#include <bitset>
#include <vector>

#include <immintrin.h>
#include <intrin.h>

CpuInstructions supportedCpuInstructions()
{
    CpuInstructions cpuInstructions = CpuInstructions::NONE;

    std::array<int, 4> cpui{};
    __cpuid( cpui.data(), 0 );

    const auto maxLeaf = cpui[ 0 ];
    std::vector<std::array<int, 4>> data;
    data.reserve( static_cast<size_t>( maxLeaf ) + 1u );

    for ( int leaf = 0; leaf <= maxLeaf; ++leaf ) {
        __cpuidex( cpui.data(), leaf, 0 );
        data.push_back( cpui );
    }

    bool osAvxEnabled = false;
    bool osAvx512Enabled = false;
    if ( maxLeaf >= 1 ) {
        const std::bitset<32> leaf1Ecx( static_cast<unsigned long long>( data[ 1 ][ 2 ] ) );
        const std::bitset<32> leaf1Edx( static_cast<unsigned long long>( data[ 1 ][ 3 ] ) );

        if ( leaf1Edx[ 26 ] ) {
            cpuInstructions |= CpuInstructions::SSE2;
        }
        if ( leaf1Ecx[ 0 ] ) {
            cpuInstructions |= CpuInstructions::SSE3;
        }
        if ( leaf1Ecx[ 9 ] ) {
            cpuInstructions |= CpuInstructions::SSSE3;
        }
        if ( leaf1Ecx[ 19 ] ) {
            cpuInstructions |= CpuInstructions::SSE41;
        }
        if ( leaf1Ecx[ 23 ] ) {
            cpuInstructions |= CpuInstructions::POPCNT;
        }
        if ( leaf1Ecx[ 27 ] ) {
            const auto xcr0 = _xgetbv( 0 );
            osAvxEnabled = ( xcr0 & 0x6u ) == 0x6u;
            osAvx512Enabled = ( xcr0 & 0xE6u ) == 0xE6u;
        }
        if ( leaf1Ecx[ 28 ] && osAvxEnabled ) {
            cpuInstructions |= CpuInstructions::AVX;
        }
    }

    if ( maxLeaf >= 7 ) {
        const std::bitset<32> leaf7Ebx( static_cast<unsigned long long>( data[ 7 ][ 1 ] ) );
        const std::bitset<32> leaf7Ecx( static_cast<unsigned long long>( data[ 7 ][ 2 ] ) );

        if ( leaf7Ebx[ 5 ] && osAvxEnabled ) {
            cpuInstructions |= CpuInstructions::AVX2;
        }
        if ( leaf7Ebx[ 16 ] && osAvx512Enabled ) {
            cpuInstructions |= CpuInstructions::AVX512F;
        }
        if ( leaf7Ecx[ 1 ] && osAvx512Enabled ) {
            cpuInstructions |= CpuInstructions::AVX512VBMI;
        }
    }

    return cpuInstructions;
}

#elif defined( Q_OS_LINUX ) && ( defined( __x86_64__ ) || defined( __i386__ ) )

CpuInstructions supportedCpuInstructions()
{
    CpuInstructions cpuInstructions = CpuInstructions::NONE;

    if ( __builtin_cpu_supports( "sse2" ) ) {
        cpuInstructions |= CpuInstructions::SSE2;
    }
    if ( __builtin_cpu_supports( "sse3" ) ) {
        cpuInstructions |= CpuInstructions::SSE3;
    }
    if ( __builtin_cpu_supports( "ssse3" ) ) {
        cpuInstructions |= CpuInstructions::SSSE3;
    }
    if ( __builtin_cpu_supports( "sse4.1" ) ) {
        cpuInstructions |= CpuInstructions::SSE41;
    }
    if ( __builtin_cpu_supports( "popcnt" ) ) {
        cpuInstructions |= CpuInstructions::POPCNT;
    }
    if ( __builtin_cpu_supports( "avx" ) ) {
        cpuInstructions |= CpuInstructions::AVX;
    }
    if ( __builtin_cpu_supports( "avx2" ) ) {
        cpuInstructions |= CpuInstructions::AVX2;
    }
    if ( __builtin_cpu_supports( "avx512f" ) ) {
        cpuInstructions |= CpuInstructions::AVX512F;
    }
    if ( __builtin_cpu_supports( "avx512vbmi" ) ) {
        cpuInstructions |= CpuInstructions::AVX512VBMI;
    }
    return cpuInstructions;
}

#elif defined( Q_OS_MACOS ) && ( defined( __x86_64__ ) || defined( __i386__ ) )

#include <sys/sysctl.h>

namespace {
bool hasMacOsSysctlFlag( const char* name )
{
    int flagValue = 0;
    size_t flagSize = sizeof( flagValue );
    return sysctlbyname( name, &flagValue, &flagSize, nullptr, 0 ) == 0 && flagValue != 0;
}
} // namespace

CpuInstructions supportedCpuInstructions()
{
    CpuInstructions cpuInstructions = CpuInstructions::NONE;
    if ( hasMacOsSysctlFlag( "hw.optional.sse2" ) ) {
        cpuInstructions |= CpuInstructions::SSE2;
    }
    if ( hasMacOsSysctlFlag( "hw.optional.sse3" ) ) {
        cpuInstructions |= CpuInstructions::SSE3;
    }
    if ( hasMacOsSysctlFlag( "hw.optional.supplementalsse3" ) ) {
        cpuInstructions |= CpuInstructions::SSSE3;
    }
    if ( hasMacOsSysctlFlag( "hw.optional.sse4_1" ) ) {
        cpuInstructions |= CpuInstructions::SSE41;
    }
    if ( hasMacOsSysctlFlag( "hw.optional.sse4_2" ) ) {
        cpuInstructions |= CpuInstructions::POPCNT;
    }
    if ( hasMacOsSysctlFlag( "hw.optional.avx1_0" ) ) {
        cpuInstructions |= CpuInstructions::AVX;
    }
    if ( hasMacOsSysctlFlag( "hw.optional.avx2_0" ) ) {
        cpuInstructions |= CpuInstructions::AVX2;
    }
    if ( hasMacOsSysctlFlag( "hw.optional.avx512f" ) ) {
        cpuInstructions |= CpuInstructions::AVX512F;
    }
    if ( hasMacOsSysctlFlag( "hw.optional.avx512vbmi" ) ) {
        cpuInstructions |= CpuInstructions::AVX512VBMI;
    }
    return cpuInstructions;
}

#else

CpuInstructions supportedCpuInstructions()
{
    return CpuInstructions::NONE;
}

#endif

CpuInstructions requiredVectorscanCpuInstructions() noexcept
{
#if defined( __aarch64__ ) || defined( _M_ARM64 )
    return CpuInstructions::NEON;
#else
    CpuInstructions required = CpuInstructions::SSE2;
    required |= CpuInstructions::SSSE3;
#ifdef KLOGG_VECTORSCAN_REQUIRES_AVX2
    required |= CpuInstructions::AVX2;
#endif
#ifdef KLOGG_VECTORSCAN_REQUIRES_AVX512
    required |= CpuInstructions::AVX512F;
    required |= CpuInstructions::AVX512VBMI;
#endif
    return required;
#endif
}
