@echo off
rem Full force-stop, rebuild, wait, primary-user install, launch, and verify sequence;
rem the steps live in scripts\android_app_deploy.bat (shared with oculus_quest_gs).
call "%~dp0..\scripts\android_app_deploy.bat" "%~dp0." com.esp32camfpv.androidgs com.esp32camfpv.androidgs/.MainActivity "Android GS"
exit /b %errorlevel%
