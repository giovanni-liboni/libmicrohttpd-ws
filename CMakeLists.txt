cmake_minimum_required(VERSION 3.16)

project(libmicrohttpd-ws VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)

find_package(Threads REQUIRED)
include(ExternalProject)

#############################
####### LIBMICROHTTPD #######
#############################
# Upstream release, built static without HTTPS (no GnuTLS needed).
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
    --disable-https --disable-curl --disable-doc --disable-examples --disable-tools
  BUILD_COMMAND make -j4
  INSTALL_COMMAND make install
  BUILD_BYPRODUCTS ${MHD_LIBRARY}
)
file(MAKE_DIRECTORY ${MHD_PREFIX}/include)

add_library(libmicrohttpd STATIC IMPORTED)
set_target_properties(libmicrohttpd PROPERTIES
  IMPORTED_LOCATION ${MHD_LIBRARY}
  INTERFACE_INCLUDE_DIRECTORIES ${MHD_PREFIX}/include
  INTERFACE_LINK_LIBRARIES Threads::Threads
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
