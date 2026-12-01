@echo off
setlocal
rem 兼容统一的打包入口，将所有参数和最终退出码传递给 V2 打包脚本。
call "%~dp0package-v2.cmd" %*
exit /b %errorlevel%
