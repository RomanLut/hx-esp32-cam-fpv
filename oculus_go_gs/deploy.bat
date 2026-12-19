@echo off
rem Full force-stop, rebuild, install, launch, and verify sequence; the steps live in
rem scripts\android_app_deploy.bat (shared with android_gs and oculus_quest_gs).
rem The Oculus Go refuses to start apps ("Activity not started because the current
rem activity is being kept for the user") while the system wake-up screen
rem (com.oculus.os.clearactivity) is in front. Wake the headset and dismiss that screen
rem with Home before running this; with Auto Wake off the screen does not appear.
call "%~dp0..\scripts\android_app_deploy.bat" "%~dp0." com.esp32camfpv.gogs com.esp32camfpv.gogs/.MainActivity "Oculus Go GS"
if errorlevel 1 exit /b 1
rem The install step disables the Vol- launch shortcut service; enable it again.
call "%~dp0enable_shortcut.bat"
exit /b %errorlevel%
