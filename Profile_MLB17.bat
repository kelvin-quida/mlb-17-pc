@echo off
setlocal EnableExtensions

set "ROOT_DIR=%~dp0"
set "EXE_PATH=%ROOT_DIR%build\windows-diag\mlb17-run.exe"
set "GAME_DIR=D:\mlb17\CUSA06387"
set "USER_DIR=%ROOT_DIR%mlb17_userdata"
set "PROF_DIR=%USER_DIR%\profile_session"
set "LOG_FILE=%PROF_DIR%\run.log"
set "WPRP_PATH=%ROOT_DIR%tools\pmc_cpu_profile.wprp"
set "PMC_ETL=%PROF_DIR%\cpu_pmc.etl"
set "PMC_CSV=%PROF_DIR%\cpu_pmc_events.csv"
set "BB_FRAME_STATS=1"
set "PMC_ACTIVE=0"

if not exist "%EXE_PATH%" (
    echo [ERRO] Executavel nao encontrado: "%EXE_PATH%"
    echo Compile antes com: .\scripts\build_bbgpu.ps1 -BuildType RelWithDebInfo
    echo                      cmake --build --preset windows-diag
    pause
    exit /b 1
)

if not exist "%PROF_DIR%" mkdir "%PROF_DIR%"

echo ============================================================
echo   MLB The Show 17 - FULL MULTI-LAYER PROFILING SESSION
echo   - Renderer   : bbgpu (Vulkan 1.3 + RelWithDebInfo DWARF)
echo   - Modo       : --profile full --cpu-sample-hz 500
echo   - GPU/Shader : BB_GPU_PROFILE=1 BB_SHADER_PROFILE=1
echo   - Draw/VRAM  : BB_DRAW_PHASES=1 BB_VRAM_LOG=1 BB_FAULT_TIMES=1
echo   - Extras     : CycleTime + PDH GPU + Pipeline HW + CritPath + Locks + Heap
echo   - Saida      : %PROF_DIR%
echo   - Log        : %LOG_FILE%
echo ============================================================

net session >nul 2>&1
if %errorlevel%==0 (
    if exist "%WPRP_PATH%" (
        echo [PMC] Administrador detectado - iniciando WPR PMU counters...
        wpr -start "%WPRP_PATH%!MLB17_PMC" -filemode >nul 2>&1
        if %errorlevel%==0 (
            set "PMC_ACTIVE=1"
            echo [PMC] Ativo: TotalCycles, InstructionRetired, Branch, BranchMiss, DcacheMiss, CacheMiss
        ) else (
            echo [PMC] Aviso: wpr -start falhou; seguindo sem PMU ETW.
        )
    )
) else (
    echo [PMC] Dica: para CPU PMU counters ^(IPC/Branch/L1D/LLC^), clique direito - Executar como Administrador.
)
echo.

echo Feche a janela do jogo ao terminar a partida para gerar
echo automaticamente profile_analysis.md e profile_analysis.json!
echo.

cd /d "%ROOT_DIR%build\windows-diag"
powershell -NoProfile -Command "$ErrorActionPreference='Continue'; & $env:EXE_PATH $env:GAME_DIR --user-dir $env:USER_DIR --diag-dir $env:PROF_DIR --stage eboot --renderer bbgpu --window --unlock-fps --profile full --cpu-sample-hz 500 --diag-interval-ms 10000 --timeout-ms 0 %* 2>&1 | ForEach-Object { $_.ToString() } | Tee-Object -FilePath $env:LOG_FILE; exit $LASTEXITCODE"

if "%PMC_ACTIVE%"=="1" (
    echo.
    echo [PMC] Finalizando sessao WPR e convertendo para CSV...
    wpr -stop "%PMC_ETL%" "MLB17 PMC Session"
    if exist "%PMC_ETL%" (
        tracerpt "%PMC_ETL%" -o "%PMC_CSV%" -of CSV -y >nul 2>&1
        if exist "%PMC_CSV%" (
            echo [PMC] CSV salvo em: "%PMC_CSV%"
        ) else (
            echo [PMC] Aviso: tracerpt nao gerou CSV.
        )
    )
)

echo.
echo [ANALISANDO] Rodando tools\analyze_profile.py...
cd /d "%ROOT_DIR%"
python "%ROOT_DIR%tools\analyze_profile.py" "%PROF_DIR%" --game-dir "%GAME_DIR%"

echo.
echo Relatorio salvo em: "%PROF_DIR%\profile_analysis.md"
pause
