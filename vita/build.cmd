@echo off
rem Builds the Vita VPK with the vitasdk/vitasdk Docker image (Docker Desktop must be running).
rem The whole repository is mounted: the game sources are in ..\src, the Vita layer here.
cd /d "%~dp0.."
docker run --rm -v "%cd%:/src" -w /src/vita vitasdk/vitasdk:latest sh scripts/build.sh %*
