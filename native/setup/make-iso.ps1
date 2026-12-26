# 把安装器放进自己的系统 ISO，生成一个新的 ISO。原来的 ISO 只读，不会改动。
#
# 先用 JYPE 项目的 build\make_disc.py 把新的 JYPE 换进原版或定制 ISO，再把得到的 ISO 交给本脚本。它会：
#   1. 把根目录的 setup.exe 换成我们的 setup.exe（sources 里微软自己的安装程序不动），autorun.inf 指向它
#   2. 把安装器加进 boot.wim 里的 JYPE（X:\Tools\JYInstaller），桌面和开始菜单各有一个图标
#   3. 在光盘里加一个 \JYPE\Startup.cmd：进入 JYPE 后自动打开安装器，不再打开 WinNTSetup
#
# 用法（以管理员身份打开 PowerShell，修改 boot.wim 需要管理员）：
#   .\make-iso.ps1 -Iso D:\ISO\ZFY_OS_ALPHA_JYPE.iso -Out D:\ISO\ZFY_OS_ALPHA_JY.iso
#
# 成功标志：最后一行显示「完成：<新 ISO 的路径>」。
# boot.wim 不是 JYPE 时：旧的 Win10XPE（用 Pecmd 启动）只加桌面图标；其他的保持原样，只替换 setup.exe。
param(
    [Parameter(Mandatory = $true)][string]$Iso,        # .iso 文件，或已经打开的光盘盘符，例如 E:\
    [Parameter(Mandatory = $true)][string]$Out,        # 新 ISO，不能已经存在
    [string]$Setup = (Join-Path $PSScriptRoot 'setup.exe'),
    [string]$Work = (Join-Path ([IO.Path]::GetTempPath()) ('jyiso-' + [guid]::NewGuid().ToString('N').Substring(0, 8))),
    [string]$IconName = 'JY 系统安装器',
    [switch]$KeepBootWim                               # 不改 boot.wim，这时不需要管理员
)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System; using System.IO; using System.Runtime.InteropServices; using System.Runtime.InteropServices.ComTypes;
public static class JyIso {
    [DllImport("shlwapi.dll", CharSet = CharSet.Unicode, PreserveSig = false)]
    static extern void SHCreateStreamOnFileEx(string file, uint mode, uint attributes, bool create, IStream template, out IStream stream);
    public static object Open(string file) { IStream s; SHCreateStreamOnFileEx(file, 0x20, 0, false, null, out s); return s; }   // read, shared
    // BIOS and UEFI boot in one image. PowerShell cannot pass this array itself, and would wrap the objects in it.
    public static void SetBoot(object image, object first, object second) {
        var options = second == null ? new object[] { first } : new object[] { first, second };
        image.GetType().InvokeMember("BootImageOptionsArray", System.Reflection.BindingFlags.SetProperty, null, image, new object[] { options });
    }
    public static void Save(object source, string file, long total) {
        var stream = (IStream)source; var buffer = new byte[4 << 20]; IntPtr count = Marshal.AllocHGlobal(4); long done = 0; int shown = 0;
        try {
            using (var f = new FileStream(file, FileMode.CreateNew, FileAccess.Write))
                while (true) {
                    stream.Read(buffer, buffer.Length, count);
                    int n = Marshal.ReadInt32(count);
                    if (n <= 0) break;
                    f.Write(buffer, 0, n);
                    done += n;
                    int percent = total > 0 ? (int)(done * 100 / total) : 0;
                    if (percent / 10 != shown) { shown = percent / 10; Console.WriteLine("  已写入 " + percent + "%"); }
                }
        } finally { Marshal.FreeHGlobal(count); }
    }
}
'@

function Say([string]$text) { Write-Host $text }

function Invoke-Dism([string[]]$Arguments) {
    $text = & "$env:SystemRoot\System32\dism.exe" /English $Arguments
    if ($LASTEXITCODE -ne 0) { throw "DISM 失败（$LASTEXITCODE）：$(($text | Where-Object { $_ }) -join ' ')" }
}

