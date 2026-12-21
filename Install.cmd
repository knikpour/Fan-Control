@echo off
setlocal EnableExtensions

:: Administrator check (fltmc needs elevation and does not depend on any service)
fltmc >nul 2>&1
if errorlevel 1 (
    echo Administrator permissions required. Right-click and select "Run as administrator".
    pause
    exit /b 1
)

echo ========================================================
echo            Installing Aorus Fan Control
echo ========================================================
echo.

set "SOURCE_DIR=%~dp0"
set "INSTALL_DIR=%ProgramFiles%\Fan-Control"
set "MOF_DLL=%SystemRoot%\SysWOW64\acpimof.dll"
set "WMIACPI_KEY=HKLM\SYSTEM\CurrentControlSet\Services\WmiAcpi"
set "STATE_KEY=HKLM\SOFTWARE\Fan-Control"
set "BACKUP_DIR=%ProgramFiles%\Fan-Control-Backup"
set "FANS_LOCKED="
set "TASK_NAME=FanControl"
set "CONFIG_NAME=fan_config_split.txt"

:: Locate Fan-Control.exe: a fresh build output first, then a copy next to this script
set "EXE_SRC="
if exist "%SOURCE_DIR%x64\Release\Fan-Control.exe" set "EXE_SRC=%SOURCE_DIR%x64\Release\Fan-Control.exe"
if not defined EXE_SRC if exist "%SOURCE_DIR%Fan-Control.exe" set "EXE_SRC=%SOURCE_DIR%Fan-Control.exe"
if not defined EXE_SRC (
    echo Error: Fan-Control.exe was not found. Build the Release x64 configuration first.
    pause
    exit /b 1
)

if not exist "%SOURCE_DIR%acpimof.dll" (
    echo Error: "acpimof.dll" was not found in "%SOURCE_DIR%".
    pause
    exit /b 1
)

:: In a source tree, refuse to install an executable older than the source code
if not exist "%SOURCE_DIR%main.cpp" goto :FreshnessDone
set "FC_EXE_SRC=%EXE_SRC%"
set "FC_SRC_DIR=%SOURCE_DIR%"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$exe = (Get-Item -LiteralPath $env:FC_EXE_SRC).LastWriteTimeUtc; foreach ($n in 'main.cpp','fan_logic.h') { $f = Join-Path $env:FC_SRC_DIR $n; if ((Test-Path -LiteralPath $f) -and ((Get-Item -LiteralPath $f).LastWriteTimeUtc -gt $exe)) { exit 1 } }; exit 0"
if not errorlevel 1 goto :FreshnessDone
echo Error: "%EXE_SRC%"
echo        is older than the source code.
echo        Rebuild the Release x64 configuration in Visual Studio, then run Install again.
pause
exit /b 1
:FreshnessDone

:: Was an earlier version already installed? (decides whether there is a "before" state to remember)
set "WAS_INSTALLED="
if exist "%INSTALL_DIR%\Fan-Control.exe" set "WAS_INSTALLED=1"

:: 1. Stop a running instance cleanly so it hands the fans back to the BIOS
echo [1/6] Stopping any running Fan-Control process...
call :IsRunning
if not errorlevel 1 call :StopRunning

:: 2. Create installation directory
echo [2/6] Creating installation directory at "%INSTALL_DIR%"...
if not exist "%INSTALL_DIR%" mkdir "%INSTALL_DIR%"
if not exist "%INSTALL_DIR%" (
    echo Failed to create "%INSTALL_DIR%".
    pause
    exit /b 1
)

:: 3. Copy program files
echo [3/6] Copying program files...
copy /y "%EXE_SRC%" "%INSTALL_DIR%\Fan-Control.exe" >nul
if errorlevel 1 (
    echo Failed to copy Fan-Control.exe. Is it still running?
    pause
    exit /b 1
)
if exist "%SOURCE_DIR%Uninstall.cmd" copy /y "%SOURCE_DIR%Uninstall.cmd" "%INSTALL_DIR%\Uninstall.cmd" >nul

