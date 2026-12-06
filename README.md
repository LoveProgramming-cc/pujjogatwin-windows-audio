# Pujjogatwin Windows audio

[中文安装指南](docs/INSTALL.zh-CN.md) · [English installation guide](docs/INSTALL.en.md)

Experimental Windows 10 x64 audio driver for the Google Pujjogatwin board (Lenovo 500e Yoga Chromebook Gen 4s TWN). It targets Intel Alder Lake-N 8086:54C8, the RT5682S codec and the GPIO-controlled RT1019P speaker amplifier.

The internal microphone and speaker have been tested on one machine running Windows 10 build 19045. The R1 controller package accepted all 59 DSP setup messages and played a tone through the internal speaker. The test machine sometimes reports Code 10 (0xC000000E) during startup. Restarting the controller after sign-in restored it. Headset operation and suspend/resume have not been verified. This is a source release of locally test-signed development work. Building it produces unsigned driver packages.

Controller revision 0.1.0.2 uses Windows software endpoint volume and mute for shared-mode internal speaker playback. This removes live speaker gain messages during slider changes. The speaker DSP gain is fixed at -6 dB before amplifier enable. Exclusive-mode programs must manage their own level. This revision was built in response to reports of crackling during volume adjustment; acoustic verification is pending.

Revision 0.1.0.3 restricts render buffers to addresses representable in the IPC3 host page table and validates buffer lengths. On the test system it started after reboot with all 59 DSP configuration messages accepted. Sustained-playback sound quality is pending listener verification.

## Notification area / 通知区域

Controller package **0.1.0.6** includes **PujAudioTray.exe**. Right-click the blue speaker icon and choose **Restart Windows Audio**. Approve the Windows prompt to briefly stop and start the audio service. Playback and recording pause during the restart. The microphone and speaker retain the duplex changes from 0.1.0.5. Intermittent speaker noise is still under investigation.

右键通知区域的蓝色扬声器可重启 Windows 音频服务。菜单支持查看服务状态、切换登录自启和退出。已安装旧版声卡的用户也可以从发布页单独下载工具，在固定目录解压运行，勾选「登录时启动」。[GitHub Releases](https://github.com/LoveProgramming-cc/pujjogatwin-windows-audio/releases)

The combined release ZIP contains the matching source tree, precompiled x64 driver binaries, installation files and the tray executable under `build/pujjogatwin`. To use the precompiled drivers, follow step 3 of the installation guide to verify and extract the two upstream files into `firmware/adln`. In place of the full compiler command, run the commands below from the extracted repository root. Continue with the local signing and installation steps in the guide.

整合包包含源码、预编译的三个驱动和托盘工具。按安装指南第 3 步下载并校验上游固件和拓扑文件后，在源码根目录执行以下两行即可使用预编译版本。然后从第 4 步继续本机签名和安装。如果本机已经安装声卡驱动，可以单独解压托盘包，直接运行其中的 EXE。

```powershell
python -B tools/tplg_gen_puj.py
if ($LASTEXITCODE) { throw 'Topology generation failed' }
foreach ($file in 'puj-adln.ri','sof-adl-rt1019-rt5682.tplg','puj-io.bin') {
    Copy-Item (Join-Path 'firmware/adln' $file) 'build/pujjogatwin/pujaudio/'
}
```

## Build

Use Python 3 and Microsoft Enterprise WDK 10.0.26100.0 with the x64 v143 compiler, KMDF 1.31 and Windows kernel headers/libraries. Place the following two files in firmware/adln/ before running the build. Obtain the artifacts from the original ChromiumOS distribution and check the SHA-256 of each extracted file.

| Archive | Exact archive member | File in firmware/adln | Extracted file SHA-256 |
| --- | --- | --- | --- |
| [ADL-N firmware](https://storage.googleapis.com/chromeos-localmirror/distfiles/sof-binary-adln-3.7.tar.bz2) | sof-binary-adln-3.7/sof-adl-n.ri | puj-adln.ri | 945fb54b19542cab00e53be951742f754e15bb1a429b08c3f58a85cd95d99f48 |
| [Nissa topology](https://storage.googleapis.com/chromeos-localmirror/distfiles/sof-topology-nissa-3.11.tar.xz) | sof-topology-nissa-3.11/sof-adl-rt1019-rt5682.tplg | sof-adl-rt1019-rt5682.tplg | 03428c622921d0b39d48d9d431c11f32e2495b28b67f8a7c00cdd370c0cf7f5c |

From the repository root run the following, replacing the EWDK path with your mounted or extracted kit.

    python -B tools/build_puj.py D:\EWDK

The script generates the board header and IPC message file before compiling. The three output directories are under build/pujjogatwin. The compiler helper vctip.exe caused repeated application-error popups with a partial EWDK extraction on the development machine.

## Licenses and attribution

The Windows DSP, WaveRT and topology tooling derive from [chromebook-windows-audio-driver](https://github.com/missingtools-dev/chromebook-windows-audio-driver/tree/bf32ac80c2e015ea4c4a5d2540a40d1b83131f0c). Its MIT notice is retained in [LICENSE](LICENSE). MIT also applies to the new board-specific code outside the codec subtree.

The codec derives from [CoolStar RT5682S](https://github.com/coolstar/rt5682s/tree/bb7ba814769e5d165f9337975d92707a097a2b25). That subtree retains its [upstream terms](codec/rt5682s/LICENSE.txt), including the Microsoft Public License for Windows Driver Samples portions and the [full Apache License 2.0 text](LICENSES/Apache-2.0.txt). Board-specific modifications to the codec and its INF are marked in the affected files.

The EWDK, firmware and topology are external dependencies subject to their respective upstream terms. Release downloads include driver source and the MIT-licensed desktop companion. Obtain firmware and topology from the links above when rebuilding, and consult their terms before redistributing a binary package.
