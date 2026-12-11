#pragma once

namespace NavmeshInfoCrashFix::Hooks
{
	[[nodiscard]] bool Install();
	void               OnSKSEMessage(SKSE::MessagingInterface::Message* a_msg);
}
