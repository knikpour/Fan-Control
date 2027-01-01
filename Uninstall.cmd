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
echo           Uninstalling Aorus Fan Control
echo ========================================================
echo.

set "SCRIPT_DIR=%~dp0"
set "INSTALL_DIR=%ProgramFiles%\Fan-Control"
set "MOF_DLL=%SystemRoot%\SysWOW64\acpimof.dll"
set "WMIACPI_KEY=HKLM\SYSTEM\CurrentControlSet\Services\WmiAcpi"
set "STATE_KEY=HKLM\SOFTWARE\Fan-Control"
set "BACKUP_DIR=%ProgramFiles%\Fan-Control-Backup"
set "TASK_NAME=FanControl"
set "PROBLEMS="
set "FANS_LOCKED="
set "KEEP_STATE="

:: 1. Remove the auto-start task first so nothing restarts the program
echo [1/5] Removing scheduled task '%TASK_NAME%'...
schtasks /query /tn "%TASK_NAME%" >nul 2>&1
if errorlevel 1 goto :TaskDone
schtasks /delete /tn "%TASK_NAME%" /f >nul 2>&1
if errorlevel 1 (
    echo       WARNING: could not remove the scheduled task.
    set "PROBLEMS=1"
)
:TaskDone

:: 2. Stop the program cleanly so it hands the fans back to the BIOS
echo [2/5] Stopping Fan-Control...
call :IsRunning
if not errorlevel 1 call :StopRunning

:: 3. Put the WmiAcpi MofImagePath back the way it was before the first install
echo [3/5] Restoring the WmiAcpi MofImagePath registry value...
set "PREV_MOF="
set "PREV_TYPE=REG_SZ"
for /f "tokens=2,*" %%A in ('reg query "%STATE_KEY%" /v PrevMofImagePath 2^>nul ^| find /i "PrevMofImagePath"') do set "PREV_MOF=%%B"
for /f "tokens=2,*" %%A in ('reg query "%STATE_KEY%" /v PrevMofImageType 2^>nul ^| find /i "PrevMofImageType"') do set "PREV_TYPE=%%B"
if defined PREV_MOF goto :RestoreMof
reg query "%WMIACPI_KEY%" /v MofImagePath >nul 2>&1
if errorlevel 1 goto :MofDone
reg delete "%WMIACPI_KEY%" /v MofImagePath /f >nul 2>&1
if errorlevel 1 (
    echo       WARNING: could not remove the MofImagePath value.
    set "PROBLEMS=1"
)
goto :MofDone
:RestoreMof
echo       Restoring the previous value.
reg add "%WMIACPI_KEY%" /v MofImagePath /t %PREV_TYPE% /d "%PREV_MOF%" /f >nul 2>&1
if errorlevel 1 (
    echo       WARNING: could not restore the previous MofImagePath value.
    set "PROBLEMS=1"
    set "KEEP_STATE=1"
)
:MofDone

:: 4. acpimof.dll: restore the copy that was there before, or remove ours.
::    The saved copy is in its own folder under Program Files; older installs kept it in the install folder.
echo [4/5] Restoring acpimof.dll in "%SystemRoot%\SysWOW64"...
set "PREV_DLL="
if exist "%INSTALL_DIR%\acpimof.dll.previous" set "PREV_DLL=%INSTALL_DIR%\acpimof.dll.previous"
if exist "%BACKUP_DIR%\acpimof.dll.previous" set "PREV_DLL=%BACKUP_DIR%\acpimof.dll.previous"
if defined PREV_DLL goto :RestoreDll
if not exist "%MOF_DLL%" goto :DllDone
del /f /q "%MOF_DLL%" >nul 2>&1
if exist "%MOF_DLL%" (
    echo       WARNING: could not delete acpimof.dll; it is in use. Delete it after a restart.
    set "PROBLEMS=1"
)
goto :DllDone
:RestoreDll
echo       Restoring the previous acpimof.dll.
copy /y "%PREV_DLL%" "%MOF_DLL%" >nul 2>&1
if errorlevel 1 (
    echo       WARNING: could not restore the previous acpimof.dll.
    set "PROBLEMS=1"
    set "KEEP_STATE=1"
)
:DllDone

