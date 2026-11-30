@echo off
Setlocal EnableDelayedExpansion

for /f "tokens=4-5 delims=[.XP " %%i in ('ver') do set VERSION=%%i.%%j
if "%version%"=="10.0" (
  for /f "tokens=6 delims=[.XP " %%i in ('ver') do set BUILD=%%i
  if "!build!" geq "22000" (
    set VERSION=11.0
  )
)
set ORIGVERSION=%VERSION%

if "%1"=="install" goto addappinit
if "%1"=="uninstall" goto delappinit
if "%1"=="instwow" goto instwow
if "%1"=="delwow" goto delwow
if "%1"=="instole" goto instole
if "%1"=="delole" goto delole
if "%1"=="instolexp" goto instolexp
if "%1"=="delolexp" goto delolexp
if "%1"=="link" goto hardlink

rem Ensure that we are run from 64bit prompt
if "%ProgramFiles(x86)%" == "" goto StartExec
if not exist %SystemRoot%\Sysnative\cmd.exe goto StartExec
%SystemRoot%\Sysnative\cmd.exe /C "%~f0" %*
goto :fini

:StartExec
>nul 2>&1 "%SYSTEMROOT%\system32\cacls.exe" "%SYSTEMROOT%\system32\config\system"
if '%errorlevel%' NEQ '0' (
  echo Requesting administrative privileges...
  goto UACPrompt
) else ( goto gotAdmin )
:UACPrompt
echo Set UAC = CreateObject^("Shell.Application"^) > "%temp%\getadmin.vbs"
echo UAC.ShellExecute "%~s0", "", "", "runas", 1 >> "%temp%\getadmin.vbs"
"%temp%\getadmin.vbs"
exit /B
:gotAdmin
if exist "%temp%\getadmin.vbs" ( del "%temp%\getadmin.vbs" )
pushd "%CD%"
CD /D "%~dp0"

echo ---------------------------------------------
echo Checking machine, please wait...
echo ---------------------------------------------
reg query HKLM\Hardware\Description\System\CentralProcessor\0 | Find /i "Identifier" | Find /i "x86-64" >nul
if errorlevel 1 (
reg query HKLM\Hardware\Description\System\CentralProcessor\0 | Find /i "Identifier" | Find /i "x86" >nul
if not errorlevel 1 (
  echo You appear to be running this installation on a 32bit machine.
  echo This NTVDMx64 is only meant to be used on an x64 machine, please use 
  echo NTVDM shipped with your windows installation instead.
  echo Installation aborted
  pause
  goto fini
)
)

if not "%VERSION%"=="11.0" (
  for /F "skip=2 tokens=3" %%r in ('reg query HKLM\SYSTEM\CurrentControlSet\Control\SecureBoot\State /v UEFISecureBootEnabled') do if "%%r"=="0x1" (
    rem AppInit_DLLs can also be bypassed by Testsigning mode, so check for it too
    reg query HKLM\SYSTEM\CurrentControlSet\Control /v SystemStartOptions | findstr /i "TESTSIGNING" >nul
    if errorlevel 1 (
      echo It seems that your machine has secure boot feature enabled.
      echo This prevents our AppInit_DLL loader from working properly and 
      echo therefore prevents start of NTVDM.
      echo Please disabe secure boot in BIOS, reboot and try again
      echo.
      echo You can also circumvent the limitation by enabling Testsigning mode
      echo which also makes it possible to run HAXM build.
      echo You can do this by running the following command as administrator:
      echo.
      echo            bcdedit /set testsigning on 
      if "%VERSION%"=="10.0" (
        echo.
        echo The third possibility is to use the Windows 11 loader instead of the
        echo Windows 10 loader, but it may not be as stable as with AppInit_DLLs
        echo.
        CHOICE /C YN /M "Do you want to try the Windows 11 loader?"
        if errorlevel 2 goto fini
        set VERSION=11.0
      ) else (
        start https://msdn.microsoft.com/en-us/windows/hardware/commercialize/manufacture/desktop/disabling-secure-boot
        pause
        goto fini
      )
    )
  )
)
if exist %SYSTEMROOT%\syswow64\ntvdm.exe (
  echo It seems that you have ntvdm.exe already on your system.
  echo I assume that it's NTVDMx64. Before reinstalling ntvdmx64, you should 
  echo uninstall the old version via control panel first.
  echo.
  echo If you are absolutely sure that you don't have a control panel entry
  echo for removal, you can go ahead and force installation. If unsure, answer
  echo N here and try to uninstall it via control panel first.
  CHOICE /C YN /M "Do you want to force installation?"
  if errorlevel 2 goto fini
)

