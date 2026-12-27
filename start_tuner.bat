@echo off
set "PY=%USERPROFILE%\miniconda3\pythonw.exe"
if not exist "%PY%" set "PY=C:\Espressif\tools\python\v6.0.2\venv\Scripts\pythonw.exe"
if not exist "%PY%" set "PY=pythonw.exe"
start "" "%PY%" "%~dp0blmusic_tuner.pyw"
