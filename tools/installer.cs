using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Reflection;
using System.Security.Cryptography;
using System.Text.RegularExpressions;
using System.Windows.Forms;
using Microsoft.Win32;

[assembly: AssemblyTitle("Установщик BlurGuard")]
[assembly: AssemblyProduct("BlurGuard")]
[assembly: AssemblyVersion("0.4.2.0")]
[assembly: AssemblyFileVersion("0.4.2.0")]

internal static class Installer
{
    private const string Plugin = "obs-censor";
    private const string Title = "BlurGuard 0.4.2-beta.1";
    private const string FastHash = "C15D8273ADAD2D0A92F014CC69AB2D6C311A06777A55545F2C4EB46F51911F0F";
    private const string DetailHash = "04FE3D77980780C1F8297DC6D7F942FD5B3ABE6942A188F742A85241E4F634EB";
    private const string DetailUrl = "https://huggingface.co/datasets/drspacelove/onnx/resolve/1072a5ed37c5bc8cd8f7c8a48cbae67376774e80/640m.onnx";

    [STAThread]
    private static int Main(string[] args)
    {
        try {
            if (args.Length != 0) {
                if (args.Length == 3 && args[0] == "--install-portable-local")
                    Install(args[1], true, args[2], false, true);
                else if (args.Length == 2 && args[0] == "--install-portable-download-320")
                    Install(args[1], true, "", true, false);
                else if (args.Length == 2 && args[0] == "--remove-portable")
                    Remove(args[1], true);
                else if (args.Length == 3 && args[0] == "--uninstall") {
                    if (MessageBox.Show("Удалить BlurGuard из выбранной установки OBS?", Title,
                                        MessageBoxButtons.YesNo, MessageBoxIcon.Question) == DialogResult.Yes)
                        Remove(args[1], args[2] == "portable");
                }
                else
                    return 2;
                return 0;
            }
            Application.EnableVisualStyles();
            Show();
            return 0;
        } catch (Exception error) {
            if (args.Length == 0 || args[0] == "--uninstall")
                MessageBox.Show(error.Message, Title, MessageBoxButtons.OK, MessageBoxIcon.Error);
            else
                Console.Error.WriteLine(error.Message);
            return 1;
        }
    }

    private static void Show()
    {
        using (var form = new Form { Text = Title, ClientSize = new Size(670, 365),
                                      FormBorderStyle = FormBorderStyle.FixedDialog, MaximizeBox = false,
                                      StartPosition = FormStartPosition.CenterScreen, AutoScaleMode = AutoScaleMode.Dpi }) {
            var root = AddPath(form, 20, "Папка OBS Studio");
            string standard = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "obs-studio");
            if (File.Exists(Path.Combine(standard, "bin", "64bit", "obs64.exe")))
                root.Text = standard;
            var portable = new CheckBox { Text = "Переносная OBS", Left = 18, Top = 78, AutoSize = true };
            root.TextChanged += delegate {
                try { portable.Checked = File.Exists(Path.Combine(root.Text, "portable_mode.txt")); }
                catch (ArgumentException) { portable.Checked = false; }
            };
            form.Controls.Add(portable);
            var weights = AddPath(form, 112, "Папка с готовыми 320n.onnx и 640m.onnx (если есть)");
            var fetch = new CheckBox { Text = "Скачать отсутствующие веса при установке", Left = 18, Top = 177,
                                       Width = 630, Checked = true };
            var both = new CheckBox { Text = "Также установить модель 640m", Left = 18, Top = 207,
                                       Width = 630, Checked = true };
            form.Controls.AddRange(new Control[] { fetch, both });
            form.Controls.Add(new Label {
                Text = "320n загружается из PyPI. 640m — из закреплённой копии на Hugging Face.\r\n" +
                       "Установщик проверяет SHA-256 весов. После установки интернет не требуется.",
                Left = 18, Top = 243, Width = 635, Height = 48
            });
            AddButton(form, "Установить / обновить", 18, delegate {
                if (MessageBox.Show("Установить BlurGuard в указанную копию OBS?", Title,
                                    MessageBoxButtons.OKCancel, MessageBoxIcon.Question) != DialogResult.OK)
                    return;
                Install(root.Text, portable.Checked, weights.Text, fetch.Checked, both.Checked);
                MessageBox.Show("BlurGuard установлен. Откройте OBS и добавьте фильтр к источнику захвата.", Title);
            });
            AddButton(form, "Удалить плагин", 246, delegate {
                if (MessageBox.Show("Удалить BlurGuard и его локальные веса из выбранной установки?", Title,
                                    MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes)
                    return;
                Remove(root.Text, portable.Checked);
                MessageBox.Show("Папка плагина удалена. Настройки сцен OBS сохранены.", Title);
            });
            Application.Run(form);
        }
    }

