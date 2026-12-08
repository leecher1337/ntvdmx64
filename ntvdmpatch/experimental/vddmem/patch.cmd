@echo off
call ..\..\basepath.cmd
xcopy /S /Y softpc.new %BASEPATH%\mvdm\softpc.new\
pushd %BASEPATH%
for %%I IN (%PATCHROOT%\experimental\vddmem\*.patch) do call %PATCHROOT%\util\applypatch.cmd -N -p2 -i %%I
popd
:fini
