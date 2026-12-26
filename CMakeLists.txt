cmake_minimum_required(VERSION 3.14)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR
          "In-source builds are not supported. Configure with a separate build directory, "
          "for example: cmake -S . -B build_root"
  )
endif()

# Keep old dependency projects compatible with newer CMake policy handling.
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "Minimum policy version for dependencies" FORCE)
endif()

# Allow dependencies with older minimum CMake requirements
if(POLICY CMP0169)
  cmake_policy(SET CMP0169 OLD)
endif()

# Read version from environment variable (set by CI/CD) or generate from current date
set(BUILD_VERSION
    $ENV{KLOGG_VERSION}
    CACHE STRING "build version"
)

# Generate version from current date if not provided via environment variable
if(NOT BUILD_VERSION OR BUILD_VERSION STREQUAL "")
  string(TIMESTAMP KLOGG_AUTO_VERSION "%y.%m.%d" UTC)
  set(BUILD_VERSION "${KLOGG_AUTO_VERSION}" CACHE STRING "build version" FORCE)
  message(STATUS "Auto-generated version from build date: ${BUILD_VERSION}")
else()
  message(STATUS "Using version from environment: ${BUILD_VERSION}")
endif()

# Parse BUILD_VERSION to extract major.minor.patch for project() call
# BUILD_VERSION format is typically YY.MM.DD or YY.MM.DD.BUILD_NUMBER
string(REGEX MATCHALL "[0-9]+" _versionComponents "${BUILD_VERSION}")
list(LENGTH _versionComponents _len)

# Extract version components with defaults
if(${_len} GREATER 0)
  list(GET _versionComponents 0 _major)
else()
  set(_major "0")
endif()
if(${_len} GREATER 1)
  list(GET _versionComponents 1 _minor)
else()
  set(_minor "0")
endif()
if(${_len} GREATER 2)
  list(GET _versionComponents 2 _patch)
else()
  set(_patch "0")
endif()

# Use parsed version for project() call (will be overridden by prepare_version.cmake if BUILD_VERSION is set)
project(
  klogg
  VERSION ${_major}.${_minor}.${_patch}
  DESCRIPTION "klogg log viewer"
  LANGUAGES C CXX ASM
)

set(KLOGG_REPOSITORY_OWNER ZEACENT)
string(TOLOWER ${KLOGG_REPOSITORY_OWNER} KLOGG_REPOSITORY_OWNER_LOWER)
set(PROJECT_HOMEPAGE_URL "https://github.com/${KLOGG_REPOSITORY_OWNER}/${PROJECT_NAME}")
set(KLOGG_APPLICATION_ID "com.github.${KLOGG_REPOSITORY_OWNER_LOWER}.${PROJECT_NAME}")

string(TIMESTAMP PRODUCT_CURRENT_YEAR "%Y")
set(COMPANY "Anton Filimonov")
set(COPYRIGHT "Copyright (c) 2020-${PRODUCT_CURRENT_YEAR} ZEACENT, Nicolas Bonnefon, Anton Filimonov and other contributors.")
set(PROJECT_DESCRIPTION "${PROJECT_NAME} log viewer")

configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/packaging/osx/distribution.xml.in
  ${CMAKE_CURRENT_BINARY_DIR}/generated/distribution.xml
  @ONLY
)

option(KLOGG_BUILD_TESTS "Build tests" ON)
option(KLOGG_BUILD_BENCHMARKS "Build benchmark tools" ON)
option(KLOGG_USE_LTO "Use link time optimization" ON)
option(KLOGG_USE_SENTRY "Use Sentry" OFF)
option(KLOGG_GENERIC_CPU "Build for generic CPU" OFF)
option(KLOGG_VECTORSCAN_EXPERIMENTAL_AVX512
       "Enable experimental AVX512/AVX512VBMI Vectorscan codegen" OFF)
option(KLOGG_PERF_MEASURE_STREAMING "Enable streaming pipeline performance meters (off by default, for local perf profiling)" OFF)
option(KLOGG_OSX_DEPLOYMENT_TARGET "Override target MacOS version" "")
set(KLOGG_RUNTIME_INSTALL_COMPONENT klogg-runtime)
set(KLOGG_TSAN_QT_PREFIX "" CACHE PATH "Required TSan-instrumented Qt installation prefix")
set(KLOGG_TSAN_QT_VERSION "" CACHE STRING "Required TSan-instrumented Qt version")

