add_executable(test_c64_rest_outcome test_c64_rest_outcome.c ${CMAKE_SOURCE_DIR}/src/network/c64-rest-client.c)
target_include_directories(
  test_c64_rest_outcome
  PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network ${CMAKE_SOURCE_DIR}/src/util
)
if(UNIX)
  target_link_libraries(test_c64_rest_outcome PRIVATE OBS::libobs CURL::libcurl m)
else()
  target_link_libraries(test_c64_rest_outcome PRIVATE OBS::libobs CURL::libcurl)
endif()
add_test(NAME c64_rest_outcome COMMAND test_c64_rest_outcome)

add_executable(test_c64_ingest_filter test_c64_ingest_filter.c)
target_include_directories(
  test_c64_ingest_filter
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/network
    ${CMAKE_SOURCE_DIR}/src/util
    ${CMAKE_SOURCE_DIR}/src/audio
    ${CMAKE_SOURCE_DIR}/src/video
    ${CMAKE_SOURCE_DIR}/src/record
)
if(UNIX)
  target_link_libraries(test_c64_ingest_filter PRIVATE OBS::libobs m)
else()
  target_link_libraries(test_c64_ingest_filter PRIVATE OBS::libobs)
endif()
add_test(NAME c64_ingest_filter COMMAND test_c64_ingest_filter)

add_executable(test_c64_stream_dest test_c64_stream_dest.c)
target_include_directories(test_c64_stream_dest PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network)
if(UNIX)
  target_link_libraries(test_c64_stream_dest PRIVATE m)
endif()
add_test(NAME c64_stream_dest COMMAND test_c64_stream_dest)

add_executable(test_c64_network_buffer test_c64_network_buffer.c ${CMAKE_SOURCE_DIR}/src/network/c64-network-buffer.c)
target_include_directories(
  test_c64_network_buffer
  PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network ${CMAKE_SOURCE_DIR}/src/util
)
if(UNIX)
  target_link_libraries(test_c64_network_buffer PRIVATE OBS::libobs m pthread)
else()
  target_link_libraries(test_c64_network_buffer PRIVATE OBS::libobs)
endif()
add_test(NAME c64_network_buffer COMMAND test_c64_network_buffer)

# POSIX-only test harness (uses mkdtemp for a temp working dir). Runs on the
# Linux (ASan/TSan) and macOS CI gates; excluded from the Windows build, which
# only compiles the test tree and never runs it.
if(NOT WIN32)
  add_executable(
    test_c64_avi_segments
    test_c64_avi_segments.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-video.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-writer.c
  )
  target_include_directories(
    test_c64_avi_segments
    PRIVATE
      ${CMAKE_SOURCE_DIR}/src
      ${CMAKE_SOURCE_DIR}/src/record
      ${CMAKE_SOURCE_DIR}/src/util
      ${CMAKE_SOURCE_DIR}/src/video
      ${CMAKE_SOURCE_DIR}/src/network
      ${CMAKE_SOURCE_DIR}/src/audio
  )
  target_link_libraries(test_c64_avi_segments PRIVATE OBS::libobs)
  add_test(NAME c64_avi_segments COMMAND test_c64_avi_segments)
endif()

# C64CLK-001/002: pure sequence timeline and click-free concealment fill.
add_executable(test_audio_timeline test_audio_timeline.c ${CMAKE_SOURCE_DIR}/src/audio/c64-audio-timeline.c)
target_include_directories(test_audio_timeline PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/audio)
add_test(NAME audio_timeline COMMAND test_audio_timeline)

add_executable(test_audio_conceal_fill test_audio_conceal_fill.c ${CMAKE_SOURCE_DIR}/src/audio/c64-audio-timeline.c)
target_include_directories(test_audio_conceal_fill PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/audio)
add_test(NAME audio_conceal_fill COMMAND test_audio_conceal_fill)

if(UNIX)
  add_executable(test_wav_gap_fill test_wav_gap_fill.c ${CMAKE_SOURCE_DIR}/src/audio/c64-audio-timeline.c)
  target_include_directories(test_wav_gap_fill PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/audio)
  target_link_libraries(test_wav_gap_fill PRIVATE m)
  add_test(NAME wav_gap_fill COMMAND test_wav_gap_fill)
