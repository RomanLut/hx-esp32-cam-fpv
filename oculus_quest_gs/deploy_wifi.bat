@echo off
setlocal

if "%~1"=="" (
  echo Usage: %~nx0 ^<QUEST_IP[:PORT]^>
  echo Example: %~nx0 192.168.3.50:5555
  exit /b 1
)

rem Deploy sequence against a Wi-Fi ADB target; the steps live in
rem scripts\android_app_deploy.bat (shared with deploy.bat and android_gs).
call "%~dp0..\scripts\android_app_deploy.bat" "%~dp0." com.esp32camfpv.questgs com.esp32camfpv.questgs/.MainActivity "Oculus Quest GS" "%~1"
exit /b %errorlevel%