if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR
          "Windows x86 (32-bit) support has ended. The last x86 release is v26.08.08.1096. "
          "Use a 64-bit Windows toolchain."
  )
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 4)
  set(KLOGG_ARCH 32)
else()
  set(KLOGG_ARCH 64)
endif()

option(KLOGG_USE_VECTORSCAN "Use Vectorscan" ON)

# BUILD_VERSION is already set above from environment variable or date
# BUILD_NUMBER is extracted from BUILD_VERSION by prepare_version.cmake
set(BUILD_NUMBER
    ""
    CACHE STRING "build number"
)

set(NOTICE_FILE ${CMAKE_CURRENT_SOURCE_DIR}/NOTICE)
set(COPYING_FILE ${CMAKE_CURRENT_SOURCE_DIR}/COPYING)

set(README_FILE ${CMAKE_CURRENT_SOURCE_DIR}/README.md)

set(DOCUMENTATION_FILE ${CMAKE_CURRENT_SOURCE_DIR}/DOCUMENTATION.md)
set(DOCUMENTATION_HTML ${CMAKE_BINARY_DIR}/generated/documentation.html)
set(DOCUMENTATION_RESOURCE ${CMAKE_BINARY_DIR}/generated/documentation.qrc)

if(WIN32)
  set(ICON_NAME klogg.ico)
elseif(APPLE)
  set(ICON_NAME klogg.icns)
endif()

if(NOT
   ${ICON_NAME}
   STREQUAL
   ""
)
  set(ICON_FILE ${CMAKE_CURRENT_SOURCE_DIR}/Resources/${ICON_NAME})
endif()

if(MSVC AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19.14)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /experimental:external /external:W0 ")
  set(CMAKE_INCLUDE_SYSTEM_FLAG_CXX "/external:I ")
endif()

set(out_dir "${CMAKE_BINARY_DIR}/output")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${out_dir}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${out_dir}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${out_dir}")

