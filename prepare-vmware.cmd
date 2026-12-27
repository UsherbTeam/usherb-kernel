@echo off
rem SPDX-License-Identifier: GPL-2.0-only
rem Use inbox Windows PowerShell. Pass the folder as data, outside PowerShell code.
setlocal EnableExtensions DisableDelayedExpansion
set "USHERB_FOLDER=%~dp0"
powershell.exe -NoLogo -NoProfile -NonInteractive -Command ^
  "$ErrorActionPreference = 'Stop';" ^
  "$root = $env:USHERB_FOLDER;" ^
  "$utf8 = [Text.UTF8Encoding]::new($false,$true);" ^
  "function Check-Idle {" ^
  "    foreach ($item in [IO.Directory]::EnumerateFileSystemEntries($root)) {" ^
  "        if ($item -match '\.(lck|vmss|vmsn)$|-[0-9]{6}\.vmdk$') {" ^
  "            throw 'Power off the VM and close VMware. Locks and snapshots are not supported.'" ^
  "        }" ^
  "    }" ^
  "};" ^
  "function Check-File($path) {" ^
  "    $f = [IO.FileInfo]::new($path);" ^
  "    if (!$f.Exists -or !$f.Length -or ($f.Attributes -band [IO.FileAttributes]::ReparsePoint)) {" ^
  "        throw ('Missing or unsafe file: ' + $path)" ^
  "    }" ^
  "};" ^
  "function Write-Local($path,$text,$update) {" ^
  "    $temp = [IO.Path]::Combine($root,[IO.Path]::GetRandomFileName());" ^
  "    $file = [IO.File]::Open($temp,'CreateNew','Write','None');" ^
  "    try {" ^
  "        try {" ^
  "            $bytes = $utf8.GetBytes($text);" ^
  "            $file.Write($bytes,0,$bytes.Length)" ^
  "        } finally { $file.Dispose() };" ^
  "        if ($update) { [IO.File]::Replace($temp,$path,[NullString]::Value) }" ^
  "        else { [IO.File]::Move($temp,$path) }" ^
  "    } finally { [IO.File]::Delete($temp) }" ^
  "};" ^
  "Check-Idle;" ^
  "$vm = $root + 'Usherb.vmx';" ^
  "$source = $vm + '.in';" ^
  "$record = $root + 'Usherb.iso-path';" ^
  "$iso = $root + 'install.iso';" ^
  "foreach ($name in 'install.iso','Usherb.vmx.in','Usherb.vmdk','Packages.vmdk','Usherb-flat.vmdk','Packages-flat.vmdk') {" ^
  "    Check-File ($root + $name)" ^
  "};" ^
  "$disk = [IO.FileInfo]::new($root + 'Usherb-flat.vmdk');" ^
  "if ($disk.Length -ne 160MB -or [IO.FileInfo]::new($root + 'Packages-flat.vmdk').Length -ne 65MB) {" ^
  "    throw 'Unexpected virtual disk size.'" ^
  "};" ^
  "$update = [IO.File]::Exists($vm) -or [IO.File]::Exists($record);" ^
  "$previous = '@INSTALL_ISO@';" ^
  "if ($update) {" ^
  "    Check-File $vm;" ^
  "    Check-File $record;" ^
  "    $source = $vm;" ^
  "    $previous = [IO.File]::ReadAllText($record,$utf8)" ^
  "} else {" ^
  "    $diskFile = $disk.OpenRead();" ^
  "    try {" ^
  "        $label = [byte[]]::new(18);" ^
  "        if ($diskFile.Read($label,0,18) -ne 18 -or [Text.Encoding]::ASCII.GetString($label) -cne 'USHERB-VM-TARGET-1') {" ^
  "            throw 'No managed VMX beside this disk. Restore your original configuration.'" ^
  "        }" ^
  "    } finally { $diskFile.Dispose() }" ^
  "};" ^
  "$text = [IO.File]::ReadAllText($source,$utf8);" ^
  "$fields = @{ '.encoding'='UTF-8'; 'ide0:0.fileName'='Usherb.vmdk'; 'ide0:1.fileName'='Packages.vmdk'; 'ide1:0.deviceType'='cdrom-image'; 'ide1:0.fileName'=$previous };" ^
  "foreach ($name in $fields.Keys) {" ^
  "    $pattern = '(?im)^[ \t]*' + [regex]::Escape($name) + '[ \t]*=[ \t]*([^\r\n]*)';" ^
  "    $rows = [regex]::Matches($text,$pattern);" ^
  "    if ($rows.Count -ne 1 -or $rows[0].Groups[1].Value.TrimEnd() -cne ([string][char]34 + $fields[$name] + [char]34)) {" ^
  "        throw 'Unexpected VMX or a custom ISO. Configuration left unchanged.'" ^
  "    };" ^
  "    if ($name -eq 'ide1:0.fileName') { $cd = $rows[0].Groups[1] }" ^
  "};" ^
  "if ($previous -cne $iso) {" ^
  "    $updated = $text.Remove($cd.Index,$cd.Length).Insert($cd.Index,([string][char]34 + $iso + [char]34));" ^
  "    Check-Idle;" ^
  "    Write-Local $vm $updated $update;" ^
  "    Write-Local $record $iso $update" ^
  "};" ^
  "Write-Host 'Ready. Open Usherb.vmx in VMware Workstation.'"
set "status=%errorlevel%"
if not defined CI pause
exit /b %status%
