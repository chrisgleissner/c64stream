# The built plugin in libobs, without a frontend, against fake devices.
find_package(Python3 COMPONENTS Interpreter)
if(NOT Python3_Interpreter_FOUND OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  return()
endif()

add_executable(source_host source_host.c)
target_link_libraries(source_host PRIVATE OBS::libobs pthread m)

foreach(
  case
  unsaved_settings_stay
  find_devices_keeps_the_wifi_stream
  a_silent_device_is_searched
  the_wifi_address_works_without_ident
  no_packet_is_taken_for_one_of_the_other_link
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
