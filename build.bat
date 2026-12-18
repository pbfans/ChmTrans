@echo off
rem ============================================================
rem  ChmTrans 注入版: 一次编出四个文件
rem    ChmTransDll64.dll / ChmTransDll32.dll     注入进去的翻译条
rem    ChmTransInject.exe / ChmTransInject32.exe 注入器
rem ============================================================
call "%~dp0build64.bat"
if errorlevel 1 goto fail
call "%~dp0build32.bat"
if errorlevel 1 goto fail
echo.
echo ============================================================
echo  构建完成:
echo    ChmTransDll64.dll  ChmTransDll32.dll
echo    ChmTransInject.exe ChmTransInject32.exe
echo ============================================================
exit /b 0
:fail
echo.
echo [失败] 构建中止, 请看上面第一条报错
exit /b 1
