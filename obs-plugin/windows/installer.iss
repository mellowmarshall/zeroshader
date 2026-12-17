#ifndef MyAppVersion
  #define MyAppVersion "0.2.0"
#endif
#ifndef PluginStageDir
  #define PluginStageDir "..\..\stage-plugin"
#endif
#ifndef OutputDirPath
  #define OutputDirPath "..\.."
#endif

[Setup]
AppId={{8E92D6F0-39C1-4B6A-A8D1-9C4E12B5F0A1}
AppName=ZeroShader OBS Studio Plugin
AppVersion={#MyAppVersion}
AppPublisher=ZeroShader
AppPublisherURL=https://github.com/mellowmarshall/zeroshader
AppSupportURL=https://github.com/mellowmarshall/zeroshader/issues
DefaultDirName={commonappdata}\obs-studio\plugins\obs-zeroshader
DisableDirPage=yes
DisableProgramGroupPage=yes
LicenseFile=..\..\LICENSE
OutputDir={#OutputDirPath}
OutputBaseFilename=obs-zeroshader-windows-x64-installer
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
WizardStyle=modern

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Files]
Source: "{#PluginStageDir}\bin\64bit\obs-zeroshader.dll"; DestDir: "{app}\bin\64bit"; Flags: ignoreversion
Source: "{#PluginStageDir}\data\models\*.h264"; DestDir: "{app}\data\models"; Flags: ignoreversion

[Messages]
FinishedLabel=ZeroShader has been installed for OBS Studio.%n%nRestart OBS Studio, right-click any Camera or Media Source, and open Filters -> + -> ZeroShader H.264 CV.
