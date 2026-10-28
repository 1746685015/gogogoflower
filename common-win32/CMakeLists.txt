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