echo [5/5] Removing installation directory...
echo.
echo ========================================================
if defined PROBLEMS (
    echo        Uninstallation finished with warnings - see above
) else (
    echo            Uninstallation complete!
)
echo ========================================================
echo.
if defined FANS_LOCKED (
    echo IMPORTANT: Fan-Control could not hand the fans back to the BIOS, so they are
    echo            still locked at their last speed. RESTART THE COMPUTER NOW to
    echo            return them to automatic control.
    echo.
)
if defined KEEP_STATE (
    echo NOTE: the previous settings could not be put back. They have been kept so you
    echo       can run Uninstall again after a restart:
    echo         registry key  %STATE_KEY%
    echo         saved DLL     "%BACKUP_DIR%"
    echo.
)
set "LIMIT_LEFT="
findstr /r /i /c:"^ *limit" /c:"^ *shutdown_limit" "%INSTALL_DIR%\fan_config_split.txt" >nul 2>&1 && set "LIMIT_LEFT=1"
findstr /r /i /c:"^ *enabled *[=:] *no" /c:"^ *enabled *[=:] *off" "%INSTALL_DIR%\fan_config_split.txt" >nul 2>&1 && set "LIMIT_LEFT="
if defined LIMIT_LEFT (
    echo NOTE: the laptop keeps its last battery charge limit after uninstalling. To charge
    echo       normally again, close this window now, set "enabled = no" under [BATTERY] in
    echo         "%INSTALL_DIR%\fan_config_split.txt"
    echo       then run Fan-Control.exe from that folder once, and run Uninstall again.
    echo.
)
echo Note: a restart is recommended so Windows unloads the WMI classes.
echo.
echo Press any key to remove "%INSTALL_DIR%" and finish.
pause >nul

:: Must stay the last command and on ONE line: when this script runs from the install folder it deletes itself here.
:: The saved "previous" state is only discarded once the folder is really gone and everything was put back,
:: so an interrupted or partly failed uninstall can simply be run again.
cd /d "%SystemRoot%" & (if exist "%INSTALL_DIR%" rmdir /s /q "%INSTALL_DIR%") & (if exist "%INSTALL_DIR%" (echo WARNING: could not remove "%INSTALL_DIR%". Delete it manually, then run Uninstall again. & pause) else (if not defined KEEP_STATE (reg delete "%STATE_KEY%" /f >nul 2>&1 & if exist "%BACKUP_DIR%" rmdir /s /q "%BACKUP_DIR%"))) & exit /b 0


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
set "STOP_EXE="
if exist "%INSTALL_DIR%\Fan-Control.exe" set "STOP_EXE=%INSTALL_DIR%\Fan-Control.exe"
if not defined STOP_EXE if exist "%SCRIPT_DIR%Fan-Control.exe" set "STOP_EXE=%SCRIPT_DIR%Fan-Control.exe"
if not defined STOP_EXE if exist "%SCRIPT_DIR%x64\Release\Fan-Control.exe" set "STOP_EXE=%SCRIPT_DIR%x64\Release\Fan-Control.exe"
if not defined STOP_EXE goto :StopByForce
start "" /wait "%STOP_EXE%" /stop
:: Exit code 2 = it stopped but could not hand the fans back to the BIOS
if errorlevel 2 set "FANS_LOCKED=1"
:StopByForce
call :IsRunning
if errorlevel 1 exit /b 0
echo       It did not exit when asked; ending the process.
taskkill /f /im Fan-Control.exe >nul 2>&1
timeout /t 2 /nobreak >nul
set "FANS_LOCKED=1"
exit /b 0
