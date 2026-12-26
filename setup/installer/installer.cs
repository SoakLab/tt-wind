// SPDX-License-Identifier: Apache-2.0
//
// tt-wind-setup.exe - one file that installs, updates or removes the driver
// and its tools. It carries the package that build.ps1 made (payload.zip),
// unpacks it to C:\Program Files\Tenstorrent and lets setup.ps1 there do the
// work, so the two ways of installing cannot drift apart.
//
//   (nothing)   shows what will be done, then installs or updates
//   /continue   goes on after the restart (started by a one-time task)
//   /uninstall  removes everything ("Installed apps" calls this)

using System;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Reflection;
using System.Text;
using System.Threading;
using System.Windows.Forms;

[assembly: AssemblyTitle("tt-wind setup")]
[assembly: AssemblyProduct("tt-wind (community driver)")]

sealed class SetupForm : Form
{
    static readonly bool Korean = CultureInfo.CurrentUICulture.TwoLetterISOLanguageName == "ko";
    static string Say(string english, string korean) { return Korean ? korean : english; }

    const int RestartNeeded = 3010;
    static readonly string Target = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "Tenstorrent");
    static readonly string Self = Assembly.GetExecutingAssembly().Location;
    static readonly string Installed = Path.Combine(Target, "tt-wind-setup.exe");
    static readonly string[] Folders = { "driver", "symbols", "tt-smi" };   // replaced as a whole

    readonly bool uninstall;
    readonly TextBox log = new TextBox { Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, Visible = false, BorderStyle = BorderStyle.FixedSingle };
    readonly Label heading = new Label { AutoSize = false }, text = new Label { AutoSize = false };
    readonly Button go = new Button(), close = new Button();
    bool busy, deleteSelf;

    SetupForm(bool uninstall, bool start)
    {
        this.uninstall = uninstall;
        bool update = File.Exists(Installed);
        string font = Say("Segoe UI", "맑은 고딕");
        float scale;
        using (var g = CreateGraphics()) scale = g.DpiX / 96f;
        Func<int, int> s = v => (int)(v * scale);

        Text = Say("tt-wind setup", "tt-wind 설치");
        AutoScaleMode = AutoScaleMode.None;
        FormBorderStyle = FormBorderStyle.FixedSingle;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        BackColor = Color.White;
        Font = new Font(font, 9.75f);
        ClientSize = new Size(s(660), s(470));
        Icon = Icon.ExtractAssociatedIcon(Self);

        heading.Font = new Font(font, 16f);
        heading.SetBounds(s(20), s(16), s(620), s(38));
        text.SetBounds(s(22), s(62), s(616), s(330));
        log.SetBounds(s(22), s(100), s(616), s(296));
        log.Font = new Font("Consolas", 9f);
        go.SetBounds(s(412), s(416), s(110), s(34));
        close.SetBounds(s(530), s(416), s(110), s(34));
        close.Text = Say("Close", "닫기");
        close.Click += (o, e) => Close();
        go.Click += Start;
        Controls.AddRange(new Control[] { heading, text, log, go, close });
        AcceptButton = go;

        if (uninstall)
        {
            heading.Text = Say("Remove the tt-wind driver", "tt-wind 드라이버 제거");
            text.Text = Say("This removes the driver, the card monitor, tt-smi and the certificate, and puts test signing back as it was. The card cannot be used afterwards.",
                "드라이버, 상태 창, tt-smi와 인증서를 지우고 테스트 서명을 처음 상태로 되돌립니다. 지우고 나면 카드를 쓸 수 없습니다.");
            go.Text = Say("Remove", "제거");
        }
        else
        {
            heading.Text = update ? Say("Update the Tenstorrent card driver", "Tenstorrent 카드 드라이버 업데이트") : Say("Install the Tenstorrent card driver", "Tenstorrent 카드 드라이버 설치");
            text.Text = Say(
                "For p100a, p150a and p150b. A community driver, not made or supported by Tenstorrent.\n\n" +
                "What will be done:\n" +
                "  •  Install the driver, the card monitor and the command-line tools in " + Target + "\n" +
                "  •  Trust the certificate that this driver is signed with\n" +
                "  •  Turn on the \"test signing\" mode of Windows, if it is off\n\n" +
                "Good to know:\n" +
                "  •  Microsoft has not signed this driver. That is why it needs test signing, which makes this PC less secure: Windows then loads any driver that is signed with a trusted test certificate.\n" +
                "  •  Secure Boot must be off in the BIOS.\n" +
                "  •  The first installation needs one restart, and goes on by itself after you sign in.\n" +
                "  •  \"Installed apps\" in the Windows settings removes everything again.\n\n" +
                "Save your work and close programs that use the card first.",
                "p100a, p150a, p150b용입니다. 개인이 만드는 드라이버이며, Tenstorrent가 만들거나 지원하지 않습니다.\n\n" +
                "하는 일\n" +
                "  •  드라이버, 카드 상태 창, 명령 창용 도구를 " + Target + " 에 설치합니다.\n" +
                "  •  이 드라이버를 서명한 인증서를 믿도록 윈도우에 등록합니다.\n" +
                "  •  윈도우의 \"테스트 서명\" 모드가 꺼져 있으면 켭니다.\n\n" +
                "알아 둘 점\n" +
                "  •  마이크로소프트의 서명을 받지 않은 드라이버라서 테스트 서명이 필요합니다. 믿도록 등록한 시험용 인증서의 드라이버를 윈도우가 받아들이게 되므로 PC 보안이 그만큼 약해집니다.\n" +
                "  •  BIOS에서 보안 부팅이 꺼져 있어야 합니다.\n" +
                "  •  처음 설치할 때는 한 번 다시 시작해야 하고, 로그인하면 이어서 설치합니다.\n" +
                "  •  윈도우 설정의 \"설치된 앱\"에서 모두 지울 수 있습니다.\n\n" +
                "먼저 작업을 저장하고, 카드를 쓰는 프로그램을 닫아 주세요.");
            go.Text = update ? Say("Update", "업데이트") : Say("Install", "설치");
        }
        if (start) Shown += Start;
    }

    void Start(object sender, EventArgs e)
    {
        busy = true;
        go.Enabled = close.Enabled = false;
        text.Text = Say("Working. This takes about a minute...", "진행하고 있습니다. 1분쯤 걸립니다...");
        log.Visible = true;
        new Thread(Work) { IsBackground = true }.Start();
    }

    void Work()
    {
        int code;
        try
        {
            if (uninstall)
            {
                StopMonitor();
                code = RunScript("remove");
                if (code == 0) RemoveFiles();
            }
            else
            {
                if (!string.Equals(Self, Installed, StringComparison.OrdinalIgnoreCase)) Unpack();
                code = RunScript("setup");
            }
        }
        catch (Exception e)
        {
            if (!(e is IOException || e is UnauthorizedAccessException || e is InvalidOperationException || e is System.ComponentModel.Win32Exception)) throw;
            Log(e.Message);
            Log(Say("Close tt-smi and other programs that use the card, then try again.", "tt-smi처럼 카드를 쓰는 프로그램을 닫고 다시 해 주세요."));
            code = 1;
        }
        BeginInvoke((Action)(() => Finish(code)));
    }

    void Finish(int code)
    {
        busy = false;
        close.Enabled = true;
        if (code == RestartNeeded)
        {
            text.Text = Say("Restart the PC now. Choose Restart, not Shut down.", "이제 PC를 다시 시작해 주세요. \"시스템 종료\"가 아니라 \"다시 시작\"이어야 합니다.");
            close.Text = Say("Later", "나중에");
            go.Text = Say("Restart", "다시 시작");
            go.Click -= Start;
            go.Click += (o, e) => { Process.Start(Path.Combine(Environment.SystemDirectory, "shutdown.exe"), "/r /t 0"); Close(); };
            go.Enabled = true;
        }
        else if (code == 0) { text.Text = uninstall ? Say("Removed. A restart finishes it.", "제거했습니다. PC를 다시 시작하면 끝납니다.") : Say("Done. The card monitor is in the Start menu.", "설치가 끝났습니다. 시작 메뉴에서 카드 상태 창을 열 수 있습니다."); }
        else text.Text = Say("It did not work. The reason is at the end of the text below.", "끝내지 못했습니다. 아래 글의 끝에 이유가 있습니다.");
    }

    void Log(string line) { BeginInvoke((Action)(() => log.AppendText(line + "\r\n"))); }

    static void StopMonitor()
    {
        foreach (var p in Process.GetProcessesByName("ttwind-monitor"))
            using (p) { p.Kill(); p.WaitForExit(5000); }
    }

    void Unpack()
    {
        Log(Say("Copying files to ", "파일 복사: ") + Target);
        StopMonitor();
        Directory.CreateDirectory(Target);
        foreach (string folder in Folders.Select(f => Path.Combine(Target, f)).Where(Directory.Exists)) Directory.Delete(folder, true);
        using (var stream = Assembly.GetExecutingAssembly().GetManifestResourceStream("payload.zip"))
        using (var zip = new ZipArchive(stream))
            foreach (var entry in zip.Entries.Where(x => x.Name != ""))
            {
                string path = Path.Combine(Target, entry.FullName.Replace('/', '\\'));
                Directory.CreateDirectory(Path.GetDirectoryName(path));
                entry.ExtractToFile(path, true);
            }
        File.Copy(Self, Installed, true);

        // An earlier package wrote down there how Windows was set up before it.
        string before = Path.Combine(Path.GetDirectoryName(Self), "state.json"), state = Path.Combine(Target, "state.json");
        if (File.Exists(before) && !File.Exists(state)) File.Copy(before, state);
    }

    int RunScript(string step)
    {
        string script = Path.Combine(Target, "setup.ps1");
        if (!File.Exists(script)) throw new IOException(Say("Missing: ", "파일이 없습니다: ") + script);
        var info = new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe"),
            "-NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"[Console]::OutputEncoding = [Text.Encoding]::UTF8; & '" + script.Replace("'", "''") + "' -Step " + step + "; exit $LASTEXITCODE\"")
        { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true, StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8, WorkingDirectory = Target };
        using (var p = new Process { StartInfo = info })
        {
            DataReceivedEventHandler show = (o, e) => { if (e.Data != null) Log(e.Data); };
            p.OutputDataReceived += show;
            p.ErrorDataReceived += show;
            p.Start();
            p.BeginOutputReadLine();
            p.BeginErrorReadLine();
            p.WaitForExit();
            return p.ExitCode;
        }
    }

    void RemoveFiles()
    {
        foreach (string folder in Folders.Select(f => Path.Combine(Target, f)).Where(Directory.Exists)) Directory.Delete(folder, true);
        foreach (string file in Directory.GetFiles(Target).Where(f => !string.Equals(f, Self, StringComparison.OrdinalIgnoreCase))) File.Delete(file);
        deleteSelf = true;
    }

    protected override void OnFormClosing(FormClosingEventArgs e)
    {
        if (busy && e.CloseReason == CloseReason.UserClosing) e.Cancel = true;
        base.OnFormClosing(e);
    }

    protected override void OnFormClosed(FormClosedEventArgs e)
    {
        base.OnFormClosed(e);
        if (!deleteSelf) return;
        // A running program cannot delete itself. The folder goes only if it is empty.
        Process.Start(new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, "cmd.exe"),
            "/c ping -n 3 127.0.0.1 >nul & del \"" + Installed + "\" & rmdir \"" + Target + "\"")
        { UseShellExecute = false, CreateNoWindow = true, WorkingDirectory = Environment.SystemDirectory });
    }

    [STAThread]
    static void Main(string[] args)
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        Application.Run(new SetupForm(args.Contains("/uninstall"), args.Contains("/continue")));
    }
}
