@echo off
setlocal
cd /d "%~dp0"

set "PY="
where python >nul 2>&1 && set "PY=python"
if not defined PY where py >nul 2>&1 && set "PY=py"
if not defined PY goto nopython

set "PORTCHK=import socket,sys;s=socket.socket();s.settimeout(1);sys.exit(0 if s.connect_ex(('127.0.0.1',8080))==0 else 1)"
%PY% -c "%PORTCHK%"
if not errorlevel 1 goto already

set "STALE=import os,sys;e=r'firmware\.pio\build\sim\program.exe';t=os.path.getmtime(e) if os.path.exists(e) else -1;m=max([os.path.getmtime(os.path.join(d,f)) for p in ('firmware/lib','firmware/sim','firmware/src') for d,_,fs in os.walk(p) for f in fs]+[os.path.getmtime('firmware/platformio.ini')]);sys.exit(0 if t<m else 1)"
%PY% -c "%STALE%"
if errorlevel 1 goto run

echo Building simulator...
where pio >nul 2>&1
if errorlevel 1 goto buildpy
pio run -d firmware -e sim
goto builddone
:buildpy
%PY% -m platformio run -d firmware -e sim
:builddone
if errorlevel 1 goto buildfail

:run
set "OPENER=import socket,time,os;d=time.time()+60"
set "OPENER=%OPENER%;f=lambda:socket.create_connection(('127.0.0.1',8080),1).close()"
set "OPENER=%OPENER%;exec('while time.time()<d:\n try:\n  f();break\n except OSError:\n  time.sleep(0.5)')"
set "OPENER=%OPENER%;os.startfile('http://127.0.0.1:8080/');os.startfile('http://127.0.0.1:8080/sim')"
start /b "" %PY% -c "%OPENER%"
echo Simulator running. Closing this window stops it.
%PY% firmware\sim\sim_server.py --speed 1
echo.
echo ERROR: simulator server stopped or did not start.
pause
exit /b 1

:already
echo Simulator already running on port 8080. Opening tabs.
start "" http://127.0.0.1:8080/
start "" http://127.0.0.1:8080/sim
exit /b 0

:nopython
echo ERROR: python not found. Install Python and try again.
pause
exit /b 1

:buildfail
echo ERROR: simulator build failed. See messages above.
pause
exit /b 1
