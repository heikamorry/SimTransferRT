@echo off
cd /d "%~dp0.."
rem 先激活编译环境，再从当前仓库启动 VS Code，使新进程能够继承工具链路径。
call scripts\env.cmd
if errorlevel 1 exit /b 1
echo Save and close existing VS Code instances first to avoid inheriting an old compiler environment.
code .
