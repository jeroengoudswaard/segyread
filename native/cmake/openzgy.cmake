# OpenZGY (read ZGY volumes) as a static library, fetched at a pinned commit
# and built here, with the ZFP compression library from the tarball OpenZGY
# itself ships (external/zfp-0.5.5.tar.gz). Nothing is copied into this
# repository; see native/THIRD_PARTY.md for the origin and licences
# (OpenZGY: Apache-2.0, ZFP: BSD-3-Clause).
#
# Offline or with a local clone: -DFETCHCONTENT_SOURCE_DIR_OPENZGY=<path>.
# Defines the target `openzgy` (link it; it carries its include paths).

include(FetchContent)

set(SEGY_OPENZGY_COMMIT fde150997cf67fd14f27a09afb7994c64826ae49) # master, 2026-11-30
FetchContent_Declare(openzgy
    GIT_REPOSITORY https://community.opengroup.org/osdu/platform/domain-data-mgmt-services/seismic/open-zgy.git
    GIT_TAG ${SEGY_OPENZGY_COMMIT}
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(openzgy)
if(NOT openzgy_POPULATED)
    FetchContent_Populate(openzgy)
endif()

# ZFP 0.5.5 from OpenZGY's own copy, so the two always match.
set(_zfp_dir ${CMAKE_BINARY_DIR}/_deps/zfp-0.5.5)
if(NOT EXISTS ${_zfp_dir}/CMakeLists.txt)
    file(ARCHIVE_EXTRACT INPUT ${openzgy_SOURCE_DIR}/external/zfp-0.5.5.tar.gz DESTINATION ${CMAKE_BINARY_DIR}/_deps)
endif()
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_UTILITIES OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZFP_WITH_OPENMP OFF CACHE BOOL "" FORCE)
# ZFP 0.5.5 declares cmake_minimum_required(3.1), which CMake 4 refuses.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
add_subdirectory(${_zfp_dir} ${CMAKE_BINARY_DIR}/_deps/zfp-build EXCLUDE_FROM_ALL)
unset(CMAKE_POLICY_VERSION_MINIMUM)

set(_ozgy ${openzgy_SOURCE_DIR}/native/src)
set(OPENZGY_SOURCES
    ${_ozgy}/api.cpp ${_ozgy}/exception.cpp ${_ozgy}/iocontext.cpp ${_ozgy}/writerargs.cpp
    ${_ozgy}/impl/file_native.cpp ${_ozgy}/impl/minmaxscan.cpp ${_ozgy}/impl/tracktouched.cpp
    ${_ozgy}/impl/wintools.cpp ${_ozgy}/impl/workorder.cpp ${_ozgy}/impl/iocontextimpl.cpp
    ${_ozgy}/impl/writerargsimpl.cpp ${_ozgy}/impl/bulk.cpp ${_ozgy}/impl/compression.cpp
    ${_ozgy}/impl/compress_null.cpp ${_ozgy}/impl/compress_zfp.cpp ${_ozgy}/impl/cornerpoints.cpp
    ${_ozgy}/impl/databuffer.cpp ${_ozgy}/impl/apirecorder.cpp ${_ozgy}/impl/enum_mapper.cpp
    ${_ozgy}/impl/environment.cpp ${_ozgy}/impl/expandablebuilder.cpp ${_ozgy}/impl/fancy_timers.cpp
    ${_ozgy}/impl/file.cpp ${_ozgy}/impl/file_consolidate.cpp ${_ozgy}/impl/file_local.cpp
    ${_ozgy}/impl/file_parallelizer.cpp ${_ozgy}/impl/file_performance.cpp ${_ozgy}/impl/file_relay.cpp
    ${_ozgy}/impl/file_sd.cpp ${_ozgy}/impl/file_smallcache.cpp ${_ozgy}/impl/file_windows.cpp
    ${_ozgy}/impl/genlod.cpp ${_ozgy}/impl/guid.cpp ${_ozgy}/impl/histogrambuilder.cpp
    ${_ozgy}/impl/histogramdata.cpp ${_ozgy}/impl/iltf2d.cpp ${_ozgy}/impl/lodalgo.cpp
    ${_ozgy}/impl/locker.cpp ${_ozgy}/impl/lodfilters.cpp ${_ozgy}/impl/lodsampling.cpp
    ${_ozgy}/impl/logger.cpp ${_ozgy}/impl/lookuptable.cpp ${_ozgy}/impl/meta.cpp ${_ozgy}/impl/mtguard.cpp
    ${_ozgy}/impl/perflogger.cpp ${_ozgy}/impl/sdasyncio.cpp ${_ozgy}/impl/sanity.cpp
    ${_ozgy}/impl/sdinterface.cpp ${_ozgy}/impl/statisticdata.cpp ${_ozgy}/impl/structaccess.cpp
    ${_ozgy}/impl/subtiling.cpp ${_ozgy}/impl/timer.cpp ${_ozgy}/impl/transform.cpp ${_ozgy}/impl/types.cpp)

# An OBJECT library, not STATIC: OpenZGY registers its file backends with
# static initialisers that a static-library link would drop ("Don't know how
# to open ...").
add_library(openzgy OBJECT ${OPENZGY_SOURCES})
target_include_directories(openzgy PUBLIC ${_ozgy})
target_compile_definitions(openzgy PUBLIC OPENZGY_STATIC PRIVATE HAVE_ZFP)
target_link_libraries(openzgy PUBLIC zfp)
find_package(OpenMP)
if(OpenMP_CXX_FOUND)
    target_link_libraries(openzgy PUBLIC OpenMP::OpenMP_CXX)
endif()
if(MSVC)
    # Third-party code: its own warnings are not ours to fix.
    target_compile_options(openzgy PRIVATE /W0 /bigobj /EHsc)
    target_compile_definitions(openzgy PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
    target_compile_options(openzgy PRIVATE -w)
    target_link_libraries(openzgy PUBLIC pthread)
endif()
set_target_properties(openzgy PROPERTIES POSITION_INDEPENDENT_CODE ON)
