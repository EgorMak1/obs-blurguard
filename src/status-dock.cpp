#include "status-dock.hpp"
#include "model-integrity.hpp"
#include "release-check.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <windows.h>

#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QHBoxLayout>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHideEvent>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QScrollArea>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <future>
#include <memory>

namespace censor {
namespace {
constexpr char dockId[] = "blurguard-status";
QPointer<QWidget> dock;
decltype(&obs_frontend_remove_dock) removeDock{};

QString trKey(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

QColor indicator(ProtectionColor color)
{
	switch (color) {
	case ProtectionColor::automatic: return QColor(40, 165, 79);
	case ProtectionColor::detected: return QColor(231, 184, 34);
	case ProtectionColor::overload: return QColor(236, 122, 33);
	case ProtectionColor::error: return QColor(220, 65, 65);
	case ProtectionColor::manual: return QColor(60, 137, 223);
	case ProtectionColor::inactive: return QColor(132, 132, 132);
	}
	return {};
}

class StatusDock final : public QWidget {
public:
	explicit StatusDock(DockCallbacks callbacks) : callbacks_(callbacks)
	{
		auto *layout = new QVBoxLayout(this);
		manualState_ = new QLabel(this);
		manualState_->setWordWrap(true);
		layout->addWidget(manualState_);

		auto *headline = new QHBoxLayout;
		dot_ = new QLabel(QStringLiteral("●"), this);
		status_ = new QLabel(this);
		status_->setWordWrap(true);
		status_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
		headline->addWidget(dot_, 0, Qt::AlignTop);
		headline->addWidget(status_, 1);
		layout->addLayout(headline);

		filters_ = new QComboBox(this);
		filters_->setAccessibleName(trKey("Dock.Filter"));
		filters_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
		filters_->setMinimumContentsLength(12);
		layout->addWidget(filters_);

		automatic_ = new QCheckBox(trKey("Dock.Analysis"), this);
		automatic_->setToolTip(trKey("Dock.AnalysisHelp"));
		layout->addWidget(automatic_);
		manual_ = new QPushButton(trKey("Dock.Manual"), this);
		manual_->setCheckable(true);
		layout->addWidget(manual_);
		check_ = new QPushButton(trKey("Check.Button"), this);
		layout->addWidget(check_);
		statistics_ = new QPushButton(trKey("Dock.Statistics"), this);
		statistics_->setCheckable(true);
		layout->addWidget(statistics_);
		statisticsArea_ = new QScrollArea(this);
		statisticsArea_->setFrameShape(QFrame::NoFrame);
		statisticsArea_->setWidgetResizable(true);
		auto *content = new QWidget(statisticsArea_);
		auto *statisticsLayout = new QVBoxLayout(content);
		statisticsLayout->setContentsMargins(0, 0, 0, 0);
		details_ = new QLabel(content);
		details_->setWordWrap(true);
		details_->setTextFormat(Qt::PlainText);
		statisticsLayout->addWidget(details_);
		recording_ = new QLabel(content);
		recording_->setWordWrap(true);
		recording_->setTextFormat(Qt::PlainText);
		statisticsLayout->addWidget(recording_);
		const auto button = [&](const char *key) {
			auto *created = new QPushButton(trKey(key), content);
			statisticsLayout->addWidget(created);
			return created;
		};
		start_ = button("Diagnostics.Start");
		stop_ = button("Diagnostics.Stop");
		save_ = button("Session.Save");
		auto *open = button("Session.Open");
		auto *reset = button("Session.Reset");
		resetFilter_ = button("Check.Reset");
		auto *installed = new QLabel(trKey("Update.Installed") + QStringLiteral(BG_VERSION), content);
		installed->setWordWrap(true);
		statisticsLayout->addWidget(installed);
		auto *onStart = new QCheckBox(trKey("Update.OnStart"), content);
		statisticsLayout->addWidget(onStart);
		releaseStatus_ = new QLabel(trKey("Update.Idle"), content);
		releaseStatus_->setWordWrap(true);
		releaseStatus_->setTextFormat(Qt::PlainText);
		statisticsLayout->addWidget(releaseStatus_);
		checkRelease_ = button("Update.Check");
		auto *prepare = button("Update.Prepare");
		prepare->hide();
		connect(checkRelease_, &QPushButton::clicked, this, [this] { requestRelease(); });
		const auto directory = QString::fromStdString(callbacks_.diagnosticsFolder());
		connect(prepare, &QPushButton::clicked, this, [this, directory, prepare] {
			if (directory.isEmpty() || packageTask_.valid() || releaseTask_.valid() || !publisherConfigured())
				return;
			const auto updates = QFileInfo(directory).dir().absoluteFilePath("updates");
			try {
				packageTask_ = std::async(std::launch::async, stageUpdate, available_, updates, cancelUpdate_.get_token());
			} catch (...) {
				releaseStatus_->setText(trKey("Update.Rejected"));
				return;
			}
			prepare->hide();
			checkRelease_->setEnabled(false);
			releaseStatus_->setText(trKey("Update.Downloading"));
			releaseTimer_.start();
		});
		if (!directory.isEmpty()) {
			const auto file = QFileInfo(directory).dir().absoluteFilePath("updates.ini");
			onStart->setChecked(QSettings(file, QSettings::IniFormat).value("checkOnStart", true).toBool());
			connect(onStart, &QCheckBox::toggled, this, [this, file](bool enabled) {
				QSettings settings(file, QSettings::IniFormat);
				settings.setValue("checkOnStart", enabled);
				settings.sync();
				if (settings.status() != QSettings::NoError)
					releaseStatus_->setText(trKey("Update.WriteError"));
			});
			QTimer::singleShot(1000, this, [this, onStart] {
				if (onStart->isChecked() && !requested_)
					requestRelease();
			});
		}
		releaseTimer_.setInterval(200);
		connect(&releaseTimer_, &QTimer::timeout, this, [this, prepare] {
			if (packageTask_.valid()) {
				if (packageTask_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
					return;
				releaseTimer_.stop();
				checkRelease_->setEnabled(true);
				QString path;
				try {
					path = packageTask_.get();
				} catch (...) {
					path.clear();
				}
				if (path.isEmpty()) {
					releaseStatus_->setText(trKey("Update.Rejected"));
					return;
				}
				releaseStatus_->setText(trKey("Update.Ready") + QDir::toNativeSeparators(path));
				if (QMessageBox::question(this, "BlurGuard", trKey("Update.ShowFolder")) == QMessageBox::Yes)
					QDesktopServices::openUrl(QUrl::fromLocalFile(path));
				return;
			}
			if (releaseTask_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
				return;
			releaseTimer_.stop();
			checkRelease_->setEnabled(true);
			ReleaseCheck result;
			try {
				result = releaseTask_.get();
			} catch (...) {
				result = {};
			}
			available_ = result;
			const bool newer = result.state == ReleaseState::newer;
			const bool ready = publisherConfigured() && result.digest.size() == 32;
			prepare->setVisible(newer);
			prepare->setEnabled(ready);
			statistics_->setText(trKey("Dock.Statistics") + (newer ? " · " + result.tag : QString{}));
			switch (result.state) {
			case ReleaseState::unavailable: releaseStatus_->setText(trKey("Update.Unavailable")); break;
			case ReleaseState::noStable: releaseStatus_->setText(trKey("Update.NoStable")); break;
			case ReleaseState::current: releaseStatus_->setText(trKey("Update.Current")); break;
			case ReleaseState::newer:
				releaseStatus_->setText(trKey("Update.New") + result.tag +
					(ready ? QString{} : "\n" + trKey("Update.Untrusted")));
				break;
			}
		});
		statisticsLayout->addStretch();
		statisticsArea_->setWidget(content);
		statisticsArea_->hide();
		layout->addWidget(statisticsArea_, 1);
		layout->addStretch(1);
		const auto spacingIndex = layout->count() - 1;

		connect(start_, &QPushButton::clicked, this, [this] { callbacks_.startDiagnostics(); refresh(); });
		connect(stop_, &QPushButton::clicked, this, [this] { callbacks_.stopDiagnostics(); refresh(); });
		connect(save_, &QPushButton::clicked, this, [this] { saveReport(); });
		connect(open, &QPushButton::clicked, this, [this] {
			const auto directory = QString::fromStdString(callbacks_.diagnosticsFolder());
			if (directory.isEmpty() || !QDir().mkpath(directory) ||
			    !QDesktopServices::openUrl(QUrl::fromLocalFile(directory)))
				QMessageBox::warning(this, "BlurGuard", trKey("Session.OpenError"));
		});
		connect(reset, &QPushButton::clicked, this, [this] { callbacks_.resetStatistics(); refresh(); });

		connect(check_, &QPushButton::clicked, this, [this] { checkProtection(); });
		connect(resetFilter_, &QPushButton::clicked, this, [this] {
			const auto id = currentFilter_;
			if (id.empty() || QMessageBox::question(this, trKey("Check.Reset"), trKey("Check.ConfirmReset"),
				QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes)
				return;
			if (!callbacks_.resetFilter(id.c_str()))
				QMessageBox::warning(this, "BlurGuard", trKey("Check.NoFilter"));
			refresh();
		});
		connect(automatic_, &QCheckBox::toggled, this, [this](bool on) { callbacks_.setPaused(!on); });
		connect(manual_, &QPushButton::toggled, this, [this](bool on) { callbacks_.setManual(on); refresh(); });
		connect(statistics_, &QPushButton::toggled, this, [this, layout, spacingIndex](bool expanded) {
			statisticsArea_->setVisible(expanded);
			layout->setStretch(spacingIndex, expanded ? 0 : 1);
			refresh();
		});
		connect(filters_, &QComboBox::activated, this, [this](int index) {
			selected_ = filters_->itemData(index).toString().toStdString();
			refresh();
		});
		timer_.setInterval(500);
		connect(&timer_, &QTimer::timeout, this, [this] { refresh(); });
	}

	~StatusDock() override
	{
		cancelUpdate_.request_stop();
		if (probe_) {
			probe_->wait();
			delete probe_;
		}
	}

protected:
	void showEvent(QShowEvent *event) override
	{
		QWidget::showEvent(event);
		refresh();
		timer_.start();
	}

	void hideEvent(QHideEvent *event) override
	{
		timer_.stop();
		QWidget::hideEvent(event);
	}

private:
	void requestRelease()
	{
		if (releaseTask_.valid() || packageTask_.valid())
			return;
		requested_ = true;
		try {
			releaseTask_ = std::async(std::launch::async, checkReleases);
		} catch (...) {
			releaseStatus_->setText(trKey("Update.Unavailable"));
			return;
		}
		checkRelease_->setEnabled(false);
		releaseStatus_->setText(trKey("Update.Checking"));
		releaseTimer_.start();
	}

	void checkProtection()
	{
		if (probe_ || currentFilter_.empty())
			return;
		auto checked = callbacks_.inspectProtection(currentFilter_.c_str());
		if (!checked) {
			QMessageBox::warning(this, "BlurGuard", trKey("Check.NoFilter"));
			return;
		}

		auto result = std::make_shared<const char *>("Check.ModelMissing");
		probe_ = QThread::create([path = checked->modelPath, fast = checked->fast, result] {
			std::error_code error;
			const auto file = std::filesystem::status(path, error);
			if (path.empty() || file.type() == std::filesystem::file_type::not_found)
				return;
			*result = "Check.ModelFailed";
			if (error || !std::filesystem::is_regular_file(file))
				return;
			try {
				verifyModel(path, fast);
				*result = "Check.ModelVerified";
			} catch (const std::exception &) {
				// Report the failure without presenting a local path.
			}
		});
		connect(probe_, &QThread::finished, this, [this, result, summary = QString::fromStdString(checked->details),
							 fast = checked->fast] {
			probe_->wait();
			delete probe_;
			probe_ = nullptr;
			refresh();
			auto *report = new QMessageBox(QMessageBox::Information, trKey("Check.Button"), QString(),
						       QMessageBox::Ok, this);
			report->setAttribute(Qt::WA_DeleteOnClose);
			report->setTextFormat(Qt::PlainText);
			report->setText(trKey("Check.Model") + (fast ? "320n" : "640m") + " · " + trKey(*result) +
					"\n" + summary + "\n" + trKey("Check.Scope"));
			report->open();
		});
		refresh();
		probe_->start();
	}

	void saveReport()
	{
		const auto report = QStringLiteral("# BlurGuard " BG_VERSION "\n\n") + details_->text() + "\n" + recording_->text() + "\n";
		const auto path = QFileDialog::getSaveFileName(this, trKey("Session.Save"),
			QStringLiteral("BlurGuard-Session.md"), trKey("Session.Markdown"));
		if (path.isEmpty())
			return;
		QSaveFile file(path);
		const auto bytes = report.toUtf8();
		if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
			QMessageBox::warning(this, "BlurGuard", trKey("Session.SaveError"));
	}

	void refresh()
	{
		const auto entries = callbacks_.filters();
		const QSignalBlocker filterSignals(filters_), autoSignals(automatic_), manualSignals(manual_);
		bool same = filters_->count() == static_cast<int>(entries.size());
		for (int i = 0; same && i < filters_->count(); ++i)
			same = filters_->itemData(i).toString() == QString::fromStdString(entries[i].id) &&
				filters_->itemText(i) == QString::fromStdString(entries[i].name);
		if (!same) {
			filters_->clear();
			for (const auto &entry : entries)
				filters_->addItem(QString::fromStdString(entry.name), QString::fromStdString(entry.id));
		}
		auto selected = std::ranges::find(entries, selected_, &DockFilter::id);
		if (selected == entries.end())
			selected = std::ranges::find(entries, true, &DockFilter::active);
		if (selected == entries.end())
			selected = entries.begin();

		filters_->setVisible(entries.size() > 1);
		currentFilter_ = selected == entries.end() ? std::string{} : selected->id;
		check_->setEnabled(!currentFilter_.empty() && !probe_);
		check_->setText(trKey(probe_ ? "Check.Working" : "Check.Button"));
		resetFilter_->setEnabled(!currentFilter_.empty());
		automatic_->setChecked(!callbacks_.paused());
		const bool manualEnabled = callbacks_.manual();
		manualState_->setText(trKey(manualEnabled ? "Dock.ManualEnabled" : "Dock.ManualDisabled"));
		manual_->setChecked(manualEnabled);
		manual_->setText(trKey(manualEnabled ? "Dock.ManualOff" : "Dock.Manual"));

		const auto state = selected != entries.end() ? selected->status :
			ProtectionStatus{ProtectionColor::inactive, "Dock.NoFilter"};
		status_->setText(trKey(state.text));
		const auto color = indicator(state.color);
		if (color != dotColor_) {
			dot_->setStyleSheet(QStringLiteral("color: %1;").arg(color.name()));
			dotColor_ = color;
		}
		if (selected != entries.end()) {
			filters_->setCurrentIndex(static_cast<int>(selected - entries.begin()));
		}
		if (statistics_->isChecked()) {
			const auto text = selected == entries.end() ? QString() :
				QString::fromStdString(callbacks_.details(selected->id.c_str()));
			details_->setText(text.isEmpty() ? trKey("Dock.NoFilter") : text.trimmed());
			save_->setEnabled(!text.isEmpty());
			recording_->setText(QString::fromUtf8(callbacks_.recordingText()));
			const auto recorder = callbacks_.recording();
			start_->setEnabled(recorder != RecordingState::recording && recorder != RecordingState::starting &&
					   recorder != RecordingState::stopping);
			stop_->setEnabled(recorder == RecordingState::recording || recorder == RecordingState::starting);
		}
	}

	DockCallbacks callbacks_;
	QTimer timer_;
	QTimer releaseTimer_;
	std::future<ReleaseCheck> releaseTask_;
	ReleaseCheck available_;
	std::stop_source cancelUpdate_;
	std::future<QString> packageTask_;
	QLabel *releaseStatus_{};
	QPushButton *checkRelease_{};
	bool requested_{};
	QColor dotColor_;
	std::string selected_, currentFilter_;
	QThread *probe_{};
	QLabel *manualState_{}, *dot_{}, *status_{}, *details_{}, *recording_{};
	QScrollArea *statisticsArea_{};
	QComboBox *filters_{};
	QCheckBox *automatic_{};
	QPushButton *manual_{}, *statistics_{}, *start_{}, *stop_{}, *save_{}, *check_{}, *resetFilter_{};
};
} // namespace

QWidget *createStatusDockContent(DockCallbacks callbacks)
{
	return new StatusDock(callbacks);
}

void createStatusDock(void *frontendLibrary, DockCallbacks callbacks)
{
	if (!frontendLibrary)
		return;
	const auto library = static_cast<HMODULE>(frontendLibrary);
	const auto addDock = reinterpret_cast<decltype(&obs_frontend_add_dock_by_id)>(
		GetProcAddress(library, "obs_frontend_add_dock_by_id"));
	removeDock = reinterpret_cast<decltype(removeDock)>(GetProcAddress(library, "obs_frontend_remove_dock"));
	if (!addDock || !removeDock)
		return;

	std::unique_ptr<QWidget> widget(createStatusDockContent(callbacks));
	if (addDock(dockId, "BlurGuard", widget.get()))
		dock = widget.release();
}

void destroyStatusDock()
{
	if (dock && removeDock)
		removeDock(dockId);
}
} // namespace censor