set(CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
#set(CMAKE_CXX_EXTENSIONS OFF)

include(StandardProjectSettings)
include(ucm)
# ucm declares an older standalone minimum; keep the enclosing project on the
# CMake 3.14 policy baseline after returning from the bundled module.
cmake_policy(VERSION 3.14)
# Modern CMake deduplicates only for linkers known to rescan static archives;
# traditional linkers retain required repetition. Guards keep CMake 3.14 valid.
if(POLICY CMP0156)
  cmake_policy(SET CMP0156 NEW)
endif()
if(POLICY CMP0179)
  cmake_policy(SET CMP0179 NEW)
endif()
include(prepare_version)
include(FindPkgConfig)
include(GNUInstallDirs)

set(KLOGG_TARGET_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
  list(LENGTH CMAKE_OSX_ARCHITECTURES _klogg_osx_arch_count)
  if(_klogg_osx_arch_count EQUAL 1)
    set(KLOGG_TARGET_ARCH "${CMAKE_OSX_ARCHITECTURES}")
  endif()
endif()
if(NOT KLOGG_TARGET_ARCH)
  set(KLOGG_TARGET_ARCH "${CMAKE_HOST_SYSTEM_PROCESSOR}")
endif()
string(TOLOWER "${KLOGG_TARGET_ARCH}" KLOGG_TARGET_ARCH_LOWER)
if(KLOGG_TARGET_ARCH_LOWER MATCHES "^(arm64|aarch64)$")
  set(KLOGG_IS_ARM64 TRUE)
else()
  set(KLOGG_IS_ARM64 FALSE)
endif()

if(MSVC)
  if(CMAKE_CXX_FLAGS MATCHES "/W[0-4]")
    string(
      REGEX
      REPLACE "/W[0-4]"
              "/W4"
              CMAKE_CXX_FLAGS
              "${CMAKE_CXX_FLAGS}"
    )
  else(CMAKE_CXX_FLAGS MATCHES "/W[0-4]")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /W4")
  endif(CMAKE_CXX_FLAGS MATCHES "/W[0-4]")

  if(CMAKE_C_FLAGS MATCHES "/W[0-4]")
    string(
      REGEX
      REPLACE "/W[0-4]"
              "/W4"
              CMAKE_C_FLAGS
              "${CMAKE_C_FLAGS}"
    )
  else(CMAKE_C_FLAGS MATCHES "/W[0-4]")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /W4")
  endif(CMAKE_C_FLAGS MATCHES "/W[0-4]")

  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /D __SSE4_1__=1 /D __SSE4_2__=1")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /D __SSE4_1__=1 /D __SSE4_2__=1")

  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /bigobj /utf-8")
else()
  ucm_add_flags(CXX "-fno-sized-deallocation -fno-omit-frame-pointer")

  if(KLOGG_IS_ARM64)
    if(KLOGG_GENERIC_CPU)
      ucm_add_flags(C CXX "-march=armv8-a -mtune=generic")
    else()
      ucm_add_flags(C CXX "-march=native -mtune=generic")
    endif()
  else()
    ucm_add_flags(C CXX "-mmmx -msse -msse2 -msse3 -mssse3 -msse4.1 -msse4.2 -mpopcnt")
    if(KLOGG_GENERIC_CPU)
      ucm_add_flags(C CXX "-march=x86-64 -mtune=generic")
    else()
      ucm_add_flags(C CXX "-march=native -mtune=generic")
    endif()
  endif()
endif(MSVC)

# standard compiler warnings
# Link this 'library' to use the warnings specified in CompilerWarnings.cmake
include(CompilerWarnings)
add_library(project_warnings INTERFACE)
set_project_warnings(project_warnings)

# Link this 'library' to set the c++ standard / compile-time options requested
include(CompilerFlags)
add_library(project_options INTERFACE)
set_project_compile_flags(project_options)

# CI sanitizer legs build RelWithDebInfo with -g1 (line tables only) instead of
# full -g: sanitizer reports are symbolized from the symbol table plus DWARF
# line info, so the full debug tree is unused weight that inflates compile time
# and the ccache footprint. Enable on the CI sanitizer legs only
# (-DKLOGG_CI_LIGHT_DEBUG=ON); release builds keep full -g unchanged.
option(KLOGG_CI_LIGHT_DEBUG "Use -g1 instead of -g for RelWithDebInfo (CI sanitizer legs)" OFF)
if(KLOGG_CI_LIGHT_DEBUG)
  foreach(_klogg_lang C CXX)
    if(CMAKE_${_klogg_lang}_FLAGS_RELWITHDEBINFO MATCHES "(^| )-g( |$)")
      string(REGEX REPLACE "(^| )-g( |$)" "\\1-g1\\2" CMAKE_${_klogg_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_klogg_lang}_FLAGS_RELWITHDEBINFO}")
    else()
      string(APPEND CMAKE_${_klogg_lang}_FLAGS_RELWITHDEBINFO " -g1")
    endif()
  endforeach()
endif()

if(KLOGG_PERF_MEASURE_STREAMING)
  target_compile_definitions(project_options INTERFACE KLOGG_PERF_MEASURE_STREAMING)
endif()

# sanitizer options if supported by compiler
include(Sanitizers)
enable_sanitizers(project_options)

ucm_print_flags()

if(APPLE)
  if(KLOGG_IS_ARM64)
    message("Adding missing Threads workaround")
    set(CMAKE_THREAD_LIBS_INIT "-lpthread")
    set(CMAKE_HAVE_THREADS_LIBRARY 1)
    set(CMAKE_USE_WIN32_THREADS_INIT 0)
    set(CMAKE_USE_PTHREADS_INIT 1)
    set(THREADS_PREFER_PTHREAD_FLAG ON)
  endif()
endif()

set(KLOGG_QT_COMPONENTS Core Gui Widgets Concurrent Network Xml Svg)
if(KLOGG_BUILD_TESTS)
  list(APPEND KLOGG_QT_COMPONENTS Test)
endif()

find_package(
  QT
  NAMES
  Qt6
  Qt5
  COMPONENTS ${KLOGG_QT_COMPONENTS}
  REQUIRED
)
find_package(
  Qt${QT_VERSION_MAJOR}
  COMPONENTS ${KLOGG_QT_COMPONENTS}
  REQUIRED
)

set(KLOGG_QT_VERSION ${Qt${QT_VERSION_MAJOR}Core_VERSION})

if(ENABLE_SANITIZER_THREAD AND UNIX)
  if(APPLE)
    message(
      STATUS
        "macOS TSan covers first-party and source-built dependencies; prebuilt Qt remains uninstrumented. The Linux source-built Qt TSan leg verifies Qt internals."
    )
  else()
    include(VerifyTsanQt)
    set(_klogg_tsan_qt_targets)
    foreach(_klogg_qt_component ${KLOGG_QT_COMPONENTS})
      list(APPEND _klogg_tsan_qt_targets Qt${QT_VERSION_MAJOR}::${_klogg_qt_component})
    endforeach()
    klogg_verify_tsan_qt(${_klogg_tsan_qt_targets})
  endif()
endif()

message("Qt version ${KLOGG_QT_VERSION}")
message("LTO ${KLOGG_USE_LTO}")

if(KLOGG_USE_LTO)
  # Bound parallel LTO linkers under Ninja so 10+ test/app executables do not
  # thrash memory and CPU cores simultaneously on 3-4 core CI VMs.
  if(CMAKE_GENERATOR MATCHES "Ninja")
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS klogg_lto_link=2)
    set(CMAKE_JOB_POOL_LINK klogg_lto_link)
  endif()
  # Share Apple ld64's ThinLTO native-object cache across all executables
  # linking klogg's static libraries (klogg, klogg_grep, tests, benchmarks),
  # avoiding 10x redundant ThinLTO codegen of the same bitcode modules.
  if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(_klogg_lto_cache_dir "${CMAKE_BINARY_DIR}/lto_cache")
    file(MAKE_DIRECTORY "${_klogg_lto_cache_dir}")
    add_link_options("LINKER:-cache_path_lto,${_klogg_lto_cache_dir}")
  endif()
