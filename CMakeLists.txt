cmake_minimum_required(VERSION 3.23)

project(RemoteDesktop VERSION 0.1.0 LANGUAGES C CXX)

enable_testing()

if(NOT WIN32)
	message(FATAL_ERROR "The Win32 clients require Windows.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
	set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_compile_definitions(NOMINMAX)

add_library(kcp_vendor STATIC
	third_party/kcp/ikcp.c
)
target_include_directories(kcp_vendor PUBLIC third_party/kcp)
target_compile_definitions(kcp_vendor PRIVATE _CRT_SECURE_NO_WARNINGS)
set_target_properties(kcp_vendor PROPERTIES FOLDER ThirdParty)

add_subdirectory(common-win32)
add_subdirectory(server-win32)
add_subdirectory(client-win32)
add_subdirectory(desktop-win32)

if(MSVC)
	foreach(desktop_target IN ITEMS remote_client remote_server remote_desktop)
		target_link_options(${desktop_target} PRIVATE /SUBSYSTEM:WINDOWS,6.01)
	endforeach()
endif()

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

add_executable(tls_client_stream_tests
	tests/protocol/tls_client_stream_tests.cpp
)
target_compile_definitions(tls_client_stream_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(tls_client_stream_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(tls_client_stream_tests PRIVATE remote_relay)
add_test(NAME tls_client_stream_tests COMMAND tls_client_stream_tests)

add_executable(pairing_token_tests
	tests/protocol/pairing_token_tests.cpp
)
target_compile_definitions(pairing_token_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(pairing_token_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pairing_token_tests PRIVATE remote_relay)
add_test(NAME pairing_token_tests COMMAND pairing_token_tests)

add_executable(device_identity_tests
	tests/protocol/device_identity_tests.cpp
)
target_compile_definitions(device_identity_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(device_identity_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(device_identity_tests PRIVATE remote_relay)
add_test(NAME device_identity_tests COMMAND device_identity_tests)

add_executable(device_access_tests tests/protocol/device_access_tests.cpp)
target_compile_definitions(device_access_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(device_access_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(device_access_tests PRIVATE remote_ui)
add_test(NAME device_access_tests COMMAND device_access_tests)

add_executable(server_auth_regression_tests tests/protocol/server_auth_regression_tests.cpp)
target_compile_definitions(server_auth_regression_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(server_auth_regression_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(server_auth_regression_tests PRIVATE remote_client_controller remote_server_controller)
add_test(NAME server_auth_regression_tests COMMAND server_auth_regression_tests)

add_executable(trusted_device_store_tests
	tests/protocol/trusted_device_store_tests.cpp
)
target_compile_definitions(trusted_device_store_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(trusted_device_store_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(trusted_device_store_tests PRIVATE remote_ui)
add_test(NAME trusted_device_store_tests COMMAND trusted_device_store_tests)

add_executable(file_transfer_history_tests tests/protocol/file_transfer_history_tests.cpp)
target_compile_options(file_transfer_history_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(file_transfer_history_tests PRIVATE remote_ui)
add_test(NAME file_transfer_history_tests COMMAND file_transfer_history_tests)

add_executable(hello_negotiation_tests
	tests/protocol/hello_negotiation_tests.cpp
)
target_compile_definitions(hello_negotiation_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(hello_negotiation_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(hello_negotiation_tests PRIVATE remote_relay)
add_test(NAME hello_negotiation_tests COMMAND hello_negotiation_tests)

add_executable(transport_readiness_tests
	tests/protocol/transport_readiness_tests.cpp
)
target_compile_definitions(transport_readiness_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(transport_readiness_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(transport_readiness_tests PRIVATE remote_relay)
add_test(NAME transport_readiness_tests COMMAND transport_readiness_tests)

add_executable(transport_policy_tests tests/protocol/transport_policy_tests.cpp)
target_compile_definitions(transport_policy_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(transport_policy_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(transport_policy_tests PRIVATE remote_relay)
add_test(NAME transport_policy_tests COMMAND transport_policy_tests)

add_executable(invitation_xml_tests tests/protocol/invitation_xml_tests.cpp)
target_compile_definitions(invitation_xml_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(invitation_xml_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(invitation_xml_tests PRIVATE remote_relay remote_common)
add_test(NAME invitation_xml_tests COMMAND invitation_xml_tests)

add_executable(loopback_bridge_tests tests/protocol/loopback_bridge_tests.cpp)
target_compile_definitions(loopback_bridge_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(loopback_bridge_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(loopback_bridge_tests PRIVATE remote_relay)
add_test(NAME loopback_bridge_tests COMMAND loopback_bridge_tests)

add_executable(rdp_viewer_events_tests tests/protocol/rdp_viewer_events_tests.cpp)
target_compile_definitions(rdp_viewer_events_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(rdp_viewer_events_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(rdp_viewer_events_tests PRIVATE remote_rdp_viewer)
add_test(NAME rdp_viewer_events_tests COMMAND rdp_viewer_events_tests)

add_executable(whiteboard_protocol_tests tests/protocol/whiteboard_protocol_tests.cpp)
target_compile_options(whiteboard_protocol_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(whiteboard_protocol_tests PRIVATE remote_common)
add_test(NAME whiteboard_protocol_tests COMMAND whiteboard_protocol_tests)

add_executable(udp_envelope_tests
	tests/protocol/udp_envelope_tests.cpp
)
target_compile_definitions(udp_envelope_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(udp_envelope_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(udp_envelope_tests PRIVATE remote_relay)
add_test(NAME udp_envelope_tests COMMAND udp_envelope_tests)

add_executable(data_offer_tests
	tests/protocol/data_offer_tests.cpp
)
target_compile_definitions(data_offer_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(data_offer_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(data_offer_tests PRIVATE remote_relay)
add_test(NAME data_offer_tests COMMAND data_offer_tests)

add_executable(data_plane_auth_tests
	tests/protocol/data_plane_auth_tests.cpp
)
target_compile_definitions(data_plane_auth_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(data_plane_auth_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(data_plane_auth_tests PRIVATE remote_relay)
add_test(NAME data_plane_auth_tests COMMAND data_plane_auth_tests)

add_executable(hkdf_sha256_tests
	tests/protocol/hkdf_sha256_tests.cpp
)
target_compile_definitions(hkdf_sha256_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(hkdf_sha256_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(hkdf_sha256_tests PRIVATE remote_relay)
add_test(NAME hkdf_sha256_tests COMMAND hkdf_sha256_tests)

add_executable(aead_codec_tests
	tests/protocol/aead_codec_tests.cpp
)
target_compile_definitions(aead_codec_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(aead_codec_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(aead_codec_tests PRIVATE remote_relay)
add_test(NAME aead_codec_tests COMMAND aead_codec_tests)

add_executable(key_exchange_tests
	tests/protocol/key_exchange_tests.cpp
)
target_compile_definitions(key_exchange_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(key_exchange_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(key_exchange_tests PRIVATE remote_relay)
add_test(NAME key_exchange_tests COMMAND key_exchange_tests)

add_executable(kcp_adapter_tests
	tests/protocol/kcp_adapter_tests.cpp
)
target_compile_definitions(kcp_adapter_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(kcp_adapter_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(kcp_adapter_tests PRIVATE remote_relay)
add_test(NAME kcp_adapter_tests COMMAND kcp_adapter_tests)

add_executable(kcp_channel_tests
	tests/protocol/kcp_channel_tests.cpp
)
target_compile_definitions(kcp_channel_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(kcp_channel_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(kcp_channel_tests PRIVATE remote_relay)
add_test(NAME kcp_channel_tests COMMAND kcp_channel_tests)

add_executable(kcp_udp_session_tests
	tests/integration/kcp_udp_session_tests.cpp
)
target_compile_definitions(kcp_udp_session_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(kcp_udp_session_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(kcp_udp_session_tests PRIVATE remote_relay)
add_test(NAME kcp_udp_session_tests COMMAND kcp_udp_session_tests)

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

add_executable(backup_archive_tests
	tests/protocol/backup_archive_tests.cpp
)
target_compile_definitions(backup_archive_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(backup_archive_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(backup_archive_tests PRIVATE remote_relay)
add_test(NAME backup_archive_tests COMMAND backup_archive_tests)

add_executable(remote_file_browser_tests
	tests/protocol/remote_file_browser_tests.cpp
)
target_compile_definitions(remote_file_browser_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(remote_file_browser_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_file_browser_tests PRIVATE remote_relay)
add_test(NAME remote_file_browser_tests COMMAND remote_file_browser_tests)

add_executable(remote_files_panel_tests
	tests/protocol/remote_files_panel_tests.cpp
	desktop-win32/resources/remote_files_panel.rc
)
target_compile_options(remote_files_panel_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_files_panel_tests PRIVATE remote_ui)
add_test(NAME remote_files_panel_tests COMMAND remote_files_panel_tests)

add_executable(remote_audio_tests
	tests/protocol/remote_audio_tests.cpp
)
target_compile_options(remote_audio_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_audio_tests PRIVATE remote_common)
add_test(NAME remote_audio_tests COMMAND remote_audio_tests)

add_executable(command_task_runner_tests
	server-win32/src/command/command_task_runner.cpp
	server-win32/src/command/terminal_task_runner.cpp
	tests/protocol/command_task_runner_tests.cpp
)
target_compile_definitions(command_task_runner_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(command_task_runner_tests PRIVATE /W4 /permissive- /utf-8)
target_include_directories(command_task_runner_tests PRIVATE server-win32/src)
target_link_libraries(command_task_runner_tests PRIVATE remote_relay)
add_test(NAME command_task_runner_tests COMMAND command_task_runner_tests)

add_executable(screen_recorder_tests
	tests/protocol/screen_recorder_tests.cpp
)
target_compile_definitions(screen_recorder_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(screen_recorder_tests PRIVATE /W4 /permissive- /utf-8)
target_include_directories(screen_recorder_tests PRIVATE server-win32/src)
target_link_libraries(screen_recorder_tests PRIVATE remote_rdp_host)
add_test(NAME screen_recorder_tests COMMAND screen_recorder_tests)

add_executable(vs_remote_debug_target
	tests/manual/vs_remote_debug_target.cpp
)
target_compile_definitions(vs_remote_debug_target PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(vs_remote_debug_target PRIVATE /W4 /permissive- /utf-8)
if(MSVC)
	target_compile_options(vs_remote_debug_target PRIVATE /Zi /Od)
	target_link_options(vs_remote_debug_target PRIVATE /DEBUG:FULL /SUBSYSTEM:CONSOLE,6.01)
endif()
add_test(NAME vs_remote_debug_target_self_test COMMAND vs_remote_debug_target --self-test)

add_executable(system_image_backup_tests
	tests/protocol/system_image_backup_tests.cpp
	desktop-win32/src/system_image_backup.cpp
)
target_include_directories(system_image_backup_tests PRIVATE desktop-win32/src)
target_compile_options(system_image_backup_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(system_image_backup_tests PRIVATE remote_ui)
add_test(NAME system_image_backup_tests COMMAND system_image_backup_tests)

add_executable(relay_connection_probe
	tests/integration/relay_connection_probe.cpp
)
target_compile_definitions(relay_connection_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(relay_connection_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(relay_connection_probe PRIVATE remote_relay)

add_executable(device_access_probe
	common-win32/resources/desktop_compatibility.manifest
	common-win32/resources/session_ui.rc
	tests/integration/device_access_probe.cpp
)
target_compile_definitions(device_access_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(device_access_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(device_access_probe PRIVATE remote_client_controller remote_server_controller)

add_executable(remote_e2e_probe
	common-win32/resources/desktop_compatibility.manifest
	common-win32/resources/session_ui.rc
	tests/integration/remote_e2e_probe.cpp
)
target_compile_definitions(remote_e2e_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(remote_e2e_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_e2e_probe PRIVATE remote_client_controller)
add_test(NAME remote_e2e_probe_self_test COMMAND remote_e2e_probe --self-test)

# Only the integration probes link the file approval fixture.
add_library(remote_file_task_fixture STATIC common-win32/src/file_task_controller.cpp)
target_compile_definitions(remote_file_task_fixture PRIVATE RDS_FILE_TASK_TEST_FIXTURE)
target_compile_options(remote_file_task_fixture PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_file_task_fixture PUBLIC remote_relay PRIVATE remote_ui Comdlg32 User32)

add_executable(rdp_transport_probe
	tests/integration/rdp_transport_probe.cpp
)

add_executable(task_channel_probe
	tests/integration/task_channel_probe.cpp
)
target_compile_definitions(task_channel_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(task_channel_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(task_channel_probe PRIVATE remote_file_task_fixture)
target_compile_definitions(rdp_transport_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(rdp_transport_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(
	rdp_transport_probe
	PRIVATE
		remote_relay
		remote_rdp_host
		remote_rdp_viewer
		remote_file_task_fixture
)
