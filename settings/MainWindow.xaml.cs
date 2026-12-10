using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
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
        CountdownIcons.ItemsSource = EventIcons;
        Directory.CreateDirectory(previewDir);
        previewDelay.Tick += (_, _) => { previewDelay.Stop(); RenderPreview(); };
        stillWatch.Tick += (_, _) => { if (Settings.LockStill != lastStill) { RequestPreview(); RenderThumbs(); } };
        BuildStyleCards();
        WidgetList.ItemsSource = widgets;
        PictureList.ItemsSource = pictures;
        PictureTarget.ItemsSource = imageWidgets;
        foreach (Widget w in widgets) Hook(w);
        RefreshImageTargets();
        LoadAll();
        lastStill = Settings.LockStill;
        Loaded += (_, _) => { RenderPreview(); RenderThumbs(); stillWatch.Start(); };
        string[] args = Environment.GetCommandLineArgs();
        int pg = Array.IndexOf(args, "--page");
        if (pg > 0 && pg + 1 < args.Length) ShowPage(args[pg + 1]);
        int cr = Array.IndexOf(args, "--crop");   // straight to the framing editor with a picture (tests)
        if (cr > 0 && cr + 1 < args.Length) Loaded += (_, _) => { ShowPage("Widgets"); new CropWindow(args[cr + 1], new Frame(), ImageSize) { Owner = this }.ShowDialog(); };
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

        int side = Settings.Dw("WidgetsSide", Settings.Dw("WidgetsRight", 0) != 0 ? 1 : 0);
        new[] { SideLeft, SideRight, SideTop, SideBottom }[Math.Clamp(side, 0, 3)].IsChecked = true;
        (Settings.Dw("WidgetRows", 5) == 6 ? Rows6 : Rows5).IsChecked = true;
        int cmode = Math.Clamp(Settings.Dw("WidgetColorMode", 0), 0, 2);
        new[] { WColorful, WColorMono, WColorOne }[cmode].IsChecked = true;
        WColorSwatch.Background = new SolidColorBrush(FromRef(Settings.Dw("WidgetColor", 0xFF840A)));
        int bg = Math.Clamp(Settings.Dw("WidgetBg", 0), 0, 2);
        new[] { BgBlack, BgAuto, BgCustom }[bg].IsChecked = true;
        BgSwatch.Background = new SolidColorBrush(FromRef(Settings.Dw("WidgetBgColor", 0x202020)));
        new[] { BorderGrey, BorderWidget, BorderAuto, BorderCustom }[Math.Clamp(Settings.Dw("WidgetBorder", 0), 0, 3)].IsChecked = true;
        BorderSwatch.Background = new SolidColorBrush(FromRef(Settings.Dw("WidgetBorderColor", 0xFF840A)));
        foreach (Widget w in widgets) w.ShowSwatch = cmode == 0 && w.HasColour;
        AddImageWidget.IsEnabled = Widget.NewImage(widgets) != null;
        ClockFormat.SelectedIndex = Math.Clamp(Settings.Dw("ClockFormat", 0), 0, 2);
        Greeting.IsChecked = Settings.Dw("Greeting", 1) != 0;
        if (!GreetingName.IsKeyboardFocused) GreetingName.Text = Settings.Str("GreetingName");
        GreetingSize.SelectedIndex = Math.Clamp(Settings.Dw("GreetingSize", 1), 0, 3);
        ClockFont.ItemsSource ??= InstalledFonts.Value; GreetingFont.ItemsSource ??= InstalledFonts.Value;
        ClockFont.SelectedItem = FontChoiceFor(Settings.Str("ClockFont"));
        GreetingFont.SelectedItem = FontChoiceFor(Settings.Str("GreetingFont"));
        ClockAnim.SelectedIndex = Math.Clamp(Settings.Dw("ClockAnim", 0), 0, 2);
        DrawPattern.SelectedIndex = Math.Clamp(Settings.Dw("DrawPattern", 0), 0, PatternNotes.Length - 1);
        ShowPatternRow();
        if (!GitHubUser.IsKeyboardFocused) GitHubUser.Text = Settings.Str("GitHubUser");
        if (!HomelabUrl.IsKeyboardFocused) HomelabUrl.Text = Settings.Str("HomelabUrl");
        if (!HomelabKey.IsKeyboardFocused && HomelabKey.Password != Settings.Str("HomelabKey")) HomelabKey.Password = Settings.Str("HomelabKey");
        AnalogFace.SelectedIndex = Math.Clamp(Settings.Dw("AnalogFace", 0), 0, 1);
        if (!CountdownName.IsKeyboardFocused) CountdownName.Text = Settings.Str("CountdownName");
        CountdownDate.SelectedDate = DateTime.TryParseExact(Settings.Str("CountdownDate"), "yyyy-MM-dd", CultureInfo.InvariantCulture, DateTimeStyles.None, out DateTime when) ? when : null;
        int icon = Settings.Dw("CountdownIcon", EventIcons[0].Code);
        CountdownIcons.SelectedItem = EventIcons.FirstOrDefault(i => i.Code == icon) ?? EventIcons[0];
        string city = Settings.Str("WeatherCity");
        if (!WeatherPlace.IsKeyboardFocused) WeatherPlace.Text = city;
        WeatherNote.Text = city.Length > 0 ? $"Weather for {city}. Type another city and press Find, or clear it."
                                           : "Type your city and press Find. Without one, the desktop Pulse widgets' location is used, if there is one.";
        int every = Settings.Dw("ImageSlideMinutes" + ImageSuffix, 60);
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
        var psi = new ProcessStartInfo(Settings.ExePath, $"--lockscreen \"{video}\" 0 \"{profile}\" - --preview") { UseShellExecute = false };
        foreach (var (k, v) in Settings.PreviewEnvironment()) psi.Environment[k] = v;   // unsaved changes show in it too
        try { Process.Start(psi)?.Dispose(); } catch { }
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
        Settings.SetDw("WidgetsSide", Array.IndexOf(new[] { SideLeft, SideRight, SideTop, SideBottom }, sender));
        RequestPreview();
    }
    void Rows_Click(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        Settings.SetDw("WidgetRows", sender == Rows6 ? 6 : 5);
        RequestPreview();
    }

    // colours: colourful (each widget its own), black and white, one colour; the widgets' background
    void WColor_Click(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        int mode = Array.IndexOf(new[] { WColorful, WColorMono, WColorOne }, sender);
        Settings.SetDw("WidgetColorMode", mode);
        foreach (Widget w in widgets) w.ShowSwatch = mode == 0 && w.HasColour;
        RequestPreview();
    }
    void WColorPick_Click(object sender, RoutedEventArgs e)
    {
        if (PickColour(Settings.Dw("WidgetColor", 0xFF840A)) is not int c) return;
        Settings.SetDw("WidgetColor", c); Settings.SetDw("WidgetColorMode", 2);
        LoadAll(); RequestPreview();
    }
    void Bg_Click(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        Settings.SetDw("WidgetBg", Array.IndexOf(new[] { BgBlack, BgAuto, BgCustom }, sender));
        RequestPreview();
    }
    void BgPick_Click(object sender, RoutedEventArgs e)
    {
        if (PickColour(Settings.Dw("WidgetBgColor", 0x202020)) is not int c) return;
        Settings.SetDw("WidgetBgColor", c); Settings.SetDw("WidgetBg", 2);
        LoadAll(); RequestPreview();
    }
    // the widgets' border: thin grey (Pulse), each widget's colour, the wallpaper's, or one picked
    void Border_Click(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        Settings.SetDw("WidgetBorder", Array.IndexOf(new[] { BorderGrey, BorderWidget, BorderAuto, BorderCustom }, sender));
        RequestPreview();
    }
    void BorderPick_Click(object sender, RoutedEventArgs e)
    {
        if (PickColour(Settings.Dw("WidgetBorderColor", 0xFF840A)) is not int c) return;
        Settings.SetDw("WidgetBorderColor", c); Settings.SetDw("WidgetBorder", 3);
        LoadAll(); RequestPreview();
    }
    void WidgetColor_Click(object sender, RoutedEventArgs e)
    {
        if (((FrameworkElement)sender).DataContext is not Widget w) return;
        int start = w.Color.Length == 6 ? Convert.ToInt32(w.Color[4..] + w.Color[2..4] + w.Color[..2], 16) : 0xFF840A;
        if (PickColour(start) is not int c) return;
        w.Color = $"{c & 255:X2}{c >> 8 & 255:X2}{c >> 16 & 255:X2}";   // COLORREF -> RRGGBB; saves (PropertyChanged)
    }
    void WidgetColorReset_Click(object sender, RoutedEventArgs e)
    {
        if (((FrameworkElement)sender).DataContext is Widget w) w.Color = "";
    }
    /// <summary>The Windows colour picker; a COLORREF (0x00BBGGRR), or null when cancelled.</summary>
    int? PickColour(int start)
    {
        using var dlg = new System.Windows.Forms.ColorDialog { FullOpen = true, AnyColor = true };
        Color c0 = FromRef(start);
        dlg.Color = System.Drawing.Color.FromArgb(c0.R, c0.G, c0.B);
        if (dlg.ShowDialog() != System.Windows.Forms.DialogResult.OK) return null;
        return dlg.Color.R | dlg.Color.G << 8 | dlg.Color.B << 16;
    }

    // widgets come and go: extra image widgets
    void Hook(Widget w) => w.PropertyChanged += (_, e) => { if (e.PropertyName is "Shown" or "Size" or "Color") SaveWidgets(); };
    void AddImageWidget_Click(object sender, RoutedEventArgs e)
    {
        if (Widget.NewImage(widgets) is not Widget w) return;
        w.ShowSwatch = false; Hook(w); widgets.Add(w);
        RefreshImageTargets(); PictureTarget.SelectedItem = w;
        SaveWidgets(); LoadAll();
    }
    void RemoveWidget_Click(object sender, RoutedEventArgs e)
    {
        if (((FrameworkElement)sender).DataContext is not Widget w || !w.Removable) return;
        if (MessageBox.Show(this, $"Remove {w.Name} and its pictures?", "LiveWall", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        SlideStore.Load(w.ImageSuffix).DeleteAll();
        Settings.Delete("ImageSlideMinutes" + w.ImageSuffix);
        widgets.Remove(w);
        RefreshImageTargets();
        SaveWidgets(); LoadAll();
    }

    // the clock page: 12/24-hour, the greeting
    void ClockFormat_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (loading || ClockFormat.SelectedIndex < 0) return;
        Settings.SetDw("ClockFormat", ClockFormat.SelectedIndex);
        RequestPreview(); RenderThumbs();
    }
    void Greeting_Changed(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        Settings.SetDw("Greeting", Greeting.IsChecked == true ? 1 : 0);
        RequestPreview(); RenderThumbs();
    }
    void GreetingSize_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (loading || GreetingSize.SelectedIndex < 0) return;
        Settings.SetDw("GreetingSize", GreetingSize.SelectedIndex);
        RequestPreview(); RenderThumbs();
    }
    // Stage the name as it is typed: the Save bar only shows once something is staged, so a name that waited for
    // the box to lose focus was lost by Ctrl+S, or by closing the window, while the cursor was still in it.
    void GreetingName_TextChanged(object sender, TextChangedEventArgs e) { if (!loading) SaveGreetingName(); }
    void GreetingName_KeyDown(object sender, KeyEventArgs e) { if (e.Key == Key.Enter) SaveGreetingName(); }
    void GreetingName_LostFocus(object sender, RoutedEventArgs e) => SaveGreetingName();
    void SaveGreetingName()
    {
        string n = GreetingName.Text.Trim();
        if (n == Settings.Str("GreetingName")) return;
        if (n.Length == 0) Settings.Delete("GreetingName"); else Settings.SetStr("GreetingName", n);
        RequestPreview(); RenderThumbs();
    }

    void SaveWidgets() { Widget.Save(widgets); SyncPictureShape(); RequestPreview(); }

    // ---------------- fonts (the clock's, the greeting's) and the clock's animation ----------------
    public record FontChoice(string Name, string Label)
    {
        public FontFamily Family => new(Name.Length > 0 ? Name : "Segoe UI");   // each shown in itself
        public override string ToString() => Label;
    }
    static readonly Lazy<FontChoice[]> InstalledFonts = new(() =>
    {
        using var fc = new System.Drawing.Text.InstalledFontCollection();   // every font Windows has, this user's own too
        return fc.Families.Select(f => f.Name).Where(n => n.Length > 0 && n[0] != '@').Distinct()
                 .OrderBy(n => n, StringComparer.CurrentCultureIgnoreCase)
                 .Select(n => new FontChoice(n, n)).Prepend(new FontChoice("", "Default")).ToArray();
    });
    static FontChoice FontChoiceFor(string name) => InstalledFonts.Value.FirstOrDefault(f => f.Name == name) ?? InstalledFonts.Value[0];
    void ClockFont_SelectionChanged(object sender, SelectionChangedEventArgs e) => SaveFont(ClockFont, "ClockFont");
    void GreetingFont_SelectionChanged(object sender, SelectionChangedEventArgs e) => SaveFont(GreetingFont, "GreetingFont");
    void SaveFont(ComboBox box, string setting)
    {
        if (loading || box.SelectedItem is not FontChoice f) return;
        if (f.Name.Length == 0) Settings.Delete(setting); else Settings.SetStr(setting, f.Name);
        RequestPreview(); RenderThumbs();
    }
    void ClockAnim_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        ShowPatternRow();
        if (loading || ClockAnim.SelectedIndex < 0) return;
        Settings.SetDw("ClockAnim", ClockAnim.SelectedIndex);   // a still preview can't show it: "Try it" can
    }
    static readonly string[] PatternNotes =
    {
        "A pen traces the outlines, then the digits fill in.",
        "One digit after another, left to right, like handwriting.",
        "A glowing pen traces them, then the glow settles into the digits.",
        "The outline appears, then the digits fill up from the bottom like a glass.",
        "A soft brush sweeps across each digit.",
        "The digits appear grain by grain.",
    };
    void ShowPatternRow()   // only for Draw in
    {
        DrawPatternRow.Visibility = ClockAnim.SelectedIndex == 2 ? Visibility.Visible : Visibility.Collapsed;
        if (DrawPattern.SelectedIndex >= 0) DrawPatternNote.Text = PatternNotes[DrawPattern.SelectedIndex];
    }
    void DrawPattern_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        ShowPatternRow();
        if (loading || DrawPattern.SelectedIndex < 0) return;
        Settings.SetDw("DrawPattern", DrawPattern.SelectedIndex);
    }

    void AnalogFace_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (loading || AnalogFace.SelectedIndex < 0) return;
        Settings.SetDw("AnalogFace", AnalogFace.SelectedIndex);
        RequestPreview();
    }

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
            if (d is ButtonBase or TextBox or ComboBox) return true;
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

    // ---------------- homelab: the dashboard's address and a read-only widget key ----------------
    void Homelab_KeyDown(object sender, KeyEventArgs e) { if (e.Key == Key.Enter) SaveHomelab(); }
    void Homelab_LostFocus(object sender, RoutedEventArgs e) => SaveHomelab();
    void SaveHomelab()
    {
        string url = HomelabUrl.Text.Trim().TrimEnd('/'), key = HomelabKey.Password.Trim();
        if (url.Length > 0 && !url.Contains("://")) url = "http://" + url;
        // http on the tailnet or https on a public address; only a host name or address and an optional port (livewall.exe checks the same)
        bool urlOk = url.Length == 0 || Regex.IsMatch(url, @"^https?://[A-Za-z0-9.-]+(:\d{1,5})?$");
        bool keyOk = key.Length == 0 || Regex.IsMatch(key, @"^w\.[0-9]+\.[A-Za-z0-9_-]+$");
        HomelabNote.Text = !urlOk ? "The address should look like http://homelab or https://dash.example.com."
                         : !keyOk ? "That isn't a widget key: make one on the dashboard's Widgets page."
                         : "Make one on the dashboard's Widgets page. It can only read the summary.";
        if (!urlOk || !keyOk) return;
        bool changed = false;
        if (url != Settings.Str("HomelabUrl")) { if (url.Length == 0) Settings.Delete("HomelabUrl"); else Settings.SetStr("HomelabUrl", url); HomelabUrl.Text = url; changed = true; }
        if (key != Settings.Str("HomelabKey")) { if (key.Length == 0) Settings.Delete("HomelabKey"); else Settings.SetStr("HomelabKey", key); changed = true; }
        if (changed) RequestPreview();
    }

    // ---------------- countdown: an event's name, date and icon (the date it was set fills the widget's ring) ----------------
    public record EventIcon(int Code, string Label)
    {
        public string Glyph => char.ConvertFromUtf32(Code);
        public override string ToString() => Label;   // what a screen reader says for it
    }
    static readonly EventIcon[] EventIcons =   // all in Segoe Fluent Icons and Windows 10's Segoe MDL2 Assets
    {
        new(0xE787, "Event"), new(0xF133, "Birthday or gift"), new(0xE709, "Trip"), new(0xE7BE, "Exam or graduation"),
        new(0xE821, "Work or deadline"), new(0xEB51, "Anniversary"), new(0xE716, "Meet-up"), new(0xEC4F, "Concert"),
        new(0xE7FC, "Game"), new(0xE7C1, "Goal"), new(0xE80F, "Home"), new(0xE706, "Holiday"),
        new(0xE95E, "Health"), new(0xE734, "Special day"), new(0xE804, "Road trip"), new(0xE945, "Launch"),
    };
    void CountdownName_TextChanged(object sender, TextChangedEventArgs e)   // staged as it's typed, like the greeting name
    {
        if (loading) return;
        string n = CountdownName.Text.Trim();
        if (n == Settings.Str("CountdownName")) return;
        if (n.Length == 0) Settings.Delete("CountdownName"); else Settings.SetStr("CountdownName", n);
        RequestPreview();
    }
    void CountdownDate_Changed(object? sender, SelectionChangedEventArgs e)
    {
        if (loading) return;
        string d = CountdownDate.SelectedDate?.ToString("yyyy-MM-dd", CultureInfo.InvariantCulture) ?? "";
        if (d == Settings.Str("CountdownDate")) return;
        if (d.Length == 0) { Settings.Delete("CountdownDate"); Settings.Delete("CountdownFrom"); }
        else { Settings.SetStr("CountdownDate", d); Settings.SetStr("CountdownFrom", DateTime.Today.ToString("yyyy-MM-dd", CultureInfo.InvariantCulture)); }
        RequestPreview();
    }
    void CountdownIcon_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (loading || CountdownIcons.SelectedItem is not EventIcon i) return;
        Settings.SetDw("CountdownIcon", i.Code);
        RequestPreview();
    }

    // ---------------- weather location: a city, found with Open-Meteo's place search (the weather's own source) ----------------
    void WeatherPlace_KeyDown(object sender, KeyEventArgs e) { if (e.Key == Key.Enter) WeatherFind_Click(sender, e); }
    async void WeatherFind_Click(object sender, RoutedEventArgs e)
    {
        string q = WeatherPlace.Text.Trim();
        if (q.Length == 0)   // cleared: back to the Pulse location
        {
            Settings.Delete("WeatherCity"); Settings.Delete("WeatherLat"); Settings.Delete("WeatherLon");
            LoadAll(); RequestPreview(); return;
        }
        WeatherFind.IsEnabled = false; WeatherNote.Text = "Looking it up…";
        try
        {
            using var http = new System.Net.Http.HttpClient { Timeout = TimeSpan.FromSeconds(10) };
            string json = await http.GetStringAsync("https://geocoding-api.open-meteo.com/v1/search?count=1&language=en&format=json&name=" + Uri.EscapeDataString(q));
            using var doc = System.Text.Json.JsonDocument.Parse(json);
            if (!doc.RootElement.TryGetProperty("results", out var res) || res.GetArrayLength() == 0)
            { WeatherNote.Text = $"Couldn't find \"{q}\". Try the city's name in English, or add the country."; return; }
            var p = res[0];
            string name = p.GetProperty("name").GetString() ?? q;
            string where = string.Join(", ", new[] { name, p.TryGetProperty("admin1", out var a1) ? a1.GetString() : null, p.TryGetProperty("country", out var co) ? co.GetString() : null }
                                             .Where(v => !string.IsNullOrEmpty(v)));
            var inv = System.Globalization.CultureInfo.InvariantCulture;
            Settings.SetStr("WeatherCity", name);
            Settings.SetStr("WeatherLat", p.GetProperty("latitude").GetDouble().ToString("0.####", inv));
            Settings.SetStr("WeatherLon", p.GetProperty("longitude").GetDouble().ToString("0.####", inv));
            LoadAll();
            WeatherNote.Text = $"Found {where}. Save to use it.";
            RequestPreview();
        }
        catch (Exception ex) { WeatherNote.Text = "Couldn't look it up: " + ex.Message; }
        finally { WeatherFind.IsEnabled = true; }
    }

    // ---------------- image widget: the pictures added here, each framed in its square ----------------
    public class PictureView { public required Slide Slide { get; init; } public string Name => Slide.Name; public BitmapSource? Thumb { get; set; } }
    SlideStore store = SlideStore.Load();
    readonly ObservableCollection<Widget> imageWidgets = new();
    Widget ImageTarget => PictureTarget.SelectedItem as Widget ?? widgets.First(w => w.Id == "image");
    string ImageSuffix => ImageTarget.ImageSuffix;
    void RefreshImageTargets()
    {
        Widget? keep = PictureTarget.SelectedItem as Widget;
        imageWidgets.Clear();
        foreach (Widget w in widgets.Where(w => w.IsImage)) imageWidgets.Add(w);
        PictureTarget.SelectedItem = keep != null && imageWidgets.Contains(keep) ? keep : imageWidgets.FirstOrDefault();
        PictureTarget.Visibility = imageWidgets.Count > 1 ? Visibility.Visible : Visibility.Collapsed;
    }
    void PictureTarget_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (PictureTarget.SelectedItem is not Widget w) return;
        store = SlideStore.Load(w.ImageSuffix);
        SyncPictureShape(); LoadPictures();
        bool was = loading; loading = true;
        int every = Settings.Dw("ImageSlideMinutes" + w.ImageSuffix, 60);
        SlideEvery.SelectedItem = SlideEvery.Items.Cast<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == every.ToString()) ?? SlideEvery.Items[3];
        loading = was;
    }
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
        GreyRow.Visibility = n >= 1 ? Visibility.Visible : Visibility.Collapsed;
        bool was = loading; loading = true;
        PicturesGrey.IsChecked = n > 0 && store.Items.All(s => s.Grey);
        loading = was;
    }

    // The pictures take the image widget's shape: 1x1 and 2x2 square, 2x1 wide, 1x2 tall.
    string ImageSize => ImageTarget.Size;
    void SyncPictureShape()   // every image widget's pictures take its shape
    {
        foreach (Widget iw in widgets.Where(x => x.IsImage))
        {
            SlideStore st = iw == ImageTarget ? store : SlideStore.Load(iw.ImageSuffix);
            var (w, h) = Widget.CardSize(iw.Size);
            if (Math.Abs(st.Aspect - w / h) < 1e-6 && st.Items.All(s => Math.Abs(s.Aspect - w / h) < 1e-6)) continue;
            Mouse.OverrideCursor = Cursors.Wait;
            try { st.SetAspect(w / h); } finally { Mouse.OverrideCursor = null; }
            if (st == store && IsLoaded) LoadPictures();
        }
    }

    void PicturesGrey_Changed(object sender, RoutedEventArgs e)
    {
        if (loading) return;
        Mouse.OverrideCursor = Cursors.Wait;
        try { store.SetGrey(PicturesGrey.IsChecked == true); } finally { Mouse.OverrideCursor = null; }
        LoadPictures();
        RequestPreview();
    }

    void AddPictures_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new Microsoft.Win32.OpenFileDialog
        {
            Title = "Pictures for the lock screen", Multiselect = true,
            Filter = "Pictures|*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.tif;*.tiff;*.heic;*.webp|All files|*.*",
        };
        if (dlg.ShowDialog() != true) return;
        int added;
        Mouse.OverrideCursor = Cursors.Wait;
        try { added = store.Add(dlg.FileNames); } finally { Mouse.OverrideCursor = null; }
        ShowImageWidget();
        LoadPictures();
        // frame each new picture now: the part that shows in the widget, the rest cropped off (Cancel keeps it centred)
        var fresh = store.Items.Skip(store.Items.Count - added).ToList();
        for (int i = 0; i < fresh.Count; i++)
        {
            var crop = new CropWindow(store.Original(fresh[i]), fresh[i].Frame, ImageSize,
                                      fresh.Count > 1 ? $"Frame picture {i + 1} of {fresh.Count}" : null) { Owner = this };
            if (crop.ShowDialog() == true) { store.Reframe(fresh[i], crop.Result); LoadPictures(); }
        }
        RequestPreview();
    }

    void ShowImageWidget()   // adding pictures means wanting to see them
    {
        if (!ImageTarget.Shown) ImageTarget.Shown = true;   // saves (PropertyChanged)
    }

    void FramePicture_Click(object sender, RoutedEventArgs e)
    {
        if (((FrameworkElement)sender).DataContext is not PictureView v) return;
        var crop = new CropWindow(store.Original(v.Slide), v.Slide.Frame, ImageSize) { Owner = this };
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
        Settings.SetDw("ImageSlideMinutes" + ImageSuffix, int.Parse((string)item.Tag));
        RequestPreview();
    }
    // ---------------- save / discard ----------------
    void Save_Click(object sender, RoutedEventArgs e) => SaveNow();
    void SaveNow() { SaveGreetingName(); if (!Settings.HasChanges) return; Settings.Save(); LoadAll(); }
    void Discard_Click(object sender, RoutedEventArgs e)
    {
        Settings.Discard();
        foreach (Widget w in widgets.ToList()) widgets.Remove(w);
        foreach (Widget w in Widget.Load()) { Hook(w); widgets.Add(w); }
        RefreshImageTargets(); SyncPictureShape(); LoadPictures();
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
