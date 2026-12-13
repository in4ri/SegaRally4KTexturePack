@echo off
rem Builds one d3d11.dll (x64) for both of Wanszai's ports into combined\build:
rem the segarally.exe add-on (..\src) and the srally_pc.exe add-on (..\srallypc), chosen
rem at load time by dispatch.c. Requires VS Build Tools + Python.
setlocal
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build mkdir build
python -I ..\src\gen_stubs.py build || exit /b 1
python -I ..\src\embed.py ..\src\m2replace.hlsl build\m2replace_hlsl.h M2REPLACE_HLSL || exit /b 1
python -I ..\srallypc\embed.py ..\srallypc\scene_inserts.hlsl build\scene_inserts_hlsl.h SCENE_INSERTS || exit /b 1
python -I ..\srallypc\embed.py ..\srallypc\known_scene.hlsl build\known_scene_hlsl.h KNOWN_SCENE || exit /b 1
ml64 /nologo /c /Fobuild\stubs.obj build\stubs.asm || exit /b 1
cl /nologo /O2 /W3 /MT /c /Ibuild /Fobuild\m2p.obj /DDllMain=m2p_DllMain /DHook_D3D11CreateDevice=m2p_Hook_D3D11CreateDevice /DHook_D3D11CreateDeviceAndSwapChain=m2p_Hook_D3D11CreateDeviceAndSwapChain ..\src\proxy.c || exit /b 1
cl /nologo /O2 /W3 /MT /c /Ibuild /Fobuild\sp.obj /DDllMain=sp_DllMain /DHook_D3D11CreateDevice=sp_Hook_D3D11CreateDevice /DHook_D3D11CreateDeviceAndSwapChain=sp_Hook_D3D11CreateDeviceAndSwapChain ..\srallypc\proxy.c || exit /b 1
cl /nologo /O2 /W3 /MT /c /Fobuild\dispatch.obj dispatch.c || exit /b 1
link /nologo /DLL /DEF:build\exports.def /OUT:build\d3d11.dll build\dispatch.obj build\m2p.obj build\sp.obj build\stubs.obj user32.lib dxguid.lib ole32.lib windowscodecs.lib || exit /b 1
echo Built build\d3d11.dll (segarally.exe + srally_pc.exe)
