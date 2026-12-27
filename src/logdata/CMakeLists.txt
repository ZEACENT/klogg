add_library(
  klogg_logdata STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include/abstractlogdata.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/taskschedulerlifetime.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/taskschedulerlifetime.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/ansicolorprocessor.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/boundedlinestorage.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/concatenatedlogdata.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/compressedlinestorage.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/encodingdetector.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/encodingutils.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/logsnapshot.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/reviewmarks.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/logsnapshot.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/folderscanarena.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/folderscanarena.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/foldersearchengine.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/foldersearchresults.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/foldersearchtypes.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/indexedcontent.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/indexedlinelength.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/indexingsettings.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/preparedfilesource.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/preparedfilesource.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/indexingsettings.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/indexedcontent.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/linekind.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/linepositionarray.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/livestreamfilesink.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/livestreamtypes.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/loadingstatus.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/logdata.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/logdataoperation.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/logdataworker.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/logfiltereddata.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/logfiltereddataworker.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/pagedsearchresults.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/lineinterpretationpolicy.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/searchcontext.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/searchsettings.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/searchsettings.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/singlefilesearch.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/singlefilesearch.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/searchpreparation.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/searchpreparation.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/linetypes.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/searchablelogdata.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/fileholder.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/filedigest.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/readablesize.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/abstractlogdata.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/ansicolorprocessor.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/boundedlinestorage.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/securecapturedirectory.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/securecapturedirectory.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/rollingfilemanager.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/concatenatedlogdata.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/compressedlinestorage.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/encodingdetector.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/foldersearchengine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/foldersearchresults.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/livestreamfilesink.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/logdata.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/logdataoperation.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/logdataworker.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/logfiltereddata.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/logfilteredsearchpublication.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/logfiltereddataworker.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/pagedsearchresults.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/searchablelogdata.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/fileholder.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/filedigest.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/readablesize.cpp
  src/filedigest.cpp
)

set_target_properties(klogg_logdata PROPERTIES AUTOMOC ON)

target_include_directories(klogg_logdata PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(klogg_logdata PUBLIC "-DQT_NO_KEYWORDS")

target_link_libraries(
  klogg_logdata
  PUBLIC project_options
         project_warnings
         klogg_crash_handler
         klogg_settings
         klogg_utils
         klogg_regex
         klogg_filewatch
         Qt${QT_VERSION_MAJOR}::Core
         roaring
         roaring-headers-cpp
         roaring-headers
         tbb
         type_safe
         klogg_uchardet_wrapper
         robin_hood
         simdutf
         streamvbyte
         klogg_mimalloc_wrapper
)

target_link_libraries(klogg_logdata PRIVATE xxhash)

if(${QT_VERSION_MAJOR} GREATER_EQUAL 6)
  find_package(
    Qt6
    COMPONENTS Core5Compat
    REQUIRED
  )
  target_link_libraries(klogg_logdata PUBLIC Qt${QT_VERSION_MAJOR}::Core5Compat)
endif()

if(KLOGG_USE_LTO)
  set_property(TARGET klogg_logdata PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