endif()

if(APPLE)
  if(${KLOGG_OSX_DEPLOYMENT_TARGET})
    set(CMAKE_OSX_DEPLOYMENT_TARGET ${KLOGG_OSX_DEPLOYMENT_TARGET})
    message("OSX target ${CMAKE_OSX_DEPLOYMENT_TARGET}")
  endif()

  if(NOT DEFINED CMAKE_OSX_SYSROOT OR CMAKE_OSX_SYSROOT STREQUAL "")
    execute_process(
      COMMAND xcrun --sdk macosx --show-sdk-path
      OUTPUT_VARIABLE KLOGG_OSX_SDK_PATH
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE KLOGG_OSX_SDK_PATH_RESULT
    )
    if(KLOGG_OSX_SDK_PATH_RESULT EQUAL 0 AND NOT KLOGG_OSX_SDK_PATH STREQUAL "")
      set(CMAKE_OSX_SYSROOT "${KLOGG_OSX_SDK_PATH}" CACHE PATH "macOS SDK path" FORCE)
      message("OSX sysroot ${CMAKE_OSX_SYSROOT}")
    endif()
  endif()

  execute_process(
    COMMAND xcrun --sdk macosx --show-sdk-version
    OUTPUT_VARIABLE KLOGG_OSX_SDK_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE KLOGG_OSX_SDK_VERSION_RESULT
  )
  if(KLOGG_OSX_SDK_VERSION_RESULT EQUAL 0 AND NOT KLOGG_OSX_SDK_VERSION STREQUAL "")
    set(_klogg_sdk_stamp "${CMAKE_BINARY_DIR}/.klogg_sdk_version")
    if(EXISTS "${_klogg_sdk_stamp}")
      file(READ "${_klogg_sdk_stamp}" _klogg_sdk_prev)
      string(STRIP "${_klogg_sdk_prev}" _klogg_sdk_prev)
      if(NOT _klogg_sdk_prev STREQUAL KLOGG_OSX_SDK_VERSION)
        message(FATAL_ERROR
                "macOS SDK version changed from ${_klogg_sdk_prev} to ${KLOGG_OSX_SDK_VERSION}. "
                "Please delete your build directory to avoid mixed SDK objects.")
      endif()
    endif()
    file(WRITE "${_klogg_sdk_stamp}" "${KLOGG_OSX_SDK_VERSION}\n")
  endif()
endif()

set(CMAKE_AUTOMOC OFF)
set(CMAKE_INCLUDE_CURRENT_DIR OFF)
set(BUILD_SHARED_LIBS OFF)

add_custom_target(ci_build)

# The app/package build never downloads ADB. It consumes only a source-built,
# hash-verified helper artifact produced by the explicit prefetch/superbuild jobs.
add_subdirectory(packaging/adb)
add_subdirectory(3rdparty)
# Static analysis options are scoped to the project's own targets: enabled
# AFTER third-party is added so vendored subprojects (CPM deps, Vectorscan,
# Sentry's mini_chromium/crashpad) are not analyzed. Newer cppcheck (2.19+ on
# Ubuntu 26.04) fails on their Chromium-style macros (BUILDFLAG(...), #error
# guards), which otherwise fails the build as a compile step.
include(StaticAnalyzers)
add_subdirectory(src)
if(${KLOGG_BUILD_BENCHMARKS})
  add_subdirectory(benchmarks)
