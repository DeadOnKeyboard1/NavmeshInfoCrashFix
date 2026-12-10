#include "Hooks.h"

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse, { .trampoline = true, .trampolineSize = 1024 });

	const auto pluginVer = SKSE::GetPluginVersion();
	const auto gameVer = REL::Module::get().version();
	SKSE::log::info(
		"NavmeshInfoCrashFix v{}.{}.{} initializing on Skyrim {}.{}.{}.{}...",
		pluginVer.major(),
		pluginVer.minor(),
		pluginVer.patch(),
		gameVer.major(),
		gameVer.minor(),
		gameVer.patch(),
		gameVer.build());

	if (!NavmeshInfoCrashFix::Hooks::Install()) {
		SKSE::log::error("NavmeshInfoCrashFix: hook installation failed or was incomplete.");
		return false;
	}

	if (const auto* messaging = SKSE::GetMessagingInterface()) {
		messaging->RegisterListener(NavmeshInfoCrashFix::Hooks::OnSKSEMessage);
	} else {
		SKSE::log::warn("NavmeshInfoCrashFix: SKSE MessagingInterface unavailable; queued HUD notices may be delayed.");
	}

	SKSE::log::info("NavmeshInfoCrashFix initialized cleanly.");
	return true;
}
