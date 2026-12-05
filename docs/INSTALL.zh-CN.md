# Pujjogatwin 内置扬声器和麦克风安装指南

[English](INSTALL.en.md) · [项目首页与许可证](../README.md)

首次从源码安装请按第 1–7 步操作。已经装好驱动，只想确认是否正常，可直接看第 7 步。遇到无声或无法启动，请看第 8–9 步。

## 1. 确认这套驱动适合你的电脑

适用对象是主板名为 `Pujjogatwin` 的 Lenovo 500e Yoga Chromebook Gen 4s TWN。已验证的系统是 Windows 10 22H2 x64（内部版本 19045）。在目标机打开 PowerShell，执行下面的只读检查。第一项应为 `Pujjogatwin`，`Is64BitOperatingSystem` 应为 `True`，列表中应能找到表里的三个设备。安装前设备名称可以是“未知设备”。即使商品名相同，主板名、设备 ID 或 Intel 子系统 ID 不同也请停在这里。

```powershell
(Get-ItemProperty 'HKLM:\HARDWARE\DESCRIPTION\System\BIOS').SystemProductName
[Environment]::Is64BitOperatingSystem
(Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').CurrentBuild
Get-PnpDevice -PresentOnly | Where-Object {
    $_.InstanceId -match '^(PCI\\VEN_8086&DEV_54C8&SUBSYS_00000000|ACPI\\RTL1019\\|ACPI\\RTL5682\\)'
} | Format-List Status, FriendlyName, InstanceId
```

| 硬件 | 匹配 ID | 目录 / INF | 版本 |
| --- | --- | --- | --- |
| 内置扬声器功放 | `ACPI\RTL1019` | `pujamp/pujamp.inf` | 0.1.0.0 |
| 耳机编解码器 | `ACPI\RTL5682` | `rt5682s/rt5682s.inf` | 0.1.0.0 |
| Intel 主音频控制器，提供播放和录音端点 | `PCI\VEN_8086&DEV_54C8&SUBSYS_00000000` | `pujaudio/pujaudio.inf` | 0.1.0.3 |

GitHub 当前提供源码。首次从仓库安装请从第 2 步开始。如果你已经在自己的开发机上构建并签好了**三个完整包**，可以从第 5 步开始，准备好对应的公开 `.cer` 和你独立核对过的证书指纹。

## 2. 准备源码和工具

