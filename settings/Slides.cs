using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace LiveWallSettings;

/// <summary>How a picture sits in the widget's square: zoom (1 = just covers it), the point of the picture at the
/// square's centre (as fractions), and black and white.</summary>
public record Frame(double Zoom = 1, double CX = 0.5, double CY = 0.5, bool Grey = false);

/// <summary>The square framing, shared by the editor (what you see) and the saved picture (what the lock shows).</summary>
public static class CropRender
{
    public const double View = 400;   // the editor's square
    public const int OutSize = 600;   // the saved square

    /// <summary>The picture's size and top-left corner in a View x View square, kept covering it.</summary>
    public static Rect Place(BitmapSource bmp, double zoom, double cx, double cy)
    {
        double scale = Math.Max(View / bmp.PixelWidth, View / bmp.PixelHeight) * zoom;
        double w = bmp.PixelWidth * scale, h = bmp.PixelHeight * scale;
        double ox = Math.Clamp(View / 2 - cx * w, View - w, 0), oy = Math.Clamp(View / 2 - cy * h, View - h, 0);
        return new Rect(ox, oy, w, h);
    }

    public static BitmapSource Colours(BitmapSource bmp, bool grey)
    {
        if (!grey) return bmp;
        var g = new FormatConvertedBitmap(bmp, PixelFormats.Gray8, null, 0);
        g.Freeze();
        return g;
    }

    /// <summary>Writes the framed square as a PNG.</summary>
    public static void Render(BitmapSource bmp, Frame f, string file)
    {
        BitmapSource src = Colours(bmp, f.Grey);
        Rect r = Place(src, f.Zoom, f.CX, f.CY);
        double k = OutSize / View;
        var visual = new DrawingVisual();
        RenderOptions.SetBitmapScalingMode(visual, BitmapScalingMode.HighQuality);
        using (DrawingContext dc = visual.RenderOpen())
            dc.DrawImage(src, new Rect(r.X * k, r.Y * k, r.Width * k, r.Height * k));
        var rtb = new RenderTargetBitmap(OutSize, OutSize, 96, 96, PixelFormats.Pbgra32);
        rtb.Render(visual);
        Directory.CreateDirectory(Path.GetDirectoryName(file)!);
        var enc = new PngBitmapEncoder();
        enc.Frames.Add(BitmapFrame.Create(rtb));
        string tmp = file + ".tmp";
        using (FileStream fs = File.Create(tmp)) enc.Save(fs);
        File.Move(tmp, file, true);   // the lock screen never sees half a file
    }

    /// <summary>Loads a picture (at most ~2400 px, plenty for a 600 px square) turned upright by its camera orientation.</summary>
    public static BitmapSource? LoadUpright(string path)
    {
        try
        {
            BitmapFrame frame = BitmapFrame.Create(new Uri(path), BitmapCreateOptions.DelayCreation, BitmapCacheOption.None);
            int orientation = 1;
            try { if (frame.Metadata is BitmapMetadata md && md.GetQuery("System.Photo.Orientation") is ushort o) orientation = o; } catch { }
            var b = new BitmapImage();
            b.BeginInit();
            b.CacheOption = BitmapCacheOption.OnLoad;
            b.CreateOptions = BitmapCreateOptions.IgnoreImageCache;
            b.UriSource = new Uri(path);
            if (frame.PixelWidth >= frame.PixelHeight && frame.PixelWidth > 2400) b.DecodePixelWidth = 2400;
            else if (frame.PixelHeight > 2400) b.DecodePixelHeight = 2400;
            b.EndInit();
            b.Freeze();
            double angle = orientation switch { 3 => 180, 6 => 90, 8 => 270, _ => 0 };
            if (angle == 0) return b;
            var t = new TransformedBitmap(b, new RotateTransform(angle));
            t.Freeze();
            return t;
        }
        catch { return null; }
    }
}

/// <summary>A picture in the image widget: LiveWall's own copy of it, and how it's framed.</summary>
public class Slide
{
    public string Id { get; set; } = Guid.NewGuid().ToString("N");
    public string Name { get; set; } = "";
    public double Zoom { get; set; } = 1;
    public double CX { get; set; } = 0.5;
    public double CY { get; set; } = 0.5;
    public bool Grey { get; set; }
    [JsonIgnore] public Frame Frame { get => new(Zoom, CX, CY, Grey); set { Zoom = value.Zoom; CX = value.CX; CY = value.CY; Grey = value.Grey; } }
}

