@echo off
rem INSTALLER.cmd - first setup on a new PC, from the folder cloned from GitHub (double-click it).
rem Installs the tools (Python, LLVM-MinGW), the Python modules, builds Launcher.exe and opens it. The launcher then
rem asks for YOUR game (.nsp) and YOUR prod.keys; nothing of the game is in this repository.
cd /d "%~dp0"
echo == Outils (winget) ==
winget install -e --id Python.Python.3.12 --source winget --accept-source-agreements --accept-package-agreements
winget install -e --id MartinStorsjo.LLVM-MinGW.UCRT --source winget --accept-source-agreements --accept-package-agreements
echo == Modules Python ==
py -3 -m pip install -r requirements.txt
if errorlevel 1 (echo Echec de pip : relance INSTALLER.cmd dans une nouvelle fenetre. & pause & exit /b 1)
echo == Launcher ==
"%ProgramFiles%\Git\bin\bash.exe" tools/launcher/build.sh
if errorlevel 1 (echo Echec de la compilation du launcher. & pause & exit /b 1)
start "" "%~dp0Launcher.exe"
