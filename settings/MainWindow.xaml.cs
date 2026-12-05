using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace LiveWallSettings;

public partial class MainWindow : Window
{
    readonly ObservableCollection<Widget> widgets = new(Widget.Load());
    readonly DispatcherTimer previewDelay = new() { Interval = TimeSpan.FromMilliseconds(400) };
    readonly DispatcherTimer stillWatch = new() { Interval = TimeSpan.FromSeconds(2) };
    readonly string previewDir = Path.Combine(Path.GetTempPath(), "LiveWall");
    readonly Image[] styleThumbs = new Image[4];
    readonly RadioButton[] styleCards = new RadioButton[4];
    bool previewBusy, previewAgain, thumbsBusy, thumbsAgain;
    bool loading;   // filling the controls from the settings: their change events must not write anything back
    string lastStill = "";

    static readonly (string Name, string Note)[] Styles =
    {
        ("Tall", "Heavy tall digits, coloured from the wallpaper"),
        ("Rounded", "Rounded digits, date and weather below"),
        ("Compressed", "Very large, see-through, no colon"),
        ("Classic", "Compact, beside the widgets, date below"),
    };

    public MainWindow()
    {
        InitializeComponent();
        Directory.CreateDirectory(previewDir);
        previewDelay.Tick += (_, _) => { previewDelay.Stop(); RenderPreview(); };
        stillWatch.Tick += (_, _) => { if (Settings.LockStill != lastStill) { RequestPreview(); RenderThumbs(); } };
        BuildStyleCards();
        WidgetList.ItemsSource = widgets;
        PictureList.ItemsSource = pictures;
        LoadPictures();
        foreach (Widget w in widgets) w.PropertyChanged += (_, _) => SaveWidgets();   // a switch flipped (mouse, keyboard or screen reader)
        LoadAll();
        lastStill = Settings.LockStill;
        Loaded += (_, _) => { RenderPreview(); RenderThumbs(); stillWatch.Start(); };
        string[] args = Environment.GetCommandLineArgs();
        int pg = Array.IndexOf(args, "--page");
        if (pg > 0 && pg + 1 < args.Length) ShowPage(args[pg + 1]);
        int cr = Array.IndexOf(args, "--crop");   // straight to the framing editor with a picture (tests)
        if (cr > 0 && cr + 1 < args.Length) Loaded += (_, _) => { ShowPage("Widgets"); new CropWindow(args[cr + 1], new Frame()) { Owner = this }.ShowDialog(); };
        Activated += (_, _) => { LoadAll(); RequestPreview(); };   // the tray may have changed something meanwhile
        Settings.PendingChanged += () => SaveBar.Visibility = Settings.HasChanges ? Visibility.Visible : Visibility.Collapsed;
        InputBindings.Add(new KeyBinding(new SaveCommand(this), Key.S, ModifierKeys.Control));
        Closing += (_, e) =>
        {
            if (!Settings.HasChanges) return;
            MessageBoxResult r = MessageBox.Show(this, "Save your changes before closing?", "LiveWall", MessageBoxButton.YesNoCancel, MessageBoxImage.Question);
            if (r == MessageBoxResult.Yes) Settings.Save();
            else if (r == MessageBoxResult.Cancel) e.Cancel = true;
        };
        Deactivated += (_, _) => TrimMemory();                          // in the background: give the memory back
    }