    private static TextBox AddPath(Form form, int y, string label)
    {
        form.Controls.Add(new Label { Text = label, Left = 18, Top = y, AutoSize = true });
        var path = new TextBox { Left = 18, Top = y + 24, Width = 525 };
        var browse = new Button { Text = "Обзор…", Left = 554, Top = y + 22, Width = 97 };
        browse.Click += delegate {
            using (var dialog = new FolderBrowserDialog())
                if (dialog.ShowDialog(form) == DialogResult.OK)
                    path.Text = dialog.SelectedPath;
        };
        form.Controls.AddRange(new Control[] { path, browse });
        return path;
    }

    private static void AddButton(Form form, string text, int x, Action action)
    {
        var button = new Button { Text = text, Left = x, Top = 308, Width = 212, Height = 34 };
        button.Click += delegate {
            form.UseWaitCursor = true;
            try { action(); }
            catch (UnauthorizedAccessException) {
                MessageBox.Show("Нет доступа к каталогу. Для системной установки запустите EXE от имени администратора.", Title);
            }
            catch (Exception error) {
                MessageBox.Show(error.Message, Title, MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
            finally { form.UseWaitCursor = false; }
        };
        form.Controls.Add(button);
    }

    private static string PluginDirectory(string root, bool portable)
    {
        if (String.IsNullOrWhiteSpace(root) || !Environment.Is64BitOperatingSystem)
            throw new InvalidOperationException("Укажите папку OBS Studio для Windows x64.");
        root = Path.GetFullPath(root);
        string obs = Path.Combine(root, "bin", "64bit", "obs64.exe");
        if (!File.Exists(obs))
            throw new InvalidOperationException("В выбранной папке нет bin\\64bit\\obs64.exe.");
        var version = FileVersionInfo.GetVersionInfo(obs);
        if (version.FileMajorPart != 33 || version.FileMinorPart != 0 || version.FileBuildPart < 3)
            throw new InvalidOperationException("Поддерживается OBS 33.0.3 и исправления ветки 33.0.");
        CheckClosed();
        if (File.Exists(Path.Combine(root, "obs-plugins", "64bit", Plugin + ".dll")) ||
            File.Exists(Path.Combine(root, "core", "64bit", Plugin + ".dll")))
            throw new IOException("Найдена старая копия DLL в системной папке OBS. Вынесите её в резервную папку и повторите установку.");
        return portable
            ? Path.Combine(root, "plugins", Plugin)
            : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData),
                           "obs-studio", "plugins", Plugin);
    }

    private static void CheckClosed()
    {
        var processes = Process.GetProcessesByName("obs64");
        foreach (var process in processes)
            process.Dispose();
        if (processes.Length != 0)
            throw new InvalidOperationException("Закройте OBS перед установкой или удалением плагина.");
    }

