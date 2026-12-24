cmake_minimum_required(VERSION 3.16)
project(skyhook-sqc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(skyhook-sqc
    src/main.cpp
    src/rson.cpp
    src/preprocessor.cpp
    src/lexer.cpp
    src/api.cpp
    src/compiler.cpp
)

if (MSVC)
    target_compile_options(skyhook-sqc PRIVATE /W4 /WX- /O2 /EHsc /permissive- /utf-8)
    target_compile_definitions(skyhook-sqc PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
    target_compile_options(skyhook-sqc PRIVATE -Wall -Wextra -O2)
endif()

set_target_properties(skyhook-sqc PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/bin"
)