    // ---------------- loading ----------------
    void LoadAll()
    {
        loading = true;
        try { Fill(); } finally { loading = false; }
    }
    void Fill()
    {
        DesktopEnabled.IsChecked = Settings.Dw("DesktopEnabled", 1) != 0;
        DesktopOptions.IsEnabled = DesktopEnabled.IsChecked == true;
        DesktopOptions.Opacity = DesktopOptions.IsEnabled ? 1 : 0.5;
        DesktopVideoName.Text = FileLabel(Settings.Str("Video"), "Nothing chosen yet");
        LockVideoName.Text = FileLabel(Settings.Str("LockVideo", Settings.Str("Video")), "Same as the desktop");
        PauseOnBattery.IsChecked = Settings.Dw("PauseOnBattery", 0) != 0;
        KeepPlaying.IsChecked = Settings.Dw("KeepPlaying", 0) != 0;
        WorkMode.IsChecked = Settings.Dw("WorkMode", 0) != 0;
        StartWithWindows.IsChecked = Settings.StartWithWindows;
        LockEnabled.IsChecked = Settings.Dw("LockEnabled", 1) != 0;
        DepthEffect.IsChecked = Settings.Dw("DepthEffect", 1) != 0;

        bool svc = Settings.ServiceInstalled;
        ServiceButton.Content = svc ? "Remove (admin)" : "Install (admin)";
        ServiceNote.Text = svc ? "Installed. It shows the live lock screen and starts with Windows."
                               : "Not installed. It's needed for the live lock screen.";
        LockEnabled.IsEnabled = DepthEffect.IsEnabled = svc;

        int style = Math.Clamp(Settings.Dw("ClockStyle", 0), 0, 3);
        styleCards[style].IsChecked = true;
        int color = Settings.Dw("ClockColor", -1);
        (color == -1 ? ColorAuto : color == 0xFFFFFF ? ColorWhite : color == 0 ? ColorBlack : ColorCustom).IsChecked = true;
        SwatchFill.Background = new SolidColorBrush(FromRef(Settings.Dw("ClockColorCustom", color is -1 or 0 or 0xFFFFFF ? 0x3C8CFF : color)));

        (Settings.Dw("WidgetsRight", 0) != 0 ? SideRight : SideLeft).IsChecked = true;
        if (!GitHubUser.IsKeyboardFocused) GitHubUser.Text = Settings.Str("GitHubUser");
        int every = Settings.Dw("ImageSlideMinutes", 60);
        SlideEvery.SelectedItem = SlideEvery.Items.Cast<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == every.ToString()) ?? SlideEvery.Items[2];