endif()

# C64STR-014: per-source palette / colour-LUT isolation. Links only the
# dependency-free colour module. POSIX-only test harness (pthreads plus GCC/
# Clang __atomic_* builtins for a TSan-clean stop flag). Validated under TSan
# on Linux; excluded from the Windows build, which only compiles the test tree.
if(NOT WIN32)
  add_executable(test_c64_palette_isolation test_c64_palette_isolation.c ${CMAKE_SOURCE_DIR}/src/video/c64-color.c)
  target_include_directories(test_c64_palette_isolation PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/video)
  target_link_libraries(test_c64_palette_isolation PRIVATE pthread)
  add_test(NAME c64_palette_isolation COMMAND test_c64_palette_isolation)
endif()

# C64STR-017: in-place REST retarget keeps a running script's client valid.
add_executable(test_rest_client_retarget test_rest_client_retarget.c ${CMAKE_SOURCE_DIR}/src/network/c64-rest-client.c)
target_include_directories(
  test_rest_client_retarget
  PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network ${CMAKE_SOURCE_DIR}/src/util
)
if(UNIX)
  target_link_libraries(test_rest_client_retarget PRIVATE OBS::libobs CURL::libcurl m pthread)
else()
  target_link_libraries(test_rest_client_retarget PRIVATE OBS::libobs CURL::libcurl)
endif()
add_test(NAME rest_client_retarget COMMAND test_rest_client_retarget)

# C64STR-002: a password change is carried by the next REST request.
# POSIX-only test harness (spins up a loopback TCP server via BSD sockets).
# Excluded from the Windows build, which only compiles the test tree.
if(NOT WIN32)
  add_executable(
    test_rest_password_change
    test_rest_password_change.c
    ${CMAKE_SOURCE_DIR}/src/network/c64-rest-client.c
  )
  target_include_directories(
    test_rest_password_change
    PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network ${CMAKE_SOURCE_DIR}/src/util
  )
  target_link_libraries(test_rest_password_change PRIVATE OBS::libobs CURL::libcurl m pthread)
  add_test(NAME rest_password_change COMMAND test_rest_password_change)
endif()

# C64STR-008: coherent publication of frame dimensions vs the render thread.
add_executable(test_frame_dimensions test_frame_dimensions.c ${CMAKE_SOURCE_DIR}/src/util/c64-dimensions.c)
target_include_directories(test_frame_dimensions PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/util)
if(UNIX)
  target_link_libraries(test_frame_dimensions PRIVATE pthread)
else()
  # Windows: pthreads (and its header) come from libobs' bundled w32-pthreads.
  target_link_libraries(test_frame_dimensions PRIVATE OBS::libobs)
endif()
add_test(NAME frame_dimensions COMMAND test_frame_dimensions)

# C64STR-021 (+C64STR-023): packet-derived frame height is clamped to the buffer size.
add_executable(test_frame_height_clamp test_frame_height_clamp.c)
target_include_directories(test_frame_height_clamp PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network)
add_test(NAME frame_height_clamp COMMAND test_frame_height_clamp)

add_executable(test_c64_palette_packet test_c64_palette_packet.c)
target_include_directories(test_c64_palette_packet PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network)
add_test(NAME c64_palette_packet COMMAND test_c64_palette_packet)

# C64STR-010/011: WAV header carries the true rate and clamps past 4 GiB.
# POSIX-only test harness (uses mkstemp). Excluded from the Windows build,
# which only compiles the test tree and never runs it.
if(NOT WIN32)
  add_executable(
    test_wav_header
    test_wav_header.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-audio.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-writer.c
  )
  target_include_directories(
    test_wav_header
    PRIVATE
      ${CMAKE_SOURCE_DIR}/src
      ${CMAKE_SOURCE_DIR}/src/record
      ${CMAKE_SOURCE_DIR}/src/util
      ${CMAKE_SOURCE_DIR}/src/audio
      ${CMAKE_SOURCE_DIR}/src/network
      ${CMAKE_SOURCE_DIR}/src/video
  )
  target_link_libraries(test_wav_header PRIVATE OBS::libobs)
  add_test(NAME wav_header COMMAND test_wav_header)
endif()

