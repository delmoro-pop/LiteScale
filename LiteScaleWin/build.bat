@echo off
setlocal
echo ================================================================
echo   Compilando LiteScaleWin.exe (Release x64 - Estilo Magpie)
echo ================================================================

where cmake >nul 2>nul
if %ERRORLEVEL% neq 0 (
    echo [ERRO] CMake nao encontrado. Instale o Visual Studio 2022 Build Tools com C++ e CMake.
    pause
    exit /b 1
)

if not exist build mkdir build
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
if %ERRORLEVEL% neq 0 (
    echo [ERRO] Falha ao configurar CMake.
    pause
    exit /b 1
)

cmake --build build --config Release
if %ERRORLEVEL% neq 0 (
    echo [ERRO] Falha ao compilar LiteScaleWin.exe.
    pause
    exit /b 1
)

echo.
echo [OK] Executavel gerado em: build\Release\LiteScaleWin.exe
echo      Mantenha a pasta shaders\ e o config.ini junto do .exe!
pause
