cmake_minimum_required(VERSION 3.16)

project(libmicrohttpd-ws VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)

option(MHD_WS_HTTPS "Build libmicrohttpd with HTTPS (needs GnuTLS, found with pkg-config)" OFF)

find_package(Threads REQUIRED)
include(ExternalProject)

#############################
####### LIBMICROHTTPD #######
#############################
# Upstream release, built static; with MHD_WS_HTTPS it links the system GnuTLS.
if(MHD_WS_HTTPS)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(GNUTLS REQUIRED IMPORTED_TARGET gnutls)
  set(MHD_HTTPS_FLAG --enable-https)
  set(MHD_EXTRA_LIBS PkgConfig::GNUTLS)
  # Hand configure the flags CMake found: its own pkg-config probe fails when
  # gnutls.pc lists private dependencies without .pc files (e.g. Nix on Linux).
  string(REPLACE ";" " " _gnutls_libs "${GNUTLS_LDFLAGS}")
  string(REPLACE ";" " " _gnutls_cflags "${GNUTLS_CFLAGS}")
  set(MHD_CONFIGURE_ENV ${CMAKE_COMMAND} -E env
      "GNUTLS_CFLAGS=${_gnutls_cflags}" "GNUTLS_LIBS=${_gnutls_libs}")
else()
  set(MHD_HTTPS_FLAG --disable-https)
  set(MHD_EXTRA_LIBS)
  set(MHD_CONFIGURE_ENV)
endif()
set(MHD_VERSION 1.0.11)
set(MHD_PREFIX ${CMAKE_BINARY_DIR}/libmicrohttpd)
set(MHD_LIBRARY ${MHD_PREFIX}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}microhttpd${CMAKE_STATIC_LIBRARY_SUFFIX})

ExternalProject_Add(libmicrohttpd_build
  URL https://ftp.gnu.org/gnu/libmicrohttpd/libmicrohttpd-${MHD_VERSION}.tar.gz
  URL_HASH SHA256=f227a044b75688e449b58ddedf0582255cc562899ff69f173a8ef76439744b4e
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  INSTALL_DIR ${MHD_PREFIX}
  CONFIGURE_COMMAND ${MHD_CONFIGURE_ENV} <SOURCE_DIR>/configure --prefix=<INSTALL_DIR>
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

#############################
########## MHD_WS ###########
#############################
add_library(mhd_ws STATIC src/mhd_ws.c src/sha1.c)
add_dependencies(mhd_ws libmicrohttpd_build)
target_include_directories(mhd_ws PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(mhd_ws PUBLIC libmicrohttpd Threads::Threads)
target_compile_options(mhd_ws PRIVATE -Wall -Wextra -Werror)

add_subdirectory(src)

enable_testing()
add_executable(test_mhd_ws tests/test_mhd_ws.c)
target_link_libraries(test_mhd_ws PRIVATE mhd_ws)
target_compile_options(test_mhd_ws PRIVATE -Wall -Wextra -Werror)
add_test(NAME mhd_ws COMMAND test_mhd_ws)
set_tests_properties(mhd_ws PROPERTIES TIMEOUT 60)

if(MHD_WS_HTTPS)
  add_executable(test_mhd_ws_tls tests/test_mhd_ws_tls.c)
  target_link_libraries(test_mhd_ws_tls PRIVATE mhd_ws PkgConfig::GNUTLS)
  target_compile_options(test_mhd_ws_tls PRIVATE -Wall -Wextra -Werror)
  add_test(NAME mhd_ws_tls COMMAND test_mhd_ws_tls ${CMAKE_CURRENT_SOURCE_DIR}/tests/tls)
  set_tests_properties(mhd_ws_tls PROPERTIES TIMEOUT 60)
endif()
