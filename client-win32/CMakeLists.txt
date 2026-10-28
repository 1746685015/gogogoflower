add_executable(rdp_viewer_probe
	src/app/main.cpp
	src/rdp/rdp_viewer_probe.cpp
	src/rdp/rdp_viewer_probe.h
)

target_include_directories(rdp_viewer_probe PRIVATE src)
target_compile_definitions(rdp_viewer_probe PRIVATE UNICODE _UNICODE)
target_compile_options(rdp_viewer_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(rdp_viewer_probe PRIVATE remote_common)
