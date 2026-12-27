set(QAPPLICATION_CLASS QApplication)

# First-party-only sanitizers: the root CMakeLists adds sanitizer COMPILE flags
# at directory scope before this subdirectory is added, which would instrument
# every vendored dependency (vectorscan/uchardet/tbb/efsw/...). Instrumenting
# them is what makes the sanitizer CI legs the slowest (ASan+UBSan on
# vectorscan's NFA/codegen TUs dominates the build), and klogg only needs its
# own code checked. Strip the sanitizer COMPILE flags for this directory so
# 3rdparty builds uninstrumented; the directory-wide sanitizer LINK flags stay,
# which is exactly the supported partial-instrumentation model (first-party
# TUs instrumented, sanitizer runtime still linked into the final binaries).
if(KLOGG_ANY_SANITIZER AND NOT MSVC)
  get_directory_property(_klogg_3rdparty_compile_options COMPILE_OPTIONS)
  set(_klogg_3rdparty_sanitized_options)
  foreach(_klogg_opt IN LISTS _klogg_3rdparty_compile_options)
    if(NOT _klogg_opt MATCHES "fsanitize")
      list(APPEND _klogg_3rdparty_sanitized_options "${_klogg_opt}")
    endif()
  endforeach()
  set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_klogg_3rdparty_sanitized_options}")
endif()

include(CPM)
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/MsvcAsanDependencies.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/verify_pinned_source.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/verify_cpm_cache_hermetic.cmake)

# Snapshot the shared CPM source cache before any dependency is processed;
# klogg_require_hermetic_cpm_cache() at the end of this file fails the configure
# if a dependency downloaded its own package-manager bootstrap instead of using
# the prefetched cache.
klogg_cpm_bootstrap_artifacts(_klogg_cpm_bootstrap_artifacts)

set(_TMP_CPM_USE_LOCAL_PACKAGES ${CPM_USE_LOCAL_PACKAGES})

option(
  KLOGG_FETCH_IOS_NATIVE_DEPENDENCIES
  "Fetch the complete pinned native iOS source stack"
  OFF
)
option(
  KLOGG_ENABLE_IOS_NATIVE_STACK
  "Link the macOS application to a verified, prefetched native iOS dylib closure"
  OFF
)

if(KLOGG_FETCH_IOS_NATIVE_DEPENDENCIES)
  if(NOT APPLE)
    message(FATAL_ERROR "The iOS native dependency source closure is macOS-only")
  endif()
  find_package(Git REQUIRED)
  set(CPM_USE_LOCAL_PACKAGES OFF)
  cpmaddpackage(
    NAME openssl
    GIT_REPOSITORY https://github.com/openssl/openssl.git
    # OpenSSL 3.5.7 LTS; the official release archive is separately SHA-256 locked.
    GIT_TAG 8cf17aaeb4599f8af87fefd810b5b5fee90fe69e
    DOWNLOAD_ONLY YES
  )
  cpmaddpackage(
    NAME curl
    GITHUB_REPOSITORY curl/curl
    GIT_TAG 68720b4837284335b2d63cb358f8f6ce65f5bc55
    DOWNLOAD_ONLY YES
  )
  cpmaddpackage(
    NAME libplist
    GITHUB_REPOSITORY libimobiledevice/libplist
    GIT_TAG cf5897a71ea412ea2aeb1e2f6b5ea74d4fabfd8c
    DOWNLOAD_ONLY YES
  )
  cpmaddpackage(
    NAME libtatsu
    GITHUB_REPOSITORY libimobiledevice/libtatsu
    GIT_TAG 42329cb756682535c7c0f087987b78d1dd5b16c8
    DOWNLOAD_ONLY YES
  )
  cpmaddpackage(
    NAME libimobiledevice-glue
    GITHUB_REPOSITORY libimobiledevice/libimobiledevice-glue
    GIT_TAG aef2bf0f5bfe961ad83d224166462d87b1df2b00
    DOWNLOAD_ONLY YES
  )
  cpmaddpackage(
    NAME libusbmuxd
    GITHUB_REPOSITORY libimobiledevice/libusbmuxd
    GIT_TAG adf9c22b9010490e4b55eaeb14731991db1c172c
    DOWNLOAD_ONLY YES
  )
  cpmaddpackage(
    NAME libimobiledevice
    GITHUB_REPOSITORY libimobiledevice/libimobiledevice
    GIT_TAG 149f7623c672c1fa73122c7119a12bfc0012f2ac
    GIT_CONFIG core.autocrlf=false
    DOWNLOAD_ONLY YES
    PATCH_COMMAND
      ${GIT_EXECUTABLE} apply --whitespace=nowarn
      ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0001-fix-ostrace-live-packet-leak.patch
    COMMAND
      ${GIT_EXECUTABLE} apply --whitespace=nowarn
      ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0002-interrupt-live-capture-receive.patch
    COMMAND
      ${GIT_EXECUTABLE} apply --whitespace=nowarn
      ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0003-passive-lockdown-handshake.patch
    COMMAND
      ${GIT_EXECUTABLE} apply --whitespace=nowarn
      ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0004-syslog-terminal-callback.patch
    COMMAND
      ${GIT_EXECUTABLE} apply --whitespace=nowarn
      ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0005-ostrace-record-type-callback.patch
  )
  set(CPM_USE_LOCAL_PACKAGES ${_TMP_CPM_USE_LOCAL_PACKAGES})
endif()

