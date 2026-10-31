cmake_minimum_required(VERSION 3.23)

project(RemoteDesktop VERSION 0.1.0 LANGUAGES CXX)

enable_testing()

if(NOT WIN32)
	message(FATAL_ERROR "The Win32 clients require Windows.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_definitions(NOMINMAX)

add_subdirectory(common-win32)
add_subdirectory(server-win32)
add_subdirectory(client-win32)

add_executable(rdp_loopback_probe
	tests/acceptance/rdp_loopback_probe.cpp
)

target_compile_definitions(rdp_loopback_probe PRIVATE UNICODE _UNICODE)
target_compile_options(rdp_loopback_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(rdp_loopback_probe PRIVATE remote_rdp_host remote_rdp_viewer)

add_executable(relay_protocol_tests
	tests/protocol/relay_protocol_tests.cpp
)
target_compile_definitions(relay_protocol_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(relay_protocol_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(relay_protocol_tests PRIVATE remote_relay)
add_test(NAME relay_protocol_tests COMMAND relay_protocol_tests)

add_executable(rdp_transport_stream_tests
	tests/protocol/rdp_transport_stream_tests.cpp
)
target_compile_definitions(rdp_transport_stream_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(rdp_transport_stream_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(rdp_transport_stream_tests PRIVATE remote_relay)
add_test(NAME rdp_transport_stream_tests COMMAND rdp_transport_stream_tests)

add_executable(file_transfer_tests
	tests/protocol/file_transfer_tests.cpp
)
target_compile_definitions(file_transfer_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(file_transfer_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(file_transfer_tests PRIVATE remote_relay)
add_test(NAME file_transfer_tests COMMAND file_transfer_tests)

add_executable(command_task_runner_tests
	server-win32/src/command/command_task_runner.cpp
	tests/protocol/command_task_runner_tests.cpp
)
target_compile_definitions(command_task_runner_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(command_task_runner_tests PRIVATE /W4 /permissive- /utf-8)
target_include_directories(command_task_runner_tests PRIVATE server-win32/src)
target_link_libraries(command_task_runner_tests PRIVATE remote_relay)
add_test(NAME command_task_runner_tests COMMAND command_task_runner_tests)

add_executable(relay_connection_probe
	tests/integration/relay_connection_probe.cpp
)
target_compile_definitions(relay_connection_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(relay_connection_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(relay_connection_probe PRIVATE remote_relay)

add_executable(rdp_transport_probe
	tests/integration/rdp_transport_probe.cpp
)

add_executable(task_channel_probe
	tests/integration/task_channel_probe.cpp
)
target_compile_definitions(task_channel_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(task_channel_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(task_channel_probe PRIVATE remote_ui)
target_compile_definitions(rdp_transport_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(rdp_transport_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(
	rdp_transport_probe
	PRIVATE
		remote_relay
		remote_rdp_host
		remote_rdp_viewer
)
