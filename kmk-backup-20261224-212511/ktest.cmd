@echo off
setlocal
set "KTEST_PY="
if exist "C:\Users\Administrator\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe" set "KTEST_PY=C:\Users\Administrator\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe"
if not defined KTEST_PY (for /f "delims=" %%P in ('py -3 -c "import sys;print(sys.executable)" 2^>nul') do set "KTEST_PY=%%P")
if not defined KTEST_PY (for /f "delims=" %%P in ('where python 2^>nul') do if not defined KTEST_PY set "KTEST_PY=%%P")
if not defined KTEST_PY (echo ktest: Python 3 not found 1>&2 & exit /b 2)
"%KTEST_PY%" "%~dp0ktest.py" %*
