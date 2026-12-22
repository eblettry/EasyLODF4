@echo off
rem Test build: normal LOD, but what you built in settlements (read from your newest save) is drawn bright pink.
"%~dp0EasyLODF4.exe" --canary-settlements %*
pause