# C64STR-028/029: effect parameter clamping and NaN/inf rejection.
add_executable(test_effect_clamp test_effect_clamp.c)
target_include_directories(test_effect_clamp PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/util)
if(UNIX)
  target_link_libraries(test_effect_clamp PRIVATE m)
endif()
add_test(NAME effect_clamp COMMAND test_effect_clamp)

# C64STR-016: each source instance gets a distinct default UDP port pair.
add_executable(test_default_ports test_default_ports.c)
target_include_directories(test_default_ports PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network)
add_test(NAME default_ports COMMAND test_default_ports)

# C64STR-019: oversized REST responses are aborted (MAXFILESIZE survives reset).
# POSIX-only test harness (spins up a loopback TCP server via BSD sockets).
# Excluded from the Windows build, which only compiles the test tree.
if(NOT WIN32)
  add_executable(test_rest_response_cap test_rest_response_cap.c ${CMAKE_SOURCE_DIR}/src/network/c64-rest-client.c)
  target_include_directories(
    test_rest_response_cap
    PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network ${CMAKE_SOURCE_DIR}/src/util
  )
  target_link_libraries(test_rest_response_cap PRIVATE OBS::libobs CURL::libcurl m pthread)
  add_test(NAME rest_response_cap COMMAND test_rest_response_cap)
endif()

# C64STR-004: native recursive directory creation (no system("mkdir")).
# POSIX-only test harness (mkdtemp/rmdir via <unistd.h>). Excluded from the
# Windows build, which only compiles the test tree and never runs it.
if(NOT WIN32)
  add_executable(test_file_utils test_file_utils.c ${CMAKE_SOURCE_DIR}/src/util/c64-file.c)
  target_include_directories(test_file_utils PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/util)
  target_link_libraries(test_file_utils PRIVATE OBS::libobs)
  add_test(NAME file_utils COMMAND test_file_utils)
endif()

# C64STR-018/024: CSV recording start/stop vs writes are serialised (no UAF).
# POSIX-only test harness (mkdtemp + pthreads on a recursive mutex). Validated
# under TSan on Linux; excluded from the Windows build, which only compiles the
# test tree and never runs it.
if(NOT WIN32)
  add_executable(
    test_record_csv_concurrency
    test_record_csv_concurrency.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-obs.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-network.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-writer.c
  )
  target_include_directories(
    test_record_csv_concurrency
    PRIVATE
      ${CMAKE_SOURCE_DIR}/src
      ${CMAKE_SOURCE_DIR}/src/record
      ${CMAKE_SOURCE_DIR}/src/util
      ${CMAKE_SOURCE_DIR}/src/network
      ${CMAKE_SOURCE_DIR}/src/audio
      ${CMAKE_SOURCE_DIR}/src/video
  )
  target_link_libraries(test_record_csv_concurrency PRIVATE OBS::libobs pthread m)
  add_test(NAME record_csv_concurrency COMMAND test_record_csv_concurrency)
endif()

# C64STR-009: recording start reports failure (no false success) on open error.
# POSIX-only test harness (mkstemp + recursive-mutex init via pthreads).
# Excluded from the Windows build, which only compiles the test tree.
if(NOT WIN32)
  add_executable(
    test_recording_open_failure
    test_recording_open_failure.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-obs.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-network.c
    ${CMAKE_SOURCE_DIR}/src/record/c64-record-writer.c
  )
  target_include_directories(
    test_recording_open_failure
    PRIVATE
      ${CMAKE_SOURCE_DIR}/src
      ${CMAKE_SOURCE_DIR}/src/record
      ${CMAKE_SOURCE_DIR}/src/util
      ${CMAKE_SOURCE_DIR}/src/network
      ${CMAKE_SOURCE_DIR}/src/audio
      ${CMAKE_SOURCE_DIR}/src/video
  )
  target_link_libraries(test_recording_open_failure PRIVATE OBS::libobs pthread m)
  add_test(NAME recording_open_failure COMMAND test_recording_open_failure)
endif()

add_executable(test_c64_stream_control test_c64_stream_control.c ${CMAKE_SOURCE_DIR}/src/network/c64-stream-control.c)
target_include_directories(
  test_c64_stream_control
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/network
    ${CMAKE_SOURCE_DIR}/src/util
    ${CMAKE_SOURCE_DIR}/src/video
)
target_link_libraries(test_c64_stream_control PRIVATE OBS::libobs)
add_test(NAME c64_stream_control COMMAND test_c64_stream_control)