if(KLOGG_ENABLE_IOS_NATIVE_STACK)
  if(NOT APPLE)
    message(FATAL_ERROR "The iOS native stack is supported only on macOS")
  endif()
  if(NOT KLOGG_IOS_NATIVE_STACK_ROOT)
    message(FATAL_ERROR "The iOS native stack requires KLOGG_IOS_NATIVE_STACK_ROOT")
  endif()
  set(_klogg_ios_native_libdir "${KLOGG_IOS_NATIVE_STACK_ROOT}/lib")
  set(_klogg_ios_native_dylibs
      libcrypto.3.dylib
      libssl.3.dylib
      libcurl.4.dylib
      libplist-2.0.dylib
      libtatsu.0.dylib
      libimobiledevice-glue-1.0.dylib
      libusbmuxd-2.0.dylib
      libimobiledevice-1.0.dylib
  )
  set(_klogg_ios_native_direct_aliases
      libcrypto.dylib
      libssl.dylib
      libcurl.dylib
      libtatsu.dylib
  )
  add_library(klogg_ios_native_stack INTERFACE)
  set(_klogg_ios_native_runtime_dylibs)
  foreach(_klogg_ios_dylib IN LISTS _klogg_ios_native_dylibs)
    set(_klogg_ios_dylib_path "${_klogg_ios_native_libdir}/${_klogg_ios_dylib}")
    if(NOT EXISTS "${_klogg_ios_dylib_path}")
      message(FATAL_ERROR "Required iOS native dylib is missing: ${_klogg_ios_dylib}")
    endif()
    get_filename_component(_klogg_ios_dylib_real_path "${_klogg_ios_dylib_path}" REALPATH)
    list(APPEND _klogg_ios_native_runtime_dylibs
         "${_klogg_ios_dylib_path}" "${_klogg_ios_dylib_real_path}")
    string(MAKE_C_IDENTIFIER "${_klogg_ios_dylib}" _klogg_ios_target)
    add_library("klogg_ios_${_klogg_ios_target}" SHARED IMPORTED GLOBAL)
    set_target_properties(
      "klogg_ios_${_klogg_ios_target}"
      PROPERTIES IMPORTED_LOCATION "${_klogg_ios_dylib_path}"
    )
    target_link_libraries(klogg_ios_native_stack INTERFACE "klogg_ios_${_klogg_ios_target}")
  endforeach()
  foreach(_klogg_ios_alias IN LISTS _klogg_ios_native_direct_aliases)
    set(_klogg_ios_alias_path "${_klogg_ios_native_libdir}/${_klogg_ios_alias}")
    if(NOT IS_SYMLINK "${_klogg_ios_alias_path}")
      message(FATAL_ERROR "Required iOS native direct alias is missing: ${_klogg_ios_alias}")
    endif()
    get_filename_component(_klogg_ios_alias_real_path "${_klogg_ios_alias_path}" REALPATH)
    list(FIND _klogg_ios_native_runtime_dylibs "${_klogg_ios_alias_real_path}"
         _klogg_ios_alias_target_index)
    if(_klogg_ios_alias_target_index EQUAL -1)
      message(FATAL_ERROR "iOS native direct alias escapes the verified closure: ${_klogg_ios_alias}")
    endif()
    list(APPEND _klogg_ios_native_runtime_dylibs "${_klogg_ios_alias_path}")
  endforeach()
  list(REMOVE_DUPLICATES _klogg_ios_native_runtime_dylibs)
  set_property(
    TARGET klogg_ios_native_stack
    PROPERTY KLOGG_IOS_NATIVE_RUNTIME_DYLIBS "${_klogg_ios_native_runtime_dylibs}"
  )
  target_include_directories(
    klogg_ios_native_stack INTERFACE "${KLOGG_IOS_NATIVE_STACK_ROOT}/include"
  )
endif()

function(klogg_apply_pinned_patch_series dependency source_dir expected_revision clean_hash patched_hash)
  set(_patch_files ${ARGN})
  execute_process(
    COMMAND
      ${CMAKE_COMMAND}
      -DDEPENDENCY=${dependency}
      -DREPO_DIR=${source_dir}
      -DEXPECTED_REVISION=${expected_revision}
      -DCLEAN_TREE_HASH=${clean_hash}
      "-DAPPROVED_TREE_HASHES=${clean_hash};${patched_hash}"
      -DPATCHED_TREE_HASH=${patched_hash}
      "-DPATCH_FILES=${_patch_files}"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/apply_git_patch_series.cmake
    RESULT_VARIABLE _patch_series_result
  )
  if(NOT _patch_series_result EQUAL 0)
    message(FATAL_ERROR "Failed to verify and patch ${dependency} source")
  endif()
endfunction()

if(KLOGG_FETCH_IOS_NATIVE_DEPENDENCIES)
  klogg_apply_pinned_patch_series(
    libimobiledevice
    ${libimobiledevice_SOURCE_DIR}
    149f7623c672c1fa73122c7119a12bfc0012f2ac
    0a6c741d6361d9bb83c0b73e1a463969f2f98da39b518df72f3c24ca3213695e
    dc0ef5f499295cab2678810ac6cea0ea85be00e554a6395a81a36b6373bdab15
    ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0001-fix-ostrace-live-packet-leak.patch
    ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0002-interrupt-live-capture-receive.patch
    ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0003-passive-lockdown-handshake.patch
    ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0004-syslog-terminal-callback.patch
    ${CMAKE_CURRENT_SOURCE_DIR}/libimobiledevice/patches/0005-ostrace-record-type-callback.patch
  )
