cmake_minimum_required(VERSION 3.24)
project(Sparkshot VERSION 0.1.9 LANGUAGES C CXX RC)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(SPARKSHOT_COMPILE_OPTS
    /W4 /utf-8 /EHsc /permissive- /Zc:__cplusplus /sdl /guard:cf
    $<$<CONFIG:Release>:/GL /Gw /Gy>)
set(SPARKSHOT_LINK_OPTS
    /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT /CETCOMPAT /GUARD:CF
    $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>)
set(SPARKSHOT_LIBS
    d3d11 dxgi d2d1 dwrite dwmapi dcomp
    ole32 shell32 comctl32 advapi32 wtsapi32)

# Статический libdeflate (MIT) для быстрого zlib/CRC32 при кодировании PNG без windowscodecs.dll.
add_library(libdeflate STATIC
    third_party/libdeflate/lib/utils.c
    third_party/libdeflate/lib/adler32.c
    third_party/libdeflate/lib/crc32.c
    third_party/libdeflate/lib/deflate_compress.c
    third_party/libdeflate/lib/zlib_compress.c
    third_party/libdeflate/lib/x86/cpu_features.c)
target_include_directories(libdeflate PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libdeflate)
target_compile_options(libdeflate PRIVATE /W0 /utf-8 /guard:cf $<$<CONFIG:Release>:/GL /Gw /Gy>)

# Общая объектная библиотека: исходники компилируются один раз для EXE и тестового хоста.
add_library(SparkshotCore OBJECT
    src/app.cpp src/app.hpp
    src/settings_store.cpp src/settings_store.hpp
    src/settings_view.cpp src/settings_view.hpp
    src/localization.cpp src/localization.hpp
    src/image.cpp src/image.hpp
    src/capture_gpu.cpp src/capture_gpu.hpp
    src/ui.cpp src/ui.hpp
    src/save.cpp src/save.hpp
    src/fill.cpp src/fill.hpp
    src/stroke.cpp src/stroke.hpp
    src/cursor.cpp src/cursor.hpp
    src/renderer.cpp src/renderer.hpp)
target_include_directories(SparkshotCore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/assets)
target_include_directories(SparkshotCore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libdeflate)
target_compile_definitions(SparkshotCore PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(SparkshotCore PRIVATE ${SPARKSHOT_COMPILE_OPTS})

add_executable(Sparkshot WIN32 src/main.cpp src/Sparkshot.rc $<TARGET_OBJECTS:SparkshotCore>)
target_include_directories(Sparkshot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/assets)
target_compile_definitions(Sparkshot PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(Sparkshot PRIVATE ${SPARKSHOT_COMPILE_OPTS})
target_link_libraries(Sparkshot PRIVATE ${SPARKSHOT_LIBS} libdeflate)
target_link_options(Sparkshot PRIVATE
    ${SPARKSHOT_LINK_OPTS}
    /DEPENDENTLOADFLAG:0x800
    /MANIFEST:EMBED
    /MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/Sparkshot.manifest)

# Проверки используют тот же редактор, но скрытое окно без перехвата ввода и отдельный процесс Python.
add_library(SparkshotTestHost SHARED EXCLUDE_FROM_ALL tests/test-host.cpp src/Sparkshot.rc $<TARGET_OBJECTS:SparkshotCore>)
target_include_directories(SparkshotTestHost PRIVATE src assets)
target_compile_definitions(SparkshotTestHost PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(SparkshotTestHost PRIVATE ${SPARKSHOT_COMPILE_OPTS})
target_link_libraries(SparkshotTestHost PRIVATE ${SPARKSHOT_LIBS} libdeflate)
target_link_options(SparkshotTestHost PRIVATE ${SPARKSHOT_LINK_OPTS})

add_executable(SparkshotLocalizationTest EXCLUDE_FROM_ALL tests/localization-test.cpp src/localization.cpp src/Sparkshot.rc)
target_include_directories(SparkshotLocalizationTest PRIVATE src assets)
target_compile_definitions(SparkshotLocalizationTest PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(SparkshotLocalizationTest PRIVATE ${SPARKSHOT_COMPILE_OPTS})
target_link_options(SparkshotLocalizationTest PRIVATE ${SPARKSHOT_LINK_OPTS})

add_executable(SparkshotCaptureGpuTest EXCLUDE_FROM_ALL
    tests/capture-gpu-test.cpp
    src/capture_gpu.cpp
    src/image.cpp
    src/localization.cpp
    src/renderer.cpp
    src/Sparkshot.rc)
target_include_directories(SparkshotCaptureGpuTest PRIVATE src assets third_party/libdeflate)
target_compile_definitions(SparkshotCaptureGpuTest PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(SparkshotCaptureGpuTest PRIVATE ${SPARKSHOT_COMPILE_OPTS})
target_link_libraries(SparkshotCaptureGpuTest PRIVATE ${SPARKSHOT_LIBS} libdeflate)
target_link_options(SparkshotCaptureGpuTest PRIVATE ${SPARKSHOT_LINK_OPTS})
