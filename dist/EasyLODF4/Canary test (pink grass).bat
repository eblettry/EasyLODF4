@echo off
rem Test build: normal LOD, but the grass billboards are drawn bright pink.
"%~dp0EasyLODF4.exe" --canary-grass %*
pause