endif()

set(_klogg_simdutf_options
    "SIMDUTF_TESTS OFF"
    "SIMDUTF_TOOLS OFF"
    "SIMDUTF_BENCHMARKS OFF"
)
# First-party-only sanitizers: do NOT turn on simdutf's own sanitizer options.
# The sanitizer CI legs only need klogg's own code checked; compiling vendored
# simdutf under ASan/UBSan is part of what makes those legs the slowest.
cpmaddpackage(
  NAME simdutf
  GITHUB_REPOSITORY simdutf/simdutf
  # v5.6.2
  GIT_TAG 58c12ff5d84665e26e80547e5f0d72b29ba1c5d4
  OPTIONS ${_klogg_simdutf_options}
)
# MSVC ASan trips over simdutf's lazy multi-ISA implementation registry even
# when container annotation diagnostics are disabled. Keep simdutf and all
# first-party callers instrumented, but use its scalar implementation for this
# one sanitizer/toolchain combination so no poisoned registry is constructed.
if(TARGET simdutf AND MSVC AND ENABLE_SANITIZER_ADDRESS)
  target_compile_definitions(
    simdutf
    PUBLIC SIMDUTF_IMPLEMENTATION_ICELAKE=0
           SIMDUTF_IMPLEMENTATION_HASWELL=0
           SIMDUTF_IMPLEMENTATION_WESTMERE=0
           SIMDUTF_IMPLEMENTATION_ARM64=0
           SIMDUTF_IMPLEMENTATION_PPC64=0
           SIMDUTF_IMPLEMENTATION_RVV=0
           SIMDUTF_IMPLEMENTATION_FALLBACK=1
  )
endif()
cpmaddpackage(
  NAME type_safe
  GITHUB_REPOSITORY foonathan/type_safe
  # v0.2.4
  GIT_TAG 1dbea7936a1e389caa692d01bb3f5ba4b6da7d82
)
cpmaddpackage(
  NAME CRoaring
  GITHUB_REPOSITORY RoaringBitmap/CRoaring
  # v4.2.1
  GIT_TAG 3ef7b44a4f74af09fe19bb84d30bc35cab130561
  # ROARING_USE_CPM ON (the upstream default) makes CRoaring include its
  # vendored cmake/CPM.cmake, which fetches the CPM bootstrap from a GitHub
  # release asset whenever the shared CPM source cache does not already hold it.
  # That URL is neither prefetched nor retried, so a cold cache - for example
  # right after a dependency edit rotated the CI cache key - let an HTTP error
  # from the release CDN kill the whole configure ("file DOWNLOAD cannot compute
  # hash on failed download", Static analysis master run 35614385003).
  # CRoaring uses CPM only to fetch the dependencies of its own tests and
  # benchmarks (cmocka, google/benchmark), which this build disables, so nothing
  # calls CPM once the option is off.
  OPTIONS "ENABLE_ROARING_TESTS OFF" "ROARING_USE_CPM OFF"
)

# Patched dependencies must always use their pinned source trees, never a
# find_package() result selected by CPM_USE_LOCAL_PACKAGES.
set(CPM_USE_LOCAL_PACKAGES OFF)
cpmaddpackage(
  NAME streamvbyte
  GITHUB_REPOSITORY lemire/streamvbyte
  GIT_TAG c43294a81501e0fdf14adc83818d47f7f9bc1bb6
  GIT_CONFIG core.autocrlf=false
  DOWNLOAD_ONLY YES
)
klogg_apply_pinned_patch_series(
  streamvbyte
  ${streamvbyte_SOURCE_DIR}
  c43294a81501e0fdf14adc83818d47f7f9bc1bb6
  3f4a410e6b1ad8f1f1d53c8463dc7accc7e1c94a32ca1ed1da778a181f5892b9
  d736c1c9bc9e3aca800bea90765f805e27229785e3d8e417e64103ba5fc96164
  ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_streamvbyte_unaligned_stores.patch
)
if(TARGET streamvbyte)
  get_target_property(_streamvbyte_target_source_dir streamvbyte SOURCE_DIR)
  get_filename_component(_streamvbyte_expected_source_dir "${streamvbyte_SOURCE_DIR}" REALPATH)
  get_filename_component(_streamvbyte_actual_source_dir "${_streamvbyte_target_source_dir}" REALPATH)
  if(NOT "${_streamvbyte_actual_source_dir}" STREQUAL "${_streamvbyte_expected_source_dir}")
    message(FATAL_ERROR "Existing streamvbyte target does not use the pinned patched source")
  endif()
else()
  add_subdirectory(${streamvbyte_SOURCE_DIR} ${streamvbyte_BINARY_DIR} EXCLUDE_FROM_ALL)
endif()
set(CPM_USE_LOCAL_PACKAGES ${_TMP_CPM_USE_LOCAL_PACKAGES})

if(APPLE)
  cpmaddpackage(
    NAME
    macdeployqtfix
    GITHUB_REPOSITORY
    arl/macdeployqtfix
    GIT_TAG
    df888505849d3c06d20a4338af276dfa7d11826a
    DOWNLOAD_ONLY
    YES
  )
  if(macdeployqtfix_ADDED)
    configure_file(${macdeployqtfix_SOURCE_DIR}/macdeployqtfix.py ${CMAKE_BINARY_DIR}/macdeployqtfix.py COPYONLY)
  endif()
endif()