endif()
add_subdirectory(website)

enable_testing()

# Give every registered test its own capture-coordination root and portable
# config directory so parallel ctest processes never share ownership markers
# or persisted settings (both default to per-machine locations shared by
# every klogg test binary). KLOGG_TEST_STATE_ROOT relocates that state onto
# a filesystem with working lock semantics: container builds whose build
# tree lives on a mounted/virtiofs filesystem fail QLockFile-based capture
# gates there (CI's ext4 build trees are unaffected by the default).
set(KLOGG_TEST_STATE_ROOT "${CMAKE_BINARY_DIR}/Testing" CACHE PATH
    "Directory for per-test isolation state (coordination roots, portable config)")
function(klogg_set_test_isolation test_name)
  file(MAKE_DIRECTORY "${KLOGG_TEST_STATE_ROOT}/work/${test_name}")
  set_tests_properties(
    ${test_name}
    PROPERTIES
      WORKING_DIRECTORY "${KLOGG_TEST_STATE_ROOT}/work/${test_name}"
      ENVIRONMENT
      "KLOGG_CAPTURE_COORDINATION_ROOT=${KLOGG_TEST_STATE_ROOT}/coordination/${test_name};KLOGG_PORTABLE_CONFIG_DIR=${KLOGG_TEST_STATE_ROOT}/config/${test_name}"
  )
endfunction()

function(klogg_add_runtime_test test_name target)
  if(WIN32)
    add_test(
      NAME ${test_name}
      COMMAND
        ${CMAKE_COMMAND} -E env
        "PATH=$<TARGET_FILE_DIR:${target}>$<SEMICOLON>$<TARGET_FILE_DIR:Qt${QT_VERSION_MAJOR}::Core>$<SEMICOLON>$ENV{PATH}"
        $<TARGET_FILE:${target}> -platform offscreen ${ARGN}
    )
  else()
    add_test(NAME ${test_name} COMMAND ${target} -platform offscreen ${ARGN})
  endif()

  if(test_name STREQUAL "klogg_smoke")
    set(_klogg_test_timeout 120)
  elseif(test_name STREQUAL "klogg_tests")
    set(_klogg_test_timeout 900)
  else()
    set(_klogg_test_timeout 1200)
  endif()
  set_tests_properties(${test_name} PROPERTIES TIMEOUT ${_klogg_test_timeout})
  klogg_set_test_isolation(${test_name})
endfunction()

klogg_add_runtime_test(klogg_smoke klogg -v)
if(APPLE AND KLOGG_ENABLE_IOS_NATIVE_STACK)
  get_target_property(KLOGG_SMOKE_QT_RPATH klogg KLOGG_QT_BUILD_RPATH)
  set_tests_properties(
    klogg_smoke
    PROPERTIES ENVIRONMENT
               "DYLD_FRAMEWORK_PATH=${KLOGG_SMOKE_QT_RPATH};DYLD_LIBRARY_PATH=${KLOGG_SMOKE_QT_RPATH};KLOGG_CAPTURE_COORDINATION_ROOT=${KLOGG_TEST_STATE_ROOT}/coordination/klogg_smoke;KLOGG_PORTABLE_CONFIG_DIR=${KLOGG_TEST_STATE_ROOT}/config/klogg_smoke"
  )
endif()

if(${KLOGG_BUILD_TESTS})
  add_subdirectory(tests)
endif()

# Installation and packaging
set(CMAKE_SKIP_INSTALL_ALL_DEPENDENCY true)
set(CPACK_SOURCE_IGNORE_FILES "build_root;.git")

