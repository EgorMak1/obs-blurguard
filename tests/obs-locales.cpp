#include "filter-defaults.hpp"
#include <obs.h>
#include <windows.h>

#include <cstdio>
#include <initializer_list>
#include <string_view>
#include <utility>

namespace {

bool expect(const char *actual, std::string_view expected, const char *label)
{
	if (actual && actual == expected)
		return true;
	std::fprintf(stderr, "%s: expected '%.*s', got '%s'\n", label, int(expected.size()), expected.data(),
		     actual ? actual : "(missing)");
	return false;
}

bool checkReset()
{
	auto *current = obs_data_create();
	obs_data_set_default_int(current, "blur", 50);
	obs_data_set_int(current, "blur", 90);
	obs_data_set_int(current, "operating_mode", 1);
	obs_data_set_string(current, "audio_source", "test-audio");
	obs_data_set_string(current, "model_path_320", "test.onnx");
	obs_data_set_string(current, "other_setting", "preserved");

	auto *reset = censor::copyWithDefaultFilterSettings(current);
	const bool settingsOk = !obs_data_has_user_value(reset, "blur") &&
		!obs_data_has_user_value(reset, "operating_mode") &&
		!obs_data_has_user_value(reset, "audio_source") &&
		!obs_data_has_user_value(reset, "model_path_320") &&
		std::string_view(obs_data_get_string(reset, "other_setting")) == "preserved";

	obs_data_clear(current);
	obs_data_apply(current, reset);
	const bool defaultsOk = obs_data_get_int(current, "blur") == 50;
	obs_data_release(reset);
	obs_data_release(current);
	return settingsOk && defaultsOk;
}

bool check(obs_module_t *module, bool russian)
{
	auto *defaults = obs_get_source_defaults("obs_censor_filter");
	if (!defaults)
		return false;
	const bool maleAllowed = obs_data_has_default_value(defaults, "hide_male_breast") &&
				 !obs_data_get_bool(defaults, "hide_male_breast");
	obs_data_release(defaults);
	if (!maleAllowed)
		return false;
	auto *props = obs_get_source_properties("obs_censor_filter");
	if (!props)
		return false;

	bool ok = true;
	for (const auto &entry : {
		     std::pair{"operating_mode", russian ? "Режим работы" : "Operating mode"},
		     std::pair{"blur", russian ? "Интенсивность размытия, %" : "Blur strength, %"},
		     std::pair{"advanced_toggle", russian ? "Показать расширенные настройки" : "Show advanced settings"},
		     std::pair{"audio_source", russian ? "Звук фильма" : "Film audio"},
		     std::pair{"refresh", russian ? "Обновить состояние" : "Refresh status"},
	     }) {
		auto *property = obs_properties_get(props, entry.first);
		ok &= expect(property ? obs_property_description(property) : nullptr, entry.second, entry.first);
	}
	obs_properties_destroy(props);

	ok &= expect(obs_module_get_locale_text(module, "Status.Overloaded"),
		     russian ? "Закрыто · перегрузка конвейера анализа" : "Blackout · analysis overloaded", "status");
	ok &= expect(obs_module_get_locale_text(module, "Dock.HighLoad"),
		     russian ? "Анализ не успевает. Защита включена." : "Analysis is falling behind. Protection is on.", "load");
	ok &= expect(obs_module_get_locale_text(module, "Controls.Close"), russian ? "Закрыть" : "Close", "controls");

	ok &= expect(obs_module_get_locale_text(module, "Dock.Analysis"),
		     russian ? "Автоматическое распознавание" : "Automatic detection", "dock");
	ok &= expect(obs_module_get_locale_text(module, "Dock.Statistics"),
		     russian ? "Статистика" : "Statistics", "dock statistics");
	ok &= expect(obs_module_get_locale_text(module, "Dock.ManualEnabled"),
		     russian ? "Ручное размытие активно" : "Manual blur active", "manual cover on");
	ok &= expect(obs_module_get_locale_text(module, "Dock.ManualDisabled"),
		     russian ? "Ручное размытие неактивно" : "Manual blur inactive", "manual cover off");

	ok &= expect(obs_module_get_locale_text(module, "Status.Manual"),
		     russian ? "Включена ручная блокировка" : "Manual lock enabled", "manual status");
	ok &= expect(obs_module_get_locale_text(module, "Session.Reset"),
		     russian ? "Сбросить статистику" : "Reset statistics", "statistics reset");

	struct Hotkeys {
		bool russian;
		unsigned count{};
		bool ok{true};
	} keys{russian};
	obs_enum_hotkeys([](void *data, obs_hotkey_id, obs_hotkey_t *key) {
		auto &found = *static_cast<Hotkeys *>(data);
		const std::string_view name = obs_hotkey_get_name(key);
		std::string_view expected;
		const bool grouped = obs_hotkey_get_registerer_type(key) == OBS_HOTKEY_REGISTERER_OUTPUT;
		if (name == "BlurGuard.GlobalManual")
			expected = found.russian ? "Включить или снять ручное размытие"
						 : "Toggle manual blur";
		else if (name == "BlurGuard.GlobalAnalysis")
			expected = found.russian ? "Включить или выключить автоматическое распознавание"
						 : "Toggle automatic detection";
		if (!expected.empty()) {
			++found.count;
			std::string_view description = obs_hotkey_get_description(key);
			constexpr std::string_view prefix = "BlurGuard — ";
			if (!grouped && description.starts_with(prefix))
				description.remove_prefix(prefix.size());
			found.ok &= expect(description.data(), expected, "hotkey");
		}
		return true;
	}, &keys);
	return ok && keys.ok && keys.count == 2;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 4)
		return 1;
	// OBS normally loads Qt before loading plugins. This runner has no frontend.
	const auto qt = LoadLibraryW(L"Qt6Widgets.dll");
	if (!qt || !obs_startup(argv[3], nullptr, nullptr))
		return 1;
	obs_module_t *module{};
	const bool ok = obs_open_module(&module, argv[1], argv[2]) == MODULE_SUCCESS && obs_init_module(module) &&
			checkReset() && check(module, std::string_view(argv[3]) == "ru-RU");
	obs_shutdown();
	FreeLibrary(qt);
	return ok ? 0 : 1;
}
