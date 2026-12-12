@echo off
rem Build tSIP MQTT plugin (MQTT.dll) with MinGW g++ (32-bit, same as tSIP)
rem
rem Usage: build.bat [release|debug|clean]
rem   default: release -> bin\Release\MQTT.dll
rem
rem MinGW location can be overridden with MINGW_BIN environment variable,
rem default: Code::Blocks 25.03 bundled MinGW (GCC 14.2, 32-bit).
rem
rem tSIP application directory can be overridden with TSIP_DIR, default: ..\tSIP\tSIP
rem (relative to this script). The DLL is copied to Debug_Build\phone and
rem Release_Build\phone there, if those directories exist.

setlocal EnableDelayedExpansion

if "%MINGW_BIN%"=="" set MINGW_BIN=G:\zrzut\codeblocks-25.03mingw-32bit-nosetup\MinGW\bin
if "%TSIP_DIR%"=="" set TSIP_DIR=%~dp0..\tSIP\tSIP

cd /d "%~dp0"

set CONFIG=%1
if "%CONFIG%"=="" set CONFIG=release

if /i "%CONFIG%"=="clean" (
	rmdir /s /q bin obj 2>nul
	echo cleaned
	exit /b 0
)
if /i "%CONFIG%"=="release" (
	set OUTDIR=bin\Release
	set OBJDIR=obj\Release
	set OPT=-Os
	set STRIP=-s
) else if /i "%CONFIG%"=="debug" (
	set OUTDIR=bin\Debug
	set OBJDIR=obj\Debug
	set OPT=-g
	set STRIP=
) else (
	echo ERROR: unknown configuration "%CONFIG%", use release, debug or clean
	exit /b 1
)

if not exist "%MINGW_BIN%\g++.exe" (
	echo ERROR: g++.exe not found in "%MINGW_BIN%"
	echo Set MINGW_BIN to MinGW bin directory.
	exit /b 1
)
set PATH=%MINGW_BIN%;%PATH%

set JSON=..\tSIP\jsoncpp
set FLAGS=-std=c++17 -Wall -Wextra -I%JSON%\include -I..\tSIP\tSIP\phone -DWIN32_LEAN_AND_MEAN -D_WIN32_WINNT=0x0601 %OPT%

if not exist "%OUTDIR%" mkdir "%OUTDIR%"
if not exist "%OBJDIR%" mkdir "%OBJDIR%"

echo Building %CONFIG% ...
set OBJS=
for %%F in (main Config Mqtt SettingsDialog Tls) do (
	g++ %FLAGS% -c %%F.cpp -o %OBJDIR%\%%F.o
	if errorlevel 1 goto fail
	set OBJS=!OBJS! %OBJDIR%\%%F.o
)
for %%F in (json_reader json_value json_writer) do (
	g++ %FLAGS% -Wno-unused-parameter -c %JSON%\src\lib_json\%%F.cpp -o %OBJDIR%\%%F.o
	if errorlevel 1 goto fail
	set OBJS=!OBJS! %OBJDIR%\%%F.o
)

g++ -shared -static -Wl,--add-stdcall-alias %STRIP% -o %OUTDIR%\MQTT.dll %OBJS% -lws2_32 -luser32 -lshell32 -lcomctl32 -lsecur32 -lcrypt32 -lcomdlg32
if errorlevel 1 goto fail

echo.
echo Exports (tSipPluginInit expected without decoration):
objdump -p %OUTDIR%\MQTT.dll | findstr /c:"tSipPluginInit"
if errorlevel 1 (
	echo ERROR: tSipPluginInit export not found
	exit /b 1
)

echo.
echo Imported DLLs (no MinGW runtime DLLs expected):
objdump -p %OUTDIR%\MQTT.dll | findstr /c:"DLL Name"
objdump -p %OUTDIR%\MQTT.dll | findstr /i /c:"libstdc++" /c:"libgcc_s" /c:"libwinpthread" >nul
if not errorlevel 1 (
	echo ERROR: depends on MinGW runtime DLL - check static linking
	exit /b 1
)

for %%B in (Debug_Build Release_Build) do (
	if exist "%TSIP_DIR%\%%B" (
		if not exist "%TSIP_DIR%\%%B\phone" mkdir "%TSIP_DIR%\%%B\phone"
		copy /y "%OUTDIR%\MQTT.dll" "%TSIP_DIR%\%%B\phone\" >nul
		if errorlevel 1 (
			echo ERROR: failed to copy to %TSIP_DIR%\%%B\phone - is tSIP running with plugin loaded?
		) else (
			echo Updated %TSIP_DIR%\%%B\phone\MQTT.dll
		)
	)
)

echo.
echo OK: %OUTDIR%\MQTT.dll
echo Create MQTT.cfg in the tSIP profile directory (see MQTT.cfg.example), set brokerHost, enable the plugin.
exit /b 0

:fail
echo ERROR: build failed
exit /b 1
