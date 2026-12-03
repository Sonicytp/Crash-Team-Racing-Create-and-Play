@echo off
rem Create and Play: a content hub on this PC (http://127.0.0.1:8095), for testing or a LAN.
rem A public hub: see server\README.md.
cd /d "%~dp0..\.."
where py >nul 2>nul && (py -3 server\cnp_hub.py --host 127.0.0.1 --port 8095 & goto :eof)
python server\cnp_hub.py --host 127.0.0.1 --port 8095
pause