编译可以在另一台 Windows x64 电脑上完成。准备 Git、Python 3（本项目使用过 3.13），以及含 SDK/WDK `10.0.26100.0`、VS 2022 v143 x64 工具和 KMDF 1.31 的微软 EWDK。下载完整 ISO 后双击挂载。例子使用 `D:\AudioDev` 保存项目，以 `E:\` 表示挂载后的 EWDK；请按实际盘符替换。构建脚本在这个根目录下查找 `Program Files`。第 2–4 步在开发机的同一个普通 PowerShell 窗口中执行。 [微软 EWDK 下载](https://learn.microsoft.com/windows-hardware/drivers/download-the-wdk)

```powershell
$ErrorActionPreference = 'Stop'
$work = 'D:\AudioDev'
$kit = 'E:\'
New-Item -ItemType Directory -Force $work | Out-Null
Set-Location $work
git clone https://github.com/LoveProgramming-cc/pujjogatwin-windows-audio.git
if ($LASTEXITCODE) { throw 'Clone failed' }
Set-Location .\pujjogatwin-windows-audio
$repo = (Get-Location).Path
git rev-parse HEAD
python --version
if (!(Test-Path (Join-Path $kit 'Program Files\Windows Kits\10\Include\10.0.26100.0\km'))) {
    throw 'Check the EWDK drive letter and kit version'
}
```

## 3. 取回固件和板级配置，再编译

以下命令在工作目录中下载两个原始归档，先校验归档，再只提取指定成员并校验文件。拓扑包里有同名变体，务必使用命令中的完整成员路径。遇到哈希不符应停止。固件、拓扑和 EWDK 各自适用上游条款。

```powershell
$assets = @(
    @{
        Archive='sof-binary-adln-3.7.tar.bz2'
        Member='sof-binary-adln-3.7/sof-adl-n.ri'
        Output='puj-adln.ri'
        ArchiveHash='76A656E768DFB4443CFF84CD00812C19B6B6ED9E1EE53ABFACFD720BD2035BBE'
        FileHash='945FB54B19542CAB00E53BE951742F754E15BB1A429B08C3F58A85CD95D99F48'
    }
    @{
        Archive='sof-topology-nissa-3.11.tar.xz'
        Member='sof-topology-nissa-3.11/sof-adl-rt1019-rt5682.tplg'
        Output='sof-adl-rt1019-rt5682.tplg'
        ArchiveHash='19CE74F32DC26534D94BE726276160ACB19DB4D5CCBD515A346C2C16051271EC'
        FileHash='03428C622921D0B39D48D9D431C11F32E2495B28B67F8A7C00CDD370C0CF7F5C'
    }
)
$fw = New-Item -ItemType Directory -Force (Join-Path $repo 'firmware\adln')
foreach ($a in $assets) {
    $archive = Join-Path $work $a.Archive
    curl.exe -fL "https://storage.googleapis.com/chromeos-localmirror/distfiles/$($a.Archive)" -o $archive
    if ($LASTEXITCODE -or (Get-FileHash $archive).Hash -ne $a.ArchiveHash) { throw "Bad archive: $archive" }
    $file = Join-Path $fw.FullName $a.Output
    python -c "import pathlib, sys, tarfile; a, m, out = sys.argv[1:]; t = tarfile.open(a); pathlib.Path(out).write_bytes(t.extractfile(m).read()); t.close()" $archive $a.Member $file
    if ($LASTEXITCODE) { throw "Extraction failed: $($a.Member)" }
    if ((Get-FileHash $file).Hash -ne $a.FileHash) { throw "Hash mismatch: $file" }
}
python -B .\tools\build_puj.py $kit
if ($LASTEXITCODE) { throw 'Build failed' }
$out = Join-Path $repo 'build\pujjogatwin'
$names = 'pujamp','rt5682s','pujaudio'
foreach ($n in $names) { Get-ChildItem (Join-Path $out $n) | Select-Object Name,Length }
```

成功时会看到 `59 verified-size IPC messages` 和三个包目录。每包都有同名 `.sys` 和 `.inf`；`pujaudio` 还需要 `puj-adln.ri`、`sof-adl-rt1019-rt5682.tplg`、`puj-io.bin`。此时还没有可供 Windows 验证的签名目录。

## 4. 为自己的开发包做测试签名

在开发机上创建仅供这次测试使用的代码签名证书。私钥保存在当前用户的个人证书库，只导出公钥。顺序很重要：先签 SYS，再用 Inf2Cat 生成覆盖最终包内容的 CAT，最后签 CAT。签完后编辑 INF、替换固件或 SYS 都要重新生成并签署对应 CAT。若 Inf2Cat 提示 `DriverVer` 晚于当前日期，请核对本机时间和 INF 日期；修正后重建并重签。 [微软 Inf2Cat 文档](https://learn.microsoft.com/windows-hardware/drivers/devtest/inf2cat)

```powershell
$bin = Join-Path $kit 'Program Files\Windows Kits\10\bin\10.0.26100.0'
$sign = Join-Path $bin 'x64\signtool.exe'
$catTool = Join-Path $bin 'x86\Inf2Cat.exe'
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=Pujjogatwin Audio Local Test' -HashAlgorithm SHA256 -KeyExportPolicy NonExportable -CertStoreLocation 'Cert:\CurrentUser\My'
Export-Certificate -Cert $cert -FilePath (Join-Path $out 'audio-test.cer') | Out-Null
$cert.Thumbprint
foreach ($n in $names) {
    $dir = Join-Path $out $n
    & $sign sign /s My /sha1 $cert.Thumbprint /fd SHA256 (Join-Path $dir "$n.sys")
    if ($LASTEXITCODE) { throw "SYS signing failed: $n" }
    & $catTool "/driver:$dir" /os:10_VB_X64 /uselocaltime
    if ($LASTEXITCODE) { throw "Catalog generation failed: $n" }
    & $sign sign /s My /sha1 $cert.Thumbprint /fd SHA256 (Join-Path $dir "$n.cat")
    if ($LASTEXITCODE) { throw "CAT signing failed: $n" }
}
```

## 5. 准备目标电脑，启用测试签名

将 `pujamp`、`rt5682s`、`pujaudio` 三个完整目录和 `audio-test.cer` 放到目标机的 `D:\AudioTest` 下。`D:\AudioTest\pujamp\pujamp.inf` 应直接存在。也可选择另一个可用位置；下文要相应替换路径。如果 D 盘是外置盘，请在安装期间保持连接。把回退步骤和稍后记录的 `oemNN.inf` 编号另存到手机或 U 盘，以便无法进入桌面时查看。

在目标机以管理员身份打开 **Windows PowerShell**。记录原启动项是否已有 `testsigning Yes`；查看恢复环境和系统卷的 BitLocker 状态。如果系统卷启用了加密，先确认自己能在另一台设备上找到恢复密钥。以下命令只显示状态。

```powershell
bcdedit.exe /enum '{current}'
reagentc.exe /info
manage-bde.exe -status $env:SystemDrive
```

测试签名会放宽整个 Windows 安装对测试签名内核驱动的加载限制，桌面会出现“测试模式”水印；需要重启才能生效。只有接受这个取舍才继续。如果 BCDEdit 提示 Secure Boot 策略禁止修改，先停在这里；保留当前安全策略的选择是使用正常签名模式认可的兼容驱动。如果测试签名已经生效，可直接去第 6 步。否则在管理员窗口执行下面的命令，成功后保存文件，从开始菜单正常重启。这种方式保留原有启动项。 [微软测试签名说明](https://learn.microsoft.com/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)

```powershell
bcdedit.exe /set '{current}' testsigning on
if ($LASTEXITCODE) { throw 'Boot setting was not changed' }
```

## 6. 验证、暂存并安装

重启后重新以管理员身份打开 Windows PowerShell。复制命令，将提示框要求的指纹与第 4 步开发机上实际输出的那串十六进制字符相对照。只信任自己构建或已核实来源的测试包。将该公开证书加入本机信任库后，检查三个 SYS 和三个 CAT 都受信任且签名者正确。保留下方生成的文件供回退使用。

```powershell
$ErrorActionPreference = 'Stop'
$out = 'D:\AudioTest'
$names = 'pujamp','rt5682s','pujaudio'
if ((Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control').SystemStartOptions -notmatch '\bTESTSIGNING\b') {
    throw 'The current Windows session has not booted in test mode'
}
$cer = Join-Path $out 'audio-test.cer'
$expected = (Read-Host 'Enter thumbprint from build PC').Trim() -replace '\s',''
$publicCert = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($cer)
if ($expected -notmatch '^[0-9A-Fa-f]{40}$' -or $publicCert.Thumbprint -ne $expected) { throw 'Certificate mismatch' }
foreach ($n in $names) {
    foreach ($ext in 'inf','sys','cat') {
        if (!(Test-Path (Join-Path $out "$n\$n.$ext"))) { throw "Missing $n.$ext" }
    }
}
foreach ($file in 'puj-adln.ri','sof-adl-rt1019-rt5682.tplg','puj-io.bin') {
    if (!(Test-Path (Join-Path $out "pujaudio\$file"))) { throw "Missing $file" }
}
$trustLog = Join-Path $out 'added-trust.txt'
foreach ($store in 'Root','TrustedPublisher') {
    $path = "Cert:\LocalMachine\$store"
    if (!(Test-Path "$path\$expected")) {
        Import-Certificate -FilePath $cer -CertStoreLocation $path | Out-Null
        Add-Content -LiteralPath $trustLog -Value "$path\$expected"
    }
}
foreach ($n in $names) {
    foreach ($ext in 'sys','cat') {
        $sig = Get-AuthenticodeSignature (Join-Path $out "$n\$n.$ext")
        if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Thumbprint -ne $expected) { throw "Signature check failed: $n.$ext" }
    }
}
```

先暂存三个包，记录本机分配的发布名，再绑定设备。`pnputil` 会在暂存时校验文件与签名目录是否匹配。`3010` 表示需要重启；若出现其他错误或缺少某个包的发布名，先看日志，保留已暂存包的记录。更新旧版时，`Already exists` 说明该包已在驱动库中，实际绑定版本以第 7 步为准。

```powershell
$log = Join-Path $out ('install-' + (Get-Date -Format yyyyMMdd-HHmmss) + '.txt')
foreach ($phase in 'stage','install') {
    foreach ($n in $names) {
        $pnpArgs = @('/add-driver', (Join-Path $out "$n\$n.inf"))
        if ($phase -eq 'install') { $pnpArgs += '/install' }
        "[$phase] $n" | Tee-Object -FilePath $log -Append
        $result = & pnputil.exe @pnpArgs
        $rc = $LASTEXITCODE
        $result | Tee-Object -FilePath $log -Append
        if ($rc -notin 0,3010) { throw "PnPUtil returned $rc for $n. See $log" }
        if ($phase -eq 'stage' -and ($result -join ' ') -notmatch '\boem[0-9]+\.inf\b') { throw "Check the published name in $log" }
        if ($rc -eq 3010) { Write-Warning 'Restart requested. Save your work before restarting.' }
    }
}
```

## 7. 设备状态和实际试听

如果 Windows 要求重启，保存工作并重启后再检查。下面应列出三行。确认 `Problem` 都是 `0`、三个服务名和版本与第 1 步对应，`PublishedINF` 与安装日志相符。`FwStatus = 0` 且 `ReplayOk = ReplayCount = 59` 是目前主控版本在测试机成功初始化 DSP 的读数，该注册表可能留有上次的值，要同时看当前设备状态。

```powershell
$ids = '^(PCI\\VEN_8086&DEV_54C8&SUBSYS_00000000|ACPI\\RTL1019\\|ACPI\\RTL5682\\)'
$bindings = Get-CimInstance Win32_PnPSignedDriver | Where-Object DeviceID -match $ids
Get-CimInstance Win32_PnPEntity | Where-Object PNPDeviceID -match $ids | ForEach-Object {
    $dev = $_
    $binding = $bindings | Where-Object DeviceID -eq $dev.PNPDeviceID
    [pscustomobject]@{ Device=$dev.Name; Service=$dev.Service; Problem=$dev.ConfigManagerErrorCode;
        Version=$binding.DriverVersion; PublishedINF=$binding.InfName }
} | Format-Table -AutoSize
Get-ItemProperty 'HKLM:\SOFTWARE\pujaudio' -ErrorAction SilentlyContinue | Select-Object FwStatus,ReplayOk,ReplayCount
```

在 Windows 10 的“设置 → 系统 → 声音”中，输出选 Pujjogatwin 的内置扬声器，输入选内置麦克风阵列。INF 中对应的名称是 `Speaker (Pujjogatwin)` 和 `Internal Microphone (Pujjogatwin)`。先暂停音频，将外放降到约 10%，再播放熟悉的片段。说一句话，观察输入电平或用录音机录几秒并回放。用这个方法可排除误测蓝牙耳机。若有突发杂音或爆破音，暂停播放并记录应用、音量、驱动版本；不用提高音量重现。3.5 mm 耳麦及睡眠恢复尚未完成验证。

## 8. 常见问题

| 现象 | 如何判断和处理 |
| --- | --- |
| 登录后要等几秒才有声音 | 等“声音”设置中出现内置扬声器和麦克风，再试听。如果每次都能自行就绪，无需每次重装或手动启动驱动。若始终不出现，记录第 7 步的三行结果。 |
| 设备管理器显示代码 28 或 52 | 28 表示缺少匹配驱动，重新核对硬件 ID、暂存日志和已绑定的 INF。52 表示 Windows 无法验证驱动签名，核对本次启动的测试模式、公钥指纹、SYS 和 CAT 签名。如果复制后改过任何包文件，回到第 4 步。 |
| 控制器在冷启动后显示代码 10 | 先查看下面的错误状态。只有在目标控制器显示代码 10 且状态为 `0xC000000E` 时，才尝试一次下方的设备重启。随后重复第 7 步，保留前后结果。此仓库的安装步骤不会创建开机计划任务。 |
| 设备状态正常但外放无声，或只有蓝牙有声 | 在“声音”里重新选择内置扬声器，检查应用音量和静音状态，再检查功放与主控制器的版本。固定音量下仍有爆音时，暂停播放并记录驱动版本。 |
| PnPUtil 暂存成功，但仍绑定旧版本 | 用第 7 步的 `PublishedINF` 判断实际绑定。查看 `%SystemRoot%\INF\setupapi.dev.log` 中对应设备的安装记录，保留原驱动用于回退。 |

下面的 PowerShell 只匹配这块板的 Intel 音频控制器。

```powershell
$controller = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_8086&DEV_54C8&SUBSYS_00000000*')
if ($controller.Count -ne 1) { throw 'Expected exactly one matching controller' }
$id = $controller[0].InstanceId
$problem = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_ProblemCode).Data
$status = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_ProblemStatus).Data
$hex = '0x{0:X8}' -f $status
"Problem=$problem Status=$hex"
if ($problem -eq 10 -and $hex -eq '0xC000000E') { pnputil.exe /restart-device "$id" }
```

## 9. 卸载和启动恢复

**能进入 Windows 或安全模式时**，优先使用第 6 步安装日志里的发布名（例如 `oemNN.inf`，每台电脑不同）。升级前若已有能用的旧版，也可先在设备管理器中打开对应设备的“属性 → 驱动程序 → 回退驱动程序”（按钮可用时）。若要卸载，请以管理员身份运行下方命令。每次从枚举结果核对发布名、原始 INF、供应商和版本，再输入一个发布名。先处理 `pujaudio.inf`，再处理 `rt5682s.inf` 和 `pujamp.inf`。只移除你要回退的那一版。

```powershell
pnputil.exe /enum-drivers
$remove = Read-Host 'Enter one verified published INF name from your install log'
if ($remove -notmatch '^oem[0-9]+\.inf$') { throw 'Expected a published INF name' }
pnputil.exe /delete-driver $remove /uninstall
if ($LASTEXITCODE -notin 0,3010) { throw 'Removal failed. Check the output before continuing.' }
```

每次删除后检查结果。若提示需要重启，保存工作后重启。可用第 7 步检查是否已切回旧驱动。完全卸载后，如无其他驱动使用该证书，在 `certlm.msc` 的“受信任的根证书颁发机构”和“受信任的发布者”中，仅删除 `added-trust.txt` 所记录的本次新增证书，先核对指纹。如果你在第 5 步才启用测试签名，而且其他驱动也不需要它，在正常 Windows 的管理员 PowerShell 中运行下方命令，重启生效。

```powershell
bcdedit.exe /set '{current}' testsigning off
```

**如果反复蓝屏或无法进入桌面**，从登录屏幕按住 Shift 选择“重启”，或从自动修复进入“高级选项”。若无法进入内置恢复环境，从 Windows 安装 U 盘启动并选择“修复计算机”。依次进入“疑难解答 → 高级选项 → 启动设置 → 重启”，按 **4 / F4** 进入安全模式，尝试上面的在线卸载。请提前备好 BitLocker 恢复密钥，系统提示时在自己的电脑上输入。

如果安全模式也进不去，在“高级选项 → 命令提示符”中用 `diskpart`、`list volume`、`exit` 查看卷。恢复环境中的盘符可能改变。下面仅以 **W:** 为例，所有命令都要换成含有本机 Windows 的实际卷；用第一条查到 SYSTEM 文件再继续。卷被锁定时先用恢复密钥解锁。先列出第三方驱动，再按安装日志逐一查询并核对原始 INF 和版本。只有核对成功后才运行最后一行，将 `oemNN.inf` 替换为同一个已确认的发布名。完成后重启。

```cmd
dir W:\Windows\System32\config\SYSTEM
dism /Image:W:\ /Get-Drivers /Format:Table
dism /Image:W:\ /Get-DriverInfo /Driver:oemNN.inf
dism /Image:W:\ /Remove-Driver /Driver:oemNN.inf
```