if "%version%"=="5.1" goto ossupp
if "%version%"=="5.2" (
  set VERSION=5.1
  goto ossupp
)
if "%version%"=="6.1" goto ossupp
if "%version%"=="6.2" goto ossupp
if "%version%"=="6.3" goto usew10
if "%version%"=="10.0" goto ossupp
if "%version%"=="11.0" goto ossupp
echo Your operating system version %VERSION% is currently not officially supported
echo by the loader code. You can try Windows 7 loader at your own risk by pressing
echo any key to continue. Otherwise please quit now (CTRL+C)
pause
set VERSION=6.1
goto ossupp
:usew10
set VERSION=10.0
:ossupp

if  "%VERSION%"=="11.0" (
  if not exist %SystemRoot%\system32\conhostv1.dll (
    powershell Add-WindowsCapability -Online -Name "Microsoft.Windows.Console.Legacy~~~~"
  )
)

cls
echo ---------------------------------------------
echo Installing, please wait...
echo ---------------------------------------------
echo Please check for completion-message from installer in taskbar.
if exist haxm\IntelHaxm.sys (
  certutil -f -addstore "TrustedPublisher" haxm\IntelHaxm.cer
  RUNDLL32 SETUPAPI.DLL,InstallHinfSection DefaultInstall 132 %CD%\ntvdmx64-haxm.inf
)
if exist hyperv\WinHvPlatform.dll (
  RUNDLL32 SETUPAPI.DLL,InstallHinfSection DefaultInstall 132 %CD%\ntvdmx64-hyperv.inf
  call hyperv\Setup-HyperV-User.cmd
)

echo [*] Preparing correct loader
if not "%version%"=="5.1" (
  rem Stupid Antivirus detects loader also during copying, so add exclusion to source and target prior to copying
  for %%F in (system32 syswow64) do (
    set "DefExclusion=%CD%\ldntvdm\%%F\%VERSION%\ldntvdm.dll"
    powershell -noprofile -command Add-MpPreference -Force -ExclusionPath "$env:DefExclusion" >nul
    set "DefExclusion=%CD%\ldntvdm\%%F\ldntvdm.dll"
    powershell -noprofile -command Add-MpPreference -Force -ExclusionPath "$env:DefExclusion" >nul
  )
)
copy /y ldntvdm\system32\%VERSION%\ldntvdm.dll ldntvdm\system32\
copy /y ldntvdm\syswow64\%VERSION%\ldntvdm.dll ldntvdm\syswow64\
echo [*] Trying to download necessary debug symbols
md %SYSTEMROOT%\symbols >nul 2>&1
icacls %SYSTEMROOT%\symbols /grant *S-1-1-0:(OI)(CI)F /T >nul
if "%version%"=="11.0" if "%ORIGVERSION%"=="10.0" echo 1>%SYSTEMROOT%\symbols\w11ldr
util\symfetch %SYSTEMROOT%\system32\kernel32.dll
util\symfetch %SYSTEMROOT%\syswow64\kernel32.dll
if not "%version%"=="5.1" util\symfetch %SYSTEMROOT%\system32\appinfo.dll
if "%version%"=="6.1" util\symfetch %SYSTEMROOT%\system32\conhost.exe
if "%version%"=="11.0" util\symfetch %SYSTEMROOT%\system32\ntdll.dll
if "%version%"=="11.0" util\symfetch %SYSTEMROOT%\syswow64\ntdll.dll
if "%version%"=="5.1" goto nodefender
echo [*] Adding Loader to Windows Defender exclusion list, as there are always false positives...
set "DefExclusion=%SystemRoot%\system32\ldntvdm.dll"
powershell -noprofile -command Add-MpPreference -Force -ExclusionPath "$env:DefExclusion" >nul
set "DefExclusion=%SystemRoot%\syswow64\ldntvdm.dll"
powershell -noprofile -command Add-MpPreference -Force -ExclusionPath "$env:DefExclusion" >nul
rem MSE is so dumb, that behavioral detection also sometimes detects NTVDM.EXE as a virus...
set "DefExclusion=%SystemRoot%\syswow64\ntvdm.exe"
powershell -noprofile -command Add-MpPreference -Force -ExclusionPath "$env:DefExclusion" >nul

