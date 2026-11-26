add_library(remote_rdp_viewer STATIC
	src/rdp/rdp_viewer_events.cpp
	src/rdp/rdp_viewer_events.h
	src/rdp/rdp_viewer_probe.cpp
	src/rdp/rdp_viewer_probe.h
)

target_include_directories(remote_rdp_viewer PUBLIC src)
target_compile_definitions(remote_rdp_viewer PUBLIC UNICODE _UNICODE)
target_compile_options(remote_rdp_viewer PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_rdp_viewer PUBLIC remote_common PRIVATE Comctl32 User32)

add_executable(rdp_viewer_probe
	src/app/main.cpp
)

target_compile_definitions(rdp_viewer_probe PRIVATE UNICODE _UNICODE)
target_compile_options(rdp_viewer_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(rdp_viewer_probe PRIVATE remote_rdp_viewer)

add_library(remote_client_controller STATIC
	src/app/client_session_controller.cpp
	src/app/client_session_controller.h
)

target_compile_options(remote_client_controller PRIVATE /W4 /permissive- /utf-8)
target_include_directories(remote_client_controller PUBLIC src)
target_link_libraries(remote_client_controller PUBLIC remote_rdp_viewer remote_ui)

add_executable(remote_client WIN32
	../common-win32/resources/desktop_compatibility.manifest
	../common-win32/resources/session_ui.rc
	resources/remote_client.rc
	src/app/ui_main.cpp
)

target_compile_definitions(remote_client PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(remote_client PRIVATE /W4 /permissive- /utf-8)
target_include_directories(remote_client PRIVATE src)
target_link_libraries(remote_client PRIVATE remote_client_controller)
