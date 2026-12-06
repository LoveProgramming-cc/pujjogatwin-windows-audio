// SPDX-License-Identifier: MIT
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.IO;
using System.Runtime.InteropServices;
using System.ServiceProcess;
using System.Text;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;

[assembly: System.Reflection.AssemblyTitle("Pujjogatwin Audio Tray")]
[assembly: System.Reflection.AssemblyVersion("1.0.0.0")]

internal sealed class AudioTray : ApplicationContext
{
    const string Product = "Pujjogatwin Audio";
    const string RunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";
    const string RunName = "PujjogatwinAudioTray";
    readonly NotifyIcon icon = new NotifyIcon();
    readonly ContextMenuStrip menu = new ContextMenuStrip();
    readonly ToolStripMenuItem status = new ToolStripMenuItem();
    readonly ToolStripMenuItem restart = new ToolStripMenuItem("重启音频服务 / Restart Windows Audio");
    readonly ToolStripMenuItem startup = new ToolStripMenuItem("登录时启动 / Start at sign-in");
    readonly ToolStripMenuItem quit = new ToolStripMenuItem("退出 / Exit");
    readonly BackgroundWorker worker = new BackgroundWorker();
    readonly Icon speaker = MakeIcon();

    [DllImport("user32.dll")] static extern bool DestroyIcon(IntPtr handle);

    static Icon MakeIcon()
    {
        using (Bitmap image = new Bitmap(32, 32))
        using (Graphics g = Graphics.FromImage(image))
        using (Pen waves = new Pen(Color.White, 2))
        using (Brush blue = new SolidBrush(Color.FromArgb(26, 98, 160)))
        {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.FillEllipse(blue, 0, 0, 31, 31);
            g.FillPolygon(Brushes.White, new Point[] {new Point(5,13),new Point(10,13),new Point(16,7),
                new Point(16,25),new Point(10,19),new Point(5,19)});
            g.DrawArc(waves, 13, 10, 9, 12, -60, 120);
            g.DrawArc(waves, 11, 6, 16, 20, -55, 110);
            IntPtr handle = image.GetHicon();
            try { using (Icon temp = Icon.FromHandle(handle)) return (Icon)temp.Clone(); }
            finally { DestroyIcon(handle); }
        }
    }

    static string Command { get { return "\"" + Application.ExecutablePath + "\""; } }

    static void SetStartup(bool enable)
    {
        using (RegistryKey key = Registry.CurrentUser.CreateSubKey(RunKey))
        {
            if (enable) key.SetValue(RunName, Command, RegistryValueKind.String);
            else key.DeleteValue(RunName, false);
        }
    }

    static bool HasStartup()
    {
        return String.Equals(Registry.GetValue(@"HKEY_CURRENT_USER\" + RunKey, RunName, null) as string,
                             Command, StringComparison.OrdinalIgnoreCase);
    }

    static ServiceControllerStatus ReadStatus()
    {
        using (ServiceController service = new ServiceController("Audiosrv")) return service.Status;
    }

    void RefreshMenu()
    {
        try { status.Text = "Windows Audio · " + ReadStatus(); }
        catch (Exception) { status.Text = "无法读取状态 / Status unavailable"; }
        startup.Checked = HasStartup();
        restart.Enabled = quit.Enabled = !worker.IsBusy;
    }

    static int RestartService()
    {
        // Elevate only the Windows executable with a fixed service name and operation.
        // A stopped service is started. A running service must be observed stopped first.
        const string script = @"$ErrorActionPreference='Stop'
Add-Type -AssemblyName System.ServiceProcess
$s=[System.ServiceProcess.ServiceController]::new('Audiosrv')
$t=[TimeSpan]::FromSeconds(20)
try {
    if($s.Status -eq 'StartPending') { $s.WaitForStatus('Running',$t) }
    $s.Refresh()
    if($s.Status -ne 'Stopped') {
        if($s.Status -ne 'StopPending') {
            & ([IO.Path]::Combine([Environment]::SystemDirectory,'sc.exe')) stop Audiosrv | Out-Null
            if($LASTEXITCODE -ne 0) { throw 'Service stop failed' }
        }
        $s.WaitForStatus('Stopped',$t)
    }
    $s.Start()
    $s.WaitForStatus('Running',$t)
    exit 0
} catch {
    try { $s.Refresh(); if($s.Status -eq 'Stopped') { $s.Start(); $s.WaitForStatus('Running',$t) } } catch {}
    exit 1
} finally { $s.Dispose() }";
        string windows = Environment.GetFolderPath(Environment.SpecialFolder.System);
        ProcessStartInfo info = new ProcessStartInfo(
            Path.Combine(windows, @"WindowsPowerShell\v1.0\powershell.exe"),
            "-NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand " +
            Convert.ToBase64String(Encoding.Unicode.GetBytes(script)));
        info.UseShellExecute = true;
        info.Verb = "runas";
        info.WorkingDirectory = windows;
        info.WindowStyle = ProcessWindowStyle.Hidden;
        using (Process process = Process.Start(info))
        {
            process.WaitForExit();
            return process.ExitCode;
        }
    }

    void Notify(string message, ToolTipIcon kind)
    {
        icon.ShowBalloonTip(5000, Product, message, kind);
    }

    AudioTray()
    {
        status.Enabled = false;
        menu.Items.AddRange(new ToolStripItem[] {status, new ToolStripSeparator(), restart, startup,
                                                 new ToolStripSeparator(), quit});
        menu.Opening += delegate { RefreshMenu(); };
        startup.Click += delegate {
            try { SetStartup(!HasStartup()); RefreshMenu(); }
            catch (Exception ex) { Notify(ex.Message, ToolTipIcon.Error); }
        };
        quit.Click += delegate { ExitThread(); };
        restart.Click += delegate {
            if (!worker.IsBusy) { restart.Enabled = quit.Enabled = false; worker.RunWorkerAsync(); }
        };
        worker.DoWork += delegate(object sender, DoWorkEventArgs e) { e.Result = RestartService(); };
        worker.RunWorkerCompleted += delegate(object sender, RunWorkerCompletedEventArgs e) {
            RefreshMenu();
            Win32Exception error = e.Error as Win32Exception;
            if (error != null && error.NativeErrorCode == 1223)
                Notify("已取消 / Cancelled", ToolTipIcon.Info);
            else if (e.Error != null || (int)e.Result != 0)
                Notify("重启失败，请查看菜单中的服务状态。 / Restart failed. Check service status.", ToolTipIcon.Error);
            else Notify("音频服务已重新启动 / Windows Audio restarted", ToolTipIcon.Info);
        };
        icon.Icon = speaker;
        icon.Text = Product;
        icon.ContextMenuStrip = menu;
        icon.Visible = true;
    }

    protected override void ExitThreadCore()
    {
        icon.Visible = false;
        icon.Dispose();
        menu.Dispose();
        speaker.Dispose();
        worker.Dispose();
        base.ExitThreadCore();
    }

    [STAThread]
    static void Main(string[] args)
    {
        if (args.Length == 1 && args[0] == "--install") SetStartup(true);
        else if (args.Length != 0) return;
        bool first;
        using (Mutex mutex = new Mutex(true, @"Local\Pujjogatwin.AudioTray", out first))
        {
            if (!first) return;
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            Application.Run(new AudioTray());
        }
    }
}
