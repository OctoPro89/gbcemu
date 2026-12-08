@echo off
setlocal

cd /d "%~dp0"

echo ========================================
echo       GBC Emulator - WASM Build
echo ========================================
echo.

REM Check for Emscripten
where emcc >nul 2>&1
if errorlevel 1 (
    echo ERROR: emcc not found.
    echo Please run this from the Emscripten Command Prompt.
    pause
    exit /b 1
)

REM Create output directory
if not exist "build" mkdir "build"

REM Copy browser frontend files
copy /Y "web\frontend.js" "build\frontend.js" >nul
if errorlevel 1 goto :error

copy /Y "web\audio-worklet.js" "build\audio-worklet.js" >nul
if errorlevel 1 goto :error

echo Compiling emulator...
echo.

emcc ^
    src\gbc.c ^
    src\main_wasm.c ^
    -O2 ^
    -std=c99 ^
    --no-entry ^
    --shell-file web\shell.html ^
    -o build\gbc.html ^
    -s WASM=1 ^
    -s ENVIRONMENT=web ^
    -s ALLOW_MEMORY_GROWTH=1 ^
    -s INITIAL_MEMORY=33554432 ^
    -s NO_EXIT_RUNTIME=1 ^
    -s FORCE_FILESYSTEM=1 ^
    -lidbfs.js ^
    -s EXPORTED_RUNTIME_METHODS="['FS','UTF8ToString','HEAPU8','HEAP16']" ^
    -s EXPORTED_FUNCTIONS="['_malloc','_free','_frontend_init','_frontend_load_rom','_frontend_unload','_frontend_run_frame','_frontend_set_keys','_frontend_set_paused','_frontend_is_paused','_frontend_is_loaded','_frontend_toggle_pause','_frontend_reset','_frontend_set_turbo','_frontend_flush_save','_frontend_audio_available','_frontend_audio_read','_frontend_audio_ptr','_frontend_screen_ptr','_frontend_title_ptr','_frontend_save_path_ptr','_frontend_save_size','_frontend_save_data_ptr','_frontend_import_save']"

if errorlevel 1 goto :error

echo.
echo ========================================
echo BUILD SUCCESSFUL!
echo ========================================
echo.
echo Output: build\gbc.html
echo.
echo To run:
echo   cd build
echo   python -m http.server 8000
echo.
echo Then open:
echo   http://localhost:8000/gbc.html
echo.

pause
exit /b 0

:error
echo.
echo ========================================
echo BUILD FAILED!
echo ========================================
echo Check the compiler errors above.
echo.
pause
exit /b 1
