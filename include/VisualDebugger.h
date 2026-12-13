#pragma once

#include "VisualDebuggerLogic.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace NavmeshInfoCrashFix::VisualDebugger
{
	enum class FindingKind : std::uint8_t
	{
		kBrokenNavmesh = 0,
		kBrokenPortal
	};

	struct FindingRecord
	{
		FindingKind                   kind{ FindingKind::kBrokenNavmesh };
		std::uint32_t                 navmeshFormId{ 0 };
		std::uint32_t                 cellFormId{ 0 };
		std::uint32_t                 worldspaceFormId{ 0 };
		bool                          isExterior{ false };
		bool                          hasExteriorCoords{ false };
		std::int32_t                  cellX{ 0 };
		std::int32_t                  cellY{ 0 };
		std::string                   pluginName;
		std::string                   cellDisplayName;
		std::string                   cellEditorId;
		std::string                   reason;
		std::uint32_t                 targetNavmeshId{ 0 };
		std::uint16_t                 sourceTriangle{ 0 };
		std::uint16_t                 targetTriangle{ 0 };
		std::uint8_t                  portalEdgeIndex{ 0xFFu };
		VisualLogic::GeometrySnapshot geometry{};
	};

	void Configure(const VisualLogic::VisualDebuggerSettings& a_settings) noexcept;
	[[nodiscard]] bool IsEnabled() noexcept;
	void SetNativeUiHookActive(bool a_active) noexcept;
	void OnRenderScreenspaceUi() noexcept;
	void OnDataLoaded() noexcept;
	void OnLoadTransition() noexcept;
	void OnPostLoadGame() noexcept;
	void OnMenuOpenClose(const RE::MenuOpenCloseEvent* a_event) noexcept;

	void RecordGeometrySnapshot(
		std::uint32_t                        a_navmeshFormId,
		const VisualLogic::GeometrySnapshot& a_geom) noexcept;

	void EraseGeometrySnapshot(std::uint32_t a_navmeshFormId) noexcept;

	void RegisterBrokenNavmeshFinding(
		FindingRecord a_record,
		bool          a_isStartupPhase) noexcept;

	void RegisterBrokenPortalFinding(
		FindingRecord a_record,
		bool          a_isStartupPhase) noexcept;

	void OnStartupScanComplete(
		std::size_t a_brokenNavmeshCount,
		std::size_t a_repairedPortalCount) noexcept;
}
