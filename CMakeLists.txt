cmake_minimum_required(VERSION 3.22)
project(lerp-capture VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(LerpKit 1.0 REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Core Gui)

lerpkit_add_app(capture
  APP_SOURCE src/CaptureApp.cpp
  CORE_SOURCES core/CaptureCore.cpp
  INCLUDES
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
  EXTRA_LIBS Qt6::Gui
  DESKTOP_FILES desktop/org.lerp.Capture.desktop
)

set(CAPTURE_APP_SOURCES
  src/CaptureApp.hpp
  src/CaptureOverlayUi.cpp
  src/CaptureRecordingPill.cpp
  src/CaptureAnnotationWindow.cpp
  src/CaptureOverlayCanvas.cpp
  src/AnnotationEditorCanvas.cpp
)

target_sources(lerpkit-capture PRIVATE ${CAPTURE_APP_SOURCES})
if(TARGET lerp-capture-compiled)
  target_sources(lerp-capture-compiled PRIVATE ${CAPTURE_APP_SOURCES})
endif()

enable_testing()
add_executable(capture_core_test tests/capture_core_test.cpp core/CaptureCore.cpp)
target_include_directories(capture_core_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_link_libraries(capture_core_test PRIVATE Qt6::Core Qt6::Gui)
add_test(NAME capture_core_test COMMAND capture_core_test)
set_tests_properties(capture_core_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
