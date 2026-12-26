# 仅在 VMware 测试虚拟机内运行。生成 JY-PE-TASK 1 任务文件（UEFI + 保留原系统）。
# 本脚本只读取分区身份和载荷摘要，唯一的写入是任务文件本身；
# 为采集 EFI 系统分区身份，会临时给它分配盘符并在结束时移除。
#Requires -RunAsAdministrator
param(
    [Parameter(Mandatory = $true)][string]$Wim,          # 例如 C:\JY\install.wim（不能在目标分区上）
    [string]$Target = '',                                # 将被格式化的分区盘符，例如 T:
    [int]$CarveGiB = 0,                                  # 不写 -Target 时：从当前系统的分区末尾分出这么多 GiB，新建分区来安装
    [int]$Index = 1,
    [ValidateSet('x64', 'x86')][string]$Architecture = 'x64',
    [string]$Keep = $env:SystemDrive,                    # 要保留的现有 Windows，默认当前系统盘
    [string]$Label = 'ZFY OS',
    [int]$RequiredGiB = 38,
    [string]$Id = ('vmtest-' + (Get-Date -Format 'yyyyMMdd-HHmmss')),
    [switch]$BypassWin11Checks,                          # 向新系统写入跳过 Win11 硬件限制的设置
    [ValidateSet('Legacy', 'Standard')][string]$BootMenu = 'Legacy',   # 启动菜单样式：传统文字菜单（默认）或 Windows 图形菜单
    [string]$BootName = '',                                 # 新系统在启动菜单中的名称；留空则用镜像自带的名称
    [string]$BootLocale = '',                               # 新系统启动项的语言，例如 zh-CN（bcdboot 默认写 en-us）
    [switch]$AllowEncrypted,                                # 目标分区已用 BitLocker 加密但已解锁时，不先解密，直接清空
    [switch]$CopyDrivers,                                   # 把当前系统的第三方驱动装进新系统（位数必须相同）
    [string]$Out
)
$ErrorActionPreference = 'Stop'
$tools = if ([Environment]::Is64BitOperatingSystem) { $PSScriptRoot } else { Join-Path $PSScriptRoot 'x86' }   # 32 位 Windows 用 32 位程序

function Normalize-Drive([string]$d) {
    $d = $d.Trim().TrimEnd('\').ToUpperInvariant()
    if ($d -notmatch '^[A-Z]:$') { throw "盘符格式应为 X:，收到 '$d'" }
    return $d
}
function Capture-Identity([string]$drive) {
    $output = & (Join-Path $tools 'jy_partition_check.exe') --capture $drive
    if ($LASTEXITCODE -ne 0) { throw "无法唯一识别 $drive 的分区身份（jy_partition_check 退出码 $LASTEXITCODE）" }
    return ($output | Select-Object -Last 1).Trim()
}

if ($env:firmware_type -ne 'UEFI') { throw "此脚本只覆盖 UEFI 测试，当前固件为 '$env:firmware_type'。请在 VMware 虚拟机设置中选择 UEFI。" }

if ([bool]$Target -eq ($CarveGiB -gt 0)) { throw '-Target 和 -CarveGiB 必须写一个，并且只能写一个。' }
if ($Target) { $Target = Normalize-Drive $Target }
$Keep = Normalize-Drive $Keep
$Wim = (Resolve-Path -LiteralPath $Wim).Path
$payloadDrive = Normalize-Drive (Split-Path -Qualifier $Wim)
$relative = $Wim.Substring(2)
if ($Target -eq $Keep) { throw '目标分区不能是要保留的系统分区。' }
if ($Target -eq (Normalize-Drive $env:SystemDrive)) { throw '目标分区不能是正在运行的系统盘。' }
if ($Target -eq $payloadDrive) { throw '载荷不能放在将被格式化的目标分区上。' }

Write-Host '采集分区身份……'
$keepId = Capture-Identity $Keep
$targetLines = if ($Target) { "partition = $(Capture-Identity $Target)" } else { "carve_from = $keepId`ncarve_bytes = $([int64]$CarveGiB * 1GB)" }
$payloadId = Capture-Identity $payloadDrive

# EFI 系统分区通常没有盘符：临时挂载，采集后立即移除。
$used = (Get-PSDrive -PSProvider FileSystem).Name
$letter = ('S', 'R', 'Q', 'P', 'O', 'N', 'M' | Where-Object { $used -notcontains $_ } | Select-Object -First 1)
if (-not $letter) { throw '没有可用于临时挂载 EFI 分区的盘符。' }
& mountvol "$($letter):" /s
if ($LASTEXITCODE -ne 0) { throw '无法临时挂载 EFI 系统分区。' }
try { $bootId = Capture-Identity "$($letter):" } finally { & mountvol "$($letter):" /d | Out-Null }

Write-Host '计算载荷 SHA-256（可能需要几分钟）……'
$hash = & (Join-Path $tools 'jy_install.exe') --hash $Wim
if ($LASTEXITCODE -ne 0) { throw "载荷不是受支持的 WIM/ESD/SWM，或分卷不完整：`n$($hash -join "`n")" }
$info = @{}
foreach ($line in $hash) { if ($line -match '^(\w+) = (.+)$') { $info[$Matches[1]] = $Matches[2].Trim() } }
if ([int]$info['wim_images'] -lt $Index) { throw "WIM 只有 $($info['wim_images']) 个索引，无法选择索引 $Index。" }

$confirm = '{0:X8}' -f (Get-Random -Minimum 268435456 -Maximum 2147483647)
$required = [int64]$RequiredGiB * 1GB
if (-not $Out) { $Out = Join-Path "$Keep\JY" "$Id.jytask" }
New-Item -ItemType Directory -Force -Path (Split-Path $Out) | Out-Null

$task = @"
JY-PE-TASK 1
; 由 make-task.ps1 在测试虚拟机内生成 $(Get-Date -Format s)
[task]
id = $Id
mode = dual
firmware = uefi
confirm_code = $confirm
bypass_win11_checks = $(if ($BypassWin11Checks) { 'yes' } else { 'no' })
boot_menu = $($BootMenu.ToLowerInvariant())
copy_drivers = $(if ($CopyDrivers) { 'yes' } else { 'no' })
[image]
partition = $payloadId
path = $relative
index = $Index
architecture = $Architecture
size = $($info['size'])
sha256 = $($info['sha256'])
$(($info.Keys | Where-Object { $_ -match '^part\d+$' } | ForEach-Object { "$_ = $($info[$_])" }) -join "`n")
[target]
$targetLines
label = $Label
required_bytes = $required
$(if ($AllowEncrypted) { 'allow_encrypted = yes' })
$(if ($BootName) { "boot_name = $BootName" })
$(if ($BootLocale) { "boot_locale = $BootLocale" })
[boot]
partition = $bootId
[keep]
partition = $keepId
"@
[System.IO.File]::WriteAllText($Out, $task, (New-Object System.Text.UTF8Encoding($false)))

Write-Host ''
Write-Host "任务文件：$Out"
Write-Host "$(if ($Target) { "目标 $Target 将被格式化" } else { "将从 $Keep 分出 $CarveGiB GiB 新建分区" })；保留 $Keep；载荷 $Wim（索引 $Index）"
Write-Host "确认码：$confirm"
Write-Host ''
Write-Host '下一步（管理员命令提示符）：'
Write-Host "  `"$tools\jy_install.exe`" --check `"$Out`""
Write-Host '  set JY_INSTALL_ALLOW_WRITE=1'
Write-Host "  `"$tools\jy_install.exe`" --execute `"$Out`" --confirm $confirm"
