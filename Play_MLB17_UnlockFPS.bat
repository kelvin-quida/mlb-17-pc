@echo off
setlocal EnableExtensions

set "ROOT_DIR=%~dp0"
set "EXE_PATH=%ROOT_DIR%build\windows-prod\mlb17-run.exe"
set "GAME_DIR=D:\mlb17\CUSA06387"
set "USER_DIR=%ROOT_DIR%mlb17_userdata"
set "LOG_FILE=%USER_DIR%\last_unlock_fps.log"

if not exist "%EXE_PATH%" (
    echo [ERRO] Executavel nao encontrado: "%EXE_PATH%"
    echo Compile antes com: cmake --build --preset windows-prod
    pause
    exit /b 1
)

if not exist "%USER_DIR%" mkdir "%USER_DIR%"

echo ============================================================
echo   MLB The Show 17 - MODO UNLOCK FPS (SEM LIMITADOR)
echo   - Present mode : Immediate (sem VSync)
echo   - VBlank/Limit : 480 Hz / 0 (sem limite de FPS)
echo   - Contador FPS : canto superior direito (HUD) + console (5s)
echo   - Menu overlay : pressione Insert ou L3+R3
echo   - Log          : %LOG_FILE%
echo ============================================================
echo.

cd /d "%ROOT_DIR%build\windows-prod"
powershell -NoProfile -Command "$ErrorActionPreference='Continue'; & $env:EXE_PATH $env:GAME_DIR --user-dir $env:USER_DIR --stage eboot --window --unlock-fps --timeout-ms 0 %* 2>&1 | ForEach-Object { $_.ToString() } | Tee-Object -FilePath $env:LOG_FILE; exit $LASTEXITCODE"
set "EXIT_CODE=%ERRORLEVEL%"
echo.
echo [FIM] Processo encerrado com codigo: %EXIT_CODE%
echo Log salvo em: "%LOG_FILE%"
pause