# Local socket-pair harness for legacy control command delivery and failures.
if(NOT WIN32)
  add_executable(test_c64_control_send test_c64_control_send.c ${CMAKE_SOURCE_DIR}/src/network/c64-protocol.c)
  target_include_directories(
    test_c64_control_send
    PRIVATE
      ${CMAKE_SOURCE_DIR}/src
      ${CMAKE_SOURCE_DIR}/src/network
      ${CMAKE_SOURCE_DIR}/src/util
      ${CMAKE_SOURCE_DIR}/src/video
      ${CMAKE_SOURCE_DIR}/src/audio
      ${CMAKE_SOURCE_DIR}/src/record
  )
  target_link_libraries(test_c64_control_send PRIVATE OBS::libobs)
  add_test(NAME c64_control_send COMMAND test_c64_control_send)
endif()

add_executable(
  test_c64_device
  test_c64_device.c
  ${CMAKE_SOURCE_DIR}/src/device/c64-device.c
  ${CMAKE_SOURCE_DIR}/src/util/c64-file.c
)
target_include_directories(
  test_c64_device
  PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/device ${CMAKE_SOURCE_DIR}/src/util
)
target_link_libraries(test_c64_device PRIVATE OBS::libobs)
add_test(NAME c64_device COMMAND test_c64_device)

add_executable(
  test_c64_device_scan
  test_c64_device_scan.c
  ${CMAKE_SOURCE_DIR}/src/device/c64-device-scan.c
  ${CMAKE_SOURCE_DIR}/src/network/c64-network.c
  ${CMAKE_SOURCE_DIR}/src/device/c64-device.c
  ${CMAKE_SOURCE_DIR}/src/util/c64-file.c
)
target_include_directories(
  test_c64_device_scan
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/device
    ${CMAKE_SOURCE_DIR}/src/network
    ${CMAKE_SOURCE_DIR}/src/util
    ${CMAKE_SOURCE_DIR}/src/video
)
if(UNIX)
  target_link_libraries(test_c64_device_scan PRIVATE OBS::libobs CURL::libcurl m resolv)
else()
  target_link_libraries(test_c64_device_scan PRIVATE OBS::libobs CURL::libcurl iphlpapi ws2_32)
endif()
add_test(NAME c64_device_scan COMMAND test_c64_device_scan)

add_executable(test_c64_device_switch test_c64_device_switch.c ${CMAKE_SOURCE_DIR}/src/device/c64-device-switch.c)
target_include_directories(test_c64_device_switch PRIVATE ${CMAKE_SOURCE_DIR}/src/device)
add_test(NAME c64_device_switch COMMAND test_c64_device_switch)

add_executable(
  test_c64_device_scan_hermetic
  test_c64_device_scan_hermetic.c
  ${CMAKE_SOURCE_DIR}/src/device/c64-device-scan.c
  ${CMAKE_SOURCE_DIR}/src/network/c64-network.c
  ${CMAKE_SOURCE_DIR}/src/device/c64-device.c
  ${CMAKE_SOURCE_DIR}/src/util/c64-file.c
)
target_include_directories(
  test_c64_device_scan_hermetic
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/device
    ${CMAKE_SOURCE_DIR}/src/network
    ${CMAKE_SOURCE_DIR}/src/util
    ${CMAKE_SOURCE_DIR}/src/video
)
if(UNIX)
  target_link_libraries(test_c64_device_scan_hermetic PRIVATE OBS::libobs CURL::libcurl m resolv)
else()
  target_link_libraries(test_c64_device_scan_hermetic PRIVATE OBS::libobs CURL::libcurl iphlpapi ws2_32)
endif()
add_test(NAME c64_device_scan_hermetic COMMAND test_c64_device_scan_hermetic)

