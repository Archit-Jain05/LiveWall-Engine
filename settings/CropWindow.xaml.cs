using System;
using System.Globalization;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace LiveWallSettings;

/// <summary>
/// Positions a picture inside the image widget's square: drag to move, wheel/slider to zoom (the picture always
/// covers the square). Save writes the square as a 600 x 600 PNG the lock screen draws, and remembers the source,
/// zoom and centre so "Adjust…" reopens it as it was.
/// </summary>
public partial class CropWindow : Window
{
    const double View = 400;      // the square on screen
    const int OutSize = 600;      // the saved picture
    string source;
    BitmapSource? colour, bmp;    // the picture as loaded, and as shown/saved (black and white or not)
    double baseScale = 1, ox, oy; // picture size at zoom 1 (covers the square), its top-left in the square
    bool dragging; Point dragFrom; double dragOx, dragOy;
    bool loading;

    public CropWindow(string path, bool fresh)
    {
        InitializeComponent();
        source = path;
        Open(path, !fresh);
    }

    void Open(string path, bool restore)
    {
        colour = LoadUpright(path);
        if (colour == null) { MessageBox.Show(this, "That file couldn't be opened as a picture.", "LiveWall"); return; }
        source = path;
        loading = true; Grey.IsChecked = restore && Settings.Dw("ImageGrey", 0) != 0; loading = false;
        ShowColours();
        baseScale = Math.Max(View / bmp.PixelWidth, View / bmp.PixelHeight);
        double zoom = 1, cx = 0.5, cy = 0.5;
        if (restore)
        {
            zoom = Num("ImageZoom", 1); cx = Num("ImageCX", 0.5); cy = Num("ImageCY", 0.5);
        }
        loading = true; Zoom.Value = Math.Clamp(zoom, Zoom.Minimum, Zoom.Maximum); loading = false;
        double w = PicW(), h = PicH();
        ox = View / 2 - cx * w; oy = View / 2 - cy * h;
        Apply();
    }

    static double Num(string name, double def) =>
        double.TryParse(Settings.Str(name), NumberStyles.Float, CultureInfo.InvariantCulture, out double v) ? v : def;

    double PicW() => bmp!.PixelWidth * baseScale * Zoom.Value;
    double PicH() => bmp!.PixelHeight * baseScale * Zoom.Value;

    // black and white: the same picture, so its size and place in the square stay as they are
    void ShowColours()
    {
        if (colour == null) return;
        if (Grey.IsChecked == true) { var g = new FormatConvertedBitmap(colour, PixelFormats.Gray8, null, 0); g.Freeze(); bmp = g; }
        else bmp = colour;
        Pic.Source = bmp;
    }
    void Grey_Changed(object sender, RoutedEventArgs e) { if (!loading) ShowColours(); }

    void Apply()
    {
        if (bmp == null) return;
        double w = PicW(), h = PicH();
        ox = Math.Clamp(ox, View - w, 0); oy = Math.Clamp(oy, View - h, 0);   // always covers the square
        Pic.Width = w; Pic.Height = h;
        Canvas.SetLeft(Pic, ox); Canvas.SetTop(Pic, oy);
    }

    // zoom keeping the point under the cursor (or the centre) where it is
    void ZoomTo(double z, Point at)
    {
        if (bmp == null) return;
        double w0 = PicW(), h0 = PicH();
        double fx = (at.X - ox) / w0, fy = (at.Y - oy) / h0;
        loading = true; Zoom.Value = Math.Clamp(z, Zoom.Minimum, Zoom.Maximum); loading = false;
        ox = at.X - fx * PicW(); oy = at.Y - fy * PicH();
        Apply();
    }

    void Zoom_ValueChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
    {
        if (loading || bmp == null) return;
        double z = e.NewValue; loading = true; Zoom.Value = e.OldValue; loading = false;
        ZoomTo(z, new Point(View / 2, View / 2));
    }
    void Frame_MouseWheel(object sender, MouseWheelEventArgs e) => ZoomTo(Zoom.Value * (e.Delta > 0 ? 1.1 : 1 / 1.1), e.GetPosition(Frame));

    void Frame_MouseDown(object sender, MouseButtonEventArgs e)
    {
        dragging = true; dragFrom = e.GetPosition(Frame); dragOx = ox; dragOy = oy;
        Frame.CaptureMouse();
    }
    void Frame_MouseMove(object sender, MouseEventArgs e)
    {
        if (!dragging) return;
        Vector d = e.GetPosition(Frame) - dragFrom;
        ox = dragOx + d.X; oy = dragOy + d.Y;
        Apply();
    }
    void Frame_MouseUp(object sender, MouseButtonEventArgs e) { dragging = false; Frame.ReleaseMouseCapture(); }

    void ChooseOther_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new Microsoft.Win32.OpenFileDialog { Title = "Image for the lock screen", Filter = "Pictures|*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.tif;*.tiff;*.heic;*.webp|All files|*.*" };
        if (dlg.ShowDialog(this) == true) Open(dlg.FileName, false);
    }

    void Save_Click(object sender, RoutedEventArgs e)
    {
        if (bmp == null) return;
        double f = OutSize / View;
        var visual = new DrawingVisual();
        using (DrawingContext dc = visual.RenderOpen())
            dc.DrawImage(bmp, new Rect(ox * f, oy * f, PicW() * f, PicH() * f));
        RenderOptions.SetBitmapScalingMode(visual, BitmapScalingMode.HighQuality);
        var rtb = new RenderTargetBitmap(OutSize, OutSize, 96, 96, PixelFormats.Pbgra32);
        rtb.Render(visual);
        string file = Settings.WidgetImageFile;
        Directory.CreateDirectory(Path.GetDirectoryName(file)!);
        var enc = new PngBitmapEncoder();
        enc.Frames.Add(BitmapFrame.Create(rtb));
        using (FileStream fs = File.Create(file)) enc.Save(fs);

        double cx = (View / 2 - ox) / PicW(), cy = (View / 2 - oy) / PicH();
        Settings.SetStr("ImageSource", source);
        Settings.SetDw("ImageGrey", Grey.IsChecked == true ? 1 : 0);
        Settings.SetStr("ImageZoom", Zoom.Value.ToString(CultureInfo.InvariantCulture));
        Settings.SetStr("ImageCX", cx.ToString(CultureInfo.InvariantCulture));
        Settings.SetStr("ImageCY", cy.ToString(CultureInfo.InvariantCulture));
        DialogResult = true;
    }

    /// <summary>Loads a picture (at most ~2400 px wide, which is plenty) turned upright by its camera orientation.</summary>
    static BitmapSource? LoadUpright(string path)
    {
        try
        {
            BitmapFrame frame = BitmapFrame.Create(new Uri(path), BitmapCreateOptions.DelayCreation, BitmapCacheOption.None);
            int orientation = 1;
            try { if (frame.Metadata is BitmapMetadata md && md.GetQuery("System.Photo.Orientation") is ushort o) orientation = o; } catch { }
            var b = new BitmapImage();
            b.BeginInit();
            b.CacheOption = BitmapCacheOption.OnLoad;
            b.UriSource = new Uri(path);
            if (frame.PixelWidth > 2400) b.DecodePixelWidth = 2400;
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
