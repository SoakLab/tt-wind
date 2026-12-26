// SPDX-License-Identifier: Apache-2.0
//
// ttwind-monitor - a window like the Performance tab of Task Manager, for
// Tenstorrent cards with the tt-wind driver. (Task Manager itself only lists
// devices whose driver goes through the Windows graphics kernel.)
//
// It opens the card with a handle that only watches (TTWIND_MONITOR_SUFFIX in
// ttwind_ioctl.h), so it neither wakes a card at rest nor keeps it awake.
//
// --demo shows made-up numbers, --shot <file> [metric] saves one picture of
// the window and ends. Built by setup\build.ps1 with the C# 5 compiler that is part of Windows.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;

[assembly: AssemblyTitle("Tenstorrent card monitor (tt-wind)")]
[assembly: AssemblyProduct("tt-wind (community driver)")]

// The firmware's telemetry tags that are shown (tt-umd: TelemetryTag).
static class Tags
{
    public const int Vcore = 6, ChipPower = 7, ChipCurrent = 8, ChipTemperature = 11, Clock = 14, MemorySpeed = 23,
        FirmwareBundle = 28, Columns = 34, MemoryChannels = 36, FanRpm = 41, MemoryErrors = 50, MemoryTemperature = 51,
        BoardPowerLimit = 53, BoardPower = 54, CurrentLimit = 55, ThrottleTemperature = 56, ClockLimit = 63;
    // Not from the firmware, but what the programs tell the driver (TTWIND_USE).
    public const int Load = 100, MemoryUsed = 101;
}

sealed class Sample
{
    public ulong Valid;
    public double? Load, MemoryUsed;         // %, GB; null: an older driver
    public bool AtRest;
    public uint[] ProcessIds = new uint[0];
    public uint[] Values = new uint[64];
    public string Link = "", Board = "";

    public double? Get(int tag)
    {
        if (tag >= Tags.Load) return tag == Tags.Load ? Load : MemoryUsed;
        if ((Valid >> tag & 1) == 0 || Values[tag] == 0xFFFFFFFF) return null;
        return tag == Tags.ChipTemperature ? (int)Values[tag] / 65536.0 : Values[tag];
    }
}

// The way to the driver. One object for one card.
sealed class Card : IDisposable
{
    const uint GetDeviceInfo = 0x8D802000, LinkStatus = 0x8D802038, Telemetry = 0x8D802040, GetUse = 0x8D802048;
    const int InvalidFunction = 1;
    static Guid Interface = new Guid("1f26945f-8d80-4dbe-b4af-7c60eb3c630f");

