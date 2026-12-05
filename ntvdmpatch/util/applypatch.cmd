@echo off
rem ===========================================================================
rem applypatch.cmd  --  apply ONE patch and abort the build if it fails.
rem
rem Usage:   call %PATCHROOT%\util\applypatch.cmd  ARGS-FOR-PATCH-EXE
rem Callers must propagate the failure, by appending a logical-OR exit, e.g.:
rem     call %PATCHROOT%\util\applypatch.cmd -N -p2 -i foo.patch   then   exit /b 1
rem
rem It wraps patch.exe (in this same util\ dir). A rejected hunk or a missing
rem target file makes patch.exe return a non-zero exit code; this script turns
rem that into errorlevel 1 so the build stops instead of silently shipping a
rem half-patched source tree. Returns errorlevel 0 on success. It does not kill
rem the shell, so the error stays on screen when run interactively.
rem
rem Assumes a clean, un-patched tree (how the autobuild always runs): patch -N
rem reports an already-applied patch as a failure too, so do not re-run a
rem patch.cmd on an already-patched tree.
rem ===========================================================================
"%~dp0patch.exe" %*
if not errorlevel 1 exit /b 0
echo.
echo ***************************************************************
echo *** PATCH FAILED - build aborted.
echo *** command: patch.exe %*
echo *** patch.exe returned a non-zero exit code: a rejected hunk
echo *** or a missing target file. Look for .rej / .orig files under:
echo ***   %BASEPATH%
echo ***************************************************************
exit /b 1
