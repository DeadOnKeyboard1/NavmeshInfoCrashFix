#pragma once

#include <SKSE/Interfaces.h>

namespace NavmeshInfoCrashFix::Hooks
{
	/**
	 * Installs the multi-runtime navmesh info guards and output filters.
	 * Returns true if all required hooks were verified and installed cleanly.
	 */
	[[nodiscard]] bool Install();

	/**
	 * Handles SKSE lifecycle messages (registers UI menu listener on kDataLoaded).
	 */
	void OnSKSEMessage(SKSE::MessagingInterface::Message* a_msg);
}
