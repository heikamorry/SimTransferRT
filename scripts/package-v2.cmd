@echo off
setlocal
cd /d "%~dp0.."
rem V2 构建及测试通过后单独编译安装器使用的自定义操作，再将命令行选项转交打包程序。
call scripts\build-v2.cmd
if errorlevel 1 exit /b 1
call scripts\env.cmd
if errorlevel 1 exit /b 1
cmake --build build\windows-v2-release --target SimSetupActions
if errorlevel 1 exit /b 1
python installer\package.py %*
exit /b %errorlevel%
