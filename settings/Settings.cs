using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using Microsoft.Win32;

namespace LiveWallSettings;

/// <summary>
/// LiveWall's settings: HKCU\Software\LiveWall, the same values the tray app and the lock screen service read.
/// Nothing else is stored anywhere.
/// </summary>
static class Settings
{
    const string Key = @"Software\LiveWall";

    // Changes wait here until Save (the bar at the bottom of the window): reads see them, the registry doesn't.
    // A value of null means "remove it" (back to the default). Setting a value back to what's saved drops it.
    static readonly Dictionary<string, object?> pending = new();
    const string RunValue = "\u0001Run";   // Start with Windows (another key)
    public static event Action? PendingChanged;
    public static bool HasChanges => pending.Count > 0;

    static object? Saved(string name)
    {
        if (name == RunValue) return SavedStartWithWindows;
        using RegistryKey? k = Registry.CurrentUser.OpenSubKey(Key);
        return k?.GetValue(name);
    }
    static void Stage(string name, object? value)
    {
        if (Equals(Saved(name), value)) pending.Remove(name); else pending[name] = value;
        PendingChanged?.Invoke();
    }

    public static int Dw(string name, int def)
    {
        if (pending.TryGetValue(name, out object? p)) return p is int i ? i : def;
        return Saved(name) is int v ? v : def;
    }
    public static void SetDw(string name, int v) => Stage(name, v);
    public static string Str(string name, string def = "")
    {
        if (pending.TryGetValue(name, out object? p)) return p as string ?? def;
        return Saved(name) as string ?? def;
    }
    public static void SetStr(string name, string v) => Stage(name, v);
    public static void Delete(string name) => Stage(name, null);

    /// <summary>Writes every waiting change; the tray app and the lock screen service pick them up at once.</summary>
    public static void Save()
    {
        using (RegistryKey k = Registry.CurrentUser.CreateSubKey(Key))
            foreach (var (name, value) in pending)
            {
                if (name == RunValue) continue;
                if (value == null) k.DeleteValue(name, false);
                else k.SetValue(name, value, value is int ? RegistryValueKind.DWord : RegistryValueKind.String);
            }
        if (pending.TryGetValue(RunValue, out object? run)) SavedStartWithWindows = run is true;
        pending.Clear();
        PendingChanged?.Invoke();
    }
    public static void Discard() { pending.Clear(); PendingChanged?.Invoke(); }

    /// <summary>Unsaved changes for livewall.exe --render, so previews show them (LW_SET_name; empty = default).</summary>
    public static IEnumerable<KeyValuePair<string, string>> PreviewEnvironment() =>
        pending.Where(p => p.Key != RunValue).Select(p => new KeyValuePair<string, string>("LW_SET_" + p.Key, p.Value?.ToString() ?? ""));
    /// <summary>livewall.exe: recorded by the tray app at start; else the folder above this app.</summary>
    public static string ExePath
    {
        get
        {
            string p = Str("ExePath");
            if (File.Exists(p)) return p;
            return Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "..", "livewall.exe"));
        }
    }

    /// <summary>The lock screen's still frame (made by the service from the lock video).</summary>
    public static string LockStill
    {
        get
        {
            using RegistryKey? k = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\LiveWall");
            return k?.GetValue("LockImage") as string ?? "";
        }
    }

    public static bool ServiceInstalled
    {
        get
        {
            using RegistryKey? k = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Services\LiveWallLock");
            return k != null;
        }
    }

    const string RunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";
    public static bool StartWithWindows
    {
        get => pending.TryGetValue(RunValue, out object? p) ? p is true : SavedStartWithWindows;
        set => Stage(RunValue, value);
    }
    static bool SavedStartWithWindows
    {
        get
        {
            using RegistryKey? k = Registry.CurrentUser.OpenSubKey(RunKey);
            return k?.GetValue("LiveWall") is string s && s.Length > 0;
        }
        set
        {
            using RegistryKey k = Registry.CurrentUser.CreateSubKey(RunKey);
            if (value) k.SetValue("LiveWall", "\"" + ExePath + "\"");
            else k.DeleteValue("LiveWall", false);
        }
    }

    /// <summary>The image widget's square picture (the lock screen draws this file).</summary>
    public static string WidgetImageFile =>
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "LiveWall", "widget-image.png");

    /// <summary>Runs livewall.exe with arguments; elevated (UAC) when asked.</summary>
    public static Process? RunLiveWall(string args, bool admin = false)
    {
        var psi = new ProcessStartInfo(ExePath, args) { UseShellExecute = true };
        if (admin) psi.Verb = "runas";
        try { return Process.Start(psi); }
        catch (System.ComponentModel.Win32Exception) { return null; }   // UAC cancelled
    }
}

