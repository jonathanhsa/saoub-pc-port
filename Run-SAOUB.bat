@echo off
setlocal
set "ROOT=%~dp0"
set "PATH=%ROOT%_toolchain\llvm-mingw\bin;%ROOT%build;%PATH%"
set "WZM_ROOT=%ROOT%build\fs"
set "WZM_JNI_QUIET=1"
"%ROOT%build\saoub.exe" "%ROOT%apk_lib\libapp.so" "C:\Users\CRUX1AL\Downloads\Apps\SAOUB-FORGE-1.9.62.apk"
pause
