add_executable(main main.c)
target_link_libraries(main PRIVATE mhd_ws)
target_compile_options(main PRIVATE -Wall -Wextra -Werror)