/// <summary>A lock screen widget: its place in the column and whether it shows.</summary>
public class Widget : System.ComponentModel.INotifyPropertyChanged
{
    public required string Id { get; init; }
    public required string Name { get; init; }
    public required string Description { get; init; }
    public required string Glyph { get; init; }

    bool shown;
    public bool Shown
    {
        get => shown;
        set { if (shown == value) return; shown = value; PropertyChanged?.Invoke(this, new(nameof(Shown))); }
    }

    // Its size in the lock screen's grid: columns x rows ("2x1" is wide, "1x2" tall)
    string size = "1x1";
    public string Size
    {
        get => size;
        set { if (size == value || !IsSize(value)) return; size = value; PropertyChanged?.Invoke(this, new(nameof(Size))); }
    }
    // Its own colour (colourful mode): "RRGGBB", or "" for Pulse's colours
    string color = "";
    public string Color
    {
        get => color;
        set { value ??= ""; if (color == value) return; color = value; PropertyChanged?.Invoke(this, new(nameof(Color))); PropertyChanged?.Invoke(this, new(nameof(ColorBrush))); }
    }
    public System.Windows.Media.Brush? ColorBrush => color.Length == 6
        ? new System.Windows.Media.SolidColorBrush(System.Windows.Media.Color.FromRgb(Convert.ToByte(color[..2], 16), Convert.ToByte(color[2..4], 16), Convert.ToByte(color[4..], 16))) : null;
    /// <summary>Widgets with coloured parts (a colour can be picked for them).</summary>
    public bool HasColour => Id is "calendar" or "ai" or "battery" or "github" or "analog" or "quote" or "homelab" or "countdown";
    public bool IsImage => Id.StartsWith("image");
    public bool Removable => Id is "image2" or "image3" or "image4";
    bool showSwatch;
    public bool ShowSwatch { get => showSwatch; set { if (showSwatch == value) return; showSwatch = value; PropertyChanged?.Invoke(this, new(nameof(ShowSwatch))); } }
    /// <summary>The folder name and setting suffix of an image widget: "" for the first, "2".. for the others.</summary>
    public string ImageSuffix => Id.Length > 5 ? Id[5..] : "";

    public record SizeOption(string Value, string Label);
    public static SizeOption[] SizeOptions { get; } = { new("1x1", "1 × 1"), new("2x1", "2 × 1  wide"), new("1x2", "1 × 2  tall"), new("2x2", "2 × 2") };
    static bool IsSize(string s) => SizeOptions.Any(o => o.Value == s);
    /// <summary>A card's size on the lock screen (layout units): cells of 170 with 16 between, as livewall.exe lays them out.</summary>
    public static (double W, double H) CardSize(string s)
    {
        int c = IsSize(s) ? s[0] - '0' : 1, r = IsSize(s) ? s[2] - '0' : 1;
        return (c * 170 + (c - 1) * 16, r * 170 + (r - 1) * 16);
    }
    public event System.ComponentModel.PropertyChangedEventHandler? PropertyChanged;

