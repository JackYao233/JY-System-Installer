@echo off
rem VM ONLY. Enables the JY write interlock for this launch and starts the installer GUI.
rem Use inside the disposable VMware test machine. Never run this on a physical computer.
net session >nul 2>&1
if errorlevel 1 (
    echo Right-click start-gui.cmd and choose "Run as administrator".
    pause
    exit /b 1
)
set JY_INSTALL_ALLOW_WRITE=1
rem 32-bit Windows needs the 32-bit program. PROCESSOR_ARCHITEW6432 is only set on 64-bit Windows.
set "JYDIR=%~dp0"
if /i "%PROCESSOR_ARCHITECTURE%"=="x86" if not defined PROCESSOR_ARCHITEW6432 set "JYDIR=%~dp0x86\"
start "" "%JYDIR%jy_install_gui.exe"
