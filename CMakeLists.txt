cmake_minimum_required(VERSION 3.24)
project(DcsEyes VERSION 1.12.8 LANGUAGES CXX)
set(DCS_EYES_LAYER_VERSION 41)

if(NOT WIN32)
    message(FATAL_ERROR "DCS Eyes requires Windows.")
endif()

include(CheckCXXSourceCompiles)
check_cxx_source_compiles("
    #if !defined(_M_X64) && !defined(__x86_64__)
    #error DCS Eyes requires an x64 compiler target.
    #endif
    int main() { return 0; }
" DCS_EYES_TARGET_X64)
if(NOT DCS_EYES_TARGET_X64)
    message(FATAL_ERROR "DCS Eyes requires an x64 compiler target.")
endif()

include(FetchContent)
# Khronos OpenXR-SDK release-1.1.53. The layer uses only the headers.
FetchContent_Declare(openxr_headers
    URL https://codeload.github.com/KhronosGroup/OpenXR-SDK/tar.gz/105a2a674cd7aae85de8d6a43f2d2cbdaa80af60
    URL_HASH SHA256=a4a79bdf9025427ead43b23b0e3a308220b8109052fdb3c4854497e5b4a54364
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR headers-only
)
FetchContent_MakeAvailable(openxr_headers)

find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
set(settings_defaults "${CMAKE_CURRENT_SOURCE_DIR}/dcs-eyes-defaults.json")
set(settings_generator "${CMAKE_CURRENT_SOURCE_DIR}/gui/settings_defaults.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${settings_defaults}" "${settings_generator}")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${settings_generator}"
    "${settings_defaults}" "${CMAKE_CURRENT_BINARY_DIR}" COMMAND_ERROR_IS_FATAL ANY)
include_directories("${CMAKE_CURRENT_BINARY_DIR}/generated")

set(cockpit_data_directory "${CMAKE_CURRENT_SOURCE_DIR}/cockpit-positions/data")
set(cockpit_defaults "${CMAKE_CURRENT_BINARY_DIR}/cockpits-defaults")
foreach(module F-16C FA-18C JF-17 TF-51D)
    configure_file("${cockpit_data_directory}/${module}/controls.json" "${cockpit_defaults}/${module}.json" COPYONLY)
endforeach()
set(jsoncpp_source "${openxr_headers_SOURCE_DIR}/src/external/jsoncpp")
add_library(cockpit_json STATIC "${jsoncpp_source}/src/lib_json/json_reader.cpp"
    "${jsoncpp_source}/src/lib_json/json_value.cpp" "${jsoncpp_source}/src/lib_json/json_writer.cpp")
target_include_directories(cockpit_json SYSTEM PUBLIC "${jsoncpp_source}/include")
add_library(cockpit_snap_model OBJECT src/cockpit_catalog.cpp src/cockpit_snap.cpp src/cockpit_pose_holdover.cpp)
target_compile_features(cockpit_snap_model PUBLIC cxx_std_20)
target_include_directories(cockpit_snap_model PUBLIC src)
target_link_libraries(cockpit_snap_model PUBLIC cockpit_json)
target_include_directories(cockpit_snap_model SYSTEM PUBLIC "${openxr_headers_SOURCE_DIR}/include")
set_target_properties(cockpit_snap_model PROPERTIES CXX_EXTENSIONS OFF)

add_library(dcs_eyes SHARED
    src/layer.cpp
    src/gaze.cpp
    src/input.cpp
    src/settings_ini.cpp
    src/telemetry.cpp
    src/calibration.cpp
    src/calibration_log.cpp
    src/calibration_overlay.cpp
    src/cockpit_view.cpp
    src/depth_frames.cpp
    src/menu_projection.cpp
    src/stereo_capture.cpp
    src/stereo_depth.cpp
)
target_compile_features(dcs_eyes PRIVATE cxx_std_20)
target_compile_definitions(dcs_eyes PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX WINVER=0x0A00 _WIN32_WINNT=0x0A00
    XR_USE_PLATFORM_WIN32 XR_USE_GRAPHICS_API_D3D11 DCS_EYES_VERSION="${PROJECT_VERSION}")
