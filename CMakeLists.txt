cmake_minimum_required(VERSION 3.16)

project(libmicrohttpd-ws VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)

option(MHD_WS_USE_SYSTEM_MHD "Use an installed libmicrohttpd >= 1.0 (pkg-config) instead of building one" OFF)
option(MHD_WS_HTTPS "Build the TLS tests; with the bundled libmicrohttpd, build it with HTTPS (needs GnuTLS)" OFF)
option(BUILD_SHARED_LIBS "Build mhd_ws as a shared library" OFF)
option(MHD_WS_FUZZ "Build the libFuzzer target fuzz_frames (needs clang)" OFF)

find_package(Threads REQUIRED)
include(ExternalProject)
include(GNUInstallDirs)

#############################
####### LIBMICROHTTPD #######
#############################
if(MHD_WS_USE_SYSTEM_MHD OR MHD_WS_HTTPS)
  find_package(PkgConfig REQUIRED)
endif()
if(MHD_WS_HTTPS)
  pkg_check_modules(GNUTLS REQUIRED IMPORTED_TARGET gnutls)
endif()

if(MHD_WS_USE_SYSTEM_MHD)
  # HTTPS then depends on how that libmicrohttpd was built
  pkg_check_modules(MHD REQUIRED IMPORTED_TARGET libmicrohttpd>=1.0.0)
  add_library(libmicrohttpd INTERFACE)
  target_link_libraries(libmicrohttpd INTERFACE PkgConfig::MHD Threads::Threads)
else()
# Upstream release, built static; with MHD_WS_HTTPS it links the system GnuTLS.
if(MHD_WS_HTTPS)
  set(MHD_HTTPS_FLAG --enable-https)
  set(MHD_EXTRA_LIBS PkgConfig::GNUTLS)
else()
  set(MHD_HTTPS_FLAG --disable-https)
  set(MHD_EXTRA_LIBS)
endif()
set(MHD_VERSION 1.0.11)
set(MHD_PREFIX ${CMAKE_BINARY_DIR}/libmicrohttpd)
set(MHD_LIBRARY ${MHD_PREFIX}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}microhttpd${CMAKE_STATIC_LIBRARY_SUFFIX})

ExternalProject_Add(libmicrohttpd_build
  URL https://ftp.gnu.org/gnu/libmicrohttpd/libmicrohttpd-${MHD_VERSION}.tar.gz
  URL_HASH SHA256=f227a044b75688e449b58ddedf0582255cc562899ff69f173a8ef76439744b4e
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  INSTALL_DIR ${MHD_PREFIX}
  CONFIGURE_COMMAND <SOURCE_DIR>/configure --prefix=<INSTALL_DIR>
    --disable-shared --enable-static --with-pic
    ${MHD_HTTPS_FLAG} --disable-curl --disable-doc --disable-examples --disable-tools
  BUILD_COMMAND make -j4
  INSTALL_COMMAND make install
  BUILD_BYPRODUCTS ${MHD_LIBRARY}
)
file(MAKE_DIRECTORY ${MHD_PREFIX}/include)

add_library(libmicrohttpd STATIC IMPORTED)
set_target_properties(libmicrohttpd PROPERTIES
  IMPORTED_LOCATION ${MHD_LIBRARY}
  INTERFACE_INCLUDE_DIRECTORIES ${MHD_PREFIX}/include
  INTERFACE_LINK_LIBRARIES "${MHD_EXTRA_LIBS};Threads::Threads"
)
endif()

#############################
########## MHD_WS ###########
#############################
add_library(mhd_ws src/mhd_ws.c src/sha1.c) # static or shared: BUILD_SHARED_LIBS
if(NOT MHD_WS_USE_SYSTEM_MHD)
  add_dependencies(mhd_ws libmicrohttpd_build)
endif()
target_include_directories(mhd_ws PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mhd_ws PUBLIC libmicrohttpd Threads::Threads)
target_compile_options(mhd_ws PRIVATE -Wall -Wextra -Werror)
# only the MHD_WS_API functions of mhd_ws.h are exported
set_target_properties(mhd_ws PROPERTIES
  C_VISIBILITY_PRESET hidden
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR}
  PUBLIC_HEADER include/mhd_ws.h)

