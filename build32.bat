@echo off
setlocal
rem ============================================================
rem  x86 部分: ChmTransDll32.dll + ChmTransInject32.exe
rem  用途: 32 位宿主里的 CHM 帮助窗口(例如 32 位版 IDE)
rem  位数不能混: 32 位进程只能加载 32 位 DLL。
rem
rem  v20: 同 build64.bat, DLL 里带 mbedTLS(Mode=3 直连)。
rem ============================================================
set PCDIR=C:\Program Files\PellesC
if not exist "%PCDIR%\bin\pocc.exe" set "PCDIR=C:\Program Files (x86)\PellesC"
if not exist "%PCDIR%\bin\pocc.exe" (
    echo [错误] 找不到 Pelles C, 请修改本脚本里的 PCDIR
    exit /b 1
)
set POCC="%PCDIR%\bin\pocc.exe"
set POLINK="%PCDIR%\bin\polink.exe"
set LIBDIR=%PCDIR%\lib\win32
set CFLAGS=/Ze /O2 /DUNICODE /D_UNICODE /I"tls\mbedtls\include"

del /q *_32.obj mb_*.obj ChmTransDll32.dll ChmTransDll32.exp ChmTransDll32.lib 2>nul

for %%f in (dll ui dom translate config tlshttp cacert_pem) do (
    echo [CC32] %%f.c
    %POCC% /Tx86-coff %CFLAGS% /c %%f.c
    if errorlevel 1 exit /b 1
    if exist %%f.obj ren %%f.obj %%f_32.obj
)

echo [CC32] mbedTLS 39 files
for %%f in (aes asn1parse asn1write base64 bignum chacha20 chachapoly cipher cipher_wrap constant_time ctr_drbg ecdh ecdsa ecp ecp_curves entropy entropy_poll error gcm md oid pem pk pk_wrap pkparse platform platform_util poly1305 rsa rsa_internal sha1 sha256 sha512 ssl_ciphersuites ssl_cli ssl_msg ssl_tls x509 x509_crt) do (
    %POCC% /Tx86-coff %CFLAGS% /c "tls\mbedtls\library\%%f.c"
    if errorlevel 1 exit /b 1
    if exist %%f.obj ren %%f.obj mb_%%f.obj
)

echo [LINK32] ChmTransDll32.dll
%POLINK% /OUT:ChmTransDll32.dll /DLL /MACHINE:I386 /LIBPATH:"%LIBDIR%" ^
    dll_32.obj ui_32.obj dom_32.obj translate_32.obj config_32.obj ^
    tlshttp_32.obj cacert_pem_32.obj ^
    mb_aes.obj mb_asn1parse.obj mb_asn1write.obj mb_base64.obj mb_bignum.obj ^
    mb_chacha20.obj mb_chachapoly.obj mb_cipher.obj mb_cipher_wrap.obj ^
    mb_constant_time.obj mb_ctr_drbg.obj mb_ecdh.obj mb_ecdsa.obj mb_ecp.obj ^
    mb_ecp_curves.obj mb_entropy.obj mb_entropy_poll.obj mb_error.obj mb_gcm.obj ^
    mb_md.obj mb_oid.obj mb_pem.obj mb_pk.obj mb_pk_wrap.obj mb_pkparse.obj ^
    mb_platform.obj mb_platform_util.obj mb_poly1305.obj mb_rsa.obj ^
    mb_rsa_internal.obj mb_sha1.obj mb_sha256.obj mb_sha512.obj ^
    mb_ssl_ciphersuites.obj mb_ssl_cli.obj mb_ssl_msg.obj mb_ssl_tls.obj ^
    mb_x509.obj mb_x509_crt.obj ^
    kernel32.lib user32.lib gdi32.lib comctl32.lib ole32.lib oleaut32.lib ^
    shlwapi.lib shell32.lib winhttp.lib wininet.lib advapi32.lib ws2_32.lib
if errorlevel 1 exit /b 1

echo [CC32] inject.c
%POCC% /Tx86-coff %CFLAGS% /c inject.c
if errorlevel 1 exit /b 1
if exist inject.obj ren inject.obj inject_32.obj

echo [LINK32] ChmTransInject32.exe
%POLINK% /OUT:ChmTransInject32.exe /SUBSYSTEM:WINDOWS /MACHINE:I386 /ENTRY:WinMainCRTStartup /LIBPATH:"%LIBDIR%" ^
    inject_32.obj ^
    kernel32.lib user32.lib shell32.lib advapi32.lib
if errorlevel 1 exit /b 1

echo [OK] ChmTransDll32.dll + ChmTransInject32.exe
exit /b 0
