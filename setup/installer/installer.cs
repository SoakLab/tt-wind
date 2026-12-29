// SPDX-License-Identifier: Apache-2.0
//
// Two programs from one source:
//
// tt-wind-setup.exe installs, updates or removes the driver and its tools. It
// carries the files that build.ps1 made (payload.zip) and unpacks them to
// C:\Program Files\Tenstorrent.
//
// Uninstall.exe is one of those files, the same program without the payload.
// It removes everything; with /continue it finishes an installation after the
// restart (started by a one-time task).
//
// What they change in Windows is in setup.ps1, which both carry.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Interop;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using System.Windows.Threading;
using Microsoft.Win32;
using Path = System.IO.Path;

[assembly: AssemblyTitle("tt-wind setup")]
[assembly: AssemblyProduct("tt-wind (community driver)")]

sealed class Setup
{
    static string Say(string english, params object[] values) { return Words.Of(english, values); }

    const int RestartNeeded = 3010, CardSilent = 2;   // exit codes of setup.ps1
    static readonly string Target = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "Tenstorrent");
    static readonly string Self = Assembly.GetExecutingAssembly().Location;
    static readonly string Installed = Path.Combine(Target, "Uninstall.exe");
    static readonly string Logs = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), @"Tenstorrent\Logs");
    static readonly bool Carries = Assembly.GetExecutingAssembly().GetManifestResourceInfo("payload.zip") != null;

    // Everything of ours in Target. Other things there are not touched.
    static readonly string[] Folders = { "bin", "driver", "tt-smi" };
    static readonly string[] Files = { "README.md", "LICENSE.txt", "Uninstall.exe" };
    // Left there by versions before 100.4.6.
    static readonly string[] OldFiles = { "setup.ps1", "driver-sign.cer", "tt-wind-setup.exe", "tt-wind-uninstall.cmd", "ttwind-info.exe", "ttwind-monitor.exe", "log-*.txt" };

    readonly Window window;
    readonly bool uninstall, update = Directory.Exists(Path.Combine(Target, "driver"));
    readonly string version = "";
    readonly bool hasTtSmi;
    readonly List<Shape> cores = new List<Shape>();
    readonly List<Tuple<TextBlock, TextBlock>> steps = new List<Tuple<TextBlock, TextBlock>>();
    readonly DispatcherTimer pulse = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(420) };
    readonly Random random = new Random(7);
    bool busy, removed;
    Action next, second;

    T Find<T>(string name) where T : class { return (T)window.FindName(name); }
    TextBlock Label(string name) { return Find<TextBlock>(name); }
    static Brush Paint(string color) { var b = (Brush)new BrushConverter().ConvertFromString(color); b.Freeze(); return b; }

    [DllImport("dwmapi")] static extern int DwmSetWindowAttribute(IntPtr w, int attribute, ref int value, int size);
    [DllImport("cfgmgr32", CharSet = CharSet.Unicode)] static extern int CM_Get_Device_ID_List_SizeW(out uint length, string filter, uint flags);
    [DllImport("cfgmgr32", CharSet = CharSet.Unicode)] static extern int CM_Get_Device_ID_ListW(string filter, char[] buffer, uint length, uint flags);

    Setup(bool uninstall, bool start)
    {
        this.uninstall = uninstall;
        using (var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("installer.xaml")) window = (Window)XamlReader.Load(s);
        if (Carries)
            using (var zip = Payload())
            {
                hasTtSmi = zip.Entries.Any(e => e.FullName.Replace('\\', '/') == "tt-smi/tt-smi.exe");
                var inf = zip.Entries.First(e => e.Name == "ttwind.inf");
                using (var r = new StreamReader(inf.Open())) version = Regex.Match(r.ReadToEnd(), @"DriverVer\s*=\s*[^,]+,\s*([\d.]+)").Groups[1].Value;
            }

        bool light = !0.Equals(Registry.GetValue(@"HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize", "AppsUseLightTheme", 1));
        window.Resources["Page"] = Paint(light ? "#FFFFFF" : "#17161C");
        window.Resources["Raised"] = Paint(light ? "#F2F0FA" : "#24222D");
        window.Resources["Ink"] = Paint(light ? "#202020" : "#F3F2F7");
        window.Resources["Soft"] = Paint(light ? "#625F6E" : "#A9A6B5");
        window.Resources["Accent"] = Paint(light ? "#6A54F0" : "#A293FF");

        window.FontFamily = new FontFamily("Segoe UI Variable Text, Segoe UI, " + Words.Font);
        Label("Heading").FontFamily = new FontFamily("Segoe UI Variable Display, Segoe UI, " + Words.Font);
        window.Title = Say("tt-wind setup");
        window.Icon = Imaging.CreateBitmapSourceFromHIcon(System.Drawing.Icon.ExtractAssociatedIcon(Self).Handle, Int32Rect.Empty, BitmapSizeOptions.FromEmptyOptions());
        window.SourceInitialized += (o, e) =>
        {
            int round = 2, dark = light ? 0 : 1;   // ignored by Windows 10
            var handle = new WindowInteropHelper(window).Handle;
            DwmSetWindowAttribute(handle, 33, ref round, 4);
            DwmSetWindowAttribute(handle, 20, ref dark, 4);
        };
        window.Closing += (o, e) => e.Cancel = busy;
        window.Closed += (o, e) => { pulse.Stop(); if (removed) RemoveFolder(); };

        DrawCube();
        Light(0.12);
        pulse.Tick += (o, e) => Twinkle();
        pulse.Start();

        Label("Brand").Text = "tt-wind";
        Label("Unofficial").Text = Say("An unofficial community driver.\nNot made or supported by Tenstorrent.");
        Find<Button>("Minimize").Click += (o, e) => window.WindowState = WindowState.Minimized;
        Find<Button>("Quit").Click += (o, e) => window.Close();
        Find<Button>("Go").Click += (o, e) => next();
        second = window.Close;
        Find<Button>("Second").Click += (o, e) => second();
        Find<Button>("Details").Click += (o, e) => ShowLog(Find<Border>("LogBox").Visibility != Visibility.Visible);
        Welcome();
        if (start) window.Loaded += (o, e) => Start();
    }

    static ZipArchive Payload() { return new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("payload.zip")); }

    static string Card()
    {
        uint length;
        if (CM_Get_Device_ID_List_SizeW(out length, "PCI", 0x101) != 0) return null;   // of this bus, present
        var buffer = new char[length];
        if (CM_Get_Device_ID_ListW("PCI", buffer, length, 0x101) != 0) return null;
        var boards = new string(buffer).Split('\0')
            .Select(x => Regex.Match(x, @"^PCI\\VEN_1E52&DEV_(B140|401E)&SUBSYS_(....)", RegexOptions.IgnoreCase))
            .Where(x => x.Success)
            .GroupBy(x => Board(x.Groups[1].Value.ToUpperInvariant() == "B140", x.Groups[2].Value))
            .Select(x => x.Key + (x.Count() > 1 ? " \u00d7 " + x.Count() : ""));
        return boards.Any() ? string.Join(", ", boards) : null;
    }

    static string Board(bool blackhole, string subsystem)
    {
        if (!blackhole) return "Wormhole";
        return "Blackhole" + (subsystem == "0040" ? " p150a" : subsystem == "0041" ? " p150b" : subsystem == "0043" ? " p100a" : "");
    }

    static bool TestSigning()
    {
        return (Registry.GetValue(@"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control", "SystemStartOptions", "") as string ?? "").ToUpperInvariant().Contains("TESTSIGNING");
    }

    // ---- pages ----

    void Welcome()
    {
        string card = Card();
        Find<Ellipse>("CardDot").Fill = Paint(card != null ? "#2FB673" : "#E0912B");
        Label("CardText").Text = card != null ? Say("{0} found", card) : Say("No card found");

        if (uninstall)
        {
            Label("Heading").Text = Say("Remove the driver");
            Label("Sub").Text = Say("The card cannot be used afterwards.");
            Feature("\uE74D", Say("Driver and tools"), Say("Deletes everything in {0}", Target));
            Feature("\uE7A7", Say("Windows settings"), Say("Test signing goes back to what it was, and the certificate is removed."));
            Find<Border>("Notice").Visibility = Visibility.Collapsed;
            Button("Go", Say("Remove"));
        }
        else
        {
            Label("Heading").Text = Say("Tenstorrent card driver");
            Label("Sub").Text = Say("Version {0}", version) + "  ·  Windows 10, 11";
            Feature("\uE950", Say("Driver"), Say("For p100a, p150 and p300"));
            Feature("\uE9D9", Say("Card monitor"), Say("Power, clock and temperatures as graphs"));
            Feature("\uE756", Say("Command-line tools"), Say("{0}, from any folder", hasTtSmi ? "tt-smi, ttwind-info" : "ttwind-info"));
            var notice = Label("NoticeText");
            notice.Inlines.Add(new System.Windows.Documents.Run(Say("Lowers the security of this PC.") + " ") { FontWeight = FontWeights.SemiBold });
            notice.Inlines.Add(Say("Microsoft has not signed this driver, so Windows has to run in test signing mode and trust the certificate of this driver."));
            if (1.Equals(Registry.GetValue(@"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\SecureBoot\State", "UEFISecureBootEnabled", 0)))
                notice.Inlines.Add(" " + Say("Turn off Secure Boot in the BIOS first."));
            else if (!TestSigning())
                notice.Inlines.Add(" " + Say("Needs one restart."));
            Button("Go", update ? Say("Update") : Say("Install"));
            if (update)
            {
                Button("Second", Say("Remove"));
                second = () => { Process.Start(Self, "/uninstall"); window.Close(); };
            }
        }
        next = Start;
    }

    void Button(string name, string words) { var b = Find<Button>(name); b.Content = words; b.Visibility = Visibility.Visible; b.IsEnabled = true; }

    static TextBlock Glyph(string glyph, double size) { return new TextBlock { Text = glyph, FontFamily = new FontFamily("Segoe Fluent Icons, Segoe MDL2 Assets"), FontSize = size, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center }; }

    void Feature(string glyph, string title, string words)
    {
        var icon = Glyph(glyph, 18);
        icon.SetResourceReference(TextBlock.ForegroundProperty, "Accent");
        var tile = new Border { Width = 42, Height = 42, CornerRadius = new CornerRadius(10), Child = icon, Margin = new Thickness(0, 0, 16, 0) };
        tile.SetResourceReference(Border.BackgroundProperty, "Raised");
        var soft = new TextBlock { Text = words, FontSize = 12.5, Margin = new Thickness(0, 2, 0, 0), TextWrapping = TextWrapping.Wrap };
        soft.SetResourceReference(TextBlock.ForegroundProperty, "Soft");
        var both = new StackPanel { VerticalAlignment = VerticalAlignment.Center };
        both.Children.Add(new TextBlock { Text = title, FontSize = 14.5, FontWeight = FontWeights.SemiBold });
        both.Children.Add(soft);
        var row = new DockPanel { Margin = new Thickness(0, 0, 0, 13) };
        row.Children.Add(tile);
        row.Children.Add(both);
        Find<StackPanel>("Features").Children.Add(row);
    }

    void Start()
    {
        busy = true;
        Find<DockPanel>("Welcome").Visibility = Visibility.Collapsed;
        Find<DockPanel>("Progress").Visibility = Visibility.Visible;
        Find<Button>("Quit").IsEnabled = false;
        Find<Button>("Go").Visibility = Visibility.Collapsed;
        Find<Button>("Second").Visibility = Visibility.Collapsed;
        second = window.Close;
        Label("Heading").Text = uninstall ? Say("Removing") : Say("Installing");
        Label("Sub").Text = Say("This takes about a minute.");
        Button("Details", Say("Show details"));
        foreach (string name in uninstall
            ? new[] { Say("Remove the driver"), Say("Remove the files") }
            : new[] { Say("Copy the files"), Say("Prepare Windows"), Say("Install the driver"), Say("Check the card") })
        {
            var mark = Glyph("", 15);
            mark.Width = 34;
            mark.TextAlignment = TextAlignment.Left;
            var words = new TextBlock { Text = name, FontSize = 14.5 };
            var row = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 0, 0, 14) };
            row.Children.Add(mark);
            row.Children.Add(words);
            Find<StackPanel>("Steps").Children.Add(row);
            steps.Add(Tuple.Create(mark, words));
        }
        Reach(0);
        new Thread(Work) { IsBackground = true }.Start();
    }

    // The steps before this one are done, this one is running.
    int reached;
    void Reach(int step, bool failed = false)
    {
        reached = step;
        for (int i = 0; i < steps.Count; i++)
        {
            var mark = steps[i].Item1;
            mark.Text = i < step ? "\uE73E" : i > step ? "\uECCA" : failed ? "\uE711" : "\uE72A";
            mark.SetResourceReference(TextBlock.ForegroundProperty, i > step ? "Soft" : "Accent");
            if (i == step && failed) mark.Foreground = Paint("#E5484D");
            steps[i].Item2.SetResourceReference(TextBlock.ForegroundProperty, i > step ? "Soft" : "Ink");
            steps[i].Item2.FontWeight = i == step ? FontWeights.SemiBold : FontWeights.Normal;
        }
        Light(0.12 + 0.88 * step / steps.Count);
    }

    void ShowLog(bool on)
    {
        Find<Border>("LogBox").Visibility = on ? Visibility.Visible : Visibility.Collapsed;
        Find<StackPanel>("Steps").Visibility = on ? Visibility.Collapsed : Visibility.Visible;
        Button("Details", on ? Say("Hide details") : Say("Show details"));
        Find<TextBox>("Log").ScrollToEnd();
    }

    void Finish(int code)
    {
        busy = false;
        Find<Button>("Quit").IsEnabled = true;
        if (code == RestartNeeded || code == CardSilent)
        {
            if (code == CardSilent) Reach(steps.Count - 1, true);
            Label("Heading").Text = Say("Restart the PC");
            Label("Sub").Text = code == CardSilent
                ? Say("The driver is installed, but the card did not answer everything. A restart usually helps. Save your work first.")
                : Say("Setup finishes after that. Choose Restart, not Shut down, and save your work first.");
            Button("Second", Say("Later"));
            Button("Go", Say("Restart now"));
            next = () => { Process.Start(Path.Combine(Environment.SystemDirectory, "shutdown.exe"), "/r /t 0"); window.Close(); };
        }
        else if (code == 0)
        {
            Reach(steps.Count);
            Label("Heading").Text = uninstall ? Say("Removed") : Say("Ready");
            Label("Sub").Text = uninstall ? Say("Restart the PC when it suits you, to finish.") : Say("The card answers. The monitor is also in the Start menu.");
            Button("Go", uninstall ? Say("Close") : Say("Open the monitor"));
            next = window.Close;
            if (!uninstall)
            {
                Button("Second", Say("Close"));
                // through Explorer, so that the monitor does not run as administrator
                next = () => { Process.Start(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "explorer.exe"), "\"" + Path.Combine(Target, @"bin\ttwind-monitor.exe") + "\""); window.Close(); };
            }
        }
        else
        {
            Reach(reached, true);
            Label("Heading").Text = Say("It did not work");
            Label("Sub").Text = Say("The reason is at the end of the text below.");
            ShowLog(true);
            Button("Go", Say("Close"));
            next = window.Close;
        }
    }

    // ---- the picture: a cube of cores that light up as the work goes on ----

    void DrawCube()
    {
        const int N = 6;
        const double Edge = 172, X = 174, Y = 282, Gap = 0.07;
        double c = Math.Cos(Math.PI / 6) * Edge / N, s = 0.5 * Edge / N, h = (double)Edge / N;
        var right = new Vector(c, s); var left = new Vector(-c, s); var down = new Vector(0, h);
        var top = new Point(X, Y - Edge);
        var middle = new Point(X, Y);
        var faces = new[] {
            Tuple.Create(top, right, left, "#CFC7FF"),
            Tuple.Create(middle, -right, down, "#9C8DFF"),
            Tuple.Create(middle, -left, down, "#3A28AC") };
        foreach (var f in faces)
        {
            for (int i = 0; i < N; i++)
                for (int j = 0; j < N; j++)
                {
                    Point a = f.Item1 + f.Item2 * (i + Gap) + f.Item3 * (j + Gap);
                    Vector u = f.Item2 * (1 - 2 * Gap), v = f.Item3 * (1 - 2 * Gap);
                    var tile = new Polygon { Points = new PointCollection { a, a + u, a + u + v, a + v }, Fill = Paint(f.Item4), Opacity = 0.34 };
                    Find<Canvas>("Art").Children.Add(tile);
                    cores.Add(tile);
                }
        }
        // light them in a random but fixed order
        var order = new Random(3);
        for (int i = cores.Count - 1; i > 0; i--) { int k = order.Next(i + 1); var t = cores[i]; cores[i] = cores[k]; cores[k] = t; }
    }

    int lit;
    void Light(double part)
    {
        lit = (int)Math.Round(cores.Count * Math.Min(1, part));
        for (int i = 0; i < cores.Count; i++) Fade(cores[i], i < lit ? 1 : 0.34, 350 + i % 9 * 60);
    }
    static void Fade(Shape s, double to, int milliseconds) { s.BeginAnimation(UIElement.OpacityProperty, new DoubleAnimation(to, TimeSpan.FromMilliseconds(milliseconds))); }
    void Twinkle()
    {
        if (lit == cores.Count || !SystemParameters.ClientAreaAnimation) return;
        var s = cores[random.Next(lit, cores.Count)];
        s.BeginAnimation(UIElement.OpacityProperty, new DoubleAnimation(0.34, busy ? 1 : 0.7, TimeSpan.FromMilliseconds(500)) { AutoReverse = true });
    }

    // ---- the work ----

    void Work()
    {
        int code;
        try
        {
            CheckInUse();
            StopOwn();
            if (uninstall)
            {
                code = RunScript("remove");
                if (code == 0) { At(1); RemoveFiles(); }
            }
            else
            {
                if (Carries) Unpack();
                code = RunScript("setup");
            }
        }
        catch (Exception e)   // all of them: a window that just disappears looks as if all had gone well
        {
            Write(e.Message);
            if (e is InUse || e is IOException) Write(Say("Close tt-smi and other programs that use the card, then try again."));
            Keep(e);
            code = 1;
        }
        window.Dispatcher.BeginInvoke((Action)(() => Finish(code)));
    }

    // Only for programs that use our files; the words that go with it say so.
    sealed class InUse : InvalidOperationException { public InUse(string who) : base(who) { } }

    // setup.ps1 writes its own log. What goes wrong before it starts is kept here.
    static void Keep(Exception e)
    {
        try
        {
            Directory.CreateDirectory(Logs);
            File.WriteAllText(Path.Combine(Logs, "error-" + DateTime.Now.ToString("yyyyMMdd-HHmmss") + ".txt"), e.ToString());
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }

    void At(int step) { window.Dispatcher.BeginInvoke((Action)(() => Reach(step))); }

    void Write(string line)
    {
        var step = Regex.Match(line, @"^@@(\d)$");   // where setup.ps1 is
        if (step.Success) { At(int.Parse(step.Groups[1].Value)); return; }
        window.Dispatcher.BeginInvoke((Action)(() => { var log = Find<TextBox>("Log"); log.AppendText(line + "\r\n"); log.ScrollToEnd(); }));
    }

    // The programs that setup.ps1 or a click starts again.
    static readonly string[] Own = { "ttwind-monitor", "ttwind-taskmgr" };

    static void StopOwn()
    {
        // The service that keeps the cards in Task Manager; an error if there is none.
        var stop = new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, "net.exe"), "stop ttwind-taskmgr") { UseShellExecute = false, CreateNoWindow = true };
        using (var p = Process.Start(stop)) p.WaitForExit();
        foreach (var p in Own.SelectMany(Process.GetProcessesByName))
            using (p)
            {
                // The service says it has stopped while its program still ends. Killing it at
                // that moment is an error ("access denied" or "has exited"), but not a problem.
                try { if (!p.WaitForExit(3000)) p.Kill(); }
                catch (System.ComponentModel.Win32Exception) { }
                catch (InvalidOperationException) { }
                if (!p.WaitForExit(5000)) throw new InUse(p.ProcessName + ".exe");
            }
    }

    [DllImport("kernel32")] static extern IntPtr OpenProcess(uint access, bool inherit, int id);
    [DllImport("kernel32", CharSet = CharSet.Unicode)] static extern bool QueryFullProcessImageNameW(IntPtr process, uint flags, StringBuilder name, ref uint length);
    [DllImport("kernel32")] static extern bool CloseHandle(IntPtr handle);

    // "" for a program that Windows protects or that has ended. Process.MainModule cannot be used
    // for this: it fails with a NullReferenceException for programs that are just starting or ending.
    static string PathOf(int id)
    {
        const uint QueryLimitedInformation = 0x1000;
        var process = OpenProcess(QueryLimitedInformation, false, id);
        if (process == IntPtr.Zero) return "";
        try
        {
            var name = new StringBuilder(32768);
            uint length = (uint)name.Capacity;
            return QueryFullProcessImageNameW(process, 0, name, ref length) ? name.ToString() : "";
        }
        finally { CloseHandle(process); }
    }

    // Files of a running program can be neither replaced nor deleted. Better to
    // find out before the first of them is gone.
    static void CheckInUse()
    {
        var all = Process.GetProcesses();
        var paths = all.Where(p => p.Id != Process.GetCurrentProcess().Id).Select(p => PathOf(p.Id)).ToList();
        foreach (var p in all) p.Dispose();
        var names = paths.Where(path => path.StartsWith(Target + "\\", StringComparison.OrdinalIgnoreCase)
            && !Own.Contains(Path.GetFileNameWithoutExtension(path), StringComparer.OrdinalIgnoreCase)).Select(Path.GetFileName).Distinct().ToList();
        if (names.Count > 0) throw new InUse(string.Join(", ", names));
    }

    void Unpack()
    {
        Write(Say("Copying files to {0}", Target));
        Directory.CreateDirectory(Target);
        Delete(Folders, OldFiles);
        using (var zip = Payload())
            foreach (var entry in zip.Entries.Where(x => x.Name != ""))
            {
                string path = Path.Combine(Target, entry.FullName.Replace('/', '\\'));
                Directory.CreateDirectory(Path.GetDirectoryName(path));
                entry.ExtractToFile(path, true);
            }
    }

    static void Delete(IEnumerable<string> folders, IEnumerable<string> files)
    {
        if (!Directory.Exists(Target)) return;
        foreach (string folder in folders.Select(f => Path.Combine(Target, f)).Where(Directory.Exists)) Directory.Delete(folder, true);
        foreach (string file in files.SelectMany(f => Directory.GetFiles(Target, f)).Where(f => !string.Equals(f, Self, StringComparison.OrdinalIgnoreCase))) File.Delete(file);
    }

    int RunScript(string step)
    {
        var info = new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe"),
            "-NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"[Console]::OutputEncoding = [Text.Encoding]::UTF8; " +
            ". ([scriptblock]::Create((New-Object IO.StreamReader([Console]::OpenStandardInput(), [Text.Encoding]::UTF8)).ReadToEnd())) " +
            "-Step " + step + " -Root '" + Target.Replace("'", "''") + "'\"")
        { UseShellExecute = false, CreateNoWindow = true, RedirectStandardInput = true, RedirectStandardOutput = true, RedirectStandardError = true, StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8, WorkingDirectory = Environment.SystemDirectory };
        using (var p = new Process { StartInfo = info })
        {
            DataReceivedEventHandler show = (o, e) => { if (e.Data != null) Write(e.Data); };
            p.OutputDataReceived += show;
            p.ErrorDataReceived += show;
            p.Start();
            p.BeginOutputReadLine();
            p.BeginErrorReadLine();
            using (var script = Assembly.GetExecutingAssembly().GetManifestResourceStream("setup.ps1")) script.CopyTo(p.StandardInput.BaseStream);
            p.StandardInput.Close();
            p.WaitForExit();
            return p.ExitCode;
        }
    }

    void RemoveFiles()
    {
        Delete(Folders, Files.Concat(OldFiles).Concat(new[] { "state.json" }));
        if (Directory.Exists(Logs)) Directory.Delete(Logs, true);
        removed = true;
    }

    // A running program cannot delete itself. The folders go only if they are empty.
    static void RemoveFolder()
    {
        Process.Start(new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, "cmd.exe"),
            "/c ping -n 3 127.0.0.1 >nul & del \"" + Installed + "\" & rmdir \"" + Target + "\" & rmdir \"" + Path.GetDirectoryName(Logs) + "\"")
        { UseShellExecute = false, CreateNoWindow = true, WorkingDirectory = Environment.SystemDirectory });
    }

    [STAThread]
    static void Main(string[] args)
    {
        bool goOn = args.Contains("/continue");
        var setup = new Setup(args.Contains("/uninstall") || !Carries && !goOn, goOn);
        new Application().Run(setup.window);
    }
}