:nodefender
rem ---------------------------------------------------------------------------
rem 16-bit WordPad/Write support (Windows 11 24H2+ removed both)
rem
rem Many 16-bit programs (and Program Manager .WRI shortcuts created by their
rem installers, e.g. Lotus SmartSuite) launch WRITE.EXE. On x64, WRITE.EXE is a
rem small 32-bit stub that in turn launches WORDPAD.EXE. Windows 11 24H2 removed
rem both, which makes such shortcuts fail. Provide our bundled WRITE.EXE (from a
rem Windows 7 ISO, staged into wow32\ by prepare.cmd) in SysWOW64 when it is
rem missing, and -- because WRITE.EXE is useless without WORDPAD.EXE -- warn the
rem user and offer to open the WordPad download page when WordPad is absent too.
rem On systems that still ship WRITE.EXE/WORDPAD.EXE (Windows 7..11 pre-24H2)
rem both checks are no-ops.
rem ---------------------------------------------------------------------------
if not exist %SystemRoot%\syswow64\write.exe (
  if exist "%CD%\wow32\write.exe" (
    echo [*] Installing WRITE.EXE into SysWOW64
    copy /y "%CD%\wow32\write.exe" %SystemRoot%\syswow64\write.exe >nul
  )
)
set "WordpadFound="
if exist "%ProgramFiles%\Windows NT\Accessories\wordpad.exe" set "WordpadFound=1"
if exist "%ProgramW6432%\Windows NT\Accessories\wordpad.exe" set "WordpadFound=1"
if exist "%ProgramFiles%\WordPad\wordpad.exe" set "WordpadFound=1"
if exist "%ProgramW6432%\WordPad\wordpad.exe" set "WordpadFound=1"
if exist "%ProgramFiles(x86)%\WordPad\wordpad.exe" set "WordpadFound=1"
if exist "%SystemRoot%\system32\wordpad.exe" set "WordpadFound=1"
if not defined WordpadFound (
  echo.
  echo ---------------------------------------------------------------------------
  echo WARNING: WordPad ^(wordpad.exe^) was not found on this machine.
  echo Windows 11 24H2 and later no longer ship WordPad. 16-bit programs that open
  echo .WRI / .RTF documents through WRITE.EXE need WordPad to be present, or those
  echo document shortcuts will not work.
  echo ---------------------------------------------------------------------------
  echo.
  CHOICE /C YN /M "Open the WordPad download page (win7games.com) now?"
  if not errorlevel 2 start https://win7games.com/#wordpad
)

if exist console-chooser.cmd call console-chooser.cmd prepare
echo [*] Installing components
rundll32.exe advpack.dll,LaunchINFSection %CD%\ntvdmx64.inf
if exist vdmredir.inf rundll32.exe advpack.dll,LaunchINFSection %CD%\vdmredir.inf
if exist console-chooser.cmd call console-chooser.cmd apply
goto fini

