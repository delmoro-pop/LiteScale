cmake_minimum_required(VERSION 3.20)
project(LiteScaleWin LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# WIN32 remove a janela de console — roda limpo em 2o plano na bandeja (estilo Magpie)
add_executable(LiteScaleWin WIN32
    src/main.cpp
)

target_include_directories(LiteScaleWin PRIVATE src)

target_compile_definitions(LiteScaleWin PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

target_link_libraries(LiteScaleWin PRIVATE
    d3d11
    dxgi
    d3dcompiler
    dwmapi
    shell32
    winmm
    windowsapp
)

# Copia shaders/litescale.hlsl e config.ini ao lado do .exe automaticamente
add_custom_command(TARGET LiteScaleWin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_SOURCE_DIR}/shaders $<TARGET_FILE_DIR:LiteScaleWin>/shaders
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/config.ini $<TARGET_FILE_DIR:LiteScaleWin>/config.ini
)
