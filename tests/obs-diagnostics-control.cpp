#include <obs-module.h>

OBS_DECLARE_MODULE()

namespace {

bool pressFilterButton(const char *name)
{
	auto *source = obs_get_source_by_name("Performance window");
	auto *filter = source ? obs_source_get_filter_by_name(source, "Performance 320n") : nullptr;
	auto *props = filter ? obs_source_properties(filter) : nullptr;
	auto *button = props ? obs_properties_get(props, name) : nullptr;
	const bool clicked = button && obs_property_button_clicked(button, nullptr);
	if (props)
		obs_properties_destroy(props);
	obs_source_release(filter);
	obs_source_release(source);
	return clicked;
}

} // namespace

bool obs_module_load()
{
	obs_source_info info{};
	info.id = "blurguard_diagnostics_test_control";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.get_name = [](void *) { return "BlurGuard diagnostics test control"; };
	info.create = [](obs_data_t *, obs_source_t *source) -> void * { return source; };
	info.destroy = [](void *) {};
	info.get_properties = [](void *) {
		auto *props = obs_properties_create();
		obs_properties_add_button2(props, "start", "Start", [](obs_properties_t *, obs_property_t *, void *) {
			return pressFilterButton("diagnostics_start");
		}, nullptr);
		obs_properties_add_button2(props, "stop", "Stop", [](obs_properties_t *, obs_property_t *, void *) {
			return pressFilterButton("diagnostics_stop");
		}, nullptr);
		return props;
	};
	obs_register_source(&info);
	return true;
}
