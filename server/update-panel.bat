@echo off
rem update-panel.bat - pulls the latest rotor panel from github
rem
rem only swaps rotor-panel.html. the controller, its calibration and the
rem running server are left alone, the server reads the panel fresh on
rem every page load so nothing needs restarting.
rem
rem first run also copies this script into C:\cw\rotor and puts an
rem "Update rotor panel" icon on the desktop. it keeps itself up to date too.

setlocal
set "DIR=C:\cw\rotor"
set "RAW=https://raw.githubusercontent.com/tristedw/rotor-controller/main/server"
set "NEW=%DIR%\rotor-panel.new"
set "NEWBAT=%DIR%\update-panel.new"
set "SELF=%DIR%\update-panel.bat"

if not exist "%DIR%\rotor-panel.html" (
    echo Can't find %DIR%\rotor-panel.html, nothing changed.
    goto done
)

rem live in C:\cw\rotor so the desktop icon always has something to point at
if /i not "%~f0"=="%SELF%" copy /y "%~f0" "%SELF%" >nul

rem desktop icon, made once. powershell is only used to write the shortcut.
if not exist "%DIR%\.shortcut-made" (
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$d=[Environment]::GetFolderPath('Desktop'); $s=(New-Object -ComObject WScript.Shell).CreateShortcut((Join-Path $d 'Update rotor panel.lnk')); $s.TargetPath='%SELF%'; $s.WorkingDirectory='%DIR%'; $s.IconLocation='%SystemRoot%\System32\shell32.dll,238'; $s.Description='Pull the latest rotor panel from GitHub'; $s.Save()" >nul 2>&1
    if not errorlevel 1 (
        echo.>"%DIR%\.shortcut-made"
        echo Put an "Update rotor panel" icon on the desktop.
    )
)

echo Downloading the latest panel from github...
curl.exe -fsSL --retry 2 -o "%NEW%" "%RAW%/rotor-panel.html?t=%RANDOM%%RANDOM%"
if errorlevel 1 (
    echo Download failed, nothing changed.
    del "%NEW%" 2>nul
    goto selfupdate
)

rem make sure it's the whole panel and not an error page or half a file
findstr /c:"<title>Rotor</title>" "%NEW%" >nul || goto bad
findstr /c:"</html>" "%NEW%" >nul || goto bad

fc /b "%NEW%" "%DIR%\rotor-panel.html" >nul
if not errorlevel 1 (
    echo Panel is already up to date.
    del "%NEW%"
    goto selfupdate
)

if not exist "%DIR%\rotor-panel.orig.html" copy /y "%DIR%\rotor-panel.html" "%DIR%\rotor-panel.orig.html" >nul
copy /y "%DIR%\rotor-panel.html" "%DIR%\rotor-panel.bak.html" >nul
move /y "%NEW%" "%DIR%\rotor-panel.html" >nul
echo Panel updated. Refresh the rotor page.
echo Previous one saved as rotor-panel.bak.html
goto selfupdate

:bad
echo Got something that isn't the panel, nothing changed.
del "%NEW%" 2>nul

:selfupdate
rem grab the newest copy of this script, swapped in after it finishes
del "%NEWBAT%" 2>nul
curl.exe -fsSL -o "%NEWBAT%" "%RAW%/update-panel.bat?t=%RANDOM%%RANDOM%" >nul 2>&1
if exist "%NEWBAT%" (
    findstr /c:"update-panel.bat - pulls the latest" "%NEWBAT%" >nul || del "%NEWBAT%"
)
if exist "%NEWBAT%" fc /b "%NEWBAT%" "%SELF%" >nul && del "%NEWBAT%"

:done
echo.
pause
rem (goto) leaves the script before the file under it gets replaced
if exist "%NEWBAT%" (goto) 2>nul & move /y "%NEWBAT%" "%SELF%" >nul
