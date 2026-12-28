@echo off
setlocal EnableExtensions

set "ROOT_DIR=%~dp0"
set "EXE_PATH=%ROOT_DIR%build\windows-prod\mlb17-run.exe"
set "GAME_DIR=D:\mlb17\CUSA06387"
set "USER_DIR=%ROOT_DIR%mlb17_userdata"

if not exist "%EXE_PATH%" (
    echo [ERRO] Executavel nao encontrado: "%EXE_PATH%"
    echo Compile antes com: cmake --build --preset windows-prod
    pause
    exit /b 1
)

cd /d "%ROOT_DIR%build\windows-prod"
"%EXE_PATH%" "%GAME_DIR%" --user-dir "%USER_DIR%" --stage eboot --window --renderer native --timeout-ms 0 %*
pause
