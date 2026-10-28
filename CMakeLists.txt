cmake_minimum_required(VERSION 3.23)

project(RemoteDesktop VERSION 0.1.0 LANGUAGES CXX)

if(NOT WIN32)
	message(FATAL_ERROR "The Win32 clients require Windows.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_subdirectory(common-win32)
add_subdirectory(server-win32)
add_subdirectory(client-win32)

add_executable(rdp_loopback_probe
	tests/acceptance/rdp_loopback_probe.cpp
	server-win32/src/rdp/rdp_sharing_probe.cpp
	client-win32/src/rdp/rdp_viewer_probe.cpp
)

target_include_directories(rdp_loopback_probe
	PRIVATE
		server-win32/src
		client-win32/src
)
target_compile_definitions(rdp_loopback_probe PRIVATE UNICODE _UNICODE)
target_compile_options(rdp_loopback_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(rdp_loopback_probe PRIVATE remote_common)
