@echo off
rem Full force-stop, rebuild, install, launch, and verify sequence; the steps live in
rem scripts\android_app_deploy.bat (shared with android_gs).
call "%~dp0..\scripts\android_app_deploy.bat" "%~dp0." com.esp32camfpv.questgs com.esp32camfpv.questgs/.MainActivity "Oculus Quest GS"
exit /b %errorlevel%
