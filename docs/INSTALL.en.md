# Installing the Pujjogatwin internal speaker and microphone drivers

[简体中文](INSTALL.zh-CN.md) · [Project overview and licenses](../README.md)

For a first installation from source, follow steps 1–7. To check an existing installation, start at step 7. For missing audio or boot recovery, see steps 8–9.

Controller package **0.1.0.6** bundles the notification-area app.

## 1. Check your machine

This guide covers the Lenovo 500e Yoga Chromebook Gen 4s TWN with board name `Pujjogatwin`. The tested OS is Windows 10 22H2 x64, build 19045. Open PowerShell on the target machine and run the read-only checks below. Look for `Pujjogatwin`, `True` for `Is64BitOperatingSystem`, and all three devices in the table. Their friendly names may be blank before installation. Stop here if the board, device IDs or Intel subsystem ID differ, even if the retail model name matches.

```powershell
(Get-ItemProperty 'HKLM:\HARDWARE\DESCRIPTION\System\BIOS').SystemProductName
[Environment]::Is64BitOperatingSystem
(Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').CurrentBuild
Get-PnpDevice -PresentOnly | Where-Object {
    $_.InstanceId -match '^(PCI\\VEN_8086&DEV_54C8&SUBSYS_00000000|ACPI\\RTL1019\\|ACPI\\RTL5682\\)'
} | Format-List Status, FriendlyName, InstanceId
```

| Hardware | Matching ID | Directory / INF | Version |
| --- | --- | --- | --- |
| Internal speaker amplifier | `ACPI\RTL1019` | `pujamp/pujamp.inf` | 0.1.0.0 |
| Headset codec | `ACPI\RTL5682` | `rt5682s/rt5682s.inf` | 0.1.0.0 |
| Intel audio controller exposing playback and capture endpoints | `PCI\VEN_8086&DEV_54C8&SUBSYS_00000000` | `pujaudio/pujaudio.inf` | 0.1.0.6 |

GitHub currently provides source. For a first installation from this repository, continue with step 2. If you already built and signed **all three complete packages** on your own development PC, start at step 5 with the matching public `.cer` and an independently checked certificate thumbprint.

## 2. Prepare the source and tools

