cmake_minimum_required(VERSION 3.20)
project(echoa_uac2_driver VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /O2)
else()
    add_compile_options(-O2 -Wall -Wextra)
endif()

set(ECHOA_COMMON_LIBS
    winusb
    setupapi
    ole32
    avrt
    uuid
)

set(ECHOA_TRAY_LIBS
    shell32
    user32
    gdi32
    advapi32
)

add_executable(echoa_uac2
    src/main.cpp
    src/uac2_descriptors.cpp
    src/winusb_uac2.cpp
    src/drift_resampler.cpp
    src/wasapi_capture.cpp
)
target_include_directories(echoa_uac2 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(echoa_uac2 PRIVATE ${ECHOA_COMMON_LIBS})

add_executable(echoa_uac2_tray WIN32
    src/tray_main.cpp
    src/tray_config.cpp
    src/uac2_descriptors.cpp
    src/winusb_uac2.cpp
    src/drift_resampler.cpp
    src/wasapi_capture.cpp
)
target_include_directories(echoa_uac2_tray PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(echoa_uac2_tray PRIVATE ${ECHOA_COMMON_LIBS} ${ECHOA_TRAY_LIBS})

enable_testing()

add_executable(test_uac2_descriptors
    src/uac2_descriptors.cpp
    src/winusb_uac2.cpp
    tests/test_uac2_descriptors.cpp
)
target_include_directories(test_uac2_descriptors PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_uac2_descriptors PRIVATE ${ECHOA_COMMON_LIBS})
add_test(NAME uac2_descriptors COMMAND test_uac2_descriptors)

add_executable(test_audio_dsp
    src/drift_resampler.cpp
    src/wasapi_capture.cpp
    tests/test_audio_dsp.cpp
)
target_include_directories(test_audio_dsp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_audio_dsp PRIVATE ${ECHOA_COMMON_LIBS})
add_test(NAME audio_dsp COMMAND test_audio_dsp)

add_executable(test_tray_config
    src/tray_config.cpp
    tests/test_tray_config.cpp
)
target_include_directories(test_tray_config PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_tray_config PRIVATE ${ECHOA_COMMON_LIBS} advapi32)
add_test(NAME tray_config COMMAND test_tray_config)

add_test(NAME tray_self_test COMMAND echoa_uac2_tray --self-test)
