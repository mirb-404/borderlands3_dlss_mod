@echo off
rem Builds run\Borderlands3.exe (test host) and copies the mod, its ini, nvngx_dlss.dll and the dumped
rem TAA shaders into run\. run\ is scratch (game shader bytecode): never commit it.
setlocal
set "VCV="
for %%P in ("%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools" "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools" "%ProgramFiles%\Microsoft Visual Studio\2022\Community" "%ProgramFiles%\Microsoft Visual Studio\18\Community") do (
  if not defined VCV if exist "%%~P\VC\Auxiliary\Build\vcvars64.bat" set "VCV=%%~P\VC\Auxiliary\Build\vcvars64.bat"
)
call "%VCV%" >nul 2>nul || exit /b 1
cd /d "%~dp0"
if not exist run mkdir run
cl /nologo /O2 /EHsc /MT host.cpp /Forun\host.obj /Ferun\Borderlands3.exe d3d11.lib d3dcompiler.lib dxgi.lib user32.lib || exit /b 1
copy /y ..\mod\out\xinput1_3.dll run\ >nul
copy /y ..\mod\out\BL3DLSS.ini run\ >nul
if not exist run\nvngx_dlss.dll copy /y "D:\SteamLibrary\steamapps\common\Need for Speed Heat\nvngx_dlss.dll" run\ >nul
rem The game's two TAA pixel shaders, dumped by the probe, go in testhost\shaders\ (never committed).
copy /y shaders\P_9b05174aefe03f40.dxbc run\ >nul
copy /y shaders\P_de1182be21b3dfa9.dxbc run\ >nul
echo Built run\Borderlands3.exe
