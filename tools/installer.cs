using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Reflection;
using System.Security.Cryptography;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;
using System.Windows.Forms;
using Microsoft.Win32;

[assembly: AssemblyTitle("BlurGuard Setup")]
[assembly: AssemblyProduct("BlurGuard")]
[assembly: AssemblyInformationalVersion("0.6.2-beta.1")]
[assembly: AssemblyVersion("0.6.2.0")]
[assembly: AssemblyFileVersion("0.6.2.0")]

internal static class Installer
{
    private const string Plugin = "obs-censor";
    private const string Title = "BlurGuard 0.6.2-beta.1";
    private const string FastHash = "C15D8273ADAD2D0A92F014CC69AB2D6C311A06777A55545F2C4EB46F51911F0F";
    private const string DetailHash = "04FE3D77980780C1F8297DC6D7F942FD5B3ABE6942A188F742A85241E4F634EB";
    private const string DetailUrl = "https://huggingface.co/datasets/drspacelove/onnx/resolve/1072a5ed37c5bc8cd8f7c8a48cbae67376774e80/640m.onnx";
    private static bool russian;

    private sealed class SetupError : Exception
    {
        public SetupError(string message) : base(message) {}
    }

    private sealed class ModelClient : WebClient
    {
        protected override WebRequest GetWebRequest(Uri address)
        {
            var request = base.GetWebRequest(address);
            request.Timeout = 15000;
            var http = request as HttpWebRequest;
            if (http != null) http.ReadWriteTimeout = 30000;
            return request;
        }
    }

    private static string Text(string en, string ru) { return russian ? ru : en; }