:addappinit
icacls %SYSTEMROOT%\system32\ldntvdm.dll /grant *S-1-1-0:(RX) >nul
icacls %SYSTEMROOT%\syswow64\ldntvdm.dll /grant *S-1-1-0:(RX) >nul
if exist %SYSTEMROOT%\symbols\w11ldr set VERSION=11.0
if not "%VERSION%"=="11.0" (
  set AppInit=
  for /F "skip=2 tokens=2*" %%r in ('reg query "HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Windows" /v AppInit_DLLs') do set AppInit=%AppInit%%%s
  echo %AppInit% | findstr /I /C:ldntvdm.dll >nul
  if errorlevel 1 reg add "HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Windows" /v AppInit_DLLs /f /d "%AppInit% ldntvdm.dll"
  set AppInit=
  for /F "skip=2 tokens=2*" %%r in ('reg query "HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Microsoft\Windows NT\CurrentVersion\Windows" /v AppInit_DLLs') do set AppInit=%AppInit%%%s
  echo %AppInit% | findstr /I /C:ldntvdm.dll >nul
  if errorlevel 1 reg add "HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Microsoft\Windows NT\CurrentVersion\Windows" /v AppInit_DLLs /f /d "%AppInit% ldntvdm.dll"
  set AppInit=
) else (
  reg add "HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Session Manager\AppCertDlls" /v ldntvdm /f /d "%SystemRoot%\system32\ldntvdm.dll"
)
goto fini

:delappinit
if exist %SYSTEMROOT%\symbols\w11ldr (
  set VERSION=11.0
  del %SYSTEMROOT%\symbols\w11ldr
)
if not "%VERSION%"=="11.0" (
  set AppInit=
  for /F "skip=2 tokens=2*" %%r in ('reg query "HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Windows" /v AppInit_DLLs') do (
    for %%t in (%%s) do if not "%%t"=="ldntvdm.dll" set AppInit=!AppInit!%%t 
  )
  reg add "HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Windows" /v AppInit_DLLs /f /d "%AppInit%"
  set AppInit=
  for /F "skip=2 tokens=2*" %%r in ('reg query "HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Microsoft\Windows NT\CurrentVersion\Windows" /v AppInit_DLLs') do (
    for %%t in (%%s) do if not "%%t"=="ldntvdm.dll" set AppInit=!AppInit!%%t 
  )
  reg add "HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Microsoft\Windows NT\CurrentVersion\Windows" /v AppInit_DLLs /f /d "%AppInit%"
  set AppInit=
) else (
  reg delete "HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Session Manager\AppCertDlls" /v ldntvdm /f
)
if exist %windir%\inf\wow32.inf RunDll32 advpack.dll,LaunchINFSection %windir%\inf\wow32.inf,DefaultUninstall
if exist %windir%\inf\ntvdmdbg.inf RunDll32 advpack.dll,LaunchINFSection %windir%\inf\ntvdmdbg.inf,DefaultUninstall
if exist %windir%\inf\ntvdmx64-haxm.inf RUNDLL32 SETUPAPI.DLL,InstallHinfSection DefaultUninstall 132 %windir%\inf\ntvdmx64-haxm.inf
if exist %windir%\inf\ntvdmx64-hyperv.inf RUNDLL32 SETUPAPI.DLL,InstallHinfSection DefaultUninstall 132 %windir%\inf\ntvdmx64-hyperv.inf
if exist %windir%\inf\vdmredir.inf RUNDLL32 SETUPAPI.DLL,InstallHinfSection DefaultUninstall 132 %windir%\inf\vdmredir.inf
if exist "%SystemRoot%\Symbols\console-chooser.cmd" call "%SystemRoot%\Symbols\console-chooser.cmd" uninstall
reg delete "HKCU\SOFTWARE\ldntvdm" /f >nul 2>&1
goto fini

