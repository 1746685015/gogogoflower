add_executable(rdp_host_probe
	src/app/main.cpp
	src/rdp/rdp_sharing_probe.cpp
	src/rdp/rdp_sharing_probe.h
)

target_include_directories(rdp_host_probe PRIVATE src)
target_compile_definitions(rdp_host_probe PRIVATE UNICODE _UNICODE)
target_compile_options(rdp_host_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(rdp_host_probe PRIVATE remote_common)
