@echo off
rem Signs one file in place with SSL.com's CodeSignTool (eSigner), as
rem rainyday's and railroad's Windows releases do. Used by build.ps1 for
rem sink.exe and sinkview.exe, and by Inno Setup (its "codesign" sign tool)
rem for Setup and the uninstaller.
rem   sign.cmd <file>
rem
rem The account comes from the environment, never from a file in the repo:
rem   ESIGNER_USERNAME, ESIGNER_PASSWORD   the SSL.com account
rem   ESIGNER_TOTP_SECRET                  for signing without a prompt
rem   ESIGNER_CREDENTIAL_ID                if the account has more than one
rem   CODESIGNTOOL_DIR                     default %USERPROFILE%\Code\CodeSignTool
setlocal
if "%~1"=="" (echo usage: sign.cmd ^<file^> & exit /b 2)
if not exist "%~1" (echo sign.cmd: %~1 not found & exit /b 2)
if "%ESIGNER_USERNAME%"=="" (echo sign.cmd: ESIGNER_USERNAME is not set & exit /b 2)
if "%ESIGNER_PASSWORD%"=="" (echo sign.cmd: ESIGNER_PASSWORD is not set & exit /b 2)

if "%CODESIGNTOOL_DIR%"=="" set "CODESIGNTOOL_DIR=%USERPROFILE%\Code\CodeSignTool"
set "CODE_SIGN_TOOL_PATH=%CODESIGNTOOL_DIR%"

set "CREDENTIAL="
if not "%ESIGNER_CREDENTIAL_ID%"=="" set "CREDENTIAL=-credential_id=%ESIGNER_CREDENTIAL_ID%"
set "TOTP="
if not "%ESIGNER_TOTP_SECRET%"=="" set "TOTP=-totp_secret=%ESIGNER_TOTP_SECRET%"

rem CodeSignTool doesn't reliably exit non-zero on failure, so its output is
rem checked for its success line.
set "LOG=%TEMP%\sink_sign_%RANDOM%.log"
call "%CODESIGNTOOL_DIR%\CodeSignTool.bat" sign -username="%ESIGNER_USERNAME%" -password="%ESIGNER_PASSWORD%" %CREDENTIAL% %TOTP% -input_file_path="%~f1" -override > "%LOG%" 2>&1
type "%LOG%"
findstr /c:"Code signed successfully" "%LOG%" >nul
set "RESULT=%ERRORLEVEL%"
del "%LOG%" >nul 2>&1
if not "%RESULT%"=="0" (echo sign.cmd: signing %~nx1 failed & exit /b 1)
exit /b 0
