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
    public event System.ComponentModel.PropertyChangedEventHandler? PropertyChanged;

    static readonly Widget[] All =
    {
        new() { Id = "github",   Name = "GitHub",       Description = "Your contributions over the last 13 weeks", Glyph = "" },
        new() { Id = "analog",   Name = "Analog clock", Description = "A small clock face",                       Glyph = "" },
        new() { Id = "calendar", Name = "Calendar",     Description = "This month, with today marked",            Glyph = "" },
        new() { Id = "ai",       Name = "AI limits",    Description = "Claude weekly usage and its pace",          Glyph = "" },
        new() { Id = "battery",  Name = "Battery",      Description = "Laptop, phone and Bluetooth devices",      Glyph = "" },
        new() { Id = "weather",  Name = "Weather",      Description = "Now and the next four days",               Glyph = "" },
        new() { Id = "image",    Name = "Image",        Description = "Your pictures, one at a time",                 Glyph = "" },
        new() { Id = "music",    Name = "Now playing",  Description = "The Spotify track",                        Glyph = "" },
    };

    /// <summary>WidgetOrder ("github:1,calendar:0,..."); before it existed, the tray's on/off bits (Widgets).</summary>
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
                list.Add(new Widget { Id = w.Id, Name = w.Name, Description = w.Description, Glyph = w.Glyph, shown = p.Length < 2 || p[1] != "0" });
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
        foreach (Widget w in All)   // new widgets go to the end, off
            if (!list.Any(x => x.Id == w.Id))
                list.Add(new Widget { Id = w.Id, Name = w.Name, Description = w.Description, Glyph = w.Glyph, shown = false });
        return list;
    }

    public static void Save(IEnumerable<Widget> list) =>
        Settings.SetStr("WidgetOrder", string.Join(",", list.Select(w => w.Id + ":" + (w.Shown ? "1" : "0"))));
}
