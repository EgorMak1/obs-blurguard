#include "shared-options.hpp"
#include <cstdio>

using namespace censor;
int main()
{
	static_assert(!Detector::blocksClass(5) && Detector::blocksClass(5, true));
	for (bool male : {false, true}) {
		for (size_t label = 0; label < 18; ++label) {
			const bool required = label == 2 || label == 3 || label == 4 || label == 6 ||
					      label == 14 || (male && label == 5);
			if (Detector::blocksClass(label, male) != required)
				return 10;
		}
	}
	auto settings = newSettings();
	obs_data_set_string(settings.get(), "audio_source", "movie");
	obs_data_set_string(settings.get(), "model_path", "legacy.onnx");
	obs_data_set_default_int(settings.get(), "blur", 50);
	auto initial = SharedOptions::read(settings.get());
	if (!initial || initial->value[SharedOptions::male] || initial->value[SharedOptions::model] != 640 ||
	    SharedOptions::read(settings.get(), true))
		return 1;
	SharedOptions edited;
	edited.value[SharedOptions::blur] = 37;
	edited.value[SharedOptions::male] = 1;
	edited.write(settings.get());
	if (SharedOptions::read(settings.get(), true) != edited ||
	    std::string(obs_data_get_string(settings.get(), "audio_source")) != "movie" ||
	    std::string(obs_data_get_string(settings.get(), "model_path")) != "legacy.onnx")
		return 2;
	obs_data_set_string(settings.get(), "blur", "bad");
	if (SharedOptions::read(settings.get(), true))
		return 3;
	obs_data_set_int(settings.get(), "blur", 101);
	if (SharedOptions::read(settings.get(), true))
		return 4;
	std::vector<MigrationSource> sources{{"A", {}, true, true, false}, {"C", {}, false, true, true},
					     {"B", edited, true, true, true}};
	if (chooseSource(sources)->uuid != "B")
		return 5;
	std::reverse(sources.begin(), sources.end());
	if (chooseSource(sources)->uuid != "B" || chooseSource({}) != nullptr)
		return 6;
	auto current = edited;
	auto other = SharedOptions{};
	other.value[SharedOptions::lead] = 800;
	current.merge({}, other);
	if (current.value[SharedOptions::blur] != 37 || current.value[SharedOptions::lead] != 800 ||
	    current.value[SharedOptions::male] != 1)
		return 7;
	constexpr auto file = "test-options-backup.json";
	if (!saveMigration(file, sources))
		return 8;
	sources.push_back(sources.front());
	if (saveMigration(file, sources))
		return 9;
	std::remove(file);
	return 0;
}