    [DllImport("cfgmgr32", CharSet = CharSet.Unicode)]
    static extern int CM_Get_Device_Interface_List_SizeW(out uint length, ref Guid id, string device, uint flags);
    [DllImport("cfgmgr32", CharSet = CharSet.Unicode)]
    static extern int CM_Get_Device_Interface_ListW(ref Guid id, string device, char[] buffer, uint length, uint flags);
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint create, uint flags, IntPtr template);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool DeviceIoControl(Microsoft.Win32.SafeHandles.SafeFileHandle h, uint code, IntPtr input, uint inputLength, byte[] output, uint outputLength, out uint returned, IntPtr overlapped);

    readonly Microsoft.Win32.SafeHandles.SafeFileHandle handle;
    string board = "", link = "";

    public static string[] Paths()
    {
        uint length;
        if (CM_Get_Device_Interface_List_SizeW(out length, ref Interface, null, 0) != 0) return new string[0];
        var buffer = new char[length];
        if (CM_Get_Device_Interface_ListW(ref Interface, null, buffer, length, 0) != 0) return new string[0];
        return new string(buffer).Split(new[] { '\0' }, StringSplitOptions.RemoveEmptyEntries);
    }

    public Card(string path)
    {
        handle = CreateFileW(path + "\\monitor", 0xC0000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
        if (handle.IsInvalid) throw new System.ComponentModel.Win32Exception();
        try
        {
            Read();   // an older driver knows no telemetry: do not keep its card awake
            var info = Ask(GetDeviceInfo, 120);
            switch (BitConverter.ToUInt16(info, 6))
            {
                case 0x40: board = "Blackhole p150a"; break;
                case 0x41: board = "Blackhole p150b"; break;
                case 0x43: board = "Blackhole p100a"; break;
                case 0x44: board = "Blackhole p300b"; break;
                case 0x45: board = "Blackhole p300a"; break;
                case 0x46: board = "Blackhole p300c"; break;
                default: board = "Blackhole"; break;
            }
            ushort status = BitConverter.ToUInt16(Ask(LinkStatus, 16), LinkStatusOffset);
            link = string.Format("PCIe Gen{0} x{1}", status & 15, status >> 4 & 63);
        }
        catch { handle.Dispose(); throw; }
    }
    const int LinkStatusOffset = 10;

    byte[] Ask(uint code, int length)
    {
        var output = new byte[length];
        uint returned;
        if (!DeviceIoControl(handle, code, IntPtr.Zero, 0, output, (uint)length, out returned, IntPtr.Zero))
        {
            int error = Marshal.GetLastWin32Error();
            if (error == InvalidFunction)
                throw new NotSupportedException(Words.Of("This needs driver {0} or newer.", "100.4.5.0"));
            throw new System.ComponentModel.Win32Exception(error);
        }
        return output;
    }

    public Sample Read()
    {
        var raw = Ask(Telemetry, 336);
        var s = new Sample { Valid = BitConverter.ToUInt64(raw, 0), AtRest = (raw[8] & 1) != 0, Board = board, Link = link };
        s.ProcessIds = Enumerable.Range(0, Math.Min(16, (int)BitConverter.ToUInt32(raw, 12))).Select(i => BitConverter.ToUInt32(raw, 16 + 4 * i)).ToArray();
        Buffer.BlockCopy(raw, 80, s.Values, 0, 256);
        try
        {
            var use = Ask(GetUse, 16);                       // new in 100.4.7.0
            s.MemoryUsed = BitConverter.ToUInt64(use, 0) / (double)(1 << 30);
            s.Load = BitConverter.ToUInt32(use, 8) / 10.0;
        }
        catch (NotSupportedException) { }
        return s;
    }

    public void Dispose() { handle.Dispose(); }
}

sealed class Metric
{
    public string Name, Unit, LimitText, Format = "0";
    public int Tag, LimitTag;
    public double Top;                       // the axis ends here, or at the first step above what was seen
    public bool LimitIsLine;                 // the limit lies inside the plot

    public double? Limit(Sample s) { return s == null || LimitTag == 0 ? null : s.Get(LimitTag); }
}

sealed class MonitorForm : Form
{
    const int Seconds = 60;
    static readonly Metric[] Metrics = {
        new Metric { Name = Words.Of("Load"), Unit = "%", Tag = Tags.Load, Top = 100 },
        new Metric { Name = Words.Of("Memory in use"), Unit = "GB", Tag = Tags.MemoryUsed, Top = 32, Format = "0.0" },
        new Metric { Name = Words.Of("Power"), Unit = "W", Tag = Tags.BoardPower, LimitTag = Tags.BoardPowerLimit, Top = 350, LimitIsLine = true, LimitText = "limit {0:0} {1}" },
        new Metric { Name = Words.Of("Clock"), Unit = "MHz", Tag = Tags.Clock, LimitTag = Tags.ClockLimit, Top = 1500, LimitIsLine = true, LimitText = "highest {0:0} {1}" },
        new Metric { Name = Words.Of("Chip temperature"), Unit = "°C", Tag = Tags.ChipTemperature, LimitTag = Tags.ThrottleTemperature, Top = 110, LimitIsLine = true, LimitText = "slows down from {0:0} {1}" },
        new Metric { Name = Words.Of("Memory temperature"), Unit = "°C", Tag = Tags.MemoryTemperature, Top = 110 },
        new Metric { Name = Words.Of("Chip current"), Unit = "A", Tag = Tags.ChipCurrent, LimitTag = Tags.CurrentLimit, Top = 250, LimitIsLine = true, LimitText = "limit {0:0} {1}" },
    };

