add_executable(remote_desktop WIN32
	../common-win32/resources/desktop_compatibility.manifest
	resources/remote_desktop.rc
	src/desktop_main.cpp
)

target_compile_options(remote_desktop PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_desktop PRIVATE remote_client_controller remote_server_controller)