    private static void Install(string root, bool portable, string local, bool fetch, bool both)
    {
        string destination = PluginDirectory(root, portable);
        string plugins = Path.GetDirectoryName(destination);
        string backupRoot = Path.Combine(Path.GetDirectoryName(plugins), "BlurGuard-backups");
        string preparation = Path.Combine(plugins, ".obs-censor-install-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(preparation);
        try {
            using (var stream = Assembly.GetExecutingAssembly().GetManifestResourceStream("plugin.zip"))
            using (var archive = new ZipArchive(stream, ZipArchiveMode.Read))
                archive.ExtractToDirectory(preparation);
            string module = Path.Combine(preparation, Plugin);
            string models = Path.Combine(module, "data", "models");
            Directory.CreateDirectory(models);
            PrepareWeights(destination, models, local, "320n.onnx", FastHash, fetch);
            if (both || File.Exists(Path.Combine(destination, "data", "models", "640m.onnx")))
                PrepareWeights(destination, models, local, "640m.onnx", DetailHash, fetch);
            CheckClosed();
            string saved = null;
            if (Directory.Exists(destination)) {
                RejectReparsePoint(destination);
                Directory.CreateDirectory(backupRoot);
                saved = Path.Combine(backupRoot, Plugin + "-" + Guid.NewGuid().ToString("N"));
                Directory.Move(destination, saved);
            }
            try { Directory.Move(module, destination); }
            catch {
                if (saved != null)
                    Directory.Move(saved, destination);
                throw;
            }
            RegisterUninstall(root, portable, destination);
        } finally {
            Directory.Delete(preparation, true);
        }
    }

    private static void PrepareWeights(string previous, string models, string local, string name, string hash, bool fetch)
    {
        string output = Path.Combine(models, name);
        string old = Path.Combine(previous, "data", "models", name);
        string supplied = String.IsNullOrWhiteSpace(local) ? null : Path.Combine(local, name);
        if (ValidHash(supplied, hash))
            File.Copy(supplied, output);
        else if (ValidHash(old, hash))
            File.Copy(old, output);
        else if (fetch) {
            ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
            using (var client = new WebClient()) {
                if (name == "640m.onnx")
                    client.DownloadFile(DetailUrl, output);
                else {
                    string metadata = client.DownloadString("https://pypi.org/pypi/nudenet/3.4.2/json");
                    var wheel = Regex.Match(metadata, "https://files\\.pythonhosted\\.org/[^\" ]*/nudenet-3\\.4\\.2-py3-none-any\\.whl");
                    if (!wheel.Success)
                        throw new IOException("Не удалось найти пакет NudeNet 3.4.2 на PyPI.");
                    using (var memory = new MemoryStream(client.DownloadData(wheel.Value)))
                    using (var archive = new ZipArchive(memory, ZipArchiveMode.Read)) {
                        var entry = archive.GetEntry("nudenet/320n.onnx");
                        if (entry == null)
                            throw new IOException("В пакете NudeNet отсутствует 320n.onnx.");
                        entry.ExtractToFile(output);
                    }
                }
            }
        }
        if (!ValidHash(output, hash))
            throw new IOException("Отсутствуют проверенные веса " + name + ". Укажите папку с весами или разрешите загрузку.");
    }

    private static bool ValidHash(string path, string expected)
    {
        if (!File.Exists(path))
            return false;
        using (var file = File.OpenRead(path))
        using (var sha = SHA256.Create())
            return String.Equals(BitConverter.ToString(sha.ComputeHash(file)).Replace("-", ""), expected,
                                 StringComparison.OrdinalIgnoreCase);
    }

    private static void RejectReparsePoint(string path)
    {
        if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
            throw new IOException("Каталог плагина является ссылкой. Выберите обычную папку.");
    }

    private static void Remove(string root, bool portable)
    {
        string destination = PluginDirectory(root, portable);
        if (!File.Exists(Path.Combine(destination, Plugin + ".dll")))
            throw new IOException("В выбранной установке BlurGuard не найден.");
        RejectReparsePoint(destination);
        Directory.Delete(destination, true);
        Registry.CurrentUser.DeleteSubKeyTree(UninstallKey(destination), false);
    }

    private static string UninstallKey(string destination)
    {
        using (var sha = SHA256.Create()) {
            var bytes = System.Text.Encoding.UTF8.GetBytes(destination.ToUpperInvariant());
            var id = BitConverter.ToString(sha.ComputeHash(bytes)).Replace("-", "").Substring(0, 16);
            return @"Software\Microsoft\Windows\CurrentVersion\Uninstall\BlurGuard-" + id;
        }
    }

    private static void RegisterUninstall(string root, bool portable, string destination)
    {
        string keyName = UninstallKey(destination);
        var storage = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                                   "BlurGuard", Path.GetFileName(keyName));
        Directory.CreateDirectory(storage);
        string program = Path.Combine(storage, "BlurGuard-Setup-0.4.2-beta.1.exe");
        string running = Assembly.GetExecutingAssembly().Location;
        if (!String.Equals(running, program, StringComparison.OrdinalIgnoreCase))
            File.Copy(running, program, true);
        using (var key = Registry.CurrentUser.CreateSubKey(keyName)) {
            key.SetValue("DisplayName", "BlurGuard");
            key.SetValue("DisplayVersion", "0.4.2-beta.1");
            key.SetValue("Publisher", "BlurGuard");
            key.SetValue("InstallLocation", destination);
            key.SetValue("UninstallString", "\"" + program + "\" --uninstall \"" + Path.GetFullPath(root).TrimEnd('\\') +
                                            "\" " + (portable ? "portable" : "standard"));
            key.SetValue("NoModify", 1);
            key.SetValue("NoRepair", 1);
        }
    }
}
