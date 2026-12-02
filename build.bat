@echo off
rem ============================================================================
rem  eaudio 编译脚本  (MSVC x86 + Windows SDK 10.0.28000.0)
rem  产物：
rem     dist\eaudio.fne          动态支持库   -> 复制到 J:\e\lib
rem     dist\eaudio_static.lib   静态支持库   -> 复制到 J:\e\static_lib
rem
rem  静态库兼容 VC98(VC6) / VC2017 / VC2019 / VC2022 / VC2026 链接环境：
rem    1) /GS- /DNDEBUG 关掉 GS 与 assert，去掉 __security_cookie 等
rem    2) /FI src\eaudio_vc6compat.h 把 fopen_s/vsnprintf/_controlfp_s/
rem       _byteswap_* 换成 VC6 运行时也有的等价实现
rem    3) resym 之后并入 src\crt\ftol3.obj，补上 VC6 没有的 __ftol3 系列
rem       （obj 取自现代 libcmt，纯汇编、无其它依赖）
rem ============================================================================
setlocal

set ROOT=%~dp0
set SDK=J:\Windows Kits\10
set MSVC=J:\msvc\vctools

set INCLUDE=%SDK%\Include\10.0.28000.0\ucrt;%SDK%\Include\10.0.28000.0\shared;%SDK%\Include\10.0.28000.0\um;%SDK%\Include\10.0.28000.0\winrt;%MSVC%\include
set LIB=%SDK%\Lib\10.0.28000.0\ucrt\x86;%SDK%\Lib\10.0.28000.0\um\x86;%MSVC%\lib\x86
set PATH=%MSVC%\bin\Hostx64\x86;%PATH%

if not exist "%ROOT%build\obj"        mkdir "%ROOT%build\obj"
if not exist "%ROOT%build\obj_static" mkdir "%ROOT%build\obj_static"
if not exist "%ROOT%dist"             mkdir "%ROOT%dist"

set CFLAGS=/nologo /W3 /EHsc /MT /D_CRT_SECURE_NO_WARNINGS /wd4838 /I"%ROOT%src" /I"%ROOT%src\elib" /I"%ROOT%vendor"
set CRTLIBS=libcmt.lib libvcruntime.lib libucrt.lib kernel32.lib

echo [1/6] 编译动态库目标文件...
cl %CFLAGS% /c "%ROOT%src\eaudio.cpp" /Fo"%ROOT%build\obj\eaudio.obj"
if errorlevel 1 goto :fail

echo [2/6] 链接 eaudio.fne ...
link /nologo /DLL /OUT:"%ROOT%dist\eaudio.fne" /DEF:"%ROOT%src\eaudio.def" /SUBSYSTEM:WINDOWS /MACHINE:X86 /NODEFAULTLIB "%ROOT%build\obj\eaudio.obj" %CRTLIBS%
if errorlevel 1 goto :fail
if exist "%ROOT%dist\eaudio.lib" del /q "%ROOT%dist\eaudio.lib"
if exist "%ROOT%dist\eaudio.exp" del /q "%ROOT%dist\eaudio.exp"

echo [3/6] 编译静态库目标文件（VC6 兼容模式）...
set SFLAGS=/D__E_STATIC_LIB /GS- /DNDEBUG /arch:SSE2 /wd4819 /FI"%ROOT%src\eaudio_vc6compat.h"
cl %CFLAGS% %SFLAGS% /c "%ROOT%src\eaudio.cpp" /Fo"%ROOT%build\obj_static\eaudio.obj"
if errorlevel 1 goto :fail
cl %CFLAGS% %SFLAGS% /c "%ROOT%src\crt\isa_inverted.cpp" /Fo"%ROOT%build\obj_static\isa_inverted.obj"
if errorlevel 1 goto :fail

echo [4/6] 归档基础静态库...
if exist "%ROOT%dist\eaudio_static.lib" del /q "%ROOT%dist\eaudio_static.lib"
lib /nologo /OUT:"%ROOT%dist\eaudio_static.lib" /MACHINE:X86 "%ROOT%build\obj_static\eaudio.obj"
if errorlevel 1 goto :fail

echo [5/6] resym 重命名符号前缀...
del /q "%ROOT%dist\resymed.lib" 2>nul
pushd "%ROOT%dist"
"J:\e\sdk\tools\resym.exe" all infile=eaudio_static.lib > "%ROOT%dist\resym.log" 2>&1
popd
if not exist "%ROOT%dist\resymed.lib" goto :fail

echo [6/6] 并入 VC6 缺失的浮点辅助目标文件，生成最终静态库...
move /y "%ROOT%dist\resymed.lib" "%ROOT%dist\eaudio_static_resymed.lib" >nul
lib /nologo /OUT:"%ROOT%dist\eaudio_static.lib" /MACHINE:X86 "%ROOT%dist\eaudio_static_resymed.lib" "%ROOT%src\crt\ftol3.obj" "%ROOT%build\obj_static\isa_inverted.obj"
if errorlevel 1 goto :fail
if exist "%ROOT%dist\eaudio_static_resymed.lib" del /q "%ROOT%dist\eaudio_static_resymed.lib"

echo.
echo ==== 编译完成 ====
dir /b "%ROOT%dist\eaudio.fne" "%ROOT%dist\eaudio_static.lib"
goto :eof

:fail
echo.
echo ==== 编译失败，退出码 %errorlevel% ====
exit /b 1
