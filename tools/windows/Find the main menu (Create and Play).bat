@echo off
rem Create and Play: reads the game's main menu layout (tools\cnp_menu_probe.py) so the Custom
rem Content button can be placed below Pit Stop. Nothing in the game folder changes.
cd /d "%~dp0..\.."
set /p GAME=Game folder (CUSA13795 with the 1.21 update merged): 
where py >nul 2>nul && (py -3 tools\cnp_menu_probe.py "%GAME%" --out cnp-menu-probe & pause & goto :eof)
python tools\cnp_menu_probe.py "%GAME%" --out cnp-menu-probe
pause
