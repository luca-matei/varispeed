# Varispeed for Windows.
#
#   VarispeedASIO.dll   the ASIO driver your DAW uses (register with regsvr32)
#   Varispeed.exe       the tray app that controls it
#   vsasiohost.exe      a command-line test host that loads the driver like a DAW would
#   FakeAsioInterface.dll  a pretend audio interface for testing the ASIO output (not installed)
#   vs_core_test.exe    simulation test of the engine
#
# Build (Visual Studio 2022, x64):   cmake -S windows -B build/windows -A x64
#                                    cmake --build build/windows --config Release
# Cross-build from Linux/macOS:      windows/build_mingw.sh
cmake_minimum_required(VERSION 3.20)
project(Varispeed LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(LSR ${ROOT}/third_party/libsamplerate)

if(MSVC)
    # Static runtime: the DLL and app need nothing installed besides themselves.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/W3 /utf-8 /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE)
else()
    add_compile_options(-Wall -DUNICODE -D_UNICODE)
    add_link_options(-static -static-libgcc -static-libstdc++)
endif()

add_library(samplerate STATIC ${LSR}/samplerate.c ${LSR}/src_linear.c ${LSR}/src_sinc.c ${LSR}/src_zoh.c)
target_include_directories(samplerate PUBLIC ${LSR})
target_compile_definitions(samplerate PRIVATE HAVE_CONFIG_H)
if(MSVC)
    target_compile_options(samplerate PRIVATE /wd4244 /wd4267 /wd4305)
endif()

add_library(vscore STATIC core/VSCore.cpp core/VSRecorder.cpp)
target_link_libraries(vscore PUBLIC samplerate)

add_library(vsdevices STATIC common/VSDevices.cpp)
target_link_libraries(vsdevices PUBLIC ole32 advapi32)

add_library(VarispeedASIO SHARED
    driver/dllmain.cpp driver/VarispeedASIO.cpp driver/WasapiOutput.cpp driver/AsioOutput.cpp
    driver/VarispeedASIO.def driver/version.rc)
target_link_libraries(VarispeedASIO PRIVATE vscore vsdevices ole32 oleaut32 uuid avrt winmm shell32 advapi32)
set_target_properties(VarispeedASIO PROPERTIES PREFIX "")

add_executable(Varispeed WIN32 app/VarispeedApp.cpp app/app.rc)
target_link_libraries(Varispeed PRIVATE vscore vsdevices ole32 oleaut32 uuid shell32 comctl32 advapi32 gdi32 user32 shlwapi)
if(MINGW)
    target_link_options(Varispeed PRIVATE -municode)   # wWinMain
elseif(MSVC)
    target_link_options(Varispeed PRIVATE /MANIFEST:NO)   # app.rc embeds app.manifest
endif()

add_executable(vsasiohost tools/vsasiohost.cpp)
target_link_libraries(vsasiohost PRIVATE vsdevices ole32 advapi32)

# A pretend audio interface with an ASIO driver, for testing the ASIO output without hardware
# (vsasiohost --fake-interface). Not installed.
add_library(FakeAsioInterface SHARED tools/fakeasio.cpp tools/fakeasio.def)
target_link_libraries(FakeAsioInterface PRIVATE ole32 uuid winmm)
set_target_properties(FakeAsioInterface PROPERTIES PREFIX "")

add_executable(vs_core_test tests/core_test.cpp)
target_link_libraries(vs_core_test PRIVATE vscore)

enable_testing()
add_test(NAME core COMMAND vs_core_test)