cpmaddpackage(
  NAME
  maddy
  GITHUB_REPOSITORY
  variar/maddy
  GIT_TAG
  602e26613e624535e2de883b3f2c98a16729d1d4
  EXCLUDE_FROM_ALL
  YES
)

if(KLOGG_USE_VECTORSCAN)
  if(NOT BOOST_ROOT AND DEFINED ENV{BOOST_ROOT})
    set(BOOST_ROOT "$ENV{BOOST_ROOT}" CACHE PATH "Boost root path" FORCE)
  endif()
  if(APPLE AND (NOT BOOST_ROOT OR BOOST_ROOT STREQUAL ""))
    find_program(KLOGG_BREW_EXECUTABLE brew)
    if(KLOGG_BREW_EXECUTABLE)
      execute_process(
        COMMAND ${KLOGG_BREW_EXECUTABLE} --prefix boost
        OUTPUT_VARIABLE KLOGG_BREW_BOOST_PREFIX
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
      )
      if(KLOGG_BREW_BOOST_PREFIX AND EXISTS "${KLOGG_BREW_BOOST_PREFIX}")
        set(BOOST_ROOT "${KLOGG_BREW_BOOST_PREFIX}" CACHE PATH "Boost root path" FORCE)
      endif()
    endif()
  endif()

  if(KLOGG_GENERIC_CPU)
    set(VECTORSCAN_BUILD_AVX2 OFF)
    set(VECTORSCAN_BUILD_AVX512 OFF)
  elseif(KLOGG_IS_ARM64)
    set(VECTORSCAN_BUILD_AVX2 OFF)
    set(VECTORSCAN_BUILD_AVX512 OFF)
  elseif(MSVC)
    set(VECTORSCAN_BUILD_AVX2 ON)
    set(VECTORSCAN_BUILD_AVX512 OFF)
  else()
    set(VECTORSCAN_BUILD_AVX2 ON)
    set(VECTORSCAN_BUILD_AVX512 ${KLOGG_VECTORSCAN_EXPERIMENTAL_AVX512})
  endif()

  if(VECTORSCAN_BUILD_AVX2)
    target_compile_definitions(project_options INTERFACE KLOGG_VECTORSCAN_REQUIRES_AVX2)
  endif()
  if(VECTORSCAN_BUILD_AVX512)
    target_compile_definitions(project_options INTERFACE KLOGG_VECTORSCAN_REQUIRES_AVX512)
  endif()

  message(
    STATUS
      "Vectorscan SIMD config: BUILD_AVX2=${VECTORSCAN_BUILD_AVX2}, BUILD_AVX512=${VECTORSCAN_BUILD_AVX512}, BUILD_AVX512VBMI=${VECTORSCAN_BUILD_AVX512}"
  )
  message(
    STATUS
      "Vectorscan toolchain: C_COMPILER_ID=${CMAKE_C_COMPILER_ID}, C_COMPILER=${CMAKE_C_COMPILER}, MSVC=${MSVC}"
  )

  # Patched Vectorscan must use the pinned source tree, never a package
  # substituted through CPM_USE_LOCAL_PACKAGES.
  set(CPM_USE_LOCAL_PACKAGES OFF)

  # Download vectorscan source without processing its cmake files.
  # Patches must be applied BEFORE add_subdirectory so that cmake-level
  # fixes (e.g. MSVC warning flags) take effect during configuration.
  # Using DOWNLOAD_ONLY keeps UNPARSED_ARGUMENTS empty, matching the
  # prefetch project's CPM source-cache hash.
  cpmaddpackage(
    NAME
    vectorscan
    GITHUB_REPOSITORY
    VectorCamp/vectorscan
    GIT_TAG
    b585ad466658624bb31fb1d194cdb168df34833c
    GIT_CONFIG
    core.autocrlf=false
    submodule.simde.update=none
    DOWNLOAD_ONLY
    YES
  )
  klogg_apply_pinned_patch_series(
    vectorscan
    ${vectorscan_SOURCE_DIR}
    b585ad466658624bb31fb1d194cdb168df34833c
    19f26c692f1b1fe3fbf387a2b2df73a25ee20b35c7d092ae8eebaefbff813ea5
    9e5814133c1a450f8addcfb564c97d208e6039c313008f9efff1833e7209d08c
    ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_vectorscan_msvc_warning_flags.patch
    ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_vectorscan_msvc_aligned_free.patch
    ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_vectorscan_null_history_ubsan.patch
    ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_vectorscan_loadu_maskz_overread.patch
    ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_vectorscan_xcode_ragel_targets.patch
  )

  # Set vectorscan build options before processing its cmake files
  set(BUILD_STATIC_LIBS ON CACHE INTERNAL "" FORCE)
  set(BUILD_UNIT OFF CACHE INTERNAL "" FORCE)
  set(BUILD_TOOLS OFF CACHE INTERNAL "" FORCE)
  set(BUILD_EXAMPLES OFF CACHE INTERNAL "" FORCE)
  set(BUILD_BENCHMARKS OFF CACHE INTERNAL "" FORCE)
  set(BUILD_DOC OFF CACHE INTERNAL "" FORCE)
  set(BUILD_CHIMERA OFF CACHE INTERNAL "" FORCE)
  set(BUILD_AVX2 ${VECTORSCAN_BUILD_AVX2} CACHE INTERNAL "" FORCE)
  set(BUILD_AVX512 ${VECTORSCAN_BUILD_AVX512} CACHE INTERNAL "" FORCE)
  set(BUILD_AVX512VBMI ${VECTORSCAN_BUILD_AVX512} CACHE INTERNAL "" FORCE)
  set(FAT_RUNTIME OFF CACHE INTERNAL "" FORCE)

  if(TARGET hs)
    message(FATAL_ERROR "hs was configured before Klogg could apply the pinned Vectorscan patches")
  endif()
  add_subdirectory(${vectorscan_SOURCE_DIR} ${vectorscan_BINARY_DIR} EXCLUDE_FROM_ALL)
  klogg_stabilize_msvc_asan_dependencies(hs_exec hs_compile)
  set(CPM_USE_LOCAL_PACKAGES ${_TMP_CPM_USE_LOCAL_PACKAGES})

  message("Adding alias for vectorscan")
  add_library(klogg_vectorscan INTERFACE)
  target_link_libraries(klogg_vectorscan INTERFACE hs)
  target_include_directories(klogg_vectorscan INTERFACE 
    ${vectorscan_SOURCE_DIR}/src
    ${vectorscan_BINARY_DIR}
  )
