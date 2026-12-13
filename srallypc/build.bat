@echo off
rem Builds d3d11.dll (x64) for srally_pc.exe into srallypc\build. Requires VS Build Tools + Python.
setlocal
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build mkdir build
python -I gen_stubs.py build || exit /b 1
python -I embed.py scene_inserts.hlsl build\scene_inserts_hlsl.h SCENE_INSERTS || exit /b 1
python -I embed.py known_scene.hlsl build\known_scene_hlsl.h KNOWN_SCENE || exit /b 1
ml64 /nologo /c /Fobuild\stubs.obj build\stubs.asm || exit /b 1
cl /nologo /O2 /W3 /MT /LD /Ibuild /Fobuild\ proxy.c build\stubs.obj /link /DEF:build\exports.def /OUT:build\d3d11.dll user32.lib dxguid.lib ole32.lib windowscodecs.lib || exit /b 1
echo Built build\d3d11.dll
