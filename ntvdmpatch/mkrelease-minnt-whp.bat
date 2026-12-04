@echo off
call mkrelease-minnt.bat %1
SETLOCAL ENABLEDELAYEDEXPANSION
for /d %%L in (releases\*.*) do (
  md %%L\hyperv >nul
  copy /Y hyperv %%L\hyperv
)
