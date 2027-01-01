# The built plugin in libobs, without a frontend, against fake devices.
find_package(Python3 COMPONENTS Interpreter)
if(NOT Python3_Interpreter_FOUND OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  return()
endif()

# mutex_check.c replaces functions that the plugin calls, so they have to be exported.
add_executable(source_host source_host.c mutex_check.c)
target_link_libraries(source_host PRIVATE OBS::libobs pthread m dl)
set_target_properties(source_host PROPERTIES ENABLE_EXPORTS ON)

foreach(
  case
  unsaved_settings_stay
  find_devices_keeps_the_wifi_stream
  a_silent_device_is_searched
  the_wifi_address_works_without_ident
  no_packet_is_taken_for_one_of_the_other_link
  one_address_for_both_links_is_enough
  a_stream_in_use_is_never_interrupted
  a_busy_device_is_not_told_to_stop
  a_running_source_is_closed
  lost_sound_leaves_no_hole_in_the_mix
)
  add_test(
    NAME libobs_${case}
    COMMAND
      Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_source.py ${case} $<TARGET_FILE:source_host>
      $<TARGET_FILE:c64stream> ${CMAKE_SOURCE_DIR}/data
  )
  # The fake devices of all cases use the same loopback addresses.
  set_tests_properties(
    libobs_${case}
    PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK loopback_devices
  )
endforeach()

# All objects of the plugin with the two output functions of libobs replaced.
add_executable(test_audio_safety test_audio_safety.c $<TARGET_OBJECTS:c64stream>)
target_include_directories(test_audio_safety PRIVATE $<TARGET_PROPERTY:c64stream,INCLUDE_DIRECTORIES>)
target_compile_definitions(test_audio_safety PRIVATE $<TARGET_PROPERTY:c64stream,COMPILE_DEFINITIONS>)
target_link_libraries(test_audio_safety PRIVATE $<TARGET_PROPERTY:c64stream,LINK_LIBRARIES> m pthread)
add_test(NAME audio_safety COMMAND test_audio_safety)
set_tests_properties(audio_safety PROPERTIES TIMEOUT 300)
