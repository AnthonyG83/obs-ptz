cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

# Generate a version number from the git tag that can be embedded in the binary
execute_process(
  COMMAND git describe --tags --dirty
  OUTPUT_VARIABLE _git_version
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  OUTPUT_STRIP_TRAILING_WHITESPACE
)
add_compile_definitions(PLUGIN_NAME="${_name}" PLUGIN_VERSION="${_git_version}")

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" ON)
option(ENABLE_QT "Use Qt functionality" ON)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)
endif()

add_subdirectory("${CMAKE_SOURCE_DIR}/shared/properties-view" "${CMAKE_BINARY_DIR}/shared/properties-view")
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::properties-view)

if(ENABLE_QT)
  # AGL was removed from Xcode 15+, but the prebuilt libraries ask for it
  if(APPLE)
    foreach(
      _qt_target
      IN
      ITEMS
        Qt6::Core
        Qt6::Widgets
        Qt6::Svg
        Qt6::Network
        Qt6::Xml
        Qt6::SerialPort
        WrapOpenGL::WrapOpenGL
        OpenGL::GL
        OpenGL::GLU
    )
      if(TARGET ${_qt_target})
        foreach(_qt_prop IN ITEMS INTERFACE_LINK_LIBRARIES INTERFACE_LINK_OPTIONS)
          get_target_property(_qt_prop_value ${_qt_target} ${_qt_prop})
          if(_qt_prop_value)
            set(_qt_prop_cleaned "${_qt_prop_value}")
            string(REPLACE "-framework;AGL;" "" _qt_prop_cleaned "${_qt_prop_cleaned}")
            string(REPLACE ";-framework;AGL" "" _qt_prop_cleaned "${_qt_prop_cleaned}")
            string(REPLACE "-framework;AGL" "" _qt_prop_cleaned "${_qt_prop_cleaned}")
            string(REPLACE "-framework AGL" "" _qt_prop_cleaned "${_qt_prop_cleaned}")
            string(REPLACE "/System/Library/Frameworks/AGL.framework" "" _qt_prop_cleaned "${_qt_prop_cleaned}")
            if(NOT _qt_prop_cleaned STREQUAL _qt_prop_value)
              set_property(TARGET ${_qt_target} PROPERTY ${_qt_prop} "${_qt_prop_cleaned}")
            endif()
          endif()
        endforeach()
      endif()
    endforeach()
  endif()
  find_package(
    Qt6
    COMPONENTS Widgets Core Svg Network Xml
  )
  target_link_libraries(
    ${CMAKE_PROJECT_NAME}
    PRIVATE Qt6::Core Qt6::Widgets Qt6::Svg Qt6::Network Qt6::Xml
  )
  target_compile_options(
    ${CMAKE_PROJECT_NAME}
    PRIVATE $<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-quoted-include-in-framework-header -Wno-comma>
  )
  set_target_properties(
    ${CMAKE_PROJECT_NAME}
    PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON
  )