:: Never overwrite a fan curve the user has already tuned
if exist "%INSTALL_DIR%\%CONFIG_NAME%" (
    echo       Keeping your existing %CONFIG_NAME%.
) else if exist "%SOURCE_DIR%%CONFIG_NAME%" (
    copy /y "%SOURCE_DIR%%CONFIG_NAME%" "%INSTALL_DIR%\%CONFIG_NAME%" >nul
) else (
    echo       No %CONFIG_NAME% supplied; the program creates a default one on first start.
)

:: Let standard users edit the curve without an admin prompt (S-1-5-32-545 = Users, any language)
if exist "%INSTALL_DIR%\%CONFIG_NAME%" icacls "%INSTALL_DIR%\%CONFIG_NAME%" /grant *S-1-5-32-545:M >nul 2>&1

:: 4. Install acpimof.dll, remembering what was there before the first install
echo [4/6] Installing acpimof.dll into "%SystemRoot%\SysWOW64"...
reg query "%STATE_KEY%" /v Installed >nul 2>&1
if errorlevel 1 call :RecordPreviousState

if not exist "%MOF_DLL%" goto :CopyDll
fc /b "%SOURCE_DIR%acpimof.dll" "%MOF_DLL%" >nul 2>&1
if not errorlevel 1 goto :DllDone
:CopyDll
copy /y "%SOURCE_DIR%acpimof.dll" "%MOF_DLL%" >nul
if errorlevel 1 (
    echo Failed to copy acpimof.dll to "%SystemRoot%\SysWOW64".
    pause
    exit /b 1
)
:DllDone

:: 5. Register WmiAcpi MOF image path
echo [5/6] Registering WmiAcpi MofImagePath in the Registry...
reg add "%WMIACPI_KEY%" /v MofImagePath /t REG_SZ /d "%MOF_DLL%" /f >nul
if errorlevel 1 (
    echo Failed to write to the Registry.
    pause
    exit /b 1
)

:: 6. Auto-start task: at logon, elevated, allowed on battery, no time limit.
::    (A task made with "schtasks /create" only starts on AC power, is stopped
::    when the laptop goes onto battery, and is stopped after 72 hours.)
echo [6/6] Creating Task Scheduler auto-start task '%TASK_NAME%'...
set "FC_EXE=%INSTALL_DIR%\Fan-Control.exe"
set "FC_TASK=%TASK_NAME%"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference = 'Stop'; $a = New-ScheduledTaskAction -Execute ('{0}{1}{0}' -f [char]34, $env:FC_EXE); $t = New-ScheduledTaskTrigger -AtLogOn; $t.Delay = 'PT5S'; $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -DontStopOnIdleEnd -MultipleInstances IgnoreNew -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1); $s.ExecutionTimeLimit = 'PT0S'; $p = New-ScheduledTaskPrincipal -UserId ([Security.Principal.WindowsIdentity]::GetCurrent().Name) -LogonType Interactive -RunLevel Highest; Register-ScheduledTask -TaskName $env:FC_TASK -Action $a -Trigger $t -Settings $s -Principal $p -Force | Out-Null"
if not errorlevel 1 goto :TaskDone

echo       PowerShell task registration failed; falling back to schtasks.
schtasks /create /tn "%TASK_NAME%" /tr "\"%INSTALL_DIR%\Fan-Control.exe\"" /sc onlogon /rl highest /f /delay 0000:05 >nul
if errorlevel 1 (
    echo Failed to create scheduled task.
    pause
    exit /b 1
)
echo.
echo       WARNING: this fallback task only runs on AC power and stops after 3 days.
echo       Open Task Scheduler, find '%TASK_NAME%', and on the Conditions and Settings
echo       tabs untick the two power options and "Stop the task if it runs longer than".
:TaskDone

echo.
echo ========================================================
echo            Installation Succeeded!
echo ========================================================
echo.
echo Program installed to: "%INSTALL_DIR%"
echo Fan curve:            "%INSTALL_DIR%\%CONFIG_NAME%"
echo                       After editing it, run: Fan-Control.exe /restart
echo Start-up log:         "%INSTALL_DIR%\Fan-Control.log"
echo Live status:          Fan-Control.exe /status
echo Auto-start task:      '%TASK_NAME%' (runs at logon, elevated)
echo.

