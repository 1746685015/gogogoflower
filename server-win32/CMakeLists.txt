add_library(remote_rdp_host STATIC
	src/recording/screen_recorder.cpp
	src/recording/screen_recorder.h
	src/rdp/rdp_sharing_probe.cpp
	src/rdp/rdp_sharing_probe.h
)

target_include_directories(remote_rdp_host PUBLIC src)
target_compile_definitions(remote_rdp_host PUBLIC UNICODE _UNICODE)
target_compile_options(remote_rdp_host PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_rdp_host PUBLIC remote_common Vfw32)

add_executable(rdp_host_probe
	src/app/main.cpp
)

target_compile_definitions(rdp_host_probe PRIVATE UNICODE _UNICODE)
target_compile_options(rdp_host_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(rdp_host_probe PRIVATE remote_rdp_host)

add_library(remote_server_controller STATIC
	src/command/command_task_runner.cpp
	src/command/command_task_runner.h
	src/command/terminal_task_runner.cpp
	src/command/terminal_task_runner.h
	src/app/server_session_controller.cpp
	src/app/server_session_controller.h
)

target_compile_options(remote_server_controller PRIVATE /W4 /permissive- /utf-8)
target_include_directories(remote_server_controller PUBLIC src)
target_link_libraries(remote_server_controller PUBLIC remote_rdp_host remote_ui)

add_executable(remote_server WIN32
	../common-win32/resources/desktop_compatibility.manifest
	../common-win32/resources/session_ui.rc
	resources/remote_server.rc
	src/app/ui_main.cpp
)

target_compile_definitions(remote_server PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(remote_server PRIVATE /W4 /permissive- /utf-8)
target_include_directories(remote_server PRIVATE src)
target_link_libraries(remote_server PRIVATE remote_server_controller)