# Follow device palette: REST/FTP client and worker against an in-process
# fake Ultimate (fake_ultimate.h).
foreach(palette_test c64_device_palette c64_palette_follow)
  set(palette_sources test_${palette_test}.c ${CMAKE_SOURCE_DIR}/src/device/c64-device-palette.c)
  if(palette_test STREQUAL "c64_palette_follow")
    list(
      APPEND palette_sources
      ${CMAKE_SOURCE_DIR}/src/video/c64-palette-follow.c
      ${CMAKE_SOURCE_DIR}/src/video/c64-color.c
      ${CMAKE_SOURCE_DIR}/src/util/c64-file.c
    )
  endif()
  add_executable(test_${palette_test} ${palette_sources})
  target_include_directories(
    test_${palette_test}
    PRIVATE
      ${CMAKE_SOURCE_DIR}/src
      ${CMAKE_SOURCE_DIR}/src/device
      ${CMAKE_SOURCE_DIR}/src/network
      ${CMAKE_SOURCE_DIR}/src/util
      ${CMAKE_SOURCE_DIR}/src/video
      ${CMAKE_SOURCE_DIR}/src/audio
      ${CMAKE_SOURCE_DIR}/src/record
  )
  if(UNIX)
    target_link_libraries(test_${palette_test} PRIVATE OBS::libobs CURL::libcurl m pthread)
  else()
    target_link_libraries(test_${palette_test} PRIVATE OBS::libobs CURL::libcurl ws2_32 iphlpapi)
  endif()
  add_test(NAME ${palette_test} COMMAND test_${palette_test})
endforeach()

# Wi-Fi streams: decoders against the vectors that the firmware and its clients share.
add_executable(test_c64_wifi_video test_c64_wifi_video.c ${CMAKE_SOURCE_DIR}/src/network/c64-wifi-video.c)
add_executable(
  test_c64_wifi_audio
  test_c64_wifi_audio.c
  ${CMAKE_SOURCE_DIR}/src/audio/c64-wifi-audio.c
  ${CMAKE_SOURCE_DIR}/src/audio/c64-audio-timeline.c
)
foreach(wifi_test c64_wifi_video c64_wifi_audio)
  target_include_directories(
    test_${wifi_test}
    PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network ${CMAKE_SOURCE_DIR}/src/audio
  )
  target_compile_definitions(
    test_${wifi_test}
    PRIVATE C64_WIFI_VECTORS="${CMAKE_CURRENT_SOURCE_DIR}/wifi_stream_vectors.txt"
  )
  if(UNIX)
    target_link_libraries(test_${wifi_test} PRIVATE m)
  endif()
  add_test(NAME ${wifi_test} COMMAND test_${wifi_test})
endforeach()

add_executable(test_c64_stream_link test_c64_stream_link.c ${CMAKE_SOURCE_DIR}/src/network/c64-stream-link.c)
target_include_directories(test_c64_stream_link PRIVATE ${CMAKE_SOURCE_DIR}/src/network)
add_test(NAME c64_stream_link COMMAND test_c64_stream_link)

add_executable(
  test_c64_wifi_start
  test_c64_wifi_start.c
  ${CMAKE_SOURCE_DIR}/src/audio/c64-audio-timeline.c
  ${CMAKE_SOURCE_DIR}/src/audio/c64-wifi-audio.c
)
target_include_directories(
  test_c64_wifi_start
  PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/network ${CMAKE_SOURCE_DIR}/src/audio
)
if(UNIX)
  target_link_libraries(test_c64_wifi_start PRIVATE m)
endif()
add_test(NAME c64_wifi_start COMMAND test_c64_wifi_start)

# Retry worker, link control and the real REST client against an in-process fake device
# (fake_wifi_device.h).
add_executable(
  test_c64_link_control
  test_c64_link_control.c
  ${CMAKE_SOURCE_DIR}/src/device/c64-device.c
  ${CMAKE_SOURCE_DIR}/src/network/c64-link-control.c
  ${CMAKE_SOURCE_DIR}/src/network/c64-retry.c
  ${CMAKE_SOURCE_DIR}/src/network/c64-rest-client.c
  ${CMAKE_SOURCE_DIR}/src/network/c64-stream-control.c
  ${CMAKE_SOURCE_DIR}/src/network/c64-stream-link.c
  ${CMAKE_SOURCE_DIR}/src/util/c64-file.c
)
# The profiles of the user are not part of the test.
set_source_files_properties(
  ${CMAKE_SOURCE_DIR}/src/network/c64-link-control.c
  PROPERTIES COMPILE_DEFINITIONS c64_device_registry_find_by_host=test_profile_by_host
)
# The test advances the clock itself to simulate minutes.
target_compile_definitions(test_c64_link_control PRIVATE os_gettime_ns=test_gettime_ns os_sleep_ms=test_sleep_ms)
target_include_directories(
  test_c64_link_control
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/network
    ${CMAKE_SOURCE_DIR}/src/util
    ${CMAKE_SOURCE_DIR}/src/video
    ${CMAKE_SOURCE_DIR}/src/audio
    ${CMAKE_SOURCE_DIR}/src/record
)
if(UNIX)
  target_link_libraries(test_c64_link_control PRIVATE OBS::libobs CURL::libcurl m pthread)
