cmake_minimum_required(VERSION 3.20)
project(antipop_dac_driver VERSION 1.1.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /O2)
else()
    add_compile_options(-O2 -Wall -Wextra)
    if(MINGW)
        add_link_options(-static -static-libgcc -static-libstdc++)
    endif()
endif()

set(ANTIPOP_COMMON_LIBS
    winusb
    setupapi
    ole32
    avrt
    uuid
)

set(ANTIPOP_GUI_LIBS
    shell32
    user32
    gdi32
    advapi32
)

set(ANTIPOP_CONFIGURATOR_LIBS
    setupapi
    ole32
    uuid
    shell32
    user32
    gdi32
    advapi32
    comctl32
    comdlg32
    winhttp
    uxtheme
)

set(APP_RC_FILE ${CMAKE_CURRENT_SOURCE_DIR}/resources/app.rc)

add_executable(antipop_dac_cli
    src/main.cpp
    src/uac2_descriptors.cpp
    src/winusb_uac2.cpp
    src/drift_resampler.cpp
    src/wasapi_capture.cpp
    src/cable_health.cpp
    src/tray_config.cpp
)
target_include_directories(antipop_dac_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(antipop_dac_cli PRIVATE ${ANTIPOP_COMMON_LIBS} shell32 advapi32)

add_executable(antipop_dac_tray WIN32
    src/tray_main.cpp
    src/tray_config.cpp
    src/uac2_descriptors.cpp
    src/winusb_uac2.cpp
    src/drift_resampler.cpp
    src/wasapi_capture.cpp
    ${APP_RC_FILE}
)
target_include_directories(antipop_dac_tray PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(antipop_dac_tray PRIVATE ${ANTIPOP_COMMON_LIBS} ${ANTIPOP_GUI_LIBS})

add_executable(antipop_dac_configurator WIN32
    src/configurator_main.cpp
    src/driver_manager.cpp
    src/cable_health.cpp
    src/tray_config.cpp
    src/uac2_descriptors.cpp
    ${APP_RC_FILE}
)
target_include_directories(antipop_dac_configurator PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(antipop_dac_configurator PRIVATE ${ANTIPOP_CONFIGURATOR_LIBS})

enable_testing()

add_executable(test_uac2_descriptors
    src/uac2_descriptors.cpp
    src/winusb_uac2.cpp
    tests/test_uac2_descriptors.cpp
)
target_include_directories(test_uac2_descriptors PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_uac2_descriptors PRIVATE ${ANTIPOP_COMMON_LIBS})
add_test(NAME uac2_descriptors COMMAND test_uac2_descriptors)

add_executable(test_audio_dsp
    src/drift_resampler.cpp
    src/wasapi_capture.cpp
    tests/test_audio_dsp.cpp
)
target_include_directories(test_audio_dsp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_audio_dsp PRIVATE ${ANTIPOP_COMMON_LIBS})
add_test(NAME audio_dsp COMMAND test_audio_dsp)

add_executable(test_tray_config
    src/tray_config.cpp
    tests/test_tray_config.cpp
)
target_include_directories(test_tray_config PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_tray_config PRIVATE ${ANTIPOP_COMMON_LIBS} advapi32)
add_test(NAME tray_config COMMAND test_tray_config)

add_test(NAME tray_self_test COMMAND antipop_dac_tray --self-test)
add_test(NAME configurator_self_test COMMAND antipop_dac_configurator --self-test)