endif()

cpmaddpackage(
  NAME
  Uchardet
  GIT_REPOSITORY
  https://gitlab.freedesktop.org/uchardet/uchardet
  # v0.0.8
  GIT_TAG
  ae6302a016088ad07177f86d417b20010053632b
  EXCLUDE_FROM_ALL
  YES
  OPTIONS
  "BUILD_BINARY OFF"
)
if(Uchardet_ADDED)
  message("Adding alias for uchardet")
  add_library(klogg_uchardet_wrapper INTERFACE)
  target_link_libraries(klogg_uchardet_wrapper INTERFACE libuchardet)
  target_include_directories(klogg_uchardet_wrapper INTERFACE ${Uchardet_SOURCE_DIR}/src)
else()
  add_library(klogg_uchardet_wrapper INTERFACE)
  target_link_libraries(klogg_uchardet_wrapper INTERFACE ${UCHARDET_LIBRARY})
  target_include_directories(klogg_uchardet_wrapper INTERFACE ${UCHARDET_INCLUDE_DIR})
endif()

if(${QT_VERSION_MAJOR} EQUAL 6) 
set(CPM_USE_LOCAL_PACKAGES OFF)
endif()

cpmaddpackage(
  NAME
  KF5Archive
  GITHUB_REPOSITORY
  variar/klogg_karchive
  GIT_TAG
  f546bf6ae66a8d34b43da5a41afcfbf4e1a47906
  EXCLUDE_FROM_ALL
  YES
)
if(KF5Archive_ADDED)
  execute_process(
    COMMAND
      ${CMAKE_COMMAND}
      -DREPO_DIR=${KF5Archive_SOURCE_DIR}
      -DPATCH_FILE=${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_karchive_qt6.patch
      -P ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/apply_git_patch.cmake
    RESULT_VARIABLE _karchive_patch_result
  )
  if(NOT _karchive_patch_result EQUAL 0)
    message(FATAL_ERROR "Failed to apply KArchive Qt6 patch: ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_karchive_qt6.patch")
  endif()
else()
  # KF5Archive_ADDED is false — use system package
  find_package(KF5Archive)
  add_library(klogg_karchive INTERFACE)
  target_link_libraries(klogg_karchive INTERFACE KF5::Archive)
endif()

if(${QT_VERSION_MAJOR} EQUAL 6)
message("Resetting CPM_USE_LOCAL_PACKAGES to ${_TMP_CPM_USE_LOCAL_PACKAGES}")
set(CPM_USE_LOCAL_PACKAGES ${_TMP_CPM_USE_LOCAL_PACKAGES})
endif()

cpmaddpackage(
  NAME
  robin_hood
  GITHUB_REPOSITORY
  martinus/robin-hood-hashing
  # 3.11.2
  GIT_TAG
  f2cae2e6b8231c46fe9c324e31b0a1f64e0de8c6
  EXCLUDE_FROM_ALL
  YES
)

# GCC 15 (Ubuntu 26.04) removed the transitive <cstdint> include that
# robin_hood.h relied on for uint64_t/uint32_t; without it the resolute build
# fails with "'uint32_t' does not name a type" (e.g. booleanevaluator.cpp).
if(robin_hood_ADDED)
  execute_process(
    COMMAND
      ${CMAKE_COMMAND}
      -DREPO_DIR=${robin_hood_SOURCE_DIR}
      -DPATCH_FILE=${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_robin_hood_cstdint.patch
      -P ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/apply_git_patch.cmake
    RESULT_VARIABLE _robin_hood_patch_result
  )
  if(NOT _robin_hood_patch_result EQUAL 0)
    message(FATAL_ERROR "Failed to apply robin_hood cstdint patch: ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_robin_hood_cstdint.patch")
  endif()
endif()

if(NOT TARGET robin_hood)
  message("Adding imported target for robin_hood")
  add_library(robin_hood INTERFACE)
  target_include_directories(robin_hood INTERFACE ${ROBIN_HOOD_INCLUDE_DIRS})
endif(NOT TARGET robin_hood)

if(KLOGG_BUILD_TESTS)
  cpmaddpackage(
    NAME
    Catch2
    GITHUB_REPOSITORY
    catchorg/Catch2
    VERSION
    2.13.8
    EXCLUDE_FROM_ALL
    YES
  )
  if(NOT TARGET Catch2)
    message("Adding imported target for catch2")
    add_library(Catch2 INTERFACE)
    target_include_directories(Catch2 INTERFACE ${CATCH2_INCLUDE_DIRS})
  endif(NOT TARGET Catch2)
endif()

cpmaddpackage(
  NAME
  KDSingleApplication
  GITHUB_REPOSITORY
  variar/KDSingleApplication
  GIT_TAG
  5b30db30266f92bc01f1439777803ce8dbf16c79
  DOWNLOAD_ONLY
  YES
)
if(KDSingleApplication_ADDED)
  add_library(
    kdsingleapp STATIC ${KDSingleApplication_SOURCE_DIR}/src/kdsingleapplication.cpp
                     ${KDSingleApplication_SOURCE_DIR}/src/kdsingleapplication_localsocket.cpp
  )

  target_include_directories(kdsingleapp PUBLIC ${KDSingleApplication_SOURCE_DIR}/src)
  target_link_libraries(kdsingleapp Qt${QT_VERSION_MAJOR}::Core)
  target_compile_definitions(kdsingleapp PUBLIC KDSINGLEAPPLICATION_STATIC_BUILD)

  set_target_properties(kdsingleapp PROPERTIES AUTOMOC ON)
endif()


cpmaddpackage(
  NAME
  xxHash
  GITHUB_REPOSITORY
  Cyan4973/xxHash
  # v0.8.1
  GIT_TAG
  35b0373c697b5f160d3db26b1cbb45a0d5ba788c
  DOWNLOAD_ONLY
  YES
)
if(xxHash_ADDED)
  set(XXHASH_BUILD_ENABLE_INLINE_API OFF)
  set(XXHASH_BUILD_XXHSUM OFF)
  add_subdirectory(${xxHash_SOURCE_DIR}/cmake_unofficial ${CMAKE_BINARY_DIR}/xxhash EXCLUDE_FROM_ALL)
endif()

cpmaddpackage(
  NAME
  whereami
  GITHUB_REPOSITORY
  gpakosz/whereami
  GIT_TAG
  dcb52a058dc14530ba9ae05e4339bd3ddfae0e0e
  DOWNLOAD_ONLY
  YES
)
if(whereami_ADDED)
  add_library(whereami STATIC ${whereami_SOURCE_DIR}/src/whereami.h ${whereami_SOURCE_DIR}/src/whereami.c)
  target_include_directories(whereami PUBLIC ${whereami_SOURCE_DIR}/src)
endif()

cpmaddpackage(
  NAME
  exprtk
  GITHUB_REPOSITORY
  variar/klogg_exprtk
  GIT_TAG
  1f9f4cd7d2620b7b24232de9ea22908d63913459
  DOWNLOAD_ONLY
  YES
)
if(exprtk_ADDED)
  add_library(exprtk INTERFACE)
  target_link_libraries(exprtk INTERFACE robin_hood)
  target_include_directories(exprtk SYSTEM INTERFACE ${exprtk_SOURCE_DIR})
  target_compile_definitions(
    exprtk
    INTERFACE -Dexprtk_disable_caseinsensitivity
              -Dexprtk_disable_comments
              -Dexprtk_disable_break_continue
              -Dexprtk_disable_return_statement
              -Dexprtk_disable_superscalar_unroll
              -Dexprtk_disable_rtl_io_file
              -Dexprtk_disable_rtl_vecops
              -Dexprtk_disable_string_capabilities
  )
endif()

cpmaddpackage(
  NAME
  KDToolBox
  GITHUB_REPOSITORY
  KDAB/KDToolBox
  GIT_TAG
  6468867d1a46eabe1bcb2cd342f338fe66f06675
  DOWNLOAD_ONLY
  YES
)
if(KDToolBox_ADDED)
  add_library(
    kdtoolbox STATIC ${KDToolBox_SOURCE_DIR}/qt/KDSignalThrottler/src/KDSignalThrottler.cpp
                     ${KDToolBox_SOURCE_DIR}/qt/KDSignalThrottler/src/KDSignalThrottler.h
  )

  target_include_directories(kdtoolbox PUBLIC ${KDToolBox_SOURCE_DIR}/qt/KDSignalThrottler/src)
  target_link_libraries(kdtoolbox Qt${QT_VERSION_MAJOR}::Core)
  set_target_properties(kdtoolbox PROPERTIES AUTOMOC ON)
endif()

# Download before configuring so the backend race fixes can be applied
# deterministically to the pinned 1.4.1 source. Upgrading wholesale would
# raise efsw's CMake minimum beyond klogg's Ubuntu 20.04 baseline.
set(CPM_USE_LOCAL_PACKAGES OFF)
cpmaddpackage(
  NAME
  efsw
  GITHUB_REPOSITORY
  SpartanJ/efsw
  GIT_TAG
  62f785c56b7a34f035193d4cb831921347b586b8
  GIT_CONFIG
  core.autocrlf=false
  DOWNLOAD_ONLY
  YES
)
# Script-mode preparation needs an explicit compatible host interpreter;
# interpreter variables from sibling packaging scopes are not inherited here.
find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
# The shared cache retains its approved bytes; this build alone owns the
# checkout that the patch transaction may modify or recover.
set(KLOGG_EFSW_PATCHED_TREE_SHA256 9918e5cf36c7e6030770785f31f56495ab2d63812d6f6801bccf0078be9e4124)
set(KLOGG_EFSW_PREPARED_SOURCE_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/klogg-prepared/efsw-${KLOGG_EFSW_PATCHED_TREE_SHA256}")
execute_process(
  COMMAND "${CMAKE_COMMAND}"
          "-DDEPENDENCY=efsw"
          "-DPREPARE_PYTHON_EXECUTABLE=${Python3_EXECUTABLE}"
          "-DCACHE_SOURCE=${efsw_SOURCE_DIR}"
          "-DDESTINATION=${KLOGG_EFSW_PREPARED_SOURCE_DIR}"
          "-DEXPECTED_REVISION=62f785c56b7a34f035193d4cb831921347b586b8"
          "-DCLEAN_TREE_HASH=c9dfe877307cb578f7db72f536a8ce26f4049573ceb434d3a8736862746be677"
          "-DPATCHED_TREE_HASH=${KLOGG_EFSW_PATCHED_TREE_SHA256}"
          "-DAPPROVED_CACHE_TREE_HASHES=c9dfe877307cb578f7db72f536a8ce26f4049573ceb434d3a8736862746be677;dd0fac8dd03bee124f4b780ad131019590dd49e7ae7ce75f812e280e50c039f3"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/prepare_efsw_source.cmake"
  RESULT_VARIABLE _efsw_prepare_result
)
if(NOT _efsw_prepare_result EQUAL 0)
  message(FATAL_ERROR "Failed to prepare build-private pinned efsw source")
endif()

klogg_apply_pinned_patch_series(
  efsw
  ${KLOGG_EFSW_PREPARED_SOURCE_DIR}
  62f785c56b7a34f035193d4cb831921347b586b8
  c9dfe877307cb578f7db72f536a8ce26f4049573ceb434d3a8736862746be677
  ${KLOGG_EFSW_PATCHED_TREE_SHA256}
  ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_efsw_inotify_watcher_uaf.patch
  ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_efsw_kqueue_watcher_races.patch
  ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_efsw_win32_iocp_retirement.patch
)

# The target used by klogg must always come from the pinned, patched source.
# Do not let an earlier superproject package registration silently substitute
# an unpatched efsw target.

if(TARGET efsw)
  get_target_property(_efsw_target_source_dir efsw SOURCE_DIR)
  get_filename_component(_efsw_expected_source_dir "${KLOGG_EFSW_PREPARED_SOURCE_DIR}" REALPATH)
  get_filename_component(_efsw_actual_source_dir "${_efsw_target_source_dir}" REALPATH)
  if(NOT "${_efsw_actual_source_dir}" STREQUAL "${_efsw_expected_source_dir}")
    message(
      FATAL_ERROR
        "Existing efsw target comes from '${_efsw_actual_source_dir}', expected pinned source '${_efsw_expected_source_dir}'"
    )
  endif()
else()
  set(BUILD_TEST_APP OFF CACHE BOOL "" FORCE)
  add_subdirectory(${KLOGG_EFSW_PREPARED_SOURCE_DIR} ${efsw_BINARY_DIR} EXCLUDE_FROM_ALL)
endif()
target_compile_definitions(efsw PRIVATE EFSW_FSEVENTS_NOT_SUPPORTED)
set(CPM_USE_LOCAL_PACKAGES ${_TMP_CPM_USE_LOCAL_PACKAGES})

if(WIN32)
  set(BUILD_SHARED_LIBS ON)
endif()
set(_klogg_tbb_options
    "TBB_TEST OFF"
    "TBB_EXAMPLES OFF"
    "TBB_STRICT OFF"
)
# TBB stays instrumented: the thread library must carry sanitizer annotations
# (TBB_SANITIZE) or TSan/ASan lose visibility into its synchronization and
# allocator paths and report false positives on first-party code. This is the
# one vendored runtime library where instrumentation is a correctness
# requirement, not just overhead. (The heavy compile-time offenders --
# vectorscan/uchardet/efsw -- are NOT instrumented; see the top of this file.)
if(ENABLE_SANITIZER_THREAD)
  list(APPEND _klogg_tbb_options "TBB_SANITIZE thread")
elseif(ENABLE_SANITIZER_ADDRESS AND NOT MSVC)
  list(APPEND _klogg_tbb_options "TBB_SANITIZE address")
endif()
cpmaddpackage(
  NAME
  tbb
  GITHUB_REPOSITORY
  variar/oneTBB
  GIT_TAG
  c9be1ac2930f02dea523003ed801b4489f3e6b6e
  EXCLUDE_FROM_ALL
  YES
  OPTIONS ${_klogg_tbb_options}
)

if(WIN32)
  set(BUILD_SHARED_LIBS OFF)
endif()

set(CPM_USE_LOCAL_PACKAGES OFF)
set(MI_BUILD_TESTS OFF)
set(MI_SECURE OFF)
set(MI_BUILD_SHARED OFF)
set(MI_BUILD_STATIC ON)
set(MI_BUILD_OBJECT OFF)
set(MI_OVERRIDE OFF)
set(MI_TRACK_ASAN OFF)
set(MI_DEBUG_TSAN OFF)
if(ENABLE_SANITIZER_ADDRESS AND NOT MSVC)
  set(MI_TRACK_ASAN ON)
endif()
if(ENABLE_SANITIZER_THREAD)
  set(MI_DEBUG_TSAN ON)
endif()
# Peeled commit for the annotated v2.1.7 tag. Download without evaluating the
# dependency's CMakeLists.txt, verify its complete source tree, then add it.
cpmaddpackage(
  NAME
  mimalloc
  GITHUB_REPOSITORY
  microsoft/mimalloc
  GIT_TAG
  8c532c32c3c96e5ba1f2283e032f69ead8add00f
  DOWNLOAD_ONLY
  YES
)
if(TARGET mimalloc-static)
  message(FATAL_ERROR "mimalloc-static exists before pinned source verification")
endif()
klogg_add_verified_subdirectory(
  mimalloc
  ${mimalloc_SOURCE_DIR}
  ${mimalloc_BINARY_DIR}
  8c532c32c3c96e5ba1f2283e032f69ead8add00f
  f08b3cb3f1dfb1e37558e9f9461913bc69b2062998a42f5365c95fd1e3807db1
)
if(NOT TARGET mimalloc-static)
  message(FATAL_ERROR "Verified mimalloc source did not define mimalloc-static")
endif()
get_target_property(_mimalloc_target_source_dir mimalloc-static SOURCE_DIR)
get_filename_component(_mimalloc_expected_source_dir "${mimalloc_SOURCE_DIR}" REALPATH)
get_filename_component(_mimalloc_actual_source_dir "${_mimalloc_target_source_dir}" REALPATH)
if(NOT "${_mimalloc_actual_source_dir}" STREQUAL "${_mimalloc_expected_source_dir}")
  message(FATAL_ERROR "mimalloc-static does not use the verified pinned source")
endif()
message("Adding alias for mimalloc")
add_library(klogg_mimalloc_wrapper INTERFACE)
target_link_libraries(klogg_mimalloc_wrapper INTERFACE mimalloc-static)
target_include_directories(klogg_mimalloc_wrapper INTERFACE ${mimalloc_SOURCE_DIR}/include)

set(CPM_USE_LOCAL_PACKAGES ${_TMP_CPM_USE_LOCAL_PACKAGES})

if(KLOGG_USE_SENTRY)
  set(SENTRY_BACKEND
     "crashpad"
     CACHE INTERNAL "" FORCE
  )
  set(SENTRY_TRANSPORT
     "none"
     CACHE INTERNAL "" FORCE
  )
  set(SENTRY_BUILD_EXAMPLES
     OFF
     CACHE INTERNAL "" FORCE
  )
  set(CRASHPAD_ENABLE_INSTALL
     OFF
     CACHE INTERNAL "" FORCE
  )
  set(CRASHPAD_ENABLE_INSTALL_DEV
     OFF
     CACHE INTERNAL "" FORCE
  )

  cpmaddpackage(
    NAME
    sentry
    GITHUB_REPOSITORY
    getsentry/sentry-native
    GIT_TAG
    a3d58622a807b9dda174cb9fc18fa0f98c89d043
    EXCLUDE_FROM_ALL
    YES
  )

  # GCC 15 (Ubuntu 26.04) removed a transitive <cstdint> include that
  # crashpad's util/file/filesystem.h relied on for uint64_t; without it the
  # resolute build fails with "'uint64_t' does not name a type". crashpad is a
  # submodule of sentry-native, so the patch targets the submodule root.
  if(sentry_ADDED)
    execute_process(
      COMMAND
        ${CMAKE_COMMAND}
        -DREPO_DIR=${sentry_SOURCE_DIR}/external/crashpad
        -DPATCH_FILE=${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_sentry_crashpad_cstdint.patch
        -P ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/apply_git_patch.cmake
      RESULT_VARIABLE _sentry_patch_result
    )
    if(NOT _sentry_patch_result EQUAL 0)
      message(FATAL_ERROR "Failed to apply Sentry crashpad cstdint patch: ${CMAKE_CURRENT_SOURCE_DIR}/patches/fix_sentry_crashpad_cstdint.patch")
    endif()
  endif()

  if(WIN32)
    set_target_properties(crashpad_handler PROPERTIES OUTPUT_NAME "klogg_crashpad_handler.exe")
  else()
    set_target_properties(crashpad_handler PROPERTIES OUTPUT_NAME "klogg_crashpad_handler")
  endif()
endif(KLOGG_USE_SENTRY)

set(klogg_cpm_targets
    xxhash
    Catch2
    roaring
    roaring-headers-cpp
    libuchardet
    robin_hood
    whereami
    simdutf
    efsw
    SingleApplication
    hs
    tbb
    exprtk
    type_safe
    mimalloc-static
    sentry
    crashpad_client
    crashpad_compat
    crashpad_util
    mini_chromium
    streamvbyte
    FastPFor
)
foreach(target ${klogg_cpm_targets})
  if(TARGET ${target})
    get_property(
      ${target}_include_dirs
      TARGET ${target}
      PROPERTY INTERFACE_INCLUDE_DIRECTORIES
    )
    #message("Marking ${${target}_include_dirs} as system incldue")
    set_property(TARGET ${target} PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES ${${target}_include_dirs})
  endif()
endforeach()

# CodeQL's paths-ignore does not exclude C/C++ translation units observed by a
# manual traced build. This target lets the workflow compile every vendored
# library before extractor initialization; the subsequent klogg build then
# traces only first-party application and generated Qt translation units.
add_custom_target(klogg_codeql_thirdparty)
set(
  klogg_codeql_thirdparty_targets
  simdutf
  roaring
  libuchardet
  streamvbyte
  klogg_karchive
  kdsingleapp
  xxhash
  whereami
  kdtoolbox
  efsw
  tbb
  tbbmalloc
  mimalloc-static
  maddy
  FastPFor
)
foreach(target IN LISTS klogg_codeql_thirdparty_targets)
  if(TARGET ${target})
    add_dependencies(klogg_codeql_thirdparty ${target})
  endif()
endforeach()

klogg_require_hermetic_cpm_cache("${_klogg_cpm_bootstrap_artifacts}")
