#include "register_types.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include "hf_luisa_renderer.h"
#include "hf_ui_engine_service.h"

#include "core/config/engine.h"
#include "core/object/class_db.h"

static HFLuisaRenderer *hf_luisa_renderer = nullptr;
static HFUiEngineService *hf_ui_engine_service = nullptr;

void initialize_hf_luisa_renderer_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SERVERS) {
		GDREGISTER_CLASS(HFLuisaRenderer);
		hf_luisa_renderer = memnew(HFLuisaRenderer);
		Engine::get_singleton()->add_singleton(Engine::Singleton("HFLuisaRenderer", hf_luisa_renderer));

		GDREGISTER_CLASS(HFUiEngineService);
		hf_ui_engine_service = memnew(HFUiEngineService);
		Engine::get_singleton()->add_singleton(Engine::Singleton("HFUiEngineService", hf_ui_engine_service));
	}
}

void uninitialize_hf_luisa_renderer_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SERVERS) {
		if (hf_ui_engine_service) {
			memdelete(hf_ui_engine_service);
			hf_ui_engine_service = nullptr;
		}
		// Release Luisa Device / Stream / Image BEFORE Godot destroys VkDevice.
		if (hf_luisa_renderer) {
			hf_luisa_renderer->shutdown();
			memdelete(hf_luisa_renderer);
			hf_luisa_renderer = nullptr;
		}
	}
}

#else

void initialize_hf_luisa_renderer_module(ModuleInitializationLevel p_level) {}
void uninitialize_hf_luisa_renderer_module(ModuleInitializationLevel p_level) {}

#endif // HF_LUISA_RENDERER_ENABLED
