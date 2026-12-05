@echo off
call ..\..\basepath.cmd
xcopy /S /Y softpc.new %BASEPATH%\mvdm\softpc.new\
pushd %BASEPATH%
rem Apply in order: vesa.patch introduces the banked V7/VBE support,
rem vesa-lfb.patch adds the VBE 2.0 linear-frame-buffer path on top of it.
rem Listed explicitly rather than globbed because FOR does not guarantee
rem alphabetical enumeration and the second patch depends on the first.
call %PATCHROOT%\util\applypatch.cmd -N -p2 -i %PATCHROOT%\experimental\vesa\vesa.patch || exit /b 1
call %PATCHROOT%\util\applypatch.cmd -N -p2 -i %PATCHROOT%\experimental\vesa\vesa-lfb.patch || exit /b 1
popd
:fini
