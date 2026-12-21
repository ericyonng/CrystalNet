@echo off
:: 取得当前路径
SET CUR_PATH="%~dp0"
SET VER="%1"
SET SUFFIX="%2"

echo CUR_PATH:%CUR_PATH%
echo VER:%VER%
echo SUFFIX:%SUFFIX%

:: 获取管理员权限
:: if not "%1"=="am_admin" (powershell start -verb runas '%0' am_admin & exit /b)

:: --------------------------------------- windows 下线拷贝Plugin.dll ------------------------
call %CUR_PATH%runcopyplugindll.bat %VER% %SUFFIX%

:: -------------------------------------- 链接配置 -------------------------------------------
if not exist %CUR_PATH%\..\..\output\%VER%\build\Cfgs (
    mklink /d %CUR_PATH%\..\..\output\%VER%\build\Cfgs %CUR_PATH%\..\..\ForTestSuitService\TestService\config\data\cpp\
	
)
if not exist %CUR_PATH%\..\..\output\%VER%\build\ini (
    mklink /d %CUR_PATH%\..\..\output\%VER%\build\ini %CUR_PATH%\..\..\doc\ini
	
)

:: mysql dll拷贝
del /q %CUR_PATH%\..\..\output\%VER%\build\libmysql.dll
xcopy /s /y %CUR_PATH%\..\..\3rd\mysql\win\lib\libmysql.dll %CUR_PATH%\..\..\output\%VER%\build\

:: ssl拷贝
del /q %CUR_PATH%\..\..\output\%VER%\build\libssl-1_1-x64.dll
xcopy /s /y %CUR_PATH%\..\..\3rd\openssl\staticlib\dlls\libssl-1_1-x64.dll %CUR_PATH%\..\..\output\%VER%\build\

del /q %CUR_PATH%\..\..\output\%VER%\build\libcrypto-1_1-x64.dll
xcopy /s /y %CUR_PATH%\..\..\3rd\openssl\staticlib\dlls\libcrypto-1_1-x64.dll %CUR_PATH%\..\..\output\%VER%\build\

::脚本拷贝
xcopy /s /y %CUR_PATH%\..\..\toolbox\scripts\* %CUR_PATH%\..\..\output\%VER%\build\

:: lua脚本
if not exist %CUR_PATH%\..\..\output\%VER%\build\TestServiceLuaScript (
    mklink /d %CUR_PATH%\..\..\output\%VER%\build\TestServiceLuaScript %CUR_PATH%\..\..\ForTestSuitService\TestService\TestServiceLuaScript
	
)

:: ------------------------------------ 结束杂项链接 -----------------------------------------
echo Done!
ping -n 1 -w 1618 11.11.11.11 > nul
exit 0

:: -------------------------------------- 函数定义 -------------------------------------------
:: relink目录函数定义
:relink_dir
if exist %2 (
    rd /s/q %2
)
mklink /d %2 %1
goto EOF


:: relink文件函数定义
:relink_file
if exist %2 (
    del /q %2
)
mklink %2 %1
goto EOF


::remove_dir 删除目录
:remove_dir
set DelDir=%1
if exist %delDir% (
    rd /s/q %delDir%
)
goto EOF
:: ------------------------------------ 结束函数定义 -----------------------------------------

:EOF
