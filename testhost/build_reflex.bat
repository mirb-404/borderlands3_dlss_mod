@echo off
rem Builds run_reflex\Borderlands3.exe (Reflex test host) and copies the mod and its ini next to it.
rem run_reflex\ is scratch: never commit it.
setlocal
set "VCV="
for %%P in ("%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools" "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools" "%ProgramFiles%\Microsoft Visual Studio\2022\Community" "%ProgramFiles%\Microsoft Visual Studio\18\Community") do (
  if not defined VCV if exist "%%~P\VC\Auxiliary\Build\vcvars64.bat" set "VCV=%%~P\VC\Auxiliary\Build\vcvars64.bat"
)
call "%VCV%" >nul 2>nul || exit /b 1
cd /d "%~dp0"
if not exist run_reflex mkdir run_reflex
cl /nologo /O1 /EHsc /MT host_reflex.cpp /Forun_reflex\host_reflex.obj /Ferun_reflex\Borderlands3.exe || exit /b 1
copy /y ..\mod\out\xinput1_3.dll run_reflex\ >nul
copy /y ..\mod\out\BL3DLSS.ini run_reflex\ >nul
echo Built run_reflex\Borderlands3.exe