endif()

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    src/ptz-controls.ui
    src/settings.ui
    src/ptz-controls.qrc
    src/ptz.c
    src/ptz-controls.cpp
    src/ptz-device.cpp
    src/ptz-device-hall.cpp
    src/ptz-device-calib.cpp
    src/ptz-picture.cpp
    src/ptz-picture.hpp
    src/ptz-websocket.cpp
    src/obs-websocket-api.h
    src/ptz-list-model.cpp
    src/ptz-preset-model.cpp
    src/settings.cpp
    src/ptz-visca.cpp
    src/ptz-visca-picture.cpp
    src/ptz-visca-udp.cpp
    src/ptz-visca-tcp.cpp
    src/protocol-helpers.cpp
    src/ptz-action-source.c
    src/circularlistview.cpp
    src/touch-control.cpp
    src/ptz.h
    src/ptz-controls.hpp
    src/ptz-device.hpp
    src/ptz-list-model.hpp
    src/ptz-preset-model.hpp
    src/settings.hpp
    src/ptz-visca.hpp
    src/ptz-visca-udp.hpp
    src/ptz-visca-tcp.hpp
    src/protocol-helpers.hpp
    src/circularlistview.hpp
    src/touch-control.hpp
    src/color/color-math.cpp
    src/color/color-math.hpp
    src/color/color-filter.cpp
    src/color/color-filter.hpp
    src/color/color-session.cpp
    src/color/color-session.hpp
    src/color/color-dock.cpp
    src/color/color-dock.hpp
    src/color/chart-view.cpp
    src/color/chart-view.hpp
    src/color/chart-detect.cpp
    src/color/chart-detect.hpp
    src/color/camera-advisor.cpp
    src/color/camera-advisor.hpp
    src/color/calib-lease.cpp
    src/color/calib-lease.hpp
    src/color/color-session-suggest.cpp
    src/color/color-dock-phone.cpp
    src/phone/phone-pairing.cpp
    src/phone/phone-pairing.hpp
    src/phone/phone-server.cpp
    src/phone/phone-server.hpp
    src/phone/phone-bridge.cpp
    src/phone/phone-bridge.hpp
    src/phone/phone-dialog.cpp
    src/phone/phone-dialog.hpp
    src/phone/phone-qr.cpp
    src/phone/phone-qr.hpp
    third_party/qrcodegen/qrcodegen.cpp
    third_party/qrcodegen/qrcodegen.hpp
    src/ptz-device-framing.cpp
    src/framing/face-detect.cpp
    src/framing/face-detect.hpp
    src/framing/framing-rules.cpp
    src/framing/framing-rules.hpp
    src/framing/framing-controller.cpp
    src/framing/framing-controller.hpp
)

option(ENABLE_USB_CAM "Enable USB camera support" ON)
if(ENABLE_USB_CAM)
  add_compile_definitions(ENABLE_USB_CAM)
  target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/ptz-usb-cam.cpp src/ptz-usb-cam.hpp)
endif()

option(ENABLE_ONVIF "Enable ONVIF camera support" ON)
if(ENABLE_ONVIF)
  add_compile_definitions(ENABLE_ONVIF)
  target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/ptz-onvif.cpp src/ptz-onvif.hpp)
endif()

option(ENABLE_SERIALPORT "Enable UART connected camera support" OFF)
if(ENABLE_SERIALPORT)
  set(_serialport_ok FALSE)
  if(APPLE OR WIN32)
    # macOS/Windows: our own de-privatized, statically-linked QSerialPort
    # fork (see shared/qtserialport/README.md) - real Qt::SerialPort pulls
    # in Qt::CorePrivate, whose ABI breaks across every Qt point release.
    add_subdirectory(shared/qtserialport)
    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE qtserialport)
    set(_serialport_ok TRUE)
  else()
    # Linux: distro-packaged Qt6::SerialPort. Never had the ABI problem
    # above (obs-ptz and OBS build against the same distro Qt6 there).
    find_package(Qt6 COMPONENTS SerialPort)
    if(Qt6SerialPort_FOUND)
      target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt::SerialPort)
      package_qt_library(${CMAKE_PROJECT_NAME} SerialPort)
      set(_serialport_ok TRUE)
    endif()
  endif()

  if(_serialport_ok)
    add_compile_definitions(ENABLE_SERIALPORT)
    target_sources(
      ${CMAKE_PROJECT_NAME}
      PRIVATE
        src/uart-wrapper.cpp
        src/uart-wrapper.hpp
        src/ptz-visca-uart.cpp
        src/ptz-visca-uart.hpp
        src/ptz-pelco.cpp
        src/ptz-pelco.hpp
    )
  endif()
  unset(_serialport_ok)
endif()

option(ENABLE_JOYSTICK "Enable Joystick support" OFF)
if(ENABLE_JOYSTICK)
  add_subdirectory("${CMAKE_SOURCE_DIR}/shared/qjoysticks" "${CMAKE_BINARY_DIR}/shared/qjoysticks")
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE qjoysticks)
  add_compile_definitions(ENABLE_JOYSTICK SDL_SUPPORTED)
