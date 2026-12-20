@echo off
rem update-panel.bat - pulls the latest rotor panel from github
rem
rem only swaps rotor-panel.html. the controller, its calibration and the
rem running server are left alone, the server reads the panel fresh on
rem every page load so nothing needs restarting.

setlocal
set "DIR=C:\cw\rotor"
set "URL=https://raw.githubusercontent.com/tristedw/rotor-controller/main/server/rotor-panel.html"
set "NEW=%DIR%\rotor-panel.new"

if not exist "%DIR%\rotor-panel.html" (
    echo Can't find %DIR%\rotor-panel.html, nothing changed.
    goto done
)

echo Downloading the latest panel from github...
curl.exe -fsSL --retry 2 -o "%NEW%" "%URL%?t=%RANDOM%%RANDOM%"
if errorlevel 1 (
    echo Download failed, nothing changed.
    del "%NEW%" 2>nul
    goto done
)

rem make sure it's the whole panel and not an error page or half a file
findstr /c:"<title>Rotor</title>" "%NEW%" >nul || goto bad
findstr /c:"</html>" "%NEW%" >nul || goto bad

fc /b "%NEW%" "%DIR%\rotor-panel.html" >nul
if not errorlevel 1 (
    echo Already up to date.
    del "%NEW%"
    goto done
)

if not exist "%DIR%\rotor-panel.orig.html" copy /y "%DIR%\rotor-panel.html" "%DIR%\rotor-panel.orig.html" >nul
copy /y "%DIR%\rotor-panel.html" "%DIR%\rotor-panel.bak.html" >nul
move /y "%NEW%" "%DIR%\rotor-panel.html" >nul
echo Panel updated. Refresh the rotor page.
echo Previous one saved as rotor-panel.bak.html
goto done

:bad
echo Got something that isn't the panel, nothing changed.
del "%NEW%" 2>nul

:done
endlocal
pause