/// <summary>
/// The image widget's pictures, in %LOCALAPPDATA%\LiveWall\slides: originals\ (copies, so moving the user's files
/// breaks nothing), slides.json (order and framing), and the framed squares NNN-id.png the lock screen shows, one
/// per interval, in name order.
/// </summary>
public class SlideStore
{
    public static readonly string Dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "LiveWall", "slides");
    static string Originals => Path.Combine(Dir, "originals");
    static string Json => Path.Combine(Dir, "slides.json");

    public List<Slide> Items { get; private set; } = new();

    public static SlideStore Load()
    {
        var s = new SlideStore();
        try { if (File.Exists(Json)) s.Items = JsonSerializer.Deserialize<List<Slide>>(File.ReadAllText(Json)) ?? new(); } catch { }
        s.Items.RemoveAll(x => !File.Exists(s.Original(x)));
        s.Migrate();
        return s;
    }

    public string Original(Slide s) => Path.Combine(Originals, s.Id + ".jpg");
    public string Square(Slide s) => Path.Combine(Dir, $"{Items.IndexOf(s):000}-{s.Id}.png");

    /// <summary>Adds pictures (a copy of each, at most 2400 px) with a centred square. Returns how many worked.</summary>
    public int Add(IEnumerable<string> files)
    {
        int n = 0;
        foreach (string f in files)
        {
            BitmapSource? bmp = CropRender.LoadUpright(f);
            if (bmp == null) continue;
            var s = new Slide { Name = Path.GetFileName(f) };
            Directory.CreateDirectory(Originals);
            var enc = new JpegBitmapEncoder { QualityLevel = 92 };
            enc.Frames.Add(BitmapFrame.Create(bmp));
            using (FileStream fs = File.Create(Original(s))) enc.Save(fs);
            Items.Add(s);
            CropRender.Render(bmp, s.Frame, Square(s));
            n++;
        }
        Save();
        return n;
    }

    public void Reframe(Slide s, Frame f)
    {
        s.Frame = f;
        BitmapSource? bmp = CropRender.LoadUpright(Original(s));
        if (bmp != null) CropRender.Render(bmp, f, Square(s));
        Save();
    }

    public void Remove(Slide s)
    {
        TryDelete(Square(s));
        TryDelete(Original(s));
        Items.Remove(s);
        Save();
    }

    public void Move(Slide s, int to)
    {
        int from = Items.IndexOf(s);
        if (from < 0 || to < 0 || to >= Items.Count || from == to) return;
        Items.RemoveAt(from); Items.Insert(to, s);
        Save();
    }

    /// <summary>Writes the list and gives every square its place-in-order name (removing strays).</summary>
    void Save()
    {
        Directory.CreateDirectory(Dir);
        File.WriteAllText(Json, JsonSerializer.Serialize(Items, new JsonSerializerOptions { WriteIndented = true }));
        var want = Items.ToDictionary(x => x.Id, x => Square(x));
        foreach (string png in Directory.GetFiles(Dir, "*.png"))
        {
            string name = Path.GetFileNameWithoutExtension(png);
            string id = name.Length > 4 ? name[4..] : "";
            if (!want.TryGetValue(id, out string? target)) { TryDelete(png); continue; }
            if (!string.Equals(png, target, StringComparison.OrdinalIgnoreCase)) File.Move(png, target, true);
        }
    }

    /// <summary>The single picture from before the collection existed becomes its first entry.</summary>
    void Migrate()
    {
        if (Items.Count > 0 || !File.Exists(Settings.WidgetImageFile)) return;
        string src = Settings.Str("ImageSource");
        if (!File.Exists(src)) return;
        static double Num(string n, double d) => double.TryParse(Settings.Str(n), NumberStyles.Float, CultureInfo.InvariantCulture, out double v) ? v : d;
        if (Add(new[] { src }) == 1)
        {
            Reframe(Items[0], new Frame(Num("ImageZoom", 1), Num("ImageCX", 0.5), Num("ImageCY", 0.5), Settings.Dw("ImageGrey", 0) != 0));
            TryDelete(Settings.WidgetImageFile);
        }
    }

    static void TryDelete(string f) { try { File.Delete(f); } catch { } }
}