endif()

# Stand-alone tests for the colour maths (no OBS, no Qt). Off by default so
# CI and packaging are unaffected: cmake -DENABLE_TESTS=ON, then ctest
option(ENABLE_TESTS "Build the colour maths and chart detection tests" OFF)
if(ENABLE_TESTS)
  enable_testing()
  add_executable(ptz-color-tests tests/color/test_color_math.cpp src/color/color-math.cpp src/color/color-math.hpp)
  target_include_directories(ptz-color-tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME ptz-color-tests COMMAND ptz-color-tests ${CMAKE_SOURCE_DIR}/tests/color/golden)
  # Chart detection on generated pictures; --quick keeps ctest to a few
  # seconds, run without it for the full corpus
  add_executable(
    ptz-color-detect-tests
    tests/color/test_chart_detect.cpp
    src/color/chart-detect.cpp
    src/color/chart-detect.hpp
    src/color/color-math.cpp
    src/color/color-math.hpp
  )
  target_include_directories(ptz-color-detect-tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME ptz-color-detect-tests COMMAND ptz-color-detect-tests --quick)
  # Camera-settings suggestions (Phase 3): pure C++, no OBS, no Qt
  add_executable(
    ptz-color-advisor-tests
    tests/color/test_camera_advisor.cpp
    src/color/camera-advisor.cpp
    src/color/camera-advisor.hpp
    src/color/color-math.cpp
    src/color/color-math.hpp
  )
  target_include_directories(ptz-color-advisor-tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME ptz-color-advisor-tests COMMAND ptz-color-advisor-tests)
  # Automatic framing: the YuNet port against onnxruntime golden data, and
  # the framing rules. Pure C++, no OBS, no Qt. Add --bench to time detect()
  add_executable(
    ptz-framing-detect-tests
    tests/framing/test_face_detect.cpp
    src/framing/face-detect.cpp
    src/framing/face-detect.hpp
    src/color/color-math.cpp
    src/color/color-math.hpp
  )
  target_include_directories(ptz-framing-detect-tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(
    NAME ptz-framing-detect-tests
    COMMAND ptz-framing-detect-tests ${CMAKE_SOURCE_DIR}/data/models/yunet.bin ${CMAKE_SOURCE_DIR}/tests/framing/golden
  )
  add_executable(
    ptz-framing-rules-tests
    tests/framing/test_framing_rules.cpp
    src/framing/framing-rules.cpp
    src/framing/framing-rules.hpp
    src/framing/face-detect.hpp
  )
  target_include_directories(ptz-framing-rules-tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME ptz-framing-rules-tests COMMAND ptz-framing-rules-tests)
  # Phone page pairing: codes, tokens, expiry and rate limits. Pure C++
  add_executable(
    ptz-phone-pairing-tests
    tests/phone/test_pairing.cpp
    src/phone/phone-pairing.cpp
    src/phone/phone-pairing.hpp
  )
  target_include_directories(ptz-phone-pairing-tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME ptz-phone-pairing-tests COMMAND ptz-phone-pairing-tests)
endif()

# Phone page (src/phone): cpp-httplib and qrcodegen, unchanged copies in
# third_party/ (see third_party/README.md). SYSTEM keeps their headers out
# of our warnings; qrcodegen.cpp is built with warnings off
target_include_directories(
  ${CMAKE_PROJECT_NAME}
  SYSTEM
  PRIVATE ${CMAKE_SOURCE_DIR}/third_party/cpp-httplib ${CMAKE_SOURCE_DIR}/third_party/qrcodegen
)
set_source_files_properties(
  third_party/qrcodegen/qrcodegen.cpp
  PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>" SKIP_AUTOMOC ON SKIP_AUTOUIC ON
)
if(OS_WINDOWS)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ws2_32)
endif()

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})

if(OS_WINDOWS)
  configure_file(installer-Windows.iss.in ${CMAKE_BINARY_DIR}/installer-Windows.iss)
endif()
