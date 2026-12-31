#include "status-dock.hpp"
#include "release-check.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QCryptographicHash>
#include <QSettings>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <iostream>
#include <memory>
#include <string_view>

extern "C" const char *obs_module_text(const char *key)
{
	if (std::string_view(key) == "Session.Markdown")
		return "Markdown report (*.md)";
	return key;
}

int main(int argc, char **argv)
{
	using namespace censor;
	QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
	QApplication app(argc, argv);
	if (argc == 2 && std::string_view(argv[1]) == "--check-github") {
		const auto result = checkReleases();
		std::cout << "GitHub release state " << int(result.state) << " " << result.tag.toStdString() << '\n';
		return result.state == ReleaseState::unavailable ? 1 : 0;
	}
	const auto select = [](const QByteArray &json) { return selectRelease(json, "0.5.9-beta.1"); };
	const auto candidate = select(R"([{"tag_name":"v1.0.0","draft":false,"prerelease":false,"assets":[
		{"name":"BlurGuard-Setup-1.0.0.exe","digest":"sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"}]}])");
	if (candidate.digest.size() != 32 || candidate.state != ReleaseState::newer)
		return 24;
	QFile unsignedFile(QCoreApplication::applicationFilePath());
	if (!unsignedFile.open(QIODevice::ReadOnly))
		return 25;
	const auto sha = QCryptographicHash::hash(unsignedFile.readAll(), QCryptographicHash::Sha256);
	const QByteArray fakePublisher(32, 'x');
	if (trustedPackage(unsignedFile.fileName(), "1.0.0", sha, fakePublisher) ||
	    trustedPackage(unsignedFile.fileName(), "1.0.0", QByteArray(32, 'x'), fakePublisher) ||
	    trustedPackage(unsignedFile.fileName(), "1.0.0", sha, {}) ||
	    (!publisherConfigured() && !stageUpdate(candidate, {}, {}).isEmpty()))
		return 26;
	const auto mixed = select(R"([
		{"draft":true,"prerelease":false,"tag_name":"v9.0.0"},
		{"draft":false,"prerelease":true,"tag_name":"v8.0.0"},
		{"draft":false,"prerelease":false,"tag_name":"v7.0.0-rc.2"},
		{"draft":false,"prerelease":false,"tag_name":"v0.5.10"},
		{"draft":false,"prerelease":false,"tag_name":"v0.5.9"}])");
	if (mixed.state != ReleaseState::newer || mixed.tag != "v0.5.10" ||
	    select("").state != ReleaseState::unavailable || select("{}").state != ReleaseState::unavailable ||
	    select("[]").state != ReleaseState::noStable ||
	    select(R"([{"draft":false,"prerelease":false,"tag_name":"v0.5.8"}])").state != ReleaseState::current ||
	    select(R"([{"draft":false,"prerelease":false,"tag_name":"v0.5.9"}])").state != ReleaseState::newer)
		return 21;
	for (const auto *suffix : {"-alpha", "-beta.5", "-RC", "-preview", "dev"})
		if (select(QByteArray(R"([{"draft":false,"prerelease":false,"tag_name":"v1.0.0)") + suffix + R"("}])").state
		    != ReleaseState::noStable)
			return 22;
	static bool manual = false, paused = false;
	static unsigned resets = 0;
	static std::string resetId;
	static std::filesystem::path modelPath;
	QTemporaryDir directory;
	if (!directory.isValid())
		return 8;
	static auto diagnosticsPath = directory.filePath("diagnostics").toStdString();
	const auto fixture = directory.filePath("invalid.onnx");
	QFile model(fixture);
	if (!model.open(QIODevice::WriteOnly) || model.write("invalid model") < 0)
		return 8;
	model.close();
	modelPath = fixture.toStdWString();
	static auto recorder = RecordingState::idle;
	std::unique_ptr<QWidget> panel(createStatusDockContent({
		[] {
			return std::vector<DockFilter>{
				{"1", "First test source", true, {ProtectionColor::automatic, "Dock.Automatic"}},
				{"2", "Second test source", false, {ProtectionColor::inactive, "Dock.Inactive"}},
			};
		},
		[](const char *id) { return std::string("Test statistics ") + id + "\nResets " + std::to_string(resets); },
		[] { return recorder; },
		[] { return recorder == RecordingState::recording ? "Test recording active" : "Test recording off"; },
		[] { return diagnosticsPath; },
		[] { recorder = RecordingState::recording; },
		[] { recorder = RecordingState::saved; },
		[] { ++resets; },
		[] { return paused; }, [](bool value) { paused = value; },
		[] { return manual; }, [](bool value) { manual = value; },
		[](const char *id) -> std::optional<ProtectionCheck> {
			return ProtectionCheck{std::string("Test check ") + id, modelPath, true};
		},
		[](const char *id) { resetId = id; return true; },
	}));
	panel->resize(310, 650);
	bool preferenceChecked = false;
	for (auto *option : panel->findChildren<QCheckBox *>()) {
		if (option->text() == "Update.OnStart" && option->isChecked()) {
			option->setChecked(false);
			QSettings settings(directory.filePath("updates.ini"), QSettings::IniFormat);
			preferenceChecked = !settings.value("checkOnStart", true).toBool();
		}
	}
	if (!preferenceChecked)
		return 23;
	panel->show();
	QApplication::processEvents();
	const auto button = [&](const char *label) -> QPushButton * {
		for (auto *item : panel->findChildren<QPushButton *>())
			if (item->text() == QString::fromUtf8(label))
				return item;
		return nullptr;
	};
	const auto hasText = [&](const char *label) {
		for (auto *item : panel->findChildren<QLabel *>())
			if (item->isVisible() && item->text().startsWith(QString::fromUtf8(label)))
				return true;
		return false;
	};
	auto *statistics = button("Dock.Statistics");
	auto *start = button("Diagnostics.Start");
	auto *stop = button("Diagnostics.Stop");
	auto *reset = button("Session.Reset");
	auto *save = button("Session.Save");
	auto *open = button("Session.Open");
	auto *blur = button("Dock.Manual");
	auto *filters = panel->findChild<QComboBox *>();
	if (!statistics || !start || !stop || !reset || !save || !open || !blur || !filters || start->isVisible())
		return 1;
	QLabel *manualLine = nullptr;
	QLabel *statusLine = nullptr;
	QLabel *dot = nullptr;
	for (auto *label : panel->findChildren<QLabel *>()) {
		if (label->text() == "Dock.ManualDisabled") manualLine = label;
		if (label->text() == "Dock.Automatic") statusLine = label;
		if (label->text() == QStringLiteral("●")) dot = label;
	}
	if (!manualLine || !statusLine || !dot || manualLine->y() > 25 ||
	    statusLine->y() - manualLine->geometry().bottom() > 20 ||
	    dot->y() != statusLine->y() || statistics->geometry().bottom() > panel->height() / 2) {
		std::cerr << "Collapsed controls must stay together at the top of a tall dock.\n";
		return 11;
	}
	blur->click();
	if (!manual || !hasText("Dock.ManualEnabled"))
		return 2;
	statistics->click();
	QApplication::processEvents();
	auto *scrollArea = panel->findChild<QScrollArea *>();
	if (!scrollArea || scrollArea->geometry().bottom() < panel->height() - 30) {
		std::cerr << "Expanded statistics should use the rest of the dock.\n";
		return 12;
	}
	if (!start->isVisible() || !hasText("Test statistics 1") || stop->isEnabled())
		return 3;
	filters->setCurrentIndex(1);
	QMetaObject::invokeMethod(filters, "activated", Q_ARG(int, 1));
	if (!hasText("Test statistics 2"))
		return 4;
	start->click();
	if (!stop->isEnabled() || start->isEnabled() || !hasText("Test recording active"))
		return 5;
	reset->click();
	if (resets != 1 || recorder != RecordingState::recording)
		return 6;
	stop->click();
	if (recorder != RecordingState::saved || !start->isEnabled() || stop->isEnabled())
		return 7;

	auto *check = button("Check.Button");
	auto *resetFilter = button("Check.Reset");
	if (!check || !resetFilter || !check->isEnabled())
		return 13;
	check->click();
	bool inspected = false;
	for (int i = 0; i < 100 && !inspected; ++i) {
		QApplication::processEvents();
		for (auto *widget : QApplication::topLevelWidgets()) {
			auto *report = qobject_cast<QMessageBox *>(widget);
			if (report && report->isVisible() && report->text().contains("Check.ModelFailed") &&
			    report->text().contains("Test check 2")) {
				inspected = true;
				report->accept();
			}
		}
		QThread::msleep(10);
	}
	if (!inspected)
		return 14;
	const auto answer = [](QMessageBox::StandardButton choice) {
		for (auto *widget : QApplication::topLevelWidgets()) {
			if (auto *dialog = qobject_cast<QMessageBox *>(widget); dialog && dialog->isVisible()) {
				if (auto *response = dialog->button(choice))
					response->click();
			}
		}
	};
	QTimer::singleShot(50, [&] { answer(QMessageBox::Cancel); });
	resetFilter->click();
	if (!resetId.empty())
		return 15;
	QTimer::singleShot(50, [&] { answer(QMessageBox::Yes); });
	resetFilter->click();
	if (resetId != "2")
		return 16;

	const auto path = directory.filePath("BlurGuard-Session.md");
	QTimer::singleShot(50, [&] {
		for (auto *widget : QApplication::topLevelWidgets()) {
			if (auto *dialog = qobject_cast<QFileDialog *>(widget)) {
				dialog->setDirectory(directory.path());
				QMetaObject::invokeMethod(dialog, "accept");
			}
		}
	});
	save->click();
	QFile report(path);
	if (!report.open(QIODevice::ReadOnly)) {
		std::cerr << "Report could not be read: " << report.errorString().toStdString() << '\n';
		std::cerr << "Saved names: " << QDir(directory.path()).entryList(QDir::Files).join(", ").toStdString() << '\n';
		return 9;
	}
	const auto bytes = report.readAll();
	if (!bytes.contains("Test statistics 2") || !bytes.contains("Resets 1") || bytes.contains("Second test source"))
		return 10;
	std::cout << "Panel controls and report passed.\n";
}