:: Can it run right now? Only if Windows has already loaded the Gigabyte WMI classes.
powershell -NoProfile -ExecutionPolicy Bypass -Command "if (Get-CimClass -Namespace root/WMI -ClassName GB_WMIACPI_Set -ErrorAction SilentlyContinue) { exit 0 } else { exit 1 }" >nul 2>&1
if errorlevel 1 goto :NeedReboot

echo Starting Fan-Control now...
schtasks /run /tn "%TASK_NAME%" >nul 2>&1
timeout /t 4 /nobreak >nul
call :IsRunning
if errorlevel 1 (
    echo.
    echo WARNING: Fan-Control did not stay running. The reason is in
    echo          "%INSTALL_DIR%\Fan-Control.log"
) else (
    echo Fan-Control is running.
)
echo.
pause
exit /b 0

:NeedReboot
echo Windows has not loaded the fan-control WMI classes yet, so Fan-Control cannot
echo run until the computer has been restarted. It starts by itself at the next logon.
echo.
if defined FANS_LOCKED (
    echo IMPORTANT: the previous Fan-Control could not hand the fans back to the BIOS,
    echo            so they are locked at their last speed until you restart.
    echo.
)
choice /c YN /m "Do you want to reboot your computer now"
if errorlevel 2 (
    echo.
    echo Not rebooting. Fan-Control will start after your next restart.
    pause
    exit /b 0
)
echo Rebooting in 5 seconds...
shutdown /r /t 5
exit /b 0


:: ---------------------------------------------------------------------------
:: Subroutines
:: ---------------------------------------------------------------------------

:: errorlevel 0 if Fan-Control.exe is running, 1 if not
:IsRunning
tasklist /fi "imagename eq Fan-Control.exe" 2>nul | find /i "Fan-Control.exe" >nul
exit /b %errorlevel%

:: Ask the running instance to exit (it returns the fans to automatic control
:: first). Only if that does not work is the process killed.
:StopRunning
start "" /wait "%EXE_SRC%" /stop
:: Exit code 2 = it stopped but could not hand the fans back to the BIOS
if errorlevel 2 set "FANS_LOCKED=1"
call :IsRunning
if errorlevel 1 exit /b 0
echo       It did not exit when asked; ending the process.
taskkill /f /im Fan-Control.exe >nul 2>&1
timeout /t 2 /nobreak >nul
set "FANS_LOCKED=1"
exit /b 0

:: Runs once, on the first install: saves the MofImagePath value and the
:: acpimof.dll that were present before, so Uninstall.cmd can put them back.
:: The DLL copy is kept outside the install folder, in a separate folder under
:: Program Files (writable by administrators only), so that it survives a
:: partly failed uninstall. If an earlier Fan-Control is already
:: installed, what is there now is our own and there is nothing to save.
:RecordPreviousState
if defined WAS_INSTALLED goto :RecordDone
if exist "%BACKUP_DIR%\acpimof.dll.previous" del /f /q "%BACKUP_DIR%\acpimof.dll.previous" >nul 2>&1
for /f "tokens=2,*" %%A in ('reg query "%WMIACPI_KEY%" /v MofImagePath 2^>nul ^| find /i "MofImagePath"') do (
    reg add "%STATE_KEY%" /v PrevMofImageType /t REG_SZ /d "%%A" /f >nul
    reg add "%STATE_KEY%" /v PrevMofImagePath /t REG_SZ /d "%%B" /f >nul
)
if not exist "%MOF_DLL%" goto :RecordDone
if not exist "%BACKUP_DIR%" mkdir "%BACKUP_DIR%"
copy /y "%MOF_DLL%" "%BACKUP_DIR%\acpimof.dll.previous" >nul
:RecordDone
reg add "%STATE_KEY%" /v Installed /t REG_DWORD /d 1 /f >nul
exit /b 0
