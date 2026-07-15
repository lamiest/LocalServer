cmake_minimum_required(VERSION 3.10)
project(c_html_chat_server C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBCURL REQUIRED IMPORTED_TARGET libcurl)

add_executable(c_html_chat_server main.c)
target_link_libraries(c_html_chat_server PkgConfig::LIBCURL)

if(WIN32)
    target_link_libraries(c_html_chat_server ws2_32)
else()
    target_link_libraries(c_html_chat_server pthread)
endif()
