@echo off
rem Signs one file in place with Azure Artifact Signing, through SignTool and
rem Microsoft's Artifact Signing client (its "dlib"). Used by build.ps1 for
rem sink.exe and sinkview.exe, and by Inno Setup (its "codesign" sign tool)
rem for Setup and the uninstaller.
rem   sign.cmd <file>
rem
rem Which account and certificate profile: signing.json beside this file.
rem Who is signing: whoever is signed in to the Azure CLI (az login), who
rem needs the Artifact Signing Certificate Profile Signer role on the
rem account. No password or key is kept anywhere. signing.json allows the
rem Azure CLI sign-in alone, so signing never stops for a sign-in window.
rem
rem Needs, once per machine:
rem   the Windows SDK's signtool.exe (Visual Studio installs it)
rem   the .NET 10 runtime (x64), which the dlib runs on
rem   the Microsoft.ArtifactSigning.Client NuGet package, unpacked; its
rem     folder is ARTIFACT_SIGNING_CLIENT, by default
rem     %USERPROFILE%\Code\ArtifactSigningClient\pkg
setlocal
if "%~1"=="" (echo usage: sign.cmd ^<file^> & exit /b 2)
if not exist "%~1" (echo sign.cmd: %~1 not found & exit /b 2)

if "%ARTIFACT_SIGNING_CLIENT%"=="" set "ARTIFACT_SIGNING_CLIENT=%USERPROFILE%\Code\ArtifactSigningClient\pkg"
set "DLIB=%ARTIFACT_SIGNING_CLIENT%\bin\x64\Azure.CodeSigning.Dlib.dll"
if not exist "%DLIB%" (echo sign.cmd: the Artifact Signing client is not at %ARTIFACT_SIGNING_CLIENT% & exit /b 2)

rem The newest x64 SignTool in the Windows SDK.
set "SIGNTOOL="
for /d %%d in ("%ProgramFiles(x86)%\Windows Kits\10\bin\10.*") do if exist "%%d\x64\signtool.exe" set "SIGNTOOL=%%d\x64\signtool.exe"
if "%SIGNTOOL%"=="" (echo sign.cmd: signtool.exe not found in the Windows SDK & exit /b 2)

rem Timestamped, so the signature stays good after the certificate's few
rem days of validity are up.
"%SIGNTOOL%" sign /q /fd SHA256 /tr "http://timestamp.acs.microsoft.com" /td SHA256 /dlib "%DLIB%" /dmdf "%~dp0signing.json" "%~f1"
if errorlevel 1 (echo sign.cmd: signing %~nx1 failed & exit /b 1)
exit /b 0
