@echo off
chcp 65001 >nul
setlocal

set "ADB=adb"
set "APK=%~dp0releases\NoRecall-1.0.1-arm64.apk"

echo ============================================================
echo  NoRecall 1.0.1 (libxposed API 102) - Install ^& Verify
echo ============================================================
where "%ADB%" >nul 2>nul
if errorlevel 1 (
  echo [ERR] adb not found in PATH. Install Android platform-tools first.
  goto :end
)
if not exist "%APK%" (
  echo [ERR] apk not found: %APK%
  goto :end
)

echo.
echo [1/4] Waiting for USB device ...
"%ADB%" wait-for-device
if errorlevel 1 (
  echo [ERR] No device. Enable USB debugging and allow authorization.
  goto :end
)
"%ADB%" get-state

echo.
echo [2/4] Installing module ...
"%ADB%" install -r "%APK%"
if errorlevel 1 (
  echo [ERR] Install failed ^(signature conflict? uninstall old module first^).
  goto :end
)

echo.
echo [3/4] Installed package path:
"%ADB%" shell pm path com.github.norecall

echo.
echo [4/4] NEXT STEPS ON PHONE:
echo   1^) LSPosed -^> Modules -^> enable "NoRecall" ^(API 102^)
echo   2^) Scope is fixed to com.xfrhtx.gzb ^(staticScope=true^)
echo   3^) Force-stop com.xfrhtx.gzb and reopen it
echo   4^) Then press any key here to read logs ...
pause >nul

echo.
echo ===== NoRecall logcat =====
"%ADB%" logcat -d -t 2000 | findstr /i "NoRecall PATCH OK onModuleLoaded"
echo.
echo Expected success lines:
echo   onModuleLoaded ... API=102
echo   attached to com.xfrhtx.gzb
echo   collect_got_slots -^> 7
echo   INLINE HOOK OK _Z17onUnifiedCallbackPKcS0_Pv
echo   INLINE HOOK OK _Z15onEventCallbackPKcPv
echo   PATCH OK: 7 GOT slots + 2 Dart callback inline hooks
echo   NEUTRALIZED+MARKED marks=1 in onEventCallback / onUnifiedCallback

:end
echo.
pause