You can build on a separate Windows x64 PC. Install Git and Python 3 (3.13 was used for this project), and obtain the Microsoft EWDK containing SDK/WDK `10.0.26100.0`, VS 2022 v143 x64 tools and KMDF 1.31. Mount the complete ISO. The example keeps the checkout in `D:\AudioDev` and uses `E:\` for the mounted kit. Substitute the actual drive letters. The build script expects `Program Files` directly under the kit root. Run steps 2–4 in the same regular PowerShell window on the development PC. [Microsoft EWDK download](https://learn.microsoft.com/windows-hardware/drivers/download-the-wdk)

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

## 3. Fetch the firmware and board topology, then build

These commands download the two original archives into the work directory, verify each archive, extract the specific member and verify the extracted file. The topology archive contains a variant with the same filename, so use the full member path shown. Stop if a hash differs. Upstream terms apply separately to the firmware, topology and EWDK.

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

Look for `59 verified-size IPC messages` and three package directories. Each has its own `.sys` and `.inf`. The `pujaudio` directory must also contain `puj-adln.ri`, `sof-adl-rt1019-rt5682.tplg` and `puj-io.bin`. The build has not yet produced signed catalogs.

## 4. Test-sign your development packages

On the build PC, create a code-signing certificate dedicated to this test. Its private key stays in the current user's personal certificate store. Only the public certificate is exported. Sign each SYS first, generate the CAT over the final package contents, then sign the CAT. Editing an INF or replacing a SYS or firmware file requires regenerating and signing that package's CAT. If Inf2Cat reports a future `DriverVer`, check the machine clock and INF date, correct the discrepancy, then rebuild and re-sign. [Microsoft Inf2Cat documentation](https://learn.microsoft.com/windows-hardware/drivers/devtest/inf2cat)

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

## 5. Prepare the target PC and enable test signing

Copy the complete `pujamp`, `rt5682s` and `pujaudio` directories and `audio-test.cer` into `D:\AudioTest` on the target. You should have `D:\AudioTest\pujamp\pujamp.inf`. Substitute another available path if needed. If D is removable, leave it connected during installation. Keep the recovery steps and the `oemNN.inf` names you will record on a phone or USB drive accessible if Windows fails to boot.

Open **Windows PowerShell as Administrator** on the target. Record whether the current boot entry already has `testsigning Yes`. Check recovery and system-volume encryption status. If the system volume is encrypted, confirm you can retrieve the recovery key from another device before continuing. The following commands only read the settings.

```powershell
bcdedit.exe /enum '{current}'
reagentc.exe /info
manage-bde.exe -status $env:SystemDrive
```

Test signing relaxes kernel-driver trust for the Windows installation and displays a **Test Mode** watermark. Changing this setting requires a reboot. Proceed only if you accept this tradeoff. If BCDEdit reports a Secure Boot policy restriction, stop here. A driver accepted under normal signing policy is the option that preserves that configuration. If test signing is already active, go to step 6. Otherwise run the command below as Administrator, save your work, and restart normally from Start after it succeeds. This uses the existing boot entry. [Microsoft test-signing guidance](https://learn.microsoft.com/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)

```powershell
bcdedit.exe /set '{current}' testsigning on
if ($LASTEXITCODE) { throw 'Boot setting was not changed' }
```

## 6. Verify, stage and install

After restarting, open Windows PowerShell as Administrator again. At the prompt, enter the hex thumbprint you recorded independently on the build PC in step 4. Trust only a package you built or whose source you verified. After importing its public certificate into the machine stores, verify the signer and trust status of all three SYS and CAT files. Keep the records below for rollback.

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

Stage all three packages and record their published names before binding devices. Windows checks the files against their signed catalogs during staging. Exit code `3010` requests a restart. If any other error occurs or a published name is missing, inspect the log and keep the records of packages already staged. On an upgrade, `Already exists` refers to the driver store. Check the actual bound version in step 7.

Copy `Install-AudioPackage.ps1` from the build output alongside the three package directories before running step 6. The installer registers the copy of `PujAudioTray.exe` in the staged controller package for the installing user’s next sign-in. Use the same Windows account for setup and daily use, or run the tray app in your daily account and select **Start at sign-in**.

Open **^** in the notification area if the blue speaker is hidden. Right-click it to see the current service status or choose **Restart Windows Audio**. The UAC prompt appears on demand. If an app stays silent, resume playback or reopen its audio stream. To remove the tray, uncheck **Start at sign-in**, then choose **Exit** before uninstalling the driver.

```powershell
& (Join-Path $out 'Install-AudioPackage.ps1') -PackageRoot $out
```

## 7. Verify devices and test real audio

If Windows requested a restart, save your work and restart first. The check below should return three rows. Confirm `Problem` is `0` in each row, the services and versions match step 1, and the `PublishedINF` values match your log. `FwStatus = 0` and `ReplayOk = ReplayCount = 59` were the successful DSP initialization readings with this controller revision. The registry can retain earlier values, so check live device status as well.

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

In Windows 10 **Settings → System → Sound**, select the Pujjogatwin internal speakers and internal microphone array. The INF names these endpoints `Speaker (Pujjogatwin)` and `Internal Microphone (Pujjogatwin)`. Pause audio, lower speaker volume to about 10%, then play a familiar clip. Speak and watch the input level, or record and replay a short phrase in Voice Recorder. This checks the built-in devices even when Bluetooth audio is available. If you hear loud crackling or pops, pause and record the app, volume and driver version. There is no need to repeat it at higher volume. The 3.5 mm headset path and suspend/resume remain unverified.

## 8. Troubleshooting

| Symptom | What to check |
| --- | --- |
| Audio takes a few seconds after sign-in | Wait for both built-in endpoints to appear in Sound settings, then test playback. If they become ready on their own each time, no per-boot installation or manual start is needed. If they stay missing, record the three results from step 7. |
| Device Manager shows Code 28 or 52 | For Code 28 (driver missing), check the hardware IDs, staging log and bound INF. For Code 52 (Windows cannot verify the signature), check test mode for this boot, the trusted thumbprint, and the SYS and CAT signatures. If any package file changed after signing, repeat step 4. |
| Controller shows Code 10 after a cold boot | Inspect the status below. Try the one-time device restart below only for this controller with Code 10 and status `0xC000000E`. Repeat step 7 and keep both sets of results. These installation instructions do not create a startup task. |
| Devices look healthy but speakers are silent, or only Bluetooth plays | Select the internal speakers in Sound settings, check application volume and mute, then check the amplifier and controller versions. If audio crackles at steady volume, pause playback and record the driver version. |
| PnPUtil staged the package but an earlier version is active | Check the actual `PublishedINF` in step 7. Look up the device in `%SystemRoot%\INF\setupapi.dev.log` and retain the existing driver for rollback. |

This PowerShell check targets only this board's Intel audio controller.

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

## 9. Uninstall and boot recovery

**If Windows or Safe Mode starts**, use the published names from the step 6 install log (such as `oemNN.inf`, assigned separately on each PC). If a previous working version is available, you can first try Device Manager → device Properties → Driver → Roll Back Driver. To uninstall, use the Administrator commands below. For each package, match the published name, original INF, provider and version in the listing, then enter one published name. Remove `pujaudio.inf` first, then `rt5682s.inf` and `pujamp.inf`. Remove only the revision you intend to roll back.

```powershell
pnputil.exe /enum-drivers
$remove = Read-Host 'Enter one verified published INF name from your install log'
if ($remove -notmatch '^oem[0-9]+\.inf$') { throw 'Expected a published INF name' }
pnputil.exe /delete-driver $remove /uninstall
if ($LASTEXITCODE -notin 0,3010) { throw 'Removal failed. Check the output before continuing.' }
```

Check the result after each removal. Save your work and restart if prompted. Step 7 shows whether Windows switched back to an earlier driver. After a full uninstall, if no other driver uses this certificate, open `certlm.msc`. Under Trusted Root Certification Authorities and Trusted Publishers, remove only entries added by this installation as recorded in `added-trust.txt`, checking each thumbprint first. If you enabled test signing in step 5 and no other drivers need it, run the following in an Administrator PowerShell in normal Windows, then restart.

```powershell
bcdedit.exe /set '{current}' testsigning off
```

**If Windows repeatedly crashes or cannot reach the desktop**, hold Shift while selecting Restart at sign-in, or open Advanced options from Automatic Repair. If recovery is unavailable, boot Windows installation media and choose Repair your computer. Go to Troubleshoot → Advanced options → Startup Settings → Restart, then press **4 / F4** for Safe Mode and try online removal above. Have the BitLocker recovery key available and enter it on your own PC if prompted.

If Safe Mode also fails, open Advanced options → Command Prompt. Run `diskpart`, `list volume`, then `exit` to identify the volumes. Drive letters can change in recovery. **W:** is an example. Substitute your actual offline Windows volume everywhere and confirm that the first command finds the SYSTEM file. Unlock the volume with your recovery key first if needed. List third-party drivers, then inspect each published name from the install log and match its original INF and version. Run the last command only after confirmation, substituting the same verified published name for `oemNN.inf`. Restart after removal.

```cmd
dir W:\Windows\System32\config\SYSTEM
dism /Image:W:\ /Get-Drivers /Format:Table
dism /Image:W:\ /Get-DriverInfo /Driver:oemNN.inf
dism /Image:W:\ /Remove-Driver /Driver:oemNN.inf
```
