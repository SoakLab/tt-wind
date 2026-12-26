// SPDX-License-Identifier: Apache-2.0
//
// The words of the setup program and the monitor in the display language of
// Windows, from languages.txt. A language or text that is not there: English.

using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Reflection;

static class Words
{
    static readonly Dictionary<string, string> Table = new Dictionary<string, string>();

    public static string Font { get { string f; return Table.TryGetValue("@font", out f) ? f : "Segoe UI"; } }

    static Words()
    {
        // /lang <name> on the command line chooses one, to look at it.
        var args = Environment.GetCommandLineArgs();
        int given = Array.IndexOf(args, "/lang");
        var culture = CultureInfo.CurrentUICulture;
        if (given >= 0 && given + 1 < args.Length)
            try { culture = CultureInfo.GetCultureInfo(args[given + 1]); } catch (CultureNotFoundException) { }

        // zh-TW -> zh-Hant -> zh, de-AT -> de
        var names = new List<string>();
        for (var c = culture; c.Name != ""; c = c.Parent) names.Add(c.Name);

        using (var r = new StreamReader(Assembly.GetExecutingAssembly().GetManifestResourceStream("languages.txt")))
        {
            string line;
            int column = 0;
            while ((line = r.ReadLine()) != null)
            {
                if (line == "" || line[0] == '#') continue;
                var cells = line.Split('|');
                if (cells[0] == "en") column = Math.Max(0, Array.FindIndex(cells, x => names.Contains(x, StringComparer.OrdinalIgnoreCase)));
                else if (column > 0) Table[cells[0].Replace("\\n", "\n")] = cells[column].Replace("\\n", "\n");
            }
        }
    }

    public static string Of(string english, params object[] values)
    {
        string text;
        if (!Table.TryGetValue(english, out text)) text = english;
        return values.Length == 0 ? text : string.Format(text, values);
    }
}