target_include_directories(dcs_eyes SYSTEM PRIVATE "${openxr_headers_SOURCE_DIR}/include")
target_link_libraries(dcs_eyes PRIVATE cockpit_snap_model user32 dinput8 dxguid ole32 ws2_32 gdi32 winmm)
set_target_properties(dcs_eyes PROPERTIES PREFIX "" CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(dcs_eyes PRIVATE /W4 /permissive-)
    target_compile_options(cockpit_snap_model PRIVATE /W4 /permissive- /utf-8)
    set_property(TARGET dcs_eyes cockpit_snap_model cockpit_json PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
elseif(MINGW)
    target_compile_options(dcs_eyes PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(cockpit_snap_model PRIVATE -Wall -Wextra -Wpedantic)
    target_link_options(dcs_eyes PRIVATE -static -static-libgcc -static-libstdc++)
endif()

configure_file(dcs-eyes.json.in dcs-eyes.json @ONLY)
add_custom_target(standalone_gui
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/package_gui.py"
        --dll "$<TARGET_FILE:dcs_eyes>" --manifest "${CMAKE_CURRENT_BINARY_DIR}/dcs-eyes.json"
        --settings "${CMAKE_CURRENT_BINARY_DIR}/dcs-eyes.ini"
        --cockpits "${cockpit_defaults}"
        --json-license "${jsoncpp_source}/LICENSE"
        --work "${CMAKE_CURRENT_BINARY_DIR}/standalone-gui" --output "${CMAKE_CURRENT_BINARY_DIR}"
        --name "DcsEyes-${PROJECT_VERSION}-Windows-x64"
    DEPENDS dcs_eyes
    VERBATIM)
install(TARGETS dcs_eyes RUNTIME DESTINATION .)
install(PROGRAMS "${CMAKE_CURRENT_BINARY_DIR}/DcsEyes-${PROJECT_VERSION}-Windows-x64.exe"
    DESTINATION . RENAME dcs-eyes-exporter.exe OPTIONAL)
install(DIRECTORY "${cockpit_defaults}" DESTINATION .)
install(FILES "${jsoncpp_source}/LICENSE" DESTINATION . RENAME JsonCpp-LICENSE.txt)
install(DIRECTORY cockpit-positions/tools/ DESTINATION cockpit_exporter
    FILES_MATCHING PATTERN "*.py" PATTERN "*.lua" PATTERN "__pycache__" EXCLUDE)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/dcs-eyes.json"
    "${CMAKE_CURRENT_BINARY_DIR}/dcs-eyes.ini"
    "${settings_defaults}"
    README.md
    README.zh-CN.md
    gui/dcs-eyes.ico
    gui/dcs_eyes_gui.py
    gui/deployment.py
    gui/cockpit_config.py
    gui/localization.py
    gui/settings_defaults.py
    scripts/dcs-eyes-view.lua
    scripts/dcs-eyes-install-common.ps1
    scripts/install.ps1
    scripts/uninstall.ps1
    DESTINATION .
)
install(FILES docs/USER-GUIDE.en-US.md docs/USER-GUIDE.zh-CN.md DESTINATION docs)

include(CTest)
if(BUILD_TESTING)
    add_executable(gaze_tests tests/gaze_tests.cpp src/gaze.cpp)
    target_compile_features(gaze_tests PRIVATE cxx_std_20)
    target_compile_definitions(gaze_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(gaze_tests PRIVATE src)
    target_include_directories(gaze_tests SYSTEM PRIVATE "${openxr_headers_SOURCE_DIR}/include")
    add_test(NAME gaze_tests COMMAND gaze_tests)

    add_executable(calibration_tests tests/calibration_tests.cpp src/calibration.cpp src/settings_ini.cpp)
    target_compile_features(calibration_tests PRIVATE cxx_std_20)
    target_compile_definitions(calibration_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(calibration_tests PRIVATE src)
    add_test(NAME calibration_tests COMMAND calibration_tests)

    add_executable(stereo_depth_tests tests/stereo_depth_tests.cpp src/stereo_depth.cpp src/gaze.cpp)
    target_compile_features(stereo_depth_tests PRIVATE cxx_std_20)
    target_compile_definitions(stereo_depth_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(stereo_depth_tests PRIVATE src)
    target_include_directories(stereo_depth_tests SYSTEM PRIVATE "${openxr_headers_SOURCE_DIR}/include")
    add_test(NAME stereo_depth_tests COMMAND stereo_depth_tests)

    add_executable(menu_projection_tests tests/menu_projection_tests.cpp src/menu_projection.cpp src/gaze.cpp)
    target_compile_features(menu_projection_tests PRIVATE cxx_std_20)
    target_compile_definitions(menu_projection_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(menu_projection_tests PRIVATE src)
    target_include_directories(menu_projection_tests SYSTEM PRIVATE "${openxr_headers_SOURCE_DIR}/include")
    add_test(NAME menu_projection_tests COMMAND menu_projection_tests)

    add_executable(cockpit_snap_tests tests/cockpit_snap_tests.cpp src/gaze.cpp)
    target_compile_definitions(cockpit_snap_tests PRIVATE DCS_EYES_CATALOG_DIRECTORY="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(cockpit_snap_tests PRIVATE cockpit_snap_model)
    if(MSVC)
        set_property(TARGET cockpit_snap_tests PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
    add_test(NAME cockpit_snap_tests COMMAND cockpit_snap_tests)
endif()