        VersionText.Text = "Version " + Assembly.GetExecutingAssembly().GetName().Version?.ToString(3) +
                           (File.Exists(Settings.ExePath) ? "  ·  wallpaper engine built " + File.GetLastWriteTime(Settings.ExePath).ToString("d MMM yyyy") : "");
    }

    static string FileLabel(string path, string empty) =>
        string.IsNullOrEmpty(path) ? empty : (IsPicture(path) ? "Picture  ·  " : "Video  ·  ") + Path.GetFileName(path);
    static bool IsPicture(string path) =>
        new[] { ".jpg", ".jpeg", ".png", ".bmp", ".gif", ".tif", ".tiff" }.Contains(Path.GetExtension(path).ToLowerInvariant());

    // ---------------- navigation ----------------
    public void ShowPage(string tag)
    {
        foreach (ListBoxItem item in Nav.Items) if ((string)item.Tag == tag) { Nav.SelectedItem = item; break; }
    }
    void Nav_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (PageDesktop == null || Nav.SelectedItem is not ListBoxItem item) return;
        string tag = (string)item.Tag;
        PageDesktop.Visibility = tag == "Desktop" ? Visibility.Visible : Visibility.Collapsed;
        PageLock.Visibility = tag == "Lock" ? Visibility.Visible : Visibility.Collapsed;
        PageClock.Visibility = tag == "Clock" ? Visibility.Visible : Visibility.Collapsed;
        PageWidgets.Visibility = tag == "Widgets" ? Visibility.Visible : Visibility.Collapsed;
        PageAbout.Visibility = tag == "About" ? Visibility.Visible : Visibility.Collapsed;
    }

    // ---------------- simple switches (the Tag names the setting) ----------------
    void Toggle_Click(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        var box = (CheckBox)sender;
        Settings.SetDw((string)box.Tag, box.IsChecked == true ? 1 : 0);
        if (box == DesktopEnabled) { DesktopOptions.IsEnabled = box.IsChecked == true; DesktopOptions.Opacity = DesktopOptions.IsEnabled ? 1 : 0.5; }
        RequestPreview();
    }

    void StartWithWindows_Click(object sender, RoutedEventArgs e) { if (!loading) Settings.StartWithWindows = StartWithWindows.IsChecked == true; }

    // ---------------- videos ----------------
    static string? PickVideo(string title)
    {
        var dlg = new Microsoft.Win32.OpenFileDialog
        {
            Title = title,
            Filter = "Videos and pictures|*.mp4;*.mov;*.mkv;*.wmv;*.avi;*.webm;*.m4v;*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.tif;*.tiff" +
                     "|Videos|*.mp4;*.mov;*.mkv;*.wmv;*.avi;*.webm;*.m4v|Pictures|*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.tif;*.tiff",
        };
        return dlg.ShowDialog() == true ? dlg.FileName : null;
    }

    void ChooseDesktopVideo_Click(object sender, RoutedEventArgs e)
    {
        string? v = PickVideo("Desktop wallpaper");
        if (v == null) return;
        Settings.SetStr("Video", v);   // the wallpaper switches at once
        LoadAll();
    }

    void ChooseLockVideo_Click(object sender, RoutedEventArgs e)
    {
        string? v = PickVideo("Lock screen wallpaper");
        if (v == null) return;
        Settings.SetStr("LockVideo", v);   // the service copies it and makes its still; the preview follows (stillWatch)
        LockVideoName.Text = FileLabel(v, "") + "  ·  preparing…";
    }

    static void OpenSettingsPage(string uri) => Process.Start(new ProcessStartInfo(uri) { UseShellExecute = true });
    void WindowsWallpaper_Click(object sender, RoutedEventArgs e) => OpenSettingsPage("ms-settings:personalization-background");
    void WindowsLockScreen_Click(object sender, RoutedEventArgs e) => OpenSettingsPage("ms-settings:lockscreen");

    // ---------------- lock screen ----------------
    void PreviewLock_Click(object sender, RoutedEventArgs e)
    {
        string video = Settings.Str("LockVideo", Settings.Str("Video"));
        string profile = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        Settings.RunLiveWall($"--lockscreen \"{video}\" 0 \"{profile}\" - --preview");
    }

    async void Service_Click(object sender, RoutedEventArgs e)
    {
        bool svc = Settings.ServiceInstalled;
        using Process? p = Settings.RunLiveWall(svc ? "--uninstall" : "--install", admin: true);
        if (p == null) return;
        ServiceButton.IsEnabled = false;
        await Task.Run(() => p.WaitForExit(60000));
        ServiceButton.IsEnabled = true;
        LoadAll();
    }

    // ---------------- clock ----------------
    void BuildStyleCards()
    {
        for (int i = 0; i < 4; i++)
        {
            var thumb = new Image { Width = 240, Height = 135, Stretch = Stretch.UniformToFill };
            var picture = new Border { CornerRadius = new CornerRadius(6), ClipToBounds = true, Background = new SolidColorBrush(Color.FromRgb(16, 16, 20)), Child = thumb, Width = 240, Height = 135 };
            var text = new StackPanel { Margin = new Thickness(2, 8, 2, 2) };
            text.Children.Add(new TextBlock { Text = Styles[i].Name, FontSize = 14, FontWeight = FontWeights.SemiBold });
            text.Children.Add(new TextBlock { Text = Styles[i].Note, Style = (Style)FindResource("RowNote"), Width = 236 });
            var body = new StackPanel(); body.Children.Add(picture); body.Children.Add(text);
            int index = i;
            var card = new RadioButton { Style = (Style)FindResource("ChoiceCard"), GroupName = "ClockStyle", Content = body };
            card.Checked += (_, _) => { if (!loading) { Settings.SetDw("ClockStyle", index); RequestPreview(); } };
            styleThumbs[i] = thumb; styleCards[i] = card;
            StyleCards.Children.Add(card);
        }
    }

    void Color_Click(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        if (sender == ColorAuto) Settings.Delete("ClockColor");
        else if (sender == ColorWhite) Settings.SetDw("ClockColor", 0xFFFFFF);
        else if (sender == ColorBlack) Settings.SetDw("ClockColor", 0);
        else
        {
            int custom = Settings.Dw("ClockColorCustom", -1);
            if (custom < 0) { PickColor_Click(sender, e); return; }
            Settings.SetDw("ClockColor", custom);
        }
        RequestPreview(); RenderThumbs();
    }

    void PickColor_Click(object sender, RoutedEventArgs e)
    {
        using var dlg = new System.Windows.Forms.ColorDialog { FullOpen = true, AnyColor = true };
        int cur = Settings.Dw("ClockColorCustom", 0x3C8CFF);
        Color c0 = FromRef(cur);
        dlg.Color = System.Drawing.Color.FromArgb(c0.R, c0.G, c0.B);
        if (dlg.ShowDialog() != System.Windows.Forms.DialogResult.OK) { LoadAll(); return; }
        int colorRef = dlg.Color.R | dlg.Color.G << 8 | dlg.Color.B << 16;   // Windows COLORREF (0x00BBGGRR)
        Settings.SetDw("ClockColorCustom", colorRef);
        Settings.SetDw("ClockColor", colorRef);
        ColorCustom.IsChecked = true;
        SwatchFill.Background = new SolidColorBrush(FromRef(colorRef));
        RequestPreview(); RenderThumbs();
    }

    static Color FromRef(int c) => Color.FromRgb((byte)(c & 255), (byte)(c >> 8 & 255), (byte)(c >> 16 & 255));

    // ---------------- widgets ----------------
    void Side_Click(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        Settings.SetDw("WidgetsRight", SideRight.IsChecked == true ? 1 : 0);
        RequestPreview();
    }

    void SaveWidgets() { Widget.Save(widgets); RequestPreview(); }

    void MoveUp_Click(object sender, RoutedEventArgs e) => Move(((FrameworkElement)sender).DataContext as Widget, -1);
    void MoveDown_Click(object sender, RoutedEventArgs e) => Move(((FrameworkElement)sender).DataContext as Widget, +1);
    void Move(Widget? w, int by)
    {
        if (w == null) return;
        int i = widgets.IndexOf(w), j = i + by;
        if (i < 0 || j < 0 || j >= widgets.Count) return;
        widgets.Move(i, j);
        SaveWidgets();
    }

    // drag a row onto another to put it there
    Point dragFrom; Widget? dragging;
    void Row_MouseDown(object sender, MouseButtonEventArgs e)
    {
        dragging = IsControl(e.OriginalSource as DependencyObject) ? null : ((FrameworkElement)sender).DataContext as Widget;
        dragFrom = e.GetPosition(this);
    }
    void Row_MouseMove(object sender, MouseEventArgs e)
    {
        if (dragging == null || e.LeftButton != MouseButtonState.Pressed) return;
        Vector d = e.GetPosition(this) - dragFrom;
        if (Math.Abs(d.Y) < 6 && Math.Abs(d.X) < 6) return;
        Widget w = dragging; dragging = null;
        DragDrop.DoDragDrop((DependencyObject)sender, w, DragDropEffects.Move);
    }
    void Row_DragOver(object sender, DragEventArgs e)
    {
        e.Effects = e.Data.GetDataPresent(typeof(Widget)) ? DragDropEffects.Move : DragDropEffects.None;
        e.Handled = true;
    }
    void Row_Drop(object sender, DragEventArgs e)
    {
        if (e.Data.GetData(typeof(Widget)) is not Widget src || ((FrameworkElement)sender).DataContext is not Widget dst || src == dst) return;
        widgets.Move(widgets.IndexOf(src), widgets.IndexOf(dst));
        SaveWidgets();
    }
    static bool IsControl(DependencyObject? d)
    {
        for (; d != null; d = d is Visual or System.Windows.Media.Media3D.Visual3D ? VisualTreeHelper.GetParent(d) : LogicalTreeHelper.GetParent(d))
            if (d is ButtonBase or TextBox) return true;
        return false;
    }

    void GitHubUser_KeyDown(object sender, KeyEventArgs e) { if (e.Key == Key.Enter) SaveGitHubUser(); }
    void GitHubUser_LostFocus(object sender, RoutedEventArgs e) => SaveGitHubUser();
    void SaveGitHubUser()
    {
        string u = GitHubUser.Text.Trim();
        if (u.Length > 0 && !Regex.IsMatch(u, "^[A-Za-z0-9-]{1,39}$")) { GitHubUser.Text = Settings.Str("GitHubUser"); return; }
        if (u == Settings.Str("GitHubUser")) return;
        if (u.Length == 0) Settings.Delete("GitHubUser"); else Settings.SetStr("GitHubUser", u);
        RequestPreview();
    }

    // ---------------- image widget: the pictures added here, each framed in its square ----------------
    public class PictureView { public required Slide Slide { get; init; } public string Name => Slide.Name; public BitmapSource? Thumb { get; set; } }
    SlideStore store = SlideStore.Load();
    readonly ObservableCollection<PictureView> pictures = new();

    void LoadPictures()
    {
        pictures.Clear();
        foreach (Slide s in store.Items) pictures.Add(new PictureView { Slide = s, Thumb = LoadBitmap(store.Square(s), 208) });
        int n = pictures.Count;
        PicturesNote.Text = n == 0 ? "Add pictures to show one in a rounded square on the lock screen. Two or more take turns."
                          : n == 1 ? "1 picture. Click it to choose which part shows in the square."
                          : $"{n} pictures, taking turns. Click one to choose which part shows in the square.";
        SlideRow.Visibility = n >= 2 ? Visibility.Visible : Visibility.Collapsed;
    }

    void AddPictures_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new Microsoft.Win32.OpenFileDialog
        {
            Title = "Pictures for the lock screen", Multiselect = true,
            Filter = "Pictures|*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.tif;*.tiff;*.heic;*.webp|All files|*.*",
        };
        if (dlg.ShowDialog() != true) return;
        Mouse.OverrideCursor = Cursors.Wait;
        try { store.Add(dlg.FileNames); } finally { Mouse.OverrideCursor = null; }
        ShowImageWidget();
        LoadPictures();
        RequestPreview();
    }

    void ShowImageWidget()   // adding pictures means wanting to see them
    {
        Widget image = widgets.First(w => w.Id == "image");
        if (!image.Shown) image.Shown = true;   // saves (PropertyChanged)
    }

    void FramePicture_Click(object sender, RoutedEventArgs e)
    {
        if (((FrameworkElement)sender).DataContext is not PictureView v) return;
        var crop = new CropWindow(store.Original(v.Slide), v.Slide.Frame) { Owner = this };
        if (crop.ShowDialog() != true) return;
        store.Reframe(v.Slide, crop.Result);
        LoadPictures();
        RequestPreview();
    }

    void RemovePicture_Click(object sender, RoutedEventArgs e)
    {
        if (((FrameworkElement)sender).DataContext is not PictureView v) return;
        store.Remove(v.Slide);
        LoadPictures();
        RequestPreview();
    }

    void PictureEarlier_Click(object sender, RoutedEventArgs e)
    {
        if (((FrameworkElement)sender).DataContext is not PictureView v) return;
        store.Move(v.Slide, store.Items.IndexOf(v.Slide) - 1);
        LoadPictures();
        RequestPreview();
    }

    void SlideEvery_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (loading || SlideEvery.SelectedItem is not ComboBoxItem item) return;
        Settings.SetDw("ImageSlideMinutes", int.Parse((string)item.Tag));
        RequestPreview();
    }
    // ---------------- save / discard ----------------
    void Save_Click(object sender, RoutedEventArgs e) => SaveNow();
    void SaveNow() { if (!Settings.HasChanges) return; Settings.Save(); LoadAll(); }
    void Discard_Click(object sender, RoutedEventArgs e)
    {
        Settings.Discard();
        foreach (Widget w in widgets.ToList()) widgets.Remove(w);
        foreach (Widget w in Widget.Load()) { w.PropertyChanged += (_, _) => SaveWidgets(); widgets.Add(w); }
        LoadAll(); RequestPreview(); RenderThumbs();
    }
    sealed class SaveCommand(MainWindow w) : ICommand
    {
        public event EventHandler? CanExecuteChanged { add { } remove { } }
        public bool CanExecute(object? p) => true;
        public void Execute(object? p) => w.SaveNow();
    }

    // ---------------- about ----------------
    void Restart_Click(object sender, RoutedEventArgs e)
    {
        string exe = Settings.ExePath;
        foreach (Process p in Process.GetProcessesByName("livewall"))
        {
            try { if (string.Equals(p.MainModule?.FileName, exe, StringComparison.OrdinalIgnoreCase)) { p.Kill(); p.WaitForExit(3000); } }
            catch { }   // the lock screen's own copies run as SYSTEM: not ours to touch
        }
        Process.Start(new ProcessStartInfo(exe) { UseShellExecute = true });
    }

    void OpenLog_Click(object sender, RoutedEventArgs e)
    {
        string log = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "LiveWall", "log.txt");
        if (File.Exists(log)) Process.Start(new ProcessStartInfo("notepad.exe", "\"" + log + "\"") { UseShellExecute = true });
    }

    [System.Runtime.InteropServices.DllImport("psapi.dll")] static extern bool EmptyWorkingSet(IntPtr process);
    static void TrimMemory()
    {
        GC.Collect(); GC.WaitForPendingFinalizers(); GC.Collect();
        EmptyWorkingSet(Process.GetCurrentProcess().Handle);
    }

    // ---------------- previews: livewall.exe draws the real lock screen from the current settings ----------------
    void RequestPreview() { previewDelay.Stop(); previewDelay.Start(); }

    async void RenderPreview()
    {
        if (previewBusy) { previewAgain = true; return; }
        string still = Settings.LockStill;
        if (!File.Exists(still) || !File.Exists(Settings.ExePath))
        {
            PreviewLockNote.Text = PreviewClockNote.Text = PreviewWidgetsNote.Text = "No lock screen picture yet: choose a lock screen video.";
            return;
        }
        previewBusy = true;
        lastStill = still;
        string file = Path.Combine(previewDir, "preview.png");
        await Render(still, file, null);
        BitmapSource? bmp = File.Exists(file) ? LoadBitmap(file, 1280) : null;
        PreviewLock.Source = PreviewClock.Source = PreviewWidgets.Source = bmp;
        PreviewLockNote.Visibility = PreviewClockNote.Visibility = PreviewWidgetsNote.Visibility = bmp == null ? Visibility.Visible : Visibility.Collapsed;
        LockVideoName.Text = FileLabel(Settings.Str("LockVideo", Settings.Str("Video")), "Same as the desktop");
        previewBusy = false;
        if (previewAgain) { previewAgain = false; RenderPreview(); }
    }

    async void RenderThumbs()
    {
        if (thumbsBusy) { thumbsAgain = true; return; }
        string still = Settings.LockStill;
        if (!File.Exists(still) || !File.Exists(Settings.ExePath)) return;
        thumbsBusy = true;
        for (int i = 0; i < 4; i++)
        {
            string file = Path.Combine(previewDir, $"style{i}.png");
            await Render(still, file, i);
            if (File.Exists(file)) styleThumbs[i].Source = LoadBitmap(file, 480);
        }
        thumbsBusy = false;
        if (thumbsAgain) { thumbsAgain = false; RenderThumbs(); }
    }

    static Task Render(string still, string file, int? style)
    {
        var pendingEnv = Settings.PreviewEnvironment().ToList();   // read on the UI thread
        return Task.Run(() => RenderNow(still, file, style, pendingEnv));
    }
    static void RenderNow(string still, string file, int? style, List<KeyValuePair<string, string>> pendingEnv)
    {
        var psi = new ProcessStartInfo(Settings.ExePath, $"--render \"{still}\" \"{file}\"") { UseShellExecute = false, CreateNoWindow = true };
        if (style != null) psi.Environment["LW_STYLE"] = style.Value.ToString();
        foreach (var (k, v) in pendingEnv) psi.Environment[k] = v;   // unsaved changes show in the preview
        try { using Process? p = Process.Start(psi); p?.WaitForExit(20000); } catch { }
    }

    static BitmapSource? LoadBitmap(string file, int width)
    {
        try
        {
            var b = new BitmapImage();
            b.BeginInit();
            b.CacheOption = BitmapCacheOption.OnLoad;   // don't keep the file open: the next render overwrites it
            b.CreateOptions = BitmapCreateOptions.IgnoreImageCache;
            b.UriSource = new Uri(file);
            b.DecodePixelWidth = width;
            b.EndInit();
            b.Freeze();
            return b;
        }
        catch { return null; }
    }
}
