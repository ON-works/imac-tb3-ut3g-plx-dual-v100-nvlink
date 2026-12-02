using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.Drawing.Text;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace V100ModeTray
{
    static class Program
    {
        [STAThread]
        static void Main()
        {
            bool createdNew;
            using (var mutex = new Mutex(true, "Local\\V100ModeTraySingleInstance", out createdNew))
            {
                if (!createdNew) return;
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Application.Run(new TrayContext());
            }
        }
    }

    class TrayContext : ApplicationContext
    {
        private readonly Control _uiHost;
        private readonly NotifyIcon _tray;
        private readonly ContextMenuStrip _menu;
        private readonly ToolStripMenuItem _statusItem;
        private readonly ToolStripMenuItem _wddmItem;
        private readonly ToolStripMenuItem _tccItem;
        private readonly ToolStripMenuItem _hybridItem;
        private readonly ToolStripMenuItem _audioItem;
        private readonly System.Windows.Forms.Timer _timer;
        private readonly Icon _iconWddm;
        private readonly Icon _iconTcc;
        private readonly Icon _iconHybrid;
        private readonly Icon _iconBusy;
        private bool _switching = false;
        private string _currentMode = "OFFLINE";

        private const string ScriptPathD = @"D:\v100-logs\scripts\switch_v100_mode.ps1";
        private const string ScriptPathC = @"C:\V100Tests\switch_v100_mode.ps1";

        public TrayContext()
        {
            _uiHost = new Control();
            var _ = _uiHost.Handle;

            _iconWddm   = MakePngIcon("W", Color.FromArgb(22, 163, 74),   Color.White); // Green
            _iconTcc    = MakePngIcon("T", Color.FromArgb(37, 99, 235),   Color.White); // Blue
            _iconHybrid = MakePngIcon("H", Color.FromArgb(217, 119, 6),   Color.White); // Amber
            _iconBusy   = MakePngIcon("?", Color.FromArgb(100, 116, 139), Color.White); // Grey

            _statusItem = new ToolStripMenuItem("Checking V100 GPUs...") { Enabled = false };
            _wddmItem   = new ToolStripMenuItem("Switch to Dual-WDDM (Gaming / DX12)", null, (s, e) => SwitchMode("WDDM"));
            _tccItem    = new ToolStripMenuItem("Stage Dual-TCC (290 GB/s NVLink, Reboot)", null, (s, e) => SwitchMode("TCC"));
            _hybridItem = new ToolStripMenuItem("Switch to Hybrid (GPU0 WDDM + GPU1 TCC)", null, (s, e) => SwitchMode("Hybrid"));
            _audioItem  = new ToolStripMenuItem("Fix Audio (Restart HDA)", null, (s, e) => RestartHdaAudio());

            _menu = new ContextMenuStrip();
            _menu.Items.Add(_statusItem);
            _menu.Items.Add(new ToolStripSeparator());
            _menu.Items.Add(_wddmItem);
            _menu.Items.Add(_tccItem);
            _menu.Items.Add(_hybridItem);
            _menu.Items.Add(new ToolStripSeparator());
            _menu.Items.Add(_audioItem);
            _menu.Items.Add(new ToolStripMenuItem("Refresh Status", null, (s, e) => RefreshStatusAsync()));
            _menu.Items.Add(new ToolStripMenuItem("Exit", null, (s, e) => ExitApp()));

            _tray = new NotifyIcon
            {
                Icon = _iconBusy,
                Text = "V100 Mode Tray",
                ContextMenuStrip = _menu,
                Visible = true
            };

            _tray.MouseUp += (s, e) =>
            {
                if (e.Button == MouseButtons.Left)
                {
                    var mi = typeof(NotifyIcon).GetMethod("ShowContextMenu",
                        System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic);
                    if (mi != null) mi.Invoke(_tray, null);
                }
            };

            _timer = new System.Windows.Forms.Timer { Interval = 15000 };
            _timer.Tick += (s, e) => RefreshStatusAsync();
            _timer.Start();

            RefreshStatusAsync();
        }

        // Build a standard 64x64 PNG-in-ICO stream (crisp on 5K Retina DPI, zero GetHicon mask bugs)
        private static Icon MakePngIcon(string letter, Color bg, Color fg)
        {
            const int size = 64;
            using (var bmp = new Bitmap(size, size, PixelFormat.Format32bppArgb))
            using (var g = Graphics.FromImage(bmp))
            {
                g.SmoothingMode = SmoothingMode.AntiAlias;
                g.TextRenderingHint = TextRenderingHint.AntiAliasGridFit;
                g.Clear(bg);

                using (var pen = new Pen(Color.FromArgb(220, 255, 255, 255), 4f))
                    g.DrawRectangle(pen, 2, 2, size - 5, size - 5);

                using (var font = new Font("Segoe UI", 38f, FontStyle.Bold, GraphicsUnit.Pixel))
                using (var textBrush = new SolidBrush(fg))
                using (var sf = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
                    g.DrawString(letter, font, textBrush, new RectangleF(0, 2, size, size - 2), sf);

                using (var pngMs = new MemoryStream())
                {
                    bmp.Save(pngMs, ImageFormat.Png);
                    byte[] pngBytes = pngMs.ToArray();

                    using (var icoMs = new MemoryStream())
                    using (var bw = new BinaryWriter(icoMs))
                    {
                        // ICONDIR
                        bw.Write((short)0); // reserved
                        bw.Write((short)1); // type = icon
                        bw.Write((short)1); // count = 1
                        // ICONDIRENTRY
                        bw.Write((byte)size); // width
                        bw.Write((byte)size); // height
                        bw.Write((byte)0);    // color count
                        bw.Write((byte)0);    // reserved
                        bw.Write((short)1);   // planes
                        bw.Write((short)32);  // bpp
                        bw.Write(pngBytes.Length);
                        bw.Write(6 + 16);     // offset to PNG data
                        bw.Write(pngBytes);
                        bw.Flush();
                        icoMs.Position = 0;
                        return new Icon(icoMs);
                    }
                }
            }
        }

        private void RefreshStatusAsync()
        {
            if (_switching) return;
            Task.Run(() =>
            {
                string mode = "OFFLINE";
                string detail = "No V100 GPUs detected";
                try
                {
                    var psi = new ProcessStartInfo
                    {
                        FileName = "nvidia-smi",
                        Arguments = "--query-gpu=index,driver_model.current,temperature.gpu --format=csv,noheader,nounits",
                        UseShellExecute = false,
                        RedirectStandardOutput = true,
                        CreateNoWindow = true
                    };
                    using (var p = Process.Start(psi))
                    {
                        string output = p.StandardOutput.ReadToEnd();
                        p.WaitForExit(4000);
                        var lines = output.Split(new[] { '\r', '\n' }, StringSplitOptions.RemoveEmptyEntries);
                        if (lines.Length > 0)
                        {
                            int wddm = 0, tcc = 0;
                            var partsSummary = new List<string>();
                            foreach (var line in lines)
                            {
                                var cols = line.Split(',');
                                if (cols.Length >= 3)
                                {
                                    string idx = cols[0].Trim();
                                    string dm = cols[1].Trim();
                                    string temp = cols[2].Trim();
                                    if (dm.Equals("WDDM", StringComparison.OrdinalIgnoreCase)) wddm++;
                                    else if (dm.Equals("TCC", StringComparison.OrdinalIgnoreCase)) tcc++;
                                    partsSummary.Add(string.Format("G{0}:{1} {2}\u00B0C", idx, dm, temp));
                                }
                            }
                            if (wddm > 0 && tcc == 0) mode = "WDDM";
                            else if (tcc > 0 && wddm == 0) mode = "TCC";
                            else if (wddm > 0 && tcc > 0) mode = "HYBRID";
                            detail = string.Join(" | ", partsSummary);
                        }
                    }
                }
                catch { }

                try
                {
                    _uiHost.BeginInvoke((Action)(() => ApplyStatusUi(mode, detail)));
                }
                catch { }
            });
        }

        private void ApplyStatusUi(string mode, string detail)
        {
            _currentMode = mode;
            switch (mode)
            {
                case "WDDM":
                    _tray.Icon = _iconWddm;
                    _statusItem.Text = "Active: Dual-WDDM (" + detail + ")";
                    _wddmItem.Checked = true; _tccItem.Checked = false; _hybridItem.Checked = false;
                    break;
                case "TCC":
                    _tray.Icon = _iconTcc;
                    _statusItem.Text = "Active: Dual-TCC (" + detail + ")";
                    _wddmItem.Checked = false; _tccItem.Checked = true; _hybridItem.Checked = false;
                    break;
                case "HYBRID":
                    _tray.Icon = _iconHybrid;
                    _statusItem.Text = "Active: Hybrid (" + detail + ")";
                    _wddmItem.Checked = false; _tccItem.Checked = false; _hybridItem.Checked = true;
                    break;
                default:
                    _tray.Icon = _iconBusy;
                    _statusItem.Text = "Status: " + detail;
                    _wddmItem.Checked = false; _tccItem.Checked = false; _hybridItem.Checked = false;
                    break;
            }
            string tip = "V100: " + mode + " (" + detail + ")";
            _tray.Text = tip.Length > 63 ? tip.Substring(0, 63) : tip;
        }

        private void SwitchMode(string targetMode)
        {
            if (_switching) return;
            string script = File.Exists(ScriptPathD) ? ScriptPathD : ScriptPathC;
            if (!File.Exists(script))
            {
                _tray.ShowBalloonTip(4000, "V100 Mode Tray", "Switch script not found: " + script, ToolTipIcon.Error);
                return;
            }

            bool liveSwitch = (_currentMode == "TCC") && (targetMode == "WDDM" || targetMode == "Hybrid");

            _switching = true;
            _tray.Icon = _iconBusy;
            _statusItem.Text = (liveSwitch ? "Switching live to " : "Staging ") + targetMode + "...";
            _tray.Text = "V100: " + (liveSwitch ? "Switching to " : "Staging ") + targetMode + "...";
            _wddmItem.Enabled = false;
            _tccItem.Enabled = false;
            _hybridItem.Enabled = false;

            Task.Run(() =>
            {
                bool ok = false;
                string err = null;
                try
                {
                    string psArgs = liveSwitch
                        ? string.Format("-NoProfile -ExecutionPolicy Bypass -File \"{0}\" -Mode {1} -ApplyNow -ForceLiveSwitch", script, targetMode)
                        : string.Format("-NoProfile -ExecutionPolicy Bypass -File \"{0}\" -Mode {1}", script, targetMode);
                    var psi = new ProcessStartInfo
                    {
                        FileName = "powershell.exe",
                        Arguments = psArgs,
                        Verb = "runas",
                        UseShellExecute = true,
                        WindowStyle = ProcessWindowStyle.Hidden
                    };
                    using (var p = Process.Start(psi))
                    {
                        p.WaitForExit(60000);
                        ok = (p.ExitCode == 0);
                        if (!ok) err = "Exit code " + p.ExitCode;
                    }
                }
                catch (Exception ex)
                {
                    err = ex.Message;
                }

                try
                {
                    _uiHost.BeginInvoke((Action)(() =>
                    {
                        _switching = false;
                        _wddmItem.Enabled = true;
                        _tccItem.Enabled = true;
                        _hybridItem.Enabled = true;
                        RefreshStatusAsync();
                        if (ok)
                        {
                            if (liveSwitch)
                                _tray.ShowBalloonTip(3500, "V100 Mode Switched Live", "V100 GPUs are now live in " + targetMode + " mode.", ToolTipIcon.Info);
                            else
                                _tray.ShowBalloonTip(5000, "V100 Mode Staged for Reboot", "Staged " + targetMode + " for next reboot (avoids WDDM->TCC 0xC2). Reboot normally to apply.", ToolTipIcon.Info);
                        }
                        else
                        {
                            _tray.ShowBalloonTip(4000, "V100 Switch Cancelled/Failed", err ?? "Unknown error", ToolTipIcon.Warning);
                        }
                    }));
                }
                catch { }
            });
        }

        private void RestartHdaAudio()
        {
            if (_switching) return;
            _audioItem.Enabled = false;
            Task.Run(() =>
            {
                bool ok = false;
                string err = null;
                try
                {
                    string cmd = "Stop-Service Audiosrv -Force -ErrorAction SilentlyContinue; " +
                                 "$id = (Get-PnpDevice | Where-Object { $_.InstanceId -match 'DEV_A170' -and $_.Status -eq 'OK' }).InstanceId; " +
                                 "if ($id) { pnputil /restart-device $id | Out-Null }; " +
                                 "Start-Sleep -Seconds 2; " +
                                 "Start-Service Audiosrv -ErrorAction SilentlyContinue";
                    var psi = new ProcessStartInfo
                    {
                        FileName = "powershell.exe",
                        Arguments = "-NoProfile -ExecutionPolicy Bypass -Command \"" + cmd + "\"",
                        Verb = "runas",
                        UseShellExecute = true,
                        WindowStyle = ProcessWindowStyle.Hidden
                    };
                    using (var p = Process.Start(psi))
                    {
                        p.WaitForExit(30000);
                        ok = (p.ExitCode == 0);
                        if (!ok) err = "Exit code " + p.ExitCode;
                    }
                }
                catch (Exception ex)
                {
                    err = ex.Message;
                }

                try
                {
                    _uiHost.BeginInvoke((Action)(() =>
                    {
                        _audioItem.Enabled = true;
                        if (ok)
                            _tray.ShowBalloonTip(3000, "V100 Audio Restored", "Restarted Intel HDA (DEV_A170) and Audiosrv.", ToolTipIcon.Info);
                        else
                            _tray.ShowBalloonTip(4000, "V100 Audio Restart Failed", err ?? "Unknown error", ToolTipIcon.Warning);
                    }));
                }
                catch { }
            });
        }

        private void ExitApp()
        {
            _timer.Stop();
            _tray.Visible = false;
            _tray.Dispose();
            _uiHost.Dispose();
            _iconWddm.Dispose();
            _iconTcc.Dispose();
            _iconHybrid.Dispose();
            _iconBusy.Dispose();
            ExitThread();
        }
    }
}