    readonly bool demo;
    readonly Thread reader;
    volatile bool closing;
    int selected;
    Point? mouse;

    sealed class Reading { public string Path, Trouble; public Sample Sample; }
    sealed class CardView { public string Path, Problem; public readonly List<Sample> History = new List<Sample>(); }   // one a second, null: no answer
    static readonly string[] DemoPaths = { "demo1", "demo2", "demo3" };
    static readonly List<Sample> None = new List<Sample>();
    List<CardView> cards = new List<CardView>();
    int current;                                             // the card that is shown
    string nothing = Words.Of("Looking for the card...");    // while there is none
    List<Sample> history { get { return cards.Count > 0 ? cards[current].History : None; } }
    string problem { get { return cards.Count > 0 ? cards[current].Problem : nothing; } }
    bool dark;
    Color surface, page, ink, secondInk, grid, axis, series, hover;
    Font small, normal, title, big;

    [DllImport("dwmapi")] static extern int DwmSetWindowAttribute(IntPtr w, int attribute, ref int value, int size);
    [DllImport("user32")] static extern bool SetProcessDPIAware();

    MonitorForm(bool demo, int metric)
    {
        this.demo = demo;
        selected = metric;
        base.Text = Words.Of("Tenstorrent card monitor");
        AutoScaleMode = AutoScaleMode.None;
        DoubleBuffered = true;
        ResizeRedraw = true;
        KeyPreview = true;
        StartPosition = FormStartPosition.CenterScreen;
        ClientSize = new Size(S(960), S(620));
        MinimumSize = new Size(S(760), S(540));
        try { Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch (ArgumentException) { }
        small = MakeFont(9f); normal = MakeFont(10.5f); title = MakeFont(20f); big = MakeFont(15f);
        SetTheme();
        SystemEvents.UserPreferenceChanged += ThemeChanged;
        reader = new Thread(ReadLoop) { IsBackground = true };
    }

    static Font MakeFont(float points) { return new Font(Words.Font, points); }
    static readonly float Scale96 = MeasureScale();
    static float MeasureScale() { SetProcessDPIAware(); using (var g = Graphics.FromHwnd(IntPtr.Zero)) return g.DpiX / 96f; }
    static int S(double v) { return (int)Math.Round(v * Scale96); }

    void ThemeChanged(object sender, UserPreferenceChangedEventArgs e) { SetTheme(); Invalidate(); }

    void SetTheme()
    {
        object light = Registry.GetValue(@"HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize", "AppsUseLightTheme", 1);
        dark = light is int && (int)light == 0;
        Func<string, string, Color> pick = (l, d) => ColorTranslator.FromHtml(dark ? d : l);
        surface = pick("#ffffff", "#191919"); page = pick("#f9f9f9", "#0b0b0b"); ink = pick("#191919", "#efefef");
        secondInk = pick("#666666", "#9c9c9c"); grid = pick("#e7e7e7", "#303030"); axis = pick("#c2c2c2", "#474747");
        series = pick("#6A54F0", "#9484FC"); hover = pick("#efefef", "#262626");
        BackColor = page;
        if (IsHandleCreated) DarkTitle();
    }

    void DarkTitle() { int on = dark ? 1 : 0; DwmSetWindowAttribute(Handle, 20, ref on, 4); }

    protected override void OnHandleCreated(EventArgs e) { base.OnHandleCreated(e); DarkTitle(); }
    protected override void OnShown(EventArgs e) { base.OnShown(e); reader.Start(); }
    protected override void OnFormClosed(FormClosedEventArgs e)
    {
        closing = true;
        SystemEvents.UserPreferenceChanged -= ThemeChanged;
        base.OnFormClosed(e);
    }

    // The driver answers one request after the other, so an answer can take a
    // while. The window must not wait for it.
    void ReadLoop()
    {
        var open = new Dictionary<string, Card>();
        bool tooOld = false;
        for (int tick = 0; !closing && !tooOld; tick++)   // too old: every try would wake the card
        {
            var news = new List<Reading>();
            foreach (string path in demo ? DemoPaths : Card.Paths())
            {
                var r = new Reading { Path = path };
                news.Add(r);
                Card card;
                open.TryGetValue(path, out card);
                try
                {
                    if (demo) r.Sample = Made(tick, news.Count - 1);
                    else
                    {
                        if (card == null) open[path] = card = new Card(path);
                        r.Sample = card.Read();
                    }
                }
                catch (Exception e)
                {
                    if (!(e is System.ComponentModel.Win32Exception || e is NotSupportedException)) throw;
                    r.Trouble = e is NotSupportedException ? e.Message : Words.Of("The card does not answer: {0}", e.Message);
                    tooOld |= e is NotSupportedException;
                    if (card != null) { card.Dispose(); open.Remove(path); }   // after a reset it has to be opened again
                }
            }
            foreach (string gone in open.Keys.Where(x => news.All(r => r.Path != x)).ToArray()) { open[gone].Dispose(); open.Remove(gone); }
            try { BeginInvoke((Action)(() => Add(news))); }
            catch (InvalidOperationException) { break; }              // the window has gone
            if (!tooOld) Thread.Sleep(1000);
        }
        foreach (var card in open.Values) card.Dispose();
    }

    // Each card keeps its own graphs. A card that goes takes them with it.
    void Add(List<Reading> news)
    {
        string shown = cards.Count > 0 ? cards[current].Path : null;
        cards = news.OrderBy(r => r.Path, StringComparer.OrdinalIgnoreCase).Select(r =>
        {
            var c = cards.FirstOrDefault(x => x.Path == r.Path) ?? new CardView { Path = r.Path };
            c.History.Add(r.Sample);
            if (c.History.Count > Seconds + 1) c.History.RemoveAt(0);
            c.Problem = r.Trouble;
            return c;
        }).ToList();
        current = Math.Max(0, cards.FindIndex(x => x.Path == shown));
        nothing = Words.Of("No Tenstorrent card with the tt-wind driver was found.");
        Invalidate();
    }

    static Sample Made(int t, int card)
    {
        t += card * 11;
        bool busy = t % 40 > 14;
        double wave = Math.Sin(t * 0.9) * 0.5 + Math.Sin(t * 0.37) * 0.5;
        var s = new Sample { Load = busy ? 88 + 9 * wave : 0, MemoryUsed = busy ? 21.4 + 2 * wave : 0, AtRest = !busy, Board = "Blackhole p150a", Link = "PCIe Gen4 x4" };
        s.ProcessIds = busy ? new[] { (uint)Process.GetCurrentProcess().Id } : new uint[0];
        Action<int, double> set = (tag, v) => { s.Values[tag] = (uint)v; s.Valid |= 1ul << tag; };
        double heat = busy ? Math.Min(1, (t % 40 - 14) / 12.0) : Math.Max(0, 1 - t % 40 / 14.0);
        set(Tags.BoardPower, busy ? 290 + 9 * wave : 113 + wave); set(Tags.BoardPowerLimit, 300);
        set(Tags.Clock, busy ? 830 + 25 * wave : 800); set(Tags.ClockLimit, 1350);
        set(Tags.ChipTemperature, (62 + 18 * heat) * 65536); set(Tags.ThrottleTemperature, 90);
        set(Tags.MemoryTemperature, 56 + 10 * heat); set(Tags.ChipCurrent, busy ? 200 + 8 * wave : 60); set(Tags.CurrentLimit, 200);
        set(Tags.Vcore, busy ? 712 : 735); set(Tags.ChipPower, busy ? 142 : 44); set(Tags.MemorySpeed, 16000);
        set(Tags.FirmwareBundle, 0x120A0000); set(Tags.Columns, 0x3FFF); set(Tags.MemoryChannels, 0xFF); set(Tags.MemoryErrors, 0);
        return s;
    }

    // ---- drawing ----

    const int SideWidth = 232, RowHeight = 74;

    static string Show(double? v, string unit, string format = "0") { return v == null ? "-" : v.Value.ToString(format) + " " + unit; }

    void Write(Graphics g, string s, Font f, Color c, float x, float y, StringAlignment align = StringAlignment.Near)
    {
        using (var b = new SolidBrush(c))
        using (var format = new StringFormat(StringFormatFlags.NoWrap) { Alignment = align }) g.DrawString(s, f, b, x, y, format);
    }

    double AxisTop(Metric m)
    {
        double seen = history.Where(s => s != null).Select(s => s.Get(m.Tag) ?? 0).DefaultIfEmpty(0).Max();
        double top = m.Top;
        while (top < seen) top += m.Top / 5;
        return top;
    }

    // Newest on the right. A second without an answer is a gap, not a zero.
    void Line(Graphics g, Rectangle r, Metric m, double top, float width, bool fill)
    {
        var run = new List<PointF>();
        Action flush = () =>
        {
            if (run.Count > 1)
            {
                if (fill)
                    using (var b = new SolidBrush(Color.FromArgb(26, series)))
                        g.FillPolygon(b, run.Concat(new[] { new PointF(run.Last().X, r.Bottom), new PointF(run[0].X, r.Bottom) }).ToArray());
                using (var p = new Pen(series, width) { LineJoin = LineJoin.Round }) g.DrawLines(p, run.ToArray());
            }
            run.Clear();
        };
        for (int i = 0; i < history.Count; i++)
        {
            double? v = history[i] == null ? null : history[i].Get(m.Tag);
            if (v == null) { flush(); continue; }
            run.Add(new PointF(X(r, i), Y(r, v.Value, top)));
        }
        flush();
    }

    float X(Rectangle r, int i) { return r.Right - (float)(history.Count - 1 - i) / Seconds * r.Width; }
    static float Y(Rectangle r, double v, double top) { return r.Bottom - (float)(Math.Max(0, Math.Min(v, top)) / top) * r.Height; }

    protected override void OnPaint(PaintEventArgs e)
    {
        var g = e.Graphics;
        g.SmoothingMode = SmoothingMode.AntiAlias;
        g.TextRenderingHint = System.Drawing.Text.TextRenderingHint.ClearTypeGridFit;
        g.Clear(page);
        var now = history.LastOrDefault();

        for (int i = 0; i < Metrics.Length; i++)
        {
            var m = Metrics[i];
            var row = Row(i);
            if (i == selected || mouse != null && row.Contains(mouse.Value))
                using (var b = new SolidBrush(i == selected ? (dark ? hover : grid) : hover)) g.FillRectangle(b, row);
            if (i == selected) using (var b = new SolidBrush(series)) g.FillRectangle(b, row.X, row.Y + S(18), S(3), row.Height - S(36));
            var spark = new Rectangle(row.X + S(14), row.Y + S(14), S(66), row.Height - S(28));
            using (var b = new SolidBrush(surface)) g.FillRectangle(b, spark);
            Line(g, spark, m, AxisTop(m), 1.5f * Scale96, true);
            using (var p = new Pen(axis)) g.DrawRectangle(p, spark);
            Write(g, m.Name, normal, ink, spark.Right + S(8), row.Y + S(14));
            Write(g, Show(now == null ? null : now.Get(m.Tag), m.Unit, m.Format), normal, secondInk, spark.Right + S(8), row.Y + S(38));
        }

        int left = S(SideWidth + 28), right = ClientSize.Width - S(24);
        var metric = Metrics[selected];
        Write(g, metric.Name, title, ink, left - S(4), S(12));
        Write(g, now == null ? "" : "Tenstorrent " + now.Board, normal, secondInk, cards.Count > 1 ? Tab(0).X - S(8) : right, S(28), StringAlignment.Far);
        if (cards.Count > 1) Tabs(g);

        var plot = Plot();
        double top = AxisTop(metric);
        Write(g, metric.Unit, small, secondInk, left - S(2), plot.Y - S(20));
        Write(g, string.Format("{0:0}", top), small, secondInk, right, plot.Y - S(20), StringAlignment.Far);
        using (var b = new SolidBrush(surface)) g.FillRectangle(b, plot);
        using (var p = new Pen(grid))
        {
            for (int i = 1; i < 4; i++) g.DrawLine(p, plot.X, plot.Y + plot.Height * i / 4, plot.Right, plot.Y + plot.Height * i / 4);
            for (int i = 1; i < 6; i++) g.DrawLine(p, plot.X + plot.Width * i / 6, plot.Y, plot.X + plot.Width * i / 6, plot.Bottom);
        }
        Line(g, plot, metric, top, 2f * Scale96, true);
        double? limit = metric.Limit(now);
        if (limit != null && metric.LimitIsLine)
        {
            float y = Y(plot, limit.Value, top);
            using (var p = new Pen(secondInk, Scale96) { DashStyle = DashStyle.Dash }) g.DrawLine(p, plot.X, y, plot.Right, y);
            Write(g, Words.Of(metric.LimitText, limit, metric.Unit), small, secondInk, plot.X + S(6), y - S(20));
        }
        using (var p = new Pen(axis)) g.DrawRectangle(p, plot);
        Write(g, Words.Of("60 seconds"), small, secondInk, left - S(2), plot.Bottom + S(4));
        Write(g, Words.Of("now"), small, secondInk, right, plot.Bottom + S(4), StringAlignment.Far);
        if (problem != null) Write(g, problem, normal, ink, plot.X + S(14), plot.Y + S(12));

        Hover(g, plot, metric, top);
        if (now != null) Details(g, now, left, plot.Bottom + S(36), right);
    }

    // With more than one card: a numbered field for each, eight at most at a time.
    const int MostTabs = 8;
    int FirstTab { get { return Math.Max(0, Math.Min(current - MostTabs / 2, cards.Count - MostTabs)); } }
    int TabCount { get { return Math.Min(cards.Count, MostTabs); } }
    Rectangle Tab(int i) { return new Rectangle(ClientSize.Width - S(24) - (TabCount - i) * S(30) + S(4), S(25), S(26), S(26)); }

    void Tabs(Graphics g)
    {
        for (int i = 0; i < TabCount; i++)
        {
            var r = Tab(i);
            bool on = FirstTab + i == current;
            using (var b = new SolidBrush(on ? series : mouse != null && r.Contains(mouse.Value) ? hover : surface)) g.FillRectangle(b, r);
            using (var p = new Pen(on ? series : axis)) g.DrawRectangle(p, r);
            using (var b = new SolidBrush(on ? (dark ? page : surface) : ink))
            using (var f = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
                g.DrawString((FirstTab + i + 1).ToString(), small, b, r, f);
        }
    }

    Rectangle Row(int i) { return new Rectangle(S(8), S(12) + i * S(RowHeight), S(SideWidth), S(RowHeight - 4)); }
    Rectangle Plot()
    {
        int x = S(SideWidth + 28), y = S(80);
        return new Rectangle(x, y, ClientSize.Width - S(24) - x, ClientSize.Height - y - S(214));
    }

    void Hover(Graphics g, Rectangle plot, Metric m, double top)
    {
        if (mouse == null || !plot.Contains(mouse.Value) || history.Count == 0) return;
        int back = (int)Math.Round((plot.Right - mouse.Value.X) / (double)plot.Width * Seconds);
        int i = history.Count - 1 - back;
        if (i < 0 || history[i] == null || history[i].Get(m.Tag) == null) return;
        float x = X(plot, i), y = Y(plot, history[i].Get(m.Tag).Value, top), dot = S(4);
        using (var p = new Pen(secondInk)) g.DrawLine(p, x, plot.Y, x, plot.Bottom);
        using (var b = new SolidBrush(surface)) g.FillEllipse(b, x - dot - S(2), y - dot - S(2), 2 * (dot + S(2)), 2 * (dot + S(2)));
        using (var b = new SolidBrush(series)) g.FillEllipse(b, x - dot, y - dot, 2 * dot, 2 * dot);
        string value = Show(history[i].Get(m.Tag), m.Unit, m.Format), when = back == 0 ? Words.Of("now") : Words.Of("{0} s ago", back);
        float width = Math.Max(g.MeasureString(value, big).Width, g.MeasureString(when, small).Width) + S(16), height = S(54);
        float bx = x + S(12) + width > plot.Right ? x - S(12) - width : x + S(12), by = Math.Max(plot.Y + S(4), Math.Min(y - height / 2, plot.Bottom - height - S(4)));
        using (var b = new SolidBrush(surface)) g.FillRectangle(b, bx, by, width, height);
        using (var p = new Pen(axis)) g.DrawRectangle(p, bx, by, width, height);
        Write(g, value, big, ink, bx + S(6), by + S(2));
        Write(g, when, small, secondInk, bx + S(8), by + S(32));
    }

    readonly Dictionary<uint, string> names = new Dictionary<uint, string>();
    string NameOf(uint pid)
    {
        string name;
        if (names.TryGetValue(pid, out name)) return name;
        try { using (var p = Process.GetProcessById((int)pid)) name = p.ProcessName; }
        catch (ArgumentException) { return pid.ToString(); }
        catch (InvalidOperationException) { return pid.ToString(); }
        return names[pid] = name;
    }

    static int Bits(double? v) { int n = 0; for (uint x = (uint)(v ?? 0); x != 0; x &= x - 1) n++; return n; }

    void Details(Graphics g, Sample s, int x, int y, int right)
    {
        foreach (uint gone in names.Keys.Where(k => !s.ProcessIds.Contains(k)).ToArray()) names.Remove(gone);
        double? bundle = s.Get(Tags.FirmwareBundle), clock = s.Get(Tags.MemorySpeed), rpm = s.Get(Tags.FanRpm);
        var large = new List<string[]> {
            new[] { Words.Of("State"), s.AtRest ? Words.Of("At rest") : s.ProcessIds.Length > 0 ? Words.Of("In use") : Words.Of("Awake") },
            new[] { Words.Of("Load"), Show(s.Load, "%") },
            new[] { Words.Of("Memory in use"), Show(s.MemoryUsed, "GB", "0.0") },
            new[] { Words.Of("Power"), Show(s.Get(Tags.BoardPower), "W") },
        };
        int step = Math.Min(S(150), (right - x) / 4);
        for (int i = 0; i < large.Count; i++)
        {
            Write(g, large[i][0], small, secondInk, x + i * step, y);
            Write(g, large[i][1], big, ink, x - S(2) + i * step, y + S(18));
        }
        string programs = s.ProcessIds.Length == 0 ? Words.Of("none") : string.Join(", ", s.ProcessIds.Select(NameOf).Distinct());
        var rows = new List<string[]> {
            new[] { Words.Of("Programs using it"), programs },
            new[] { Words.Of("Compute cores"), Bits(s.Get(Tags.Columns)) * 10 + "" },
            new[] { Words.Of("Memory"), Bits(s.Get(Tags.MemoryChannels)) * 4 + " GB" + (clock == null ? "" : string.Format(", {0:0.#} GT/s", clock / 1000)) },
            new[] { Words.Of("Memory errors"), Show(s.Get(Tags.MemoryErrors), "").Trim() },
            new[] { Words.Of("Chip power"), Show(s.Get(Tags.ChipPower), "W") + ", " + Show(s.Get(Tags.Vcore), "mV") },
            new[] { Words.Of("Connection"), s.Link },
            new[] { Words.Of("Firmware"), bundle == null ? "-" : string.Format("{0}.{1}.{2}", (uint)bundle >> 24, (uint)bundle >> 16 & 255, (uint)bundle >> 8 & 255) },
        };
        if (rpm != null && rpm > 0) rows.Add(new[] { Words.Of("Fan"), Show(rpm, "rpm") });
        int half = (right - x) / 2;
        for (int i = 0; i < rows.Count; i++)
        {
            int cx = x + i / 4 * half, cy = y + S(62) + i % 4 * S(24);
            Write(g, rows[i][0], small, secondInk, cx, cy);
            using (var b = new SolidBrush(ink))
            using (var f = new StringFormat(StringFormatFlags.NoWrap) { Trimming = StringTrimming.EllipsisCharacter })
                g.DrawString(rows[i][1], small, b, new RectangleF(cx + S(116), cy, half - S(124), S(22)), f);
        }
    }

    // ---- input ----

    protected override void OnMouseMove(MouseEventArgs e) { mouse = e.Location; Invalidate(); base.OnMouseMove(e); }
    protected override void OnMouseLeave(EventArgs e) { mouse = null; Invalidate(); base.OnMouseLeave(e); }
    protected override void OnMouseDown(MouseEventArgs e)
    {
        for (int i = 0; i < Metrics.Length; i++) if (Row(i).Contains(e.Location)) selected = i;
        for (int i = 0, first = FirstTab; cards.Count > 1 && i < TabCount; i++)
            if (Tab(i).Contains(e.Location)) { current = first + i; break; }
        Invalidate();
        base.OnMouseDown(e);
    }
    protected override bool ProcessCmdKey(ref Message msg, Keys key)
    {
        int step = key == Keys.Down ? 1 : key == Keys.Up ? -1 : 0;
        int turn = key == Keys.Right ? 1 : key == Keys.Left ? -1 : 0;
        if (step == 0 && turn == 0) return base.ProcessCmdKey(ref msg, key);
        if (cards.Count > 0) current = (current + turn + cards.Count) % cards.Count;
        selected = (selected + step + Metrics.Length) % Metrics.Length;
        Invalidate();
        return true;
    }

    [STAThread]
    static int Main(string[] args)
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        bool demo = args.Contains("--demo");
        int shot = Array.IndexOf(args, "--shot"), metric = 0;
        if (shot >= 0 && args.Length > shot + 2) int.TryParse(args[shot + 2], out metric);
        using (var form = new MonitorForm(demo, metric))
        {
            if (shot < 0) { Application.Run(form); return 0; }
            if (demo)
                for (int i = 0; i < Seconds; i++) form.Add(DemoPaths.Select((x, n) => new Reading { Path = x, Sample = Made(i, n) }).ToList());
            else
                using (var card = new Card(Card.Paths().First()))
                    for (int i = 0; i < 10; i++) { form.Add(new List<Reading> { new Reading { Path = "card", Sample = card.Read() } }); Thread.Sleep(200); }
            if (demo) form.current = 1;
            if (demo) form.mouse = new Point(form.Plot().X + form.Plot().Width * 3 / 5, form.Plot().Y + 50);
            using (var picture = new Bitmap(form.ClientSize.Width, form.ClientSize.Height))
            {
                using (var g = Graphics.FromImage(picture)) form.OnPaint(new PaintEventArgs(g, form.ClientRectangle));
                picture.Save(args[shot + 1]);
            }
            return 0;
        }
    }
}