# 0x8664 = 64 位，0x14C = 32 位。看文件本身，不受系统语言影响。
function Get-Machine([string]$File) {
    $b = New-Object byte[] 4096
    $f = [IO.File]::OpenRead($File)
    try { [void]$f.Read($b, 0, $b.Length) } finally { $f.Dispose() }
    [BitConverter]::ToUInt16($b, [BitConverter]::ToInt32($b, 60) + 4)
}

# 改一个文本文件：先去掉含 $Old 的行（重复运行不会加两次），再在匹配 $After 的行后面插入 $New；
# $After 为空则加在末尾。编码和换行保持原样。
function Add-Lines([string]$File, [string]$Old, [string]$After, [string[]]$New) {
    $bytes = [IO.File]::ReadAllBytes($File)
    $skip = 0
    if ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFF -and $bytes[1] -eq 0xFE) { $encoding = New-Object Text.UnicodeEncoding($false, $true); $skip = 2 }
    elseif ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB) { $encoding = New-Object Text.UTF8Encoding($true); $skip = 3 }
    else {
        $encoding = New-Object Text.UTF8Encoding($false, $true)
        try { [void]$encoding.GetString($bytes) } catch { $encoding = [Text.Encoding]::GetEncoding(936) }
    }
    $text = $encoding.GetString($bytes, $skip, $bytes.Length - $skip)
    $newline = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $lines = [Collections.Generic.List[string]]($text -split "`r?`n")
    [void]$lines.RemoveAll([Predicate[string]] { param($l) $l.Contains($Old) })
    if ($After) {
        $at = $lines.FindIndex([Predicate[string]] { param($l) $l -match $After })
        if ($at -lt 0) { throw "$(Split-Path $File -Leaf) 里没有找到放图标的位置。请用 -KeepBootWim 跳过，再手动加入" }
        $lines.InsertRange($at + 1, $New)
    } else {
        while ($lines.Count -and -not $lines[$lines.Count - 1].Trim()) { $lines.RemoveAt($lines.Count - 1) }
        $lines.AddRange($New)
        $lines.Add('')
    }
    $body = $encoding.GetBytes($lines -join $newline)
    $f = [IO.File]::Open($File, 'Create')
    try { if ($skip) { $f.Write($bytes, 0, $skip) }; $f.Write($body, 0, $body.Length) } finally { $f.Dispose() }
}

# 返回 'JYPE'、'Pecmd' 表示已经放进去；空表示不认识这个 PE，没有改动。
function Add-ToPe([string]$Wim, [string]$Files) {
    $header = New-Object byte[] 208
    $f = [IO.File]::OpenRead($Wim)
    try { [void]$f.Read($header, 0, 208) } finally { $f.Dispose() }
    $index = [Math]::Max(1, [BitConverter]::ToInt32($header, 120))     # 光盘自己启动的那一个
    $mount = Join-Path $Work 'mount'
    [void][IO.Directory]::CreateDirectory($mount)
    [void][IO.Directory]::CreateDirectory("$Work\scratch")
    Say "  打开 boot.wim（映像 $index）"
    Invoke-Dism "/Mount-Image", "/ImageFile:$Wim", "/Index:$index", "/MountDir:$mount", "/ScratchDir:$Work\scratch"
    $commit = $false
    try {
        $jype = "$mount\JYPE\shortcuts.txt"
        $pecmd = "$mount\Windows\System32\Pecmd.ini"
        if (Test-Path -LiteralPath $jype) { $kind = 'JYPE'; $to = "$mount\Tools\JYInstaller" }
        elseif (Test-Path -LiteralPath $pecmd) { $kind = 'Pecmd'; $to = "$mount\Program Files\JYInstaller" }
        else { return '' }
        $machine = Get-Machine "$mount\Windows\System32\ntdll.dll"
        if ($machine -eq 0x8664) { $from = $Files } elseif ($machine -eq 0x14C) { $from = "$Files\x86" } else { throw 'boot.wim 不是 32 位或 64 位的 x86 系统' }
        [void][IO.Directory]::CreateDirectory($to)
        Get-ChildItem -LiteralPath $from -File | Copy-Item -Destination $to -Force
        if ($kind -eq 'JYPE') {
            Add-Lines $jype '\JYInstaller\jy_install_gui.exe' '' "DS | 系统安装\$IconName | X:\Tools\JYInstaller\jy_install_gui.exe"
        } else {
            Add-Lines $pecmd '\JYInstaller\jy_install_gui.exe' '^\s*_SUB\s+Shortcuts\s*$' ('Desktop', 'Programs' | ForEach-Object { "LINK %$_%\$IconName,%ProgramFiles%\JYInstaller\jy_install_gui.exe" })
        }
        $commit = $true
        return $kind
    } finally {
        Say $(if ($commit) { '  保存 boot.wim' } else { '  关闭 boot.wim，不保存' })
        Invoke-Dism "/Unmount-Image", "/MountDir:$mount", $(if ($commit) { '/Commit' } else { '/Discard' }), "/ScratchDir:$Work\scratch"
    }
}