    static readonly Widget[] All =
    {
        new() { Id = "github",   Name = "GitHub",       Description = "Your contributions over the last 13 weeks", Glyph = "" },
        new() { Id = "analog",   Name = "Analog clock", Description = "A small clock face",                       Glyph = "" },
        new() { Id = "calendar", Name = "Calendar",     Description = "This month, with today marked",            Glyph = "" },
        new() { Id = "ai",       Name = "AI limits",    Description = "Outer ring 5-hour, inner ring weekly",      Glyph = "" },
        new() { Id = "battery",  Name = "Battery",      Description = "Laptop, phone and Bluetooth devices",      Glyph = "" },
        new() { Id = "weather",  Name = "Weather",      Description = "Now and the next four days",               Glyph = "" },
        new() { Id = "image",    Name = "Image",        Description = "Your pictures, one at a time",                 Glyph = "" },
        new() { Id = "quote",    Name = "Quote",        Description = "A wise quote, a new one each day",          Glyph = "\uE8BD" },
        new() { Id = "image2",   Name = "Image 2",      Description = "More pictures, its own choice",             Glyph = "\uEB9F" },
        new() { Id = "image3",   Name = "Image 3",      Description = "More pictures, its own choice",             Glyph = "\uEB9F" },
        new() { Id = "image4",   Name = "Image 4",      Description = "More pictures, its own choice",             Glyph = "\uEB9F" },
        new() { Id = "music",    Name = "Now playing",  Description = "The Spotify track",                        Glyph = "" },
        new() { Id = "homelab",  Name = "Homelab",      Description = "Your home server: uptime, apps and alerts", Glyph = "\uE774" },
        new() { Id = "countdown", Name = "Countdown",   Description = "The days to your event",                    Glyph = "\uE916" },
    };

    /// <summary>WidgetOrder ("github:1:2x1,calendar:0:1x1,..."); before it existed, the tray's on/off bits (Widgets).</summary>
    public static List<Widget> Load()
    {
        var list = new List<Widget>();
        string spec = Settings.Str("WidgetOrder");
        if (spec.Length > 0)
        {
            foreach (string item in spec.Split(',', StringSplitOptions.RemoveEmptyEntries))
            {
                string[] p = item.Split(':');
                Widget? w = All.FirstOrDefault(x => x.Id == p[0]);
                if (w == null || list.Any(x => x.Id == w.Id)) continue;
                list.Add(new Widget { Id = w.Id, Name = w.Name, Description = w.Description, Glyph = w.Glyph, shown = p.Length < 2 || p[1] != "0",
                                      size = p.Length > 2 && IsSize(p[2]) ? p[2] : "1x1", color = p.Length > 3 && p[3].Length == 6 ? p[3] : "" });
            }
        }
        else
        {
            int mask = Settings.Dw("Widgets", 0x3F);
            string[] bits = { "calendar", "weather", "ai", "music", "battery", "analog" };
            foreach (string id in bits)
            {
                Widget w = All.First(x => x.Id == id);
                list.Add(new Widget { Id = w.Id, Name = w.Name, Description = w.Description, Glyph = w.Glyph, shown = (mask >> Array.IndexOf(bits, id) & 1) != 0 });
            }
        }
        foreach (Widget w in All)   // new widgets go to the end, off (extra image widgets only when added)
            if (!list.Any(x => x.Id == w.Id) && !w.Removable)
                list.Add(new Widget { Id = w.Id, Name = w.Name, Description = w.Description, Glyph = w.Glyph, shown = false });
        return list;
    }

    public static void Save(IEnumerable<Widget> list) =>
        Settings.SetStr("WidgetOrder", string.Join(",", list.Select(w => w.Id + ":" + (w.Shown ? "1" : "0") + ":" + w.Size + (w.Color.Length == 6 ? ":" + w.Color : ""))));

    /// <summary>An extra image widget (image2..image4), or null when all four exist.</summary>
    public static Widget? NewImage(IEnumerable<Widget> list)
    {
        Widget? w = All.FirstOrDefault(x => x.Removable && !list.Any(y => y.Id == x.Id));
        return w == null ? null : new Widget { Id = w.Id, Name = w.Name, Description = w.Description, Glyph = w.Glyph, shown = true };
    }
}
