@echo off
setlocal

rem Enables the Vol- 5 s launch shortcut (GsLaunchShortcutService, an accessibility
rem service) on the connected Go. Must run after EVERY install: on Android 7 an
rem "adb install -r" update removes the service from enabled_accessibility_services
rem and sets accessibility_enabled to 0. The Go has no reachable Settings screen for it.
rem Optional argument: adb serial or IP:PORT when more than one device is attached.

set ADB=D:\Android\android-sdk\platform-tools\adb.exe
if not exist "%ADB%" set ADB=%LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe

set ADB_TARGET_ARGS=
if not "%~1"=="" set ADB_TARGET_ARGS=-s %~1

rem Appends the service to the colon-separated list instead of replacing it, so other
rem enabled accessibility services stay enabled. The list is edited on the device: an
rem unset setting reads back as "null".
"%ADB%" %ADB_TARGET_ARGS% shell "s=com.esp32camfpv.gogs/com.esp32camfpv.gogs.GsLaunchShortcutService; cur=$(settings get secure enabled_accessibility_services); case :$cur: in *:$s:*) ;; *) if [ -z $cur ] || [ $cur = null ]; then cur=$s; else cur=$cur:$s; fi; settings put secure enabled_accessibility_services $cur;; esac"
if errorlevel 1 exit /b 1
"%ADB%" %ADB_TARGET_ARGS% shell settings put secure accessibility_enabled 1
if errorlevel 1 exit /b 1
echo Vol- 5 s launch shortcut enabled.
