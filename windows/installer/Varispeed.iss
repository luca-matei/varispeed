; Varispeed for Windows: Inno Setup script for VarispeedSetup.exe.
;   iscc /DBuildDir=<folder with VarispeedASIO.dll and Varispeed.exe> windows\installer\Varispeed.iss
#ifndef BuildDir
  #define BuildDir "..\..\build\windows\Release"
#endif
#ifndef AppVersion
  #define AppVersion "1.0.0"
#endif

[Setup]
AppId={{6B1F3C1E-6E58-4C0B-9F1B-6C0E7E4B9A11}
AppName=Varispeed
AppVersion={#AppVersion}
AppPublisher=Varispeed contributors
DefaultDirName={autopf}\Varispeed
DisableProgramGroupPage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
LicenseFile=..\..\LICENSE
SetupIconFile=..\app\varispeed.ico
UninstallDisplayIcon={app}\Varispeed.exe
OutputBaseFilename=VarispeedSetup
OutputDir=..\..\build\installer
WizardStyle=modern
CloseApplications=yes
MinVersion=10.0

[Tasks]
Name: startup; Description: "Start Varispeed when Windows starts"; Flags: unchecked

[Files]
Source: "{#BuildDir}\VarispeedASIO.dll"; DestDir: "{app}"; Flags: ignoreversion regserver restartreplace uninsrestartdelete
Source: "{#BuildDir}\Varispeed.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\vsasiohost.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"
Source: "..\README.md"; DestDir: "{app}"; DestName: "README.md"

[Icons]
Name: "{autoprograms}\Varispeed"; Filename: "{app}\Varispeed.exe"

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "Varispeed"; \
  ValueData: """{app}\Varispeed.exe"" --background"; Tasks: startup; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Varispeed"; Flags: uninsdeletekey

[Run]
Filename: "{app}\Varispeed.exe"; Description: "Open Varispeed"; Flags: nowait postinstall skipifsilent runasoriginaluser

[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/f /im Varispeed.exe"; Flags: runhidden; RunOnceId: "StopApp"
