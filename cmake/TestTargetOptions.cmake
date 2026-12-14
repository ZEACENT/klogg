function(klogg_configure_test_target target)
  set(_klogg_test_options KEEP_DEBUG_SYMBOLS)
  cmake_parse_arguments(
    KLOGG_TEST
    "${_klogg_test_options}"
    ""
    ""
    ${ARGN}
  )

  if(KLOGG_TEST_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
        "Unknown test target options: ${KLOGG_TEST_UNPARSED_ARGUMENTS}"
    )
  endif()

  if(TARGET klogg_test_build)
    add_dependencies(klogg_test_build ${target})
  endif()

  # Test executables never ship to users; keep LTO disabled on test sources so
  # large Catch2 translation units avoid unnecessary bitcode codegen overhead
  # while release binaries (klogg, klogg_portable, klogg_grep) retain full LTO.
  set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION FALSE)

  if(MSVC)
    if(KLOGG_TEST_KEEP_DEBUG_SYMBOLS)
      set(_klogg_debug_option /DEBUG:FULL)
    else()
      set(_klogg_debug_option /DEBUG:NONE)
    endif()

    # Keep the configuration-specific target property so the debug and
    # incremental-link flags apply only to RelWithDebInfo test binaries.
    set_property(
      TARGET ${target}
      APPEND_STRING
      PROPERTY LINK_FLAGS_RELWITHDEBINFO
               " ${_klogg_debug_option} /INCREMENTAL:NO"
    )
  endif()
endfunction()