# Install: library, header, mhd_ws.pc (and the CMake package). With the bundled libmicrohttpd (a
# static build in this tree) the installed mhd_ws.pc would point at a
# libmicrohttpd that is not installed: install with MHD_WS_USE_SYSTEM_MHD=ON.
install(TARGETS mhd_ws
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
configure_file(mhd_ws.pc.in mhd_ws.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/mhd_ws.pc
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

# CMake package (find_package(mhd_ws), target mhd_ws::mhd_ws): only with the
# system libmicrohttpd, which mhd_wsConfig.cmake finds again with pkg-config.
if(MHD_WS_USE_SYSTEM_MHD)
  include(CMakePackageConfigHelpers)
  set(MHD_WS_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/mhd_ws)
  install(TARGETS mhd_ws libmicrohttpd EXPORT mhd_wsTargets)
  install(EXPORT mhd_wsTargets NAMESPACE mhd_ws:: DESTINATION ${MHD_WS_CMAKE_DIR})
  write_basic_package_version_file(mhd_wsConfigVersion.cmake COMPATIBILITY SameMajorVersion)
  install(FILES cmake/mhd_wsConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/mhd_wsConfigVersion.cmake
    DESTINATION ${MHD_WS_CMAKE_DIR})
endif()

add_subdirectory(src)

enable_testing()
add_executable(test_mhd_ws tests/test_mhd_ws.c)
target_link_libraries(test_mhd_ws PRIVATE mhd_ws)
target_compile_options(test_mhd_ws PRIVATE -Wall -Wextra -Werror)
add_test(NAME mhd_ws COMMAND test_mhd_ws)
set_tests_properties(mhd_ws PROPERTIES TIMEOUT 60)

# compiles src/mhd_ws.c in, to reach the static queue (tests/test_queue.c)
add_executable(test_queue tests/test_queue.c src/sha1.c)
target_include_directories(test_queue PRIVATE include src)
target_link_libraries(test_queue PRIVATE libmicrohttpd Threads::Threads)
if(NOT MHD_WS_USE_SYSTEM_MHD)
  add_dependencies(test_queue libmicrohttpd_build)
endif()
target_compile_options(test_queue PRIVATE -Wall -Wextra -Werror)
add_test(NAME queue COMMAND test_queue)

# load client for tests/load/run.sh (standalone: no library needed)
add_executable(ws_load tests/load/load.c)
target_compile_options(ws_load PRIVATE -Wall -Wextra -Werror)

# libFuzzer target for the frame parser (clang only; tests/fuzz/README.md)
if(MHD_WS_FUZZ)
  add_executable(fuzz_frames tests/fuzz/fuzz_frames.c src/sha1.c)
  target_include_directories(fuzz_frames PRIVATE include src)
  target_link_libraries(fuzz_frames PRIVATE libmicrohttpd Threads::Threads)
  if(NOT MHD_WS_USE_SYSTEM_MHD)
    add_dependencies(fuzz_frames libmicrohttpd_build)
  endif()
  set(FUZZ_FLAGS -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -g)
  target_compile_options(fuzz_frames PRIVATE ${FUZZ_FLAGS})
  target_link_options(fuzz_frames PRIVATE ${FUZZ_FLAGS})
endif()

if(MHD_WS_HTTPS)
  add_executable(test_mhd_ws_tls tests/test_mhd_ws_tls.c)
  target_link_libraries(test_mhd_ws_tls PRIVATE mhd_ws PkgConfig::GNUTLS)
  target_compile_options(test_mhd_ws_tls PRIVATE -Wall -Wextra -Werror)
  add_test(NAME mhd_ws_tls COMMAND test_mhd_ws_tls ${CMAKE_CURRENT_SOURCE_DIR}/tests/tls)
  set_tests_properties(mhd_ws_tls PROPERTIES TIMEOUT 60)
endif()
