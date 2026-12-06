add_library(remote_common STATIC
	src/com_apartment.cpp
	src/rdp_audio_channel.cpp
	src/rdp_display_options_channel.cpp
	src/rdp_whiteboard_channel.cpp
	src/remote_audio_engine.cpp
	src/scoped_bstr.cpp
	src/screen_recorder.cpp
)

target_include_directories(remote_common
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(remote_common PUBLIC UNICODE _UNICODE)
target_compile_options(remote_common PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_common PUBLIC Ole32 OleAut32 Vfw32 Mfuuid)

add_library(remote_relay STATIC
	src/aead_codec.cpp
	src/rotating_aead_codec.cpp
	src/backup_archive.cpp
	src/crypto_hash.cpp
	src/data_offer.cpp
	src/data_plane_auth.cpp
	src/device_identity.cpp
	src/diagnostics.cpp
	src/file_transfer.cpp
	src/hello_negotiation.cpp
	src/hkdf_sha256.cpp
	src/invitation_xml.cpp
	src/key_exchange.cpp
	src/kcp_adapter.cpp
	src/kcp_channel.cpp
	src/kcp_udp_session.cpp
	src/loopback_bridge.cpp
	src/pairing_token.cpp
	src/rdp_transport_stream.cpp
	src/remote_file_browser.cpp
	src/relay_connection.cpp
	src/relay_protocol.cpp
	src/spake2_p256.cpp
	src/task_audit.cpp
	src/task_protocol.cpp
	src/tls_client_stream.cpp
	src/transport_readiness.cpp
	src/transport_policy.cpp
	src/udp_envelope.cpp
)

target_include_directories(remote_relay
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(remote_relay PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(remote_relay PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(remote_relay PUBLIC Advapi32 Bcrypt Crypt32 Iphlpapi Ncrypt Ole32 OleAut32 Secur32 Ws2_32 PRIVATE kcp_vendor)

add_library(remote_ui STATIC
	src/connection_details.cpp
	src/device_access.cpp
	src/file_queue_store.cpp
	src/file_transfer_history.cpp
	src/file_task_controller.cpp
	src/persistent_config.cpp
	src/process_privilege.cpp
	src/relay_app_controller.cpp
	src/relay_app_window.cpp
	src/remote_files_panel.cpp
	src/shell_path.cpp
	src/trusted_device_store.cpp
	src/visual_studio_debugger.cpp
	src/whiteboard_overlay.cpp
	src/win32_ui_chrome.cpp
)

target_include_directories(remote_ui
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(remote_ui PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(remote_ui PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(
	remote_ui
	PUBLIC
		remote_common
		remote_relay
		Advapi32
		Comctl32
		Comdlg32
		Gdi32
		Shell32
		User32
		Version
		Wintrust
)
