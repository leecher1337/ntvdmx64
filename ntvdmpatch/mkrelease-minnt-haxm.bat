@echo off
call mkrelease-minnt.bat %1
SETLOCAL ENABLEDELAYEDEXPANSION
for /d %%L in (releases\*.*) do (
  md %%L\haxm >nul
  copy /Y haxm %%L\haxm
)