else()
  target_link_libraries(test_c64_link_control PRIVATE OBS::libobs CURL::libcurl ws2_32 iphlpapi)
endif()
add_test(NAME c64_link_control COMMAND test_c64_link_control)

add_executable(
  test_c64_link_properties
  test_c64_link_properties.c
  ${CMAKE_SOURCE_DIR}/src/network/c64-stream-link.c
  ${CMAKE_SOURCE_DIR}/src/ui/c64-link-properties.c
)
target_include_directories(
  test_c64_link_properties
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/network
    ${CMAKE_SOURCE_DIR}/src/ui
    ${CMAKE_SOURCE_DIR}/src/util
    ${CMAKE_SOURCE_DIR}/src/video
    ${CMAKE_SOURCE_DIR}/src/audio
    ${CMAKE_SOURCE_DIR}/src/record
)
target_compile_definitions(
  test_c64_link_properties
  PRIVATE C64_PROPERTIES_INI="${CMAKE_SOURCE_DIR}/data/properties.ini"
)
target_link_libraries(test_c64_link_properties PRIVATE OBS::libobs)
add_test(NAME c64_link_properties COMMAND test_c64_link_properties)

# Discovery and device switch tests also run in the macOS and Windows CI
# builds (see .github/scripts). On Windows the test executables need the OBS
# and libcurl DLLs, which live next to the imported libraries.
set(
  C64_PLATFORM_CI_TESTS
  c64_device
  c64_device_scan
  c64_device_palette
  c64_device_scan_hermetic
  c64_device_switch
  c64_ingest_filter
  c64_palette_follow
  c64_stream_control
  c64_wifi_audio
  c64_wifi_start
  c64_stream_link
  c64_link_control
  c64_link_properties
  c64_wifi_video
)
if(WIN32)
  foreach(test_name IN LISTS C64_PLATFORM_CI_TESTS)
    set_tests_properties(
      ${test_name}
      PROPERTIES
        ENVIRONMENT_MODIFICATION
          "PATH=path_list_prepend:$<TARGET_FILE_DIR:OBS::libobs>;PATH=path_list_prepend:$<TARGET_FILE_DIR:CURL::libcurl>"
    )
  endforeach()
endif()
if(APPLE)
  # libobs is a framework referenced through @rpath; the test executables are
  # not bundled, so point dyld at the directory that holds the framework.
  get_target_property(C64_OBS_LIBRARY OBS::libobs LOCATION)
  string(REGEX REPLACE "/[^/]+\\.framework/.*$" "" C64_OBS_FRAMEWORK_DIR "${C64_OBS_LIBRARY}")
  # libobs in turn loads FFmpeg and other dylibs from the OBS dependency
  # prefixes.
  set(C64_DYLD_MODIFICATIONS "DYLD_FRAMEWORK_PATH=path_list_prepend:${C64_OBS_FRAMEWORK_DIR}")
  foreach(prefix IN LISTS CMAKE_PREFIX_PATH)
    list(APPEND C64_DYLD_MODIFICATIONS "DYLD_LIBRARY_PATH=path_list_append:${prefix}/lib")
  endforeach()
  foreach(test_name IN LISTS C64_PLATFORM_CI_TESTS)
    set_tests_properties(${test_name} PROPERTIES ENVIRONMENT_MODIFICATION "${C64_DYLD_MODIFICATIONS}")
  endforeach()
endif()
set_tests_properties(${C64_PLATFORM_CI_TESTS} PROPERTIES LABELS platform-ci)
