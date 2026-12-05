using System;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media.Imaging;

namespace LiveWallSettings;

/// <summary>
/// Frames a picture in the image widget's square: drag to move, wheel/slider to zoom (the picture always covers
/// the square), black and white. Returns the framing (Result); the caller saves it.
/// </summary>
public partial class CropWindow : Window
{
    readonly double vw, vh;             // the frame: the card's shape, its longer side CropRender.View
    BitmapSource? colour, bmp;          // the picture as loaded, and as shown (black and white or not)
    double ox, oy;                      // its top-left corner in the square
    bool dragging; Point dragFrom; double dragOx, dragOy;
    bool loading;

    public Frame Result { get; private set; } = new();

    public CropWindow(string path, Frame frame, string size, string? heading = null)
    {
        InitializeComponent();
        if (heading != null) Heading.Text = heading;
        var (cw, ch) = Widget.CardSize(size);
        (vw, vh) = CropRender.ViewFor(cw / ch);
        double r = 22 * vw / cw;   // the card's corner, at this scale
        FrameBox.Width = vw; FrameBox.Height = vh;
        FrameBox.Clip = new System.Windows.Media.RectangleGeometry(new Rect(0, 0, vw, vh), r, r);
        colour = CropRender.LoadUpright(path);
        if (colour == null) { Loaded += (_, _) => { MessageBox.Show(this, "That picture couldn't be opened.", "LiveWall"); Close(); }; return; }
        loading = true;
        Grey.IsChecked = frame.Grey;
        Zoom.Value = Math.Clamp(frame.Zoom, Zoom.Minimum, Zoom.Maximum);
        loading = false;
        ShowColours();
        Rect pr = CropRender.Place(bmp!, Zoom.Value, frame.CX, frame.CY, vw, vh);
        ox = pr.X; oy = pr.Y;
        Apply();
    }

    double PicW() => bmp!.PixelWidth * Scale();
    double PicH() => bmp!.PixelHeight * Scale();
    double Scale() => Math.Max(vw / bmp!.PixelWidth, vh / bmp!.PixelHeight) * Zoom.Value;

    void ShowColours()
    {
        if (colour == null) return;
        bmp = CropRender.Colours(colour, Grey.IsChecked == true);
        Pic.Source = bmp;
    }
    void Grey_Changed(object sender, RoutedEventArgs e) { if (!loading) ShowColours(); }

    void Apply()
    {
        if (bmp == null) return;
        double w = PicW(), h = PicH();
        ox = Math.Clamp(ox, Math.Min(vw - w, 0), 0); oy = Math.Clamp(oy, Math.Min(vh - h, 0), 0);   // always covers the frame
        Pic.Width = w; Pic.Height = h;
        Canvas.SetLeft(Pic, ox); Canvas.SetTop(Pic, oy);
    }

    // zoom keeping the point under the cursor (or the centre) where it is
    void ZoomTo(double z, Point at)
    {
        if (bmp == null) return;
        double fx = (at.X - ox) / PicW(), fy = (at.Y - oy) / PicH();
        loading = true; Zoom.Value = Math.Clamp(z, Zoom.Minimum, Zoom.Maximum); loading = false;
        ox = at.X - fx * PicW(); oy = at.Y - fy * PicH();
        Apply();
    }

    void Zoom_ValueChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
    {
        if (loading || bmp == null) return;
        double z = e.NewValue; loading = true; Zoom.Value = e.OldValue; loading = false;
        ZoomTo(z, new Point(vw / 2, vh / 2));
    }
    void Frame_MouseWheel(object sender, MouseWheelEventArgs e) => ZoomTo(Zoom.Value * (e.Delta > 0 ? 1.1 : 1 / 1.1), e.GetPosition(FrameBox));

    void Frame_MouseDown(object sender, MouseButtonEventArgs e)
    {
        dragging = true; dragFrom = e.GetPosition(FrameBox); dragOx = ox; dragOy = oy;
        FrameBox.CaptureMouse();
    }
    void Frame_MouseMove(object sender, MouseEventArgs e)
    {
        if (!dragging) return;
        Vector d = e.GetPosition(FrameBox) - dragFrom;
        ox = dragOx + d.X; oy = dragOy + d.Y;
        Apply();
    }
    void Frame_MouseUp(object sender, MouseButtonEventArgs e) { dragging = false; FrameBox.ReleaseMouseCapture(); }

    void Reset_Click(object sender, RoutedEventArgs e)   // back to centred, whole square
    {
        if (bmp == null) return;
        loading = true; Zoom.Value = 1; loading = false;
        Rect r = CropRender.Place(bmp, 1, 0.5, 0.5, vw, vh); ox = r.X; oy = r.Y;
        Apply();
    }

    void Save_Click(object sender, RoutedEventArgs e)
    {
        if (bmp == null) return;
        Result = new Frame(Zoom.Value, (vw / 2 - ox) / PicW(), (vh / 2 - oy) / PicH(), Grey.IsChecked == true);
        DialogResult = true;
    }
}