set(CPACK_OUTPUT_FILE_PREFIX "packages")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY ${PROJECT_DESCRIPTION})
set(CPACK_PACKAGE_VENDOR ${COMPANY})
set(CPACK_PACKAGE_CONTACT "anton.filimonov@gmail.com")
set(CPACK_PACKAGE_DESCRIPTION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/packaging/description.txt")
set(CPACK_RESOURCE_FILE_LICENSE "${COPYING_FILE}")
set(CPACK_PACKAGE_VERSION
    "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}.${PROJECT_VERSION_TWEAK}"
)
set(CPACK_PACKAGE_ICON "${ICON_FILE}")

if(UNIX)
  include(InstallRequiredSystemLibraries)

  set(CPACK_STRIP_FILES "bin/klogg")

  if(APPLE)
    # macOS DMG is created directly with hdiutil in CI (not CPack).
    # See .github/actions/agent-package-mac/action.yml.
    set(CPACK_SYSTEM_NAME "OSX")

  else()
    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/app/images/hicolor/16x16/klogg.png
            DESTINATION share/icons/hicolor/16x16/apps
            COMPONENT ${KLOGG_RUNTIME_INSTALL_COMPONENT}
    )

    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/app/images/hicolor/32x32/klogg.png
            DESTINATION share/icons/hicolor/32x32/apps
            COMPONENT ${KLOGG_RUNTIME_INSTALL_COMPONENT}
    )

    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/app/images/hicolor/48x48/klogg.png
            DESTINATION share/icons/hicolor/48x48/apps
            COMPONENT ${KLOGG_RUNTIME_INSTALL_COMPONENT}
    )

    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/app/images/hicolor/scalable/klogg.svg
            DESTINATION share/icons/hicolor/scalable/apps
            COMPONENT ${KLOGG_RUNTIME_INSTALL_COMPONENT}
    )

    install(
      FILES ${COPYING_FILE}
            ${NOTICE_FILE}
            ${README_FILE}
            ${DOCUMENTATION_HTML}
            ${DOCUMENTATION_FILE}
      DESTINATION ${CMAKE_INSTALL_DOCDIR}
      COMPONENT ${KLOGG_RUNTIME_INSTALL_COMPONENT}
    )

    install(
      FILES ${CMAKE_CURRENT_SOURCE_DIR}/packaging/linux/klogg.desktop
      DESTINATION share/applications
      COMPONENT ${KLOGG_RUNTIME_INSTALL_COMPONENT}
    )

    # Source-built ADB helper CPack install DESTINATION bin/helpers is defined
    # centrally in packaging/adb/CMakeLists.txt for DEB and AppImage parity.
    set(CPACK_COMPONENTS_ALL "${KLOGG_RUNTIME_INSTALL_COMPONENT}")
    set(CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};${PROJECT_NAME};${KLOGG_RUNTIME_INSTALL_COMPONENT};/")
    set(CPACK_GENERATOR DEB)

    #deb
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "amd64")
    set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
    set(CPACK_DEBIAN_PACKAGE_HOMEPAGE ${PROJECT_HOMEPAGE_URL})
    set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Anton Filimonov <${CPACK_PACKAGE_CONTACT}>")
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS YES)

    #RPM
    set(CPACK_RPM_PACKAGE_ARCHITECTURE "x86_64")
    set(CPACK_RPM_PACKAGE_LICENSE "GPLv3")
    set(CPACK_RPM_PACKAGE_AUTOREQ YES)
    #set(CPACK_RPM_PACKAGE_REQUIRES "qt5-qtbase >= ${KLOGG_QT_VERSION}")
    set(CPACK_RPM_PACKAGE_URL ${PROJECT_HOMEPAGE_URL})
    set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
        /usr/share/applications
        /usr/share/icons
        /usr/share/icons/hicolor
        /usr/share/icons/hicolor/16x16
        /usr/share/icons/hicolor/16x16/apps
        /usr/share/icons/hicolor/32x32
        /usr/share/icons/hicolor/32x32/apps
        /usr/share/icons/hicolor/scalable
        /usr/share/icons/hicolor/scalable/apps
    )
  endif()
  include(CPack)
endif()

# for IDE grouping
add_custom_target(
  installation
  SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows/klogg.nsi
          ${CMAKE_CURRENT_SOURCE_DIR}/packaging/linux/klogg.desktop
          ${CMAKE_CURRENT_SOURCE_DIR}/packaging/osx/distribution.xml.in
          ${CMAKE_CURRENT_BINARY_DIR}/generated/distribution.xml
          ${CMAKE_CURRENT_SOURCE_DIR}/cmake/MacOSXBundleInfo.plist.in
)

add_custom_target(
  klogg_docs
  SOURCES ${README_FILE}
          ${COPYING_FILE}
          ${NOTICE_FILE}
          ${DOCUMENTATION_FILE}
          ${CMAKE_CURRENT_SOURCE_DIR}/docs/REGEX_BENCHMARKS.md
          ${CMAKE_CURRENT_SOURCE_DIR}/docs/benchmarks/regex-benchmark-results.md
          ${CMAKE_CURRENT_SOURCE_DIR}/docs/benchmarks/regex-benchmark-results.json
)

add_custom_target(klogg_stuff SOURCES .clang-format .clang-tidy .cmake-format)
