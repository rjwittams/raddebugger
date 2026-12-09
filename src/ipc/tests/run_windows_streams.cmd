@echo off
setlocal EnableExtensions
pushd "%~dp0..\..\.."
if errorlevel 1 exit /b 1
if not exist build mkdir build
cl /nologo /Z7 /Od /Zc:preprocessor /I src %SOCKET_TEST_CFLAGS% src\ipc\tests\streams.c /Fo:build\ipc_streams.obj /Fe:build\ipc_streams.exe /link /INCREMENTAL:NO
if errorlevel 1 exit /b 1
py -3 -c "import subprocess,sys; subprocess.run(['build/ipc_streams.exe']+sys.argv[1:],check=True,timeout=30)" %*
set "task_result=%ERRORLEVEL%"
popd
exit /b %task_result%