    private static string ObsConfig(string root, bool portable)
    {
        return portable
            ? Path.Combine(root, "config", "obs-studio")
            : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "obs-studio");
    }

    private static void SelectLanguage(string root, bool portable)
    {
        string language = CultureInfo.CurrentUICulture.Name;
        try {
            string config = ObsConfig(root, portable);
            string ini = Path.Combine(config, "user.ini");
            if (!File.Exists(ini))
                ini = Path.Combine(config, "global.ini");
            if (File.Exists(ini)) {
                bool general = false;
                foreach (string line in File.ReadLines(ini)) {
                    string entry = line.Trim();
                    if (entry.StartsWith("[", StringComparison.Ordinal)) {
                        general = entry.Equals("[General]", StringComparison.OrdinalIgnoreCase);
                        continue;
                    }
                    int separator = entry.IndexOf('=');
                    if (general && separator > 0 &&
                        entry.Substring(0, separator).Trim().Equals("Language", StringComparison.OrdinalIgnoreCase)) {
                        string value = entry.Substring(separator + 1).Trim();
                        if (value.Length > 0)
                            language = value;
                        break;
                    }
                }
            }
        } catch (IOException) {
            // Language is optional. Keep the Windows UI language when the OBS settings are unreadable.
        } catch (UnauthorizedAccessException) {
        } catch (ArgumentException) {
        }
        russian = language.Equals("ru", StringComparison.OrdinalIgnoreCase) ||
            language.StartsWith("ru-", StringComparison.OrdinalIgnoreCase);
    }

    private static string ErrorText(Exception error)
    {
        if (error is SetupError)
            return error.Message;
        if (error is UnauthorizedAccessException)
            return Text("Access denied. For a system installation, run Setup as administrator.",
                        "Нет доступа к каталогу. Для системной установки запустите EXE от имени администратора.");
        if (error is WebException)
            return Text("Could not download the model. Check your connection or select a local model folder.",
                        "Не удалось скачать модель. Проверьте подключение или выберите папку с готовыми моделями.");
        return Text("The operation failed. Windows error code: ", "Операция не выполнена. Код ошибки Windows: ") +
            error.HResult.ToString("X8", CultureInfo.InvariantCulture);
    }

    [STAThread]
    private static int Main(string[] args)
    {
        SelectLanguage(args.Length > 1 ? args[1] : "",
            args.Length > 1 && (args[0] != "--uninstall" || (args.Length == 3 && args[2] == "portable")));
        try {
            if (args.Length != 0) {
                if (args.Length == 3 && args[0] == "--install-portable-local")
                    Install(args[1], true, args[2], false, true);
                else if (args.Length == 2 && args[0] == "--install-portable-download-320")
                    Install(args[1], true, "", true, false);
                else if (args.Length == 2 && args[0] == "--install-portable-offline")
                    Install(args[1], true, "", false, false, true);
                else if (args.Length == 2 && args[0] == "--remove-portable")
                    Remove(args[1], true);
                else if (args.Length == 3 && args[0] == "--uninstall") {
                    if (MessageBox.Show(Text("Remove BlurGuard from the selected OBS installation?",
                                             "Удалить BlurGuard из выбранной установки OBS?"), Title,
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
                MessageBox.Show(ErrorText(error), Title, MessageBoxButtons.OK, MessageBoxIcon.Error);
            else {
                byte[] message = System.Text.Encoding.UTF8.GetBytes(ErrorText(error) + Environment.NewLine);
                using (var stderr = Console.OpenStandardError())
                    stderr.Write(message, 0, message.Length);
            }
            return 1;
        }
    }

    private static string ObsExecutable(string root)
    {
        return Path.Combine(root, "bin", "64bit", "obs64.exe");
    }

    private static bool SupportedObs(string executable)
    {
        if (!File.Exists(executable))
            return false;
        try {
            var version = FileVersionInfo.GetVersionInfo(executable);
            return version.FileMajorPart == 33 && version.FileMinorPart == 0 && version.FileBuildPart >= 3;
        } catch (IOException) {
            return false;
        }
    }

    private static bool IsPortable(string root)
    {
        if (String.IsNullOrWhiteSpace(root))
            return false;
        foreach (string marker in new[] { "portable_mode.txt", "portable_mode", "obs_portable_mode.txt", "obs_portable_mode" })
            if (File.Exists(Path.Combine(root, marker)))
                return true;
        return Directory.Exists(Path.Combine(root, "config", "obs-studio"));
    }

    private static string RootFromPath(string selection)
    {
        if (String.IsNullOrWhiteSpace(selection))
            return "";
        string root = Path.GetFullPath(selection.Trim().Trim('"'));
        if (String.Equals(Path.GetFileName(root), "obs64.exe", StringComparison.OrdinalIgnoreCase))
            root = Path.GetDirectoryName(root);
        if (File.Exists(Path.Combine(root, "obs64.exe"))) {
            var parent = Directory.GetParent(root);
            if (parent != null && parent.Parent != null &&
                String.Equals(parent.Name, "bin", StringComparison.OrdinalIgnoreCase) &&
                String.Equals(new DirectoryInfo(root).Name, "64bit", StringComparison.OrdinalIgnoreCase))
                return parent.Parent.FullName;
        }
        return root;
    }

    private static string RegisteredObs()
    {
        const string uninstall = @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\OBS Studio";
        foreach (RegistryKey registry in new[] { Registry.LocalMachine, Registry.CurrentUser }) {
            using (var obs = registry.OpenSubKey(@"SOFTWARE\OBS Studio"))
            using (var entry = registry.OpenSubKey(uninstall)) {
                foreach (string candidate in new[] { obs == null ? null : obs.GetValue(null) as string,
                                                      entry == null ? null : entry.GetValue("InstallLocation") as string }) {
                    if (!String.IsNullOrWhiteSpace(candidate) && SupportedObs(ObsExecutable(candidate)))
                        return candidate;
                }
            }
        }
        return "";
    }

    private static string DesktopObsShortcut(string desktop)
    {
        if (String.IsNullOrEmpty(desktop))
            return "";
        string linkPath = Path.Combine(desktop, "OBS — BlurGuard Beta.lnk");
        if (!File.Exists(linkPath))
            return "";
        try {
            var shellType = Type.GetTypeFromProgID("WScript.Shell");
            if (shellType == null)
                return "";
            object shell = Activator.CreateInstance(shellType);
            object link = shellType.InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, shell,
                                                  new object[] { linkPath });
            string target = link.GetType().InvokeMember("TargetPath", BindingFlags.GetProperty,
                                                        null, link, null) as string;
            string root = RootFromPath(target);
            return root.Length != 0 && IsPortable(root) && SupportedObs(ObsExecutable(root)) ? root : "";
        } catch (System.Runtime.InteropServices.COMException) {
            return "";
        } catch (TargetInvocationException) {
            return "";
        } catch (ArgumentException) {
            return "";
        }
    }

    private static string FindObs(string installerFolder, string desktop)
    {
        // A Setup copied into an OBS directory targets that copy first.
        for (var folder = new DirectoryInfo(installerFolder); folder != null; folder = folder.Parent)
            if (SupportedObs(ObsExecutable(folder.FullName)))
                return folder.FullName;

        string registered = RegisteredObs();
        if (registered.Length != 0)
            return registered;
        string standard = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "obs-studio");
        if (SupportedObs(ObsExecutable(standard)))
            return standard;
        return DesktopObsShortcut(desktop);
    }

    private static void Show()
    {
        using (var form = new Form { Text = Title, ClientSize = new Size(670, 365),
                                      FormBorderStyle = FormBorderStyle.FixedDialog, MaximizeBox = false,
                                      StartPosition = FormStartPosition.CenterScreen, AutoScaleMode = AutoScaleMode.Dpi }) {
            Label rootLabel, weightsLabel;
            Button rootBrowse, weightsBrowse;
            var root = AddPath(form, 20, out rootLabel, out rootBrowse);
            root.Text = FindObs(Path.GetDirectoryName(Assembly.GetExecutingAssembly().Location),
                                Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory));
            var portable = new CheckBox { Left = 18, Top = 78, AutoSize = true, Checked = IsPortable(root.Text) };
            root.TextChanged += delegate {
                try { portable.Checked = IsPortable(RootFromPath(root.Text)); }
                catch (ArgumentException) { portable.Checked = false; }
                catch (NotSupportedException) { portable.Checked = false; }
            };
            form.Controls.Add(portable);
            var weights = AddPath(form, 112, out weightsLabel, out weightsBrowse);
            var fetch = new CheckBox { Left = 18, Top = 177,
                                       Width = 630, Checked = true };
            var both = new CheckBox { Left = 18, Top = 207,
                                       Width = 630, Checked = false };
            form.Controls.AddRange(new Control[] { fetch, both });
            var notice = new Label { Left = 18, Top = 243, Width = 635, Height = 48 };
            form.Controls.Add(notice);
            var install = AddButton(form, 18, delegate {
                if (MessageBox.Show(Text("Install or update BlurGuard in the selected OBS installation?",
                                         "Установить или обновить BlurGuard в выбранной копии OBS?"), Title,
                                    MessageBoxButtons.OKCancel, MessageBoxIcon.Question) != DialogResult.OK)
                    return;
                var missing = Install(RootFromPath(root.Text), portable.Checked, weights.Text,
                                      fetch.Checked, both.Checked, true, true);
                if (missing == null) return;
                string message = Text("BlurGuard is installed. Open OBS and add the filter to your capture source.",
                                      "BlurGuard установлен. Откройте OBS и добавьте фильтр к источнику захвата.");
                if (missing.Length != 0)
                    message += "\r\n\r\n" + MissingMessage(missing);
                MessageBox.Show(message, Title);
            });
            var remove = AddButton(form, 246, delegate {
                if (MessageBox.Show(Text("Remove BlurGuard and its local models from the selected OBS installation?",
                                         "Удалить BlurGuard и его локальные модели из выбранной установки OBS?"), Title,
                                    MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes)
                    return;
                Remove(RootFromPath(root.Text), portable.Checked);
                MessageBox.Show(Text("The plugin was removed. OBS scene settings were preserved.",
                                     "Плагин удалён. Настройки сцен OBS сохранены."), Title);
            });
            Action applyLanguage = delegate {
                SelectLanguage(root.Text, portable.Checked);
                rootLabel.Text = Text("OBS Studio folder", "Папка OBS Studio");
                weightsLabel.Text = Text("Folder with 320n.onnx and 640m.onnx (optional)",
                                         "Папка с файлами 320n.onnx и 640m.onnx (необязательно)");
                rootBrowse.Text = weightsBrowse.Text = Text("Browse…", "Обзор…");
                portable.Text = Text("Portable OBS", "Переносная OBS");
                fetch.Text = Text("Download missing models during setup", "Скачать отсутствующие модели при установке");
                both.Text = Text("Also install the 640m model", "Также установить модель 640m");
                notice.Text = Text(
                    "Setup gets 320n from PyPI and 640m from a pinned Hugging Face copy.\r\n" +
                    "Setup verifies the models with SHA-256. BlurGuard works offline after installation.",
                    "Установщик загружает 320n из PyPI и 640m из закреплённой копии на Hugging Face.\r\n" +
                    "Установщик проверяет SHA-256 моделей. После установки BlurGuard работает без интернета.");
                install.Text = Text("Install / Update", "Установить / обновить");
                remove.Text = Text("Remove plugin", "Удалить плагин");
            };
            root.TextChanged += delegate { applyLanguage(); };
            portable.CheckedChanged += delegate { applyLanguage(); };
            applyLanguage();
            Application.Run(form);
        }
    }

    private static TextBox AddPath(Form form, int y, out Label label, out Button browse)
    {
        label = new Label { Left = 18, Top = y, AutoSize = true };
        form.Controls.Add(label);
        var path = new TextBox { Left = 18, Top = y + 24, Width = 525 };
        browse = new Button { Left = 554, Top = y + 22, Width = 97 };
        browse.Click += delegate {
            using (var dialog = new FolderBrowserDialog()) {
                if (Directory.Exists(path.Text))
                    dialog.SelectedPath = path.Text;
                if (dialog.ShowDialog(form) == DialogResult.OK)
                    path.Text = dialog.SelectedPath;
            }
        };
        form.Controls.AddRange(new Control[] { path, browse });
        return path;
    }

    private static Button AddButton(Form form, int x, Action action)
    {
        var button = new Button { Left = x, Top = 308, Width = 212, Height = 34 };
        button.Click += delegate {
            form.UseWaitCursor = true;
            try { action(); }
            catch (Exception error) {
                MessageBox.Show(ErrorText(error), Title, MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
            finally { form.UseWaitCursor = false; }
        };
        form.Controls.Add(button);
        return button;
    }

    private static string PluginDirectory(string root, bool portable)
    {
        if (String.IsNullOrWhiteSpace(root) || !Environment.Is64BitOperatingSystem)
            throw new SetupError(Text("Select the OBS Studio folder for Windows x64.",
                                      "Укажите папку OBS Studio для Windows x64."));
        root = Path.GetFullPath(root);
        string obs = ObsExecutable(root);
        if (!File.Exists(obs))
            throw new SetupError(Text("The selected folder does not contain bin\\64bit\\obs64.exe.",
                                      "В выбранной папке нет bin\\64bit\\obs64.exe."));
        if (!SupportedObs(obs))
            throw new SetupError(Text("Setup supports OBS 33.0.3 and later 33.0 patch releases.",
                                      "Поддерживается OBS 33.0.3 и исправления ветки 33.0."));
        CheckClosed();
        if (File.Exists(Path.Combine(root, "obs-plugins", "64bit", Plugin + ".dll")) ||
            File.Exists(Path.Combine(root, "core", "64bit", Plugin + ".dll")))
            throw new SetupError(Text("An older BlurGuard DLL is in the OBS program folder. Move it to a backup folder and run Setup again.",
                                      "В папке программы OBS найдена старая DLL BlurGuard. Перенесите её в резервную папку и повторите установку."));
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
            throw new SetupError(Text("Close OBS before installing or removing BlurGuard.",
                                      "Закройте OBS перед установкой или удалением BlurGuard."));
    }

    private static string MissingMessage(string names)
    {
        return Text("Automatic protection is unavailable with these missing models: ",
                    "Автоматическая защита недоступна с отсутствующими моделями: ") + names +
            Text(". Select manual mode in the filter for hotkey blur. To retry, close OBS later and run Setup again with downloads enabled.",
                 ". Для размытия по кнопке выберите в фильтре «Ручной, без задержки BlurGuard». Чтобы повторить загрузку, закройте OBS и снова запустите установщик с включённым скачиванием.");
    }

    private static string Install(string root, bool portable, string local, bool fetch, bool both,
                                  bool allowMissing = false, bool interactive = false)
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
            var missing = new List<string>();
            foreach (string name in new[] { "320n.onnx", "640m.onnx" }) {
                bool fast = name == "320n.onnx";
                if (!fast && !both && !File.Exists(Path.Combine(destination, "data", "models", name)))
                    continue;
                try {
                    PrepareWeights(destination, models, local, name, fast ? FastHash : DetailHash, fetch && (fast || both));
                } catch (Exception error) {
                    if (!allowMissing || !(error is SetupError || error is WebException ||
                        error is InvalidDataException || error is IOException))
                        throw;
                    // A partial download or a file with the wrong digest must never reach OBS.
                    File.Delete(Path.Combine(models, name));
                    missing.Add(name);
                }
            }
            string unavailable = String.Join(", ", missing);
            if (interactive && missing.Count != 0 &&
                MessageBox.Show(MissingMessage(unavailable) + "\r\n\r\n" +
                    Text("Finish installation without these models?", "Завершить установку без этих моделей?"),
                    Title, MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) != DialogResult.Yes)
                return null;
            CheckClosed();
            string saved = null;
            if (Directory.Exists(destination)) {
                RejectReparsePoint(destination);
                BackupSettings(root, portable);
                Directory.CreateDirectory(backupRoot);
                saved = Path.Combine(backupRoot, Plugin + "-" + Guid.NewGuid().ToString("N"));
                Directory.Move(destination, saved);
            }
            bool placed = false;
            try {
                Directory.Move(module, destination);
                placed = true;
                RegisterUninstall(root, portable, destination);
            }
            catch {
                if (placed)
                    Directory.Move(destination, module);
                if (saved != null)
                    Directory.Move(saved, destination);
                throw;
            }
            return unavailable;
        } finally {
            Directory.Delete(preparation, true);
        }
    }

    private static void BackupSettings(string root, bool portable)
    {
        string config = ObsConfig(root, portable);
        string profiles = Path.Combine(config, "basic", "profiles");
        string scenes = Path.Combine(config, "basic", "scenes");
        var serializer = new JavaScriptSerializer { MaxJsonLength = Int32.MaxValue };
        var shortcuts = new Dictionary<string, object>();
        if (Directory.Exists(profiles)) {
            foreach (string ini in Directory.GetFiles(profiles, "basic.ini", SearchOption.AllDirectories)) {
                var keys = new Dictionary<string, string>();
                foreach (string line in File.ReadLines(ini)) {
                    if (line.StartsWith("BlurGuard.", StringComparison.Ordinal) && line.IndexOf('=') > 0) {
                        int separator = line.IndexOf('=');
                        keys[line.Substring(0, separator)] = line.Substring(separator + 1);
                    }
                }
                if (keys.Count > 0)
                    shortcuts[Path.GetFileName(Path.GetDirectoryName(ini))] = keys;
            }
        }
        var filters = new Dictionary<string, object>();
        if (Directory.Exists(scenes)) {
            foreach (string file in Directory.GetFiles(scenes, "*.json")) {
                string json = File.ReadAllText(file);
                if (json.IndexOf("obs_censor_filter", StringComparison.Ordinal) < 0)
                    continue;
                var collection = serializer.Deserialize<Dictionary<string, object>>(json);
                if (collection == null)
                    continue;
                var sources = new List<object>();
                ExtractFilterSettings(collection, "sources", sources);
                ExtractFilterSettings(collection, "groups", sources);
                if (sources.Count > 0)
                    filters[Path.GetFileName(file)] = sources;
            }
        }
        if (shortcuts.Count == 0 && filters.Count == 0)
            return;
        string backup = Path.Combine(config, "plugin_config", Plugin, "backups");
        Directory.CreateDirectory(backup);
        var name = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss") + "-" + Guid.NewGuid().ToString("N") + ".json";
        File.WriteAllText(Path.Combine(backup, name), serializer.Serialize(new {
            schema = 1, profiles = shortcuts, collections = filters
        }));
    }

    private static void ExtractFilterSettings(Dictionary<string, object> collection, string list, List<object> snapshot)
    {
        object entries;
        if (!collection.TryGetValue(list, out entries) || !(entries is IList))
            return;
        foreach (Dictionary<string, object> source in (IEnumerable)entries) {
            object filters;
            if (!source.TryGetValue("filters", out filters) || !(filters is IList))
                continue;
            var matches = new List<object>();
            foreach (Dictionary<string, object> filter in (IEnumerable)filters) {
                object id;
                if (filter.TryGetValue("id", out id) && Object.Equals(id, "obs_censor_filter"))
                    matches.Add(filter);
            }
            if (matches.Count == 0)
                continue;
            var keys = new Dictionary<string, object>();
            object hotkeys;
            if (source.TryGetValue("hotkeys", out hotkeys) && hotkeys is Dictionary<string, object>) {
                foreach (var binding in (Dictionary<string, object>)hotkeys) {
                    if (binding.Key.StartsWith("obs_censor.toggle.", StringComparison.Ordinal))
                        keys[binding.Key] = binding.Value;
                }
            }
            object uuid;
            source.TryGetValue("uuid", out uuid);
            snapshot.Add(new { source = uuid, filters = matches, hotkeys = keys });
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
            using (var client = new ModelClient()) {
                if (name == "640m.onnx")
                    client.DownloadFile(DetailUrl, output);
                else {
                    string metadata = client.DownloadString("https://pypi.org/pypi/nudenet/3.4.2/json");
                    var wheel = Regex.Match(metadata, "https://files\\.pythonhosted\\.org/[^\" ]*/nudenet-3\\.4\\.2-py3-none-any\\.whl");
                    if (!wheel.Success)
                        throw new SetupError(Text("Could not find NudeNet 3.4.2 on PyPI.",
                                                  "Не удалось найти пакет NudeNet 3.4.2 на PyPI."));
                    using (var memory = new MemoryStream(client.DownloadData(wheel.Value)))
                    using (var archive = new ZipArchive(memory, ZipArchiveMode.Read)) {
                        var entry = archive.GetEntry("nudenet/320n.onnx");
                        if (entry == null)
                            throw new SetupError(Text("The NudeNet package does not contain 320n.onnx.",
                                                      "В пакете NudeNet нет файла 320n.onnx."));
                        entry.ExtractToFile(output);
                    }
                }
            }
        }
        if (!ValidHash(output, hash))
            throw new SetupError(String.Format(CultureInfo.InvariantCulture,
                Text("Could not verify {0}. Select a local model folder or allow downloads.",
                     "Не удалось проверить {0}. Укажите папку с моделями или разрешите загрузку."), name));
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
            throw new SetupError(Text("The plugin folder is a filesystem link. Select a regular folder.",
                                      "Каталог плагина является ссылкой. Выберите обычную папку."));
    }

    private static void Remove(string root, bool portable)
    {
        string destination = PluginDirectory(root, portable);
        if (!File.Exists(Path.Combine(destination, Plugin + ".dll")))
            throw new SetupError(Text("BlurGuard was not found in the selected OBS installation.",
                                      "В выбранной установке OBS нет BlurGuard."));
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
        string program = Path.Combine(storage, "BlurGuard-Setup-0.6.2-beta.1.exe");
        string running = Assembly.GetExecutingAssembly().Location;
        if (!String.Equals(running, program, StringComparison.OrdinalIgnoreCase))
            File.Copy(running, program, true);
        using (var key = Registry.CurrentUser.CreateSubKey(keyName)) {
            key.SetValue("DisplayName", "BlurGuard");
            key.SetValue("DisplayVersion", "0.6.2-beta.1");
            key.SetValue("Publisher", "BlurGuard");
            key.SetValue("InstallLocation", destination);
            key.SetValue("UninstallString", "\"" + program + "\" --uninstall \"" + Path.GetFullPath(root).TrimEnd('\\') +
                                            "\" " + (portable ? "portable" : "standard"));
            key.SetValue("NoModify", 1);
            key.SetValue("NoRepair", 1);
        }
    }
}
