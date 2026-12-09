cmake_minimum_required(VERSION 3.16)
project(SmsRecomp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(SmsRecomp
    src/main_sms.c
    src/rom_parser.c
    src/z80_decoder.c
    src/function_finder.c
    src/game_config.c
    src/code_generator.c
    src/toml.c
)

if(MSVC)
    target_compile_definitions(SmsRecomp PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(SmsRecomp PRIVATE /W3)
else()
    target_compile_options(SmsRecomp PRIVATE -Wall -Wextra)
    # Reproducible, path-free binary: __FILE__ strings (tomlc99's error locations) without the builder's
    # checkout / build folders (a later map wins), and no PE link time stamp.
    target_compile_options(SmsRecomp PRIVATE
        "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}/=recompiler/"
        "-ffile-prefix-map=${CMAKE_CURRENT_BINARY_DIR}/=build/")
endif()
if(MINGW)
    target_link_options(SmsRecomp PRIVATE "-Wl,--no-insert-timestamp")
endif()