# 原样取出 ISO 的启动映像（El Torito）。不用光盘里的 efisys.bin：JYPE 换过的盘用的是另一个（2023 签名）。
function Get-BootImages([string]$Source) {
    $f = New-Object IO.FileStream($Source, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    try {
        function Read-At([long]$Sector, [int]$Bytes) {
            $b = New-Object byte[] ([Math]::Ceiling($Bytes / 2048) * 2048)      # 直接读光驱时必须按整个扇区读
            [void]$f.Seek($Sector * 2048, 'Begin')
            for ($n = 0; $n -lt $b.Length; $n += $got) { $got = $f.Read($b, $n, $b.Length - $n); if ($got -le 0) { throw 'ISO 不完整' } }
            , $b
        }
        $record = Read-At 17 2048
        if ([Text.Encoding]::ASCII.GetString($record, 7, 23) -ne 'EL TORITO SPECIFICATION') { return }
        $catalog = Read-At ([BitConverter]::ToUInt32($record, 71)) 2048
        $platform = [int]$catalog[1]
        for ($at = 32; $at -lt 2048; $at += 32) {
            if ($catalog[$at] -in 0x90, 0x91) { $platform = [int]$catalog[$at + 1]; continue }        # 下一组的开头
            if ($catalog[$at] -ne 0x88) { continue }
            $sector = [BitConverter]::ToUInt32($catalog, $at + 8)
            $size = [BitConverter]::ToUInt16($catalog, $at + 6) * 512
            if ($platform -eq 0) { $size = [Math]::Max($size, 4096) }                                  # etfsboot.com
            else {                                                                                     # FAT 映像，大小以它自己记的为准
                $fat = Read-At $sector 2048
                $count = [int][BitConverter]::ToUInt16($fat, 19)
                if (-not $count) { $count = [BitConverter]::ToInt32($fat, 32) }
                $size = [Math]::Max($size, $count * [BitConverter]::ToUInt16($fat, 11))
            }
            if ($platform -notin 0, 0xEF -or $size -gt 64MB) { throw "不认识的启动映像（平台 $platform，$size 字节）" }
            $file = "$Work\boot-$platform.bin"
            [IO.File]::WriteAllBytes($file, (Read-At $sector $size))
            [pscustomobject]@{ Platform = $platform; File = $file }
        }
    } finally { $f.Dispose() }
}

# ---- 检查 ----
$Setup = (Resolve-Path -LiteralPath $Setup).Path
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)
if (Test-Path -LiteralPath $Out) { throw "$Out 已经存在。请换个名字，或先自己删除它" }
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin -and -not $KeepBootWim) { throw '修改 boot.wim 需要管理员权限。请以管理员身份打开 PowerShell 再运行' }

