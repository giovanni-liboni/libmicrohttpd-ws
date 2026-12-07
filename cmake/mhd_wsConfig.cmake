# find_package(mhd_ws) -> target mhd_ws::mhd_ws
include(CMakeFindDependencyMacro)
find_dependency(Threads)
find_dependency(PkgConfig)
pkg_check_modules(MHD REQUIRED IMPORTED_TARGET libmicrohttpd>=1.0.0)
include("${CMAKE_CURRENT_LIST_DIR}/mhd_wsTargets.cmake")
