add_executable(remote_desktop WIN32
	../common-win32/resources/desktop_compatibility.manifest
	../common-win32/resources/session_ui.rc
	resources/remote_desktop.rc
	resources/remote_files_panel.rc
	src/desktop_activity.cpp
	src/desktop_main.cpp
	src/linux_access.cpp
	src/system_image_backup.cpp
)

set(RDS_DEFAULT_RELAY_ADDRESS "" CACHE STRING "Default relay hostname or IP for the unified client")
set(RDS_DEFAULT_RELAY_PORT "50031" CACHE STRING "Default relay TLS port for the unified client")
set(RDS_DEFAULT_RELAY_PIN "" CACHE STRING "Optional SHA-256 relay certificate fingerprint")
if(NOT RDS_DEFAULT_RELAY_ADDRESS MATCHES "^[A-Za-z0-9.:-]*$")
	message(FATAL_ERROR "RDS_DEFAULT_RELAY_ADDRESS must be a hostname or IP without a scheme")
endif()
if(NOT RDS_DEFAULT_RELAY_PORT MATCHES "^[1-9][0-9]*$" OR RDS_DEFAULT_RELAY_PORT GREATER 65535)
	message(FATAL_ERROR "RDS_DEFAULT_RELAY_PORT must be from 1 to 65535")
endif()
string(LENGTH "${RDS_DEFAULT_RELAY_PIN}" relay_pin_length)
if(NOT RDS_DEFAULT_RELAY_PIN STREQUAL "" AND (NOT RDS_DEFAULT_RELAY_PIN MATCHES "^[0-9A-Fa-f]+$"
	OR NOT relay_pin_length EQUAL 64 OR RDS_DEFAULT_RELAY_ADDRESS STREQUAL ""))
	message(FATAL_ERROR "RDS_DEFAULT_RELAY_PIN requires an address and 64 hexadecimal characters")
endif()

target_compile_options(remote_desktop PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(remote_desktop PRIVATE
	RDS_DEFAULT_RELAY_ADDRESS=L"${RDS_DEFAULT_RELAY_ADDRESS}"
	RDS_DEFAULT_RELAY_PORT=${RDS_DEFAULT_RELAY_PORT}
	RDS_DEFAULT_RELAY_PIN=L"${RDS_DEFAULT_RELAY_PIN}"
)
target_link_libraries(remote_desktop PRIVATE remote_client_controller remote_server_controller)
