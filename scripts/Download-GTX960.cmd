@echo off
rem SPDX-License-Identifier: MPL-2.0
setlocal
pushd "%~dp0" || exit /b 1
echo GTX 960 firmware for AmigaOS
echo Output folder is "%CD%"
if not exist "Get-GM206.py" goto extract
py -3 -I -c "import sys" >nul 2>nul
if errorlevel 1 goto python
py -3 -I "Get-GM206.py"
goto done
:python
python -I -c "import sys" >nul 2>nul
if errorlevel 1 goto missing
python -I "Get-GM206.py"
goto done
:missing
echo Please install Python 3 for Windows with the Python launcher enabled.
goto done
:extract
echo Please extract the entire ZIP to a folder before running this file.
:done
popd
pause