$mounted = $null
[void][IO.Directory]::CreateDirectory($Work)
try {
    if ($Iso -match '^[A-Za-z]:\\?$') { $root = $Iso.Substring(0, 2) + '\' }
    else {
        $mounted = (Resolve-Path -LiteralPath $Iso).Path
        $letter = (Mount-DiskImage -ImagePath $mounted -Access ReadOnly -PassThru | Get-Volume).DriveLetter
        if (-not $letter) { throw 'ISO 已打开，但没有盘符' }
        $root = "${letter}:\"
    }
    if (-not (Get-ChildItem -Path "${root}sources\install.*" -Include install.wim, install.esd, install.swm)) { throw "$root 里没有 sources\install.wim、install.esd 或 install.swm" }
    $volume = New-Object IO.DriveInfo $root
    $size = $volume.TotalSize
    $free = (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($Out))).AvailableFreeSpace
    if ($free -lt $size + 1GB) { throw ('放新 ISO 的盘空间不够：需要 {0:N1} GB，可用 {1:N1} GB' -f (($size + 1GB) / 1GB), ($free / 1GB)) }

    $replace = [ordered]@{ 'setup.exe' = $Setup }      # 光盘里的路径 -> 新文件
    $autorun = "$Work\autorun.inf"
    [IO.File]::WriteAllText($autorun, "[AutoRun]`r`nopen=setup.exe`r`nicon=setup.exe,0`r`n", [Text.Encoding]::ASCII)
    $replace['autorun.inf'] = $autorun

    # ---- boot.wim ----
    if (-not $KeepBootWim) {
        if (-not (Test-Path -LiteralPath "${root}sources\boot.wim")) { throw '光盘里没有 sources\boot.wim' }
        Say '第 1 步，共 2 步：把安装器放进 boot.wim'
        $wim = "$Work\boot.wim"
        Copy-Item -LiteralPath "${root}sources\boot.wim" -Destination $wim
        [IO.File]::SetAttributes($wim, 'Normal')
        $files = "$Work\files"
        $p = Start-Process -FilePath $Setup -ArgumentList "--extract `"$files`"" -Wait -PassThru
        if ($p.ExitCode -ne 0 -or -not (Test-Path -LiteralPath "$files\jy_install_gui.exe")) { throw "$Setup 不完整，请重新复制" }
        $kind = Add-ToPe $wim $files
        if ($kind) { $replace['sources\boot.wim'] = $wim; Say "  已加入，桌面图标叫「$IconName」" }
        else { Say '  不认识这个 boot.wim，保持原样' }
        if ($kind -eq 'Pecmd') { Say '  注意：这是旧的 PE，不是新的 JYPE。要用新的，请先对原来的 ISO 运行 JYPE 的 make_disc.py' }
        if ($kind -eq 'JYPE') {
            if (Test-Path -LiteralPath "${root}JYPE\Startup.cmd") { Say '  光盘里已经有 \JYPE\Startup.cmd，保持原样：安装器会不会自动打开由它决定' }
            else {
                # JYPE 见到这个文件就运行它，不再打开 WinNTSetup，也不再自己检查空硬盘，所以由 --check-disks 先替它检查
                $startup = "$Work\Startup.cmd"
                [IO.File]::WriteAllText($startup, "@start `"`" X:\Tools\JYInstaller\jy_install_gui.exe --check-disks`r`n", [Text.Encoding]::ASCII)
                $replace['JYPE\Startup.cmd'] = $startup
                Say '  进入 JYPE 后会自动打开安装器'
            }
        }
    }

    # ---- 新 ISO ----
    Say '第 2 步，共 2 步：生成新的 ISO'
    $image = New-Object -ComObject IMAPI2FS.MsftFileSystemImage
    $image.FileSystemsToCreate = 4                     # 只用 UDF，单个文件可以超过 4 GB
    $image.UDFRevision = 0x102
    $image.FreeMediaBlocks = 0                         # 不限制大小
    $image.VolumeName = $volume.VolumeLabel
    $image.WorkingDirectory = $Work
    $boot = @()
    foreach ($b in Get-BootImages $(if ($mounted) { $mounted } else { "\\.\$($root.Substring(0, 2))" })) {
        $o = New-Object -ComObject IMAPI2FS.BootOptions
        $o.PlatformId = $b.Platform
        $o.AssignBootImage([JyIso]::Open($b.File))
        $o.Emulation = 0                               # 要在载入之后设：1.44 MB 的映像会被自动当成软盘
        $boot += $o
    }
    if (-not $boot) { throw '原来的 ISO 不能启动，没有可以照搬的启动信息' }
    [JyIso]::SetBoot($image, $boot[0], $(if ($boot.Count -gt 1) { $boot[1] }))
    $image.Root.AddTree($root, $false)
    foreach ($name in $replace.Keys) {
        $folder = Split-Path $name
        if ($folder -and $image.Exists("\$folder") -eq 0) { $image.Root.AddDirectory("\$folder") }
        if ($image.Exists("\$name") -ne 0) { $image.Root.Remove("\$name") }      # 光盘里的路径以 \ 开头
        $image.Root.AddFile("\$name", [JyIso]::Open($replace[$name]))
    }
    $result = $image.CreateResultImage()
    try { [JyIso]::Save($result.ImageStream, $Out, [long]$result.BlockSize * $result.TotalBlocks) }
    catch { if (Test-Path -LiteralPath $Out) { Remove-Item -LiteralPath $Out }; throw }

    # ---- 核对 ----
    Say '核对新的 ISO'
    $expect = @{}
    Get-ChildItem -LiteralPath $root -Recurse -File -Force | ForEach-Object { $expect[$_.FullName.Substring(3).ToLowerInvariant()] = $_.Length }
    foreach ($name in $replace.Keys) { $expect[$name.ToLowerInvariant()] = (Get-Item -LiteralPath $replace[$name]).Length }
    $new = "$((Mount-DiskImage -ImagePath $Out -Access ReadOnly -PassThru | Get-Volume).DriveLetter):\"
    try {
        $found = @{}
        Get-ChildItem -LiteralPath $new -Recurse -File -Force | ForEach-Object { $found[$_.FullName.Substring(3).ToLowerInvariant()] = $_.Length }
        $bad = @($expect.Keys | Where-Object { $found[$_] -ne $expect[$_] }) + @($found.Keys | Where-Object { -not $expect.ContainsKey($_) })
        if ($bad) { throw "新 ISO 与原来的不一致：$(($bad | Select-Object -First 5) -join '、')" }
        foreach ($name in $replace.Keys) {
            if ((Get-FileHash -LiteralPath ($new + $name)).Hash -ne (Get-FileHash -LiteralPath $replace[$name]).Hash) { throw "新 ISO 里的 $name 不正确" }
        }
        Say "  $($found.Count) 个文件，除了换掉或新加的 $($replace.Count) 个，其余名称和大小都与原来一致"
    } finally { [void](Dismount-DiskImage -ImagePath $Out) }
    Say ('完成：{0}（{1:N2} GB）' -f $Out, ((Get-Item -LiteralPath $Out).Length / 1GB))
} finally {
    if ($mounted) { [void](Dismount-DiskImage -ImagePath $mounted) }
    $image = $result = $boot = $o = $null
    [GC]::Collect(); [GC]::WaitForPendingFinalizers()   # 释放 IMAPI 打开的文件，才能删除临时文件夹
    Remove-Item -LiteralPath $Work -Recurse -Force -ErrorAction SilentlyContinue
    if (Test-Path -LiteralPath $Work) { Say "临时文件夹没有删干净，可以自己删除：$Work" }
}
