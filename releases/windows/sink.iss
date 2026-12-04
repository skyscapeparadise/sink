; sink's Windows installer (Inno Setup 6), as rainyday's and railroad's are.
; The counterpart of the macOS sink.dmg: sink.exe and what it runs with, a
; Start menu entry, and, when WinSparkle runs it with an update, a quiet
; reinstall that opens sink again afterwards.
;
; Installs for the current user by default, into
; %LOCALAPPDATA%\Programs\Rain Multimedia\sink, with no administrator prompt,
; so updates need none either. The first page offers all users instead
; (Program Files, an administrator prompt then and for each update); later
; installs, updates included, keep whichever was chosen.
;
; Built by releases/windows/build.ps1, which passes these defines:
;   Version    0.14.1, from CMakeLists.txt; also Setup's own file version,
;              which releases/publish_update.sh reads for the update feed
;   Stage      folder with everything that goes in the app folder
;   Art        folder with wizard_<percent>.bmp and small_<percent>.bmp
;   Icon       windows\sink.ico
;   OutputDir  where the installer goes
;   Sign       defined to sign Setup and the uninstaller with the "codesign"
;              sign tool (ISCC /S, set by build.ps1)

#ifndef Version
  #error Build this with releases/windows/build.ps1
#endif

#define Product "sink"
#define Publisher "Rain Multimedia"
#define Sizes(Prefix) Art + "\" + Prefix + "_100.bmp," + Art + "\" + Prefix + "_125.bmp," + \
                      Art + "\" + Prefix + "_150.bmp," + Art + "\" + Prefix + "_175.bmp," + \
                      Art + "\" + Prefix + "_200.bmp," + Art + "\" + Prefix + "_225.bmp," + \
                      Art + "\" + Prefix + "_250.bmp"

[Setup]
; Never change: Windows recognises upgrades and the uninstaller by it. The
; bundle ID, as on macOS.
AppId=com.rainmultimedia.sink
AppName={#Product}
AppVersion={#Version}
AppVerName={#Product} {#Version}
AppPublisher={#Publisher}
AppPublisherURL=https://github.com/skyscapeparadise/sink
AppSupportURL=https://github.com/skyscapeparadise/sink/issues
VersionInfoVersion={#Version}
VersionInfoCompany={#Publisher}
VersionInfoDescription={#Product} installer
VersionInfoProductName={#Product}

PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Windows 10 1809: the first with ConPTY.
MinVersion=10.0.17763

DefaultDirName={autopf}\{#Publisher}\{#Product}
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableWelcomePage=no
DisableReadyPage=yes

WizardStyle=modern
WizardImageFile={#Sizes("wizard")}
WizardSmallImageFile={#Sizes("small")}
WizardImageStretch=yes
SetupIconFile={#Icon}
UninstallDisplayIcon={app}\sink.exe
UninstallDisplayName={#Product}

OutputDir={#OutputDir}
OutputBaseFilename={#Product}_windows_{#Version}
Compression=lzma2/max
SolidCompression=yes

; sink, and the shells' consoles (OpenConsole.exe), hold their files open.
CloseApplications=yes
RestartApplications=no

#ifdef Sign
SignTool=codesign
SignedUninstaller=yes
#endif

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Messages]
WelcomeLabel2=This will install [name/ver] on your computer.%n%nIf sink is open, it will be closed, along with the shells running in it.

[Tasks]
Name: "desktopicon"; Description: "Put a sink shortcut on the desktop"; Flags: unchecked

[InstallDelete]
; Whatever an older version had that this one doesn't (a renamed DLL, say):
; the app folder is sink's alone.
Type: filesandordirs; Name: "{app}\*"

[Files]
Source: "{#Stage}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\sink"; Filename: "{app}\sink.exe"
Name: "{autodesktop}\sink"; Filename: "{app}\sink.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\sink.exe"; Description: "Open sink"; Flags: nowait postinstall skipifsilent
; An update: WinSparkle closed sink to run this quietly (publish_update.sh's
; installer arguments), so open it again.
Filename: "{app}\sink.exe"; Flags: nowait runasoriginaluser; Check: WizardSilent

[UninstallDelete]
; The app folder, whatever sink left in it. Settings, themes and shell
; integration in %APPDATA%\sink are yours and stay.
Type: filesandordirs; Name: "{app}"

[Registry]
; WinSparkle's settings for this user (whether to check, when it last did, a
; version skipped) go on uninstall. Setup creates none of these keys. The
; uninstaller works through these from the last up, so the innermost key
; comes last: it goes first, and then its parents, if that left them empty.
Root: HKCU; Subkey: "Software\{#Publisher}"; Flags: uninsdeletekeyifempty dontcreatekey
Root: HKCU; Subkey: "Software\{#Publisher}\{#Product}"; Flags: uninsdeletekeyifempty dontcreatekey
Root: HKCU; Subkey: "Software\{#Publisher}\{#Product}\WinSparkle"; Flags: uninsdeletekey dontcreatekey
