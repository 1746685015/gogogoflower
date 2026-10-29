add_library(remote_common STATIC
	src/com_apartment.cpp
	src/scoped_bstr.cpp
)

target_include_directories(remote_common
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(remote_common PUBLIC UNICODE _UNICODE)
target_compile_options(remote_common PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_common PUBLIC Ole32 OleAut32)

add_library(remote_relay STATIC
	src/rdp_transport_stream.cpp
	src/relay_connection.cpp
	src/relay_protocol.cpp
)

target_include_directories(remote_relay
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(remote_relay PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(remote_relay PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_relay PUBLIC Ws2_32)

add_library(remote_ui STATIC
	src/relay_app_controller.cpp
	src/relay_app_window.cpp
)

target_include_directories(remote_ui
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(remote_ui PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(remote_ui PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_ui PUBLIC remote_common remote_relay Comctl32 Gdi32 User32)
