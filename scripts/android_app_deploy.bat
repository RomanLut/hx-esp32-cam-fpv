@echo off
setlocal

rem Shared deploy sequence for the Android-family GS apps (android_gs, oculus_quest_gs, ...).
rem The per-app deploy.bat / deploy_wifi.bat files are thin wrappers around this script.
rem
rem Usage: android_app_deploy.bat <PROJECT_DIR> <PACKAGE> <ACTIVITY> <LABEL> [ADB_WIFI_TARGET]
rem   PROJECT_DIR      Gradle project root that contains gradlew.bat (e.g. android_gs)
rem   PACKAGE          application id, e.g. com.esp32camfpv.androidgs
rem   ACTIVITY         component to launch, e.g. com.esp32camfpv.androidgs/.MainActivity
rem   LABEL            app name for the final message, e.g. "Android GS"
rem   ADB_WIFI_TARGET  optional IP[:PORT]; connects to it and targets it with adb -s
rem
rem Steps run strictly one after another and stop at the first failure:
rem   1. force-stop  2. rebuild  3. wait 1 s  4. install for primary user 0
rem   5. launch  6. verify pidof + resumed activity
rem Never run install and launch in parallel. --user 0 keeps Samsung Dual App profiles
rem from receiving a second copy of the APK (see android_gs/AGENTS.md).

if "%~4"=="" (
  echo Usage: %~nx0 ^<PROJECT_DIR^> ^<PACKAGE^> ^<ACTIVITY^> ^<LABEL^> [ADB_WIFI_TARGET]
  exit /b 1
)

set PROJECT_DIR=%~1
set PACKAGE=%~2
set ACTIVITY=%~3
set LABEL=%~4
set TARGET=%~5

set ADB=D:\Android\android-sdk\platform-tools\adb.exe
if not exist "%ADB%" set ADB=%LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe

set ADB_TARGET_ARGS=
if not "%TARGET%"=="" (
  "%ADB%" connect %TARGET% >nul
  set ADB_TARGET_ARGS=-s %TARGET%
)

pushd "%PROJECT_DIR%"

"%ADB%" %ADB_TARGET_ARGS% shell am force-stop %PACKAGE%
if errorlevel 1 exit /b 1

call gradlew.bat assembleDebug
if errorlevel 1 exit /b 1

timeout /t 1 /nobreak >nul

rem Reinstall only the APK. Do not clear app data, uninstall, or delete external
rem storage files here; GS recordings are user data and must survive deploys.
"%ADB%" %ADB_TARGET_ARGS% install --user 0 -r "app\build\outputs\apk\debug\app-debug.apk"
if errorlevel 1 exit /b 1

"%ADB%" %ADB_TARGET_ARGS% shell am start --user 0 -n %ACTIVITY%
if errorlevel 1 exit /b 1

"%ADB%" %ADB_TARGET_ARGS% shell pidof %PACKAGE% >nul
if errorlevel 1 exit /b 1

"%ADB%" %ADB_TARGET_ARGS% shell dumpsys activity activities | findstr /C:"%ACTIVITY%" | findstr /C:"Resumed" >nul
if errorlevel 1 exit /b 1

popd

if "%TARGET%"=="" (
  echo %LABEL% deployed and running for primary user 0.
) else (
  echo %LABEL% deployed over Wi-Fi to %TARGET%.
)
