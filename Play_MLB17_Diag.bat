@echo off
setlocal EnableExtensions

set "ROOT_DIR=%~dp0"
set "EXE_PATH=%ROOT_DIR%build\windows-diag\mlb17-run.exe"
set "GAME_DIR=D:\mlb17\CUSA06387"
set "USER_DIR=%ROOT_DIR%mlb17_userdata"
set "DIAG_DIR=%USER_DIR%\diag_match"
set "PROF_MODE=%~1"
if "%PROF_MODE%"=="" set "PROF_MODE=full"

if not exist "%EXE_PATH%" (
    echo [ERRO] Executavel nao encontrado: "%EXE_PATH%"
    echo Compile antes com: cmake --build --preset windows-diag
    pause
    exit /b 1
)

if not exist "%DIAG_DIR%" mkdir "%DIAG_DIR%"

echo ============================================================
echo   MLB The Show 17 - Compatibility Profiling ^& Diagnostics
echo   Modo       : %PROF_MODE%
echo   Executavel : %EXE_PATH%
echo   Jogo       : %GAME_DIR%
echo   Diag dir   : %DIAG_DIR%
echo   Saidas     : diag_report.txt, diag_report.json,
echo                diag_trace.json, diag_anomalies.log
echo   Dica       : Pressione F12 no RenderDoc para capturar frame
echo                Use "%~nx0 light" ou "%~nx0 off" para trocar modo
echo ============================================================
echo.

cd /d "%ROOT_DIR%build\windows-diag"
"%EXE_PATH%" "%GAME_DIR%" --user-dir "%USER_DIR%" --diag-dir "%DIAG_DIR%" --stage eboot --window --profile %PROF_MODE% --vk-validation --diag-interval-ms 5000 --timeout-ms 0 %2 %3 %4 %5 %6

echo.
echo Diagnosticos salvos em: "%DIAG_DIR%"
pause