:instwow
rem Windows XP SFP 
for %%I in (gdi.exe user.exe wow32.dll wowexec.exe comm.drv keyboard.drv lanman.drv mmsystem.dll mouse.drv sound.drv system.drv timer.drv vga.drv wfwnet.drv) do util\wfpreplace %2\%%I
md %3
for %%F in (wow32.dll user.exe) do call :replsysfil %%F %2 %3
rem Pick the OLE2 payload that suits this Windows version:
rem   5.x          -> ole2xp.inf, only the four files XP/2003 x64 is missing
rem                   (its own compobj/ole2/olethk32 must be kept, see ole2xp.inf)
rem   6.0 - 6.2    -> nothing, the in-box files work there
rem   6.3 and up   -> ole2.inf, the full Win 7 set
if exist %CD%\ole2\ole2disp.dll (
  set OLEINF=
  for /f "tokens=1,2 delims=." %%i in ("%VERSION%") do (
    if %%i LEQ 5 set OLEINF=ole2xp.inf
    if %%i GEQ 7 set OLEINF=ole2.inf
    if %%i EQU 6 if %%j GEQ 3 set OLEINF=ole2.inf
  )
  if defined OLEINF if exist %CD%\!OLEINF! rundll32.exe advpack.dll,LaunchINFSection %CD%\!OLEINF!
)
goto fini

:delwow

for %%F in (wow32.dll user.exe) do if exist %3\%%F (
  move /y %3\%%F %2\
  if exist %3\%%F del %3\%%F
)

if exist %windir%\inf\ole2.inf RunDll32 advpack.dll,LaunchINFSection %windir%\inf\ole2.inf,DefaultUninstall
if exist %windir%\inf\ole2xp.inf RunDll32 advpack.dll,LaunchINFSection %windir%\inf\ole2xp.inf,DefaultUninstall
goto fini

:instole
for %%F in (olethk32.dll compobj.dll ole2.dll ole2disp.dll ole2nls.dll storage.dll typelib.dll) do call :replsysfil %%F %2 %3
goto fini

:delole
for %%F in (olethk32.dll compobj.dll ole2.dll ole2disp.dll ole2nls.dll storage.dll typelib.dll) do if exist %3\%%F (
  move /y %3\%%F %2\
  rem If they still remain in backup, it means that the files in the system directory probably were replaced by Windows
  rem Update (and protected), thus, we delete our backups in this case so that reinstallation doesn't fail
  if exist %3\%%F del %3\%%F
)

goto fini

:instolexp
rem XP/2003 x64 subset, see ole2xp.inf.  ole2nls.dll (and storage.dll on some
rem builds) are SFP-protected there, so clear the protection before the INF
rem copies over them, then keep the same backup strategy as :instole.
if exist util\wfpreplace.exe for %%F in (ole2disp.dll ole2nls.dll storage.dll typelib.dll) do util\wfpreplace %2\%%F
md %3
for %%F in (ole2disp.dll ole2nls.dll storage.dll typelib.dll) do call :replsysfil %%F %2 %3
goto fini

:delolexp
for %%F in (ole2disp.dll ole2nls.dll storage.dll typelib.dll) do if exist %3\%%F (
  move /y %3\%%F %2\
  rem Same reasoning as :delole - drop a backup Windows Update has overtaken
  if exist %3\%%F del %3\%%F
)

goto fini

:hardlink
if exist %2\%4 del %2\%4
if exist %2\%4 echo %2\%4 is in use, please delete manually and then install again
fsutil hardlink create %2\%4 %3\%4 
goto fini

:replsysfil
takeown /f %2\%1
icacls %2\%1  /grant *S-1-1-0:F /T
if not exist %3\%1 (
  move %2\%1 %3\
)
exit /B

:fini
exit /b
