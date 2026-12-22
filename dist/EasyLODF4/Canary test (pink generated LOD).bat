@echo off
rem Test build: normal LOD, but the LOD models lodlite generates for large objects are drawn bright pink.
"%~dp0EasyLODF4.exe" --canary-generated %*
pause
