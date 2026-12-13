#pragma once

#include "NavmeshGuardLogic.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace NavmeshInfoCrashFix::VisualLogic
{
	inline constexpr std::uint32_t kDefaultToggleVk = 0x77u;  // VK_F8
	inline constexpr float         kNearClipW = 1.0f;
	inline constexpr float         kCellWorldSize = 4096.0f;

	struct Vec2f
	{
		float x{ 0.0f };
		float y{ 0.0f };
	};

	struct Vec3f
	{
		float x{ 0.0f };
		float y{ 0.0f };
		float z{ 0.0f };
	};

	struct GeometrySnapshot
	{
		bool         hasBounds{ false };
		Vec3f        boundsMin{};
		Vec3f        boundsMax{};
		bool         hasTriangle{ false };
		Vec3f        tri[3]{};
		std::uint8_t highlightEdge{ 0xFFu };  // 0, 1, 2 for a specific broken portal edge; 0xFF for full triangle
	};

	struct VisualDebuggerSettings
	{
		bool          enabled{ true };
		bool          promptOnFinding{ true };
		bool          promptOnRepairedPortals{ false };
		bool          showStatusBanner{ true };
		bool          show3DMarkers{ true };
		bool          show3DLabels{ true };
		std::uint32_t toggleKeyVk{ kDefaultToggleVk };
		std::string   toggleKeyName{ "F8" };
		std::string   languageSetting{ "auto" };
	};

	struct ParsedKey
	{
		std::uint32_t vk{ kDefaultToggleVk };
		std::string   displayName{ "F8" };
	};

	/**
	 * Parses a Win32 Virtual-Key code from key names ("F1".."F12", "A".."Z", "0".."9",
	 * "Insert", "Delete", "Home", "End", "PageUp", "PageDown", "Num0".."Num9", "Tab",
	 * "Tilde", "Pause", "ScrollLock"), hex ("0x77"), or decimal ("119").
	 */
	[[nodiscard]] inline std::optional<ParsedKey> ParseToggleKeyVk(std::string_view a_value) noexcept
	{
		const auto t = NavmeshGuard::ini_detail::TrimWhitespace(a_value);
		if (t.empty()) {
			return std::nullopt;
		}

		struct KeyDef
		{
			std::string_view name;
			std::uint32_t    vk;
		};
		static constexpr auto kTable = std::to_array<KeyDef>({
			{ "F1", 0x70 }, { "F2", 0x71 }, { "F3", 0x72 }, { "F4", 0x73 },
			{ "F5", 0x74 }, { "F6", 0x75 }, { "F7", 0x76 }, { "F8", 0x77 },
			{ "F9", 0x78 }, { "F10", 0x79 }, { "F11", 0x7A }, { "F12", 0x7B },
			{ "Insert", 0x2D }, { "Ins", 0x2D },
			{ "Delete", 0x2E }, { "Del", 0x2E },
			{ "Home", 0x24 }, { "End", 0x23 },
			{ "PageUp", 0x21 }, { "PgUp", 0x21 },
			{ "PageDown", 0x22 }, { "PgDn", 0x22 },
			{ "Tab", 0x09 }, { "Pause", 0x13 }, { "ScrollLock", 0x91 },
			{ "Tilde", 0xC0 }, { "Grave", 0xC0 },
			{ "Num0", 0x60 }, { "Num1", 0x61 }, { "Num2", 0x62 }, { "Num3", 0x63 },
			{ "Num4", 0x64 }, { "Num5", 0x65 }, { "Num6", 0x66 }, { "Num7", 0x67 },
			{ "Num8", 0x68 }, { "Num9", 0x69 },
			{ "Multiply", 0x6A }, { "Add", 0x6B }, { "Subtract", 0x6D }, { "Divide", 0x6F },
		});

		for (const auto& entry : kTable) {
			if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(t, entry.name)) {
				return ParsedKey{ entry.vk, std::string(entry.name) };
			}
		}

		if (t.size() == 1) {
			const char ch = t[0];
			if (ch >= 'a' && ch <= 'z') {
				const char up = static_cast<char>(ch - 'a' + 'A');
				return ParsedKey{ static_cast<std::uint32_t>(up), std::string(1, up) };
			}
			if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
				return ParsedKey{ static_cast<std::uint32_t>(ch), std::string(1, ch) };
			}
		}

		if (t.size() >= 3 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
			std::uint32_t vk = 0;
			const auto [ptr, ec] = std::from_chars(t.data() + 2, t.data() + t.size(), vk, 16);
			if (ec == std::errc{} && ptr == t.data() + t.size() && vk >= 0x08u && vk <= 0xFEu) {
				return ParsedKey{ vk, std::string(t) };
			}
			return std::nullopt;
		}

		{
			std::uint32_t vk = 0;
			const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), vk, 10);
			if (ec == std::errc{} && ptr == t.data() + t.size() && vk >= 0x08u && vk <= 0xFEu) {
				return ParsedKey{ vk, std::string(t) };
			}
		}

		return std::nullopt;
	}

	/**
	 * Parses `[VisualDebugger]` settings from NavmeshInfoCrashFix.ini (UTF-8 BOM safe).
	 */
	[[nodiscard]] inline VisualDebuggerSettings ParseVisualDebuggerIni(std::string_view a_iniText) noexcept
	{
		if (a_iniText.size() >= 3 &&
		    static_cast<unsigned char>(a_iniText[0]) == 0xEF &&
		    static_cast<unsigned char>(a_iniText[1]) == 0xBB &&
		    static_cast<unsigned char>(a_iniText[2]) == 0xBF) {
			a_iniText.remove_prefix(3);
		}

		VisualDebuggerSettings settings{};
		std::string_view       currentSection;
		std::size_t            pos = 0;

		while (pos <= a_iniText.size()) {
			const std::size_t      lineEnd = a_iniText.find('\n', pos);
			const std::string_view rawLine = (lineEnd == std::string_view::npos) ?
			                                     a_iniText.substr(pos) :
			                                     a_iniText.substr(pos, lineEnd - pos);
			pos = (lineEnd == std::string_view::npos) ? (a_iniText.size() + 1) : (lineEnd + 1);

			const std::string_view line = NavmeshGuard::ini_detail::StripIniComment(rawLine);
			if (line.empty()) {
				continue;
			}
			if (line.front() == '[' && line.back() == ']' && line.size() >= 2) {
				currentSection = NavmeshGuard::ini_detail::TrimWhitespace(line.substr(1, line.size() - 2));
				continue;
			}
			if (!NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(currentSection, "VisualDebugger")) {
				continue;
			}

			const std::size_t eqPos = line.find('=');
			if (eqPos == std::string_view::npos) {
				continue;
			}
			const std::string_view key = NavmeshGuard::ini_detail::TrimWhitespace(line.substr(0, eqPos));
			const std::string_view val = NavmeshGuard::ini_detail::TrimWhitespace(line.substr(eqPos + 1));

			if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "bEnabled")) {
				if (const auto b = NavmeshGuard::ParseIniBool(val)) {
					settings.enabled = *b;
				}
			} else if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "bPromptOnFinding")) {
				if (const auto b = NavmeshGuard::ParseIniBool(val)) {
					settings.promptOnFinding = *b;
				}
			} else if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "bPromptOnRepairedPortals")) {
				if (const auto b = NavmeshGuard::ParseIniBool(val)) {
					settings.promptOnRepairedPortals = *b;
				}
			} else if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "bShowStatusBanner")) {
				if (const auto b = NavmeshGuard::ParseIniBool(val)) {
					settings.showStatusBanner = *b;
				}
			} else if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "bShow3DMarkers")) {
				if (const auto b = NavmeshGuard::ParseIniBool(val)) {
					settings.show3DMarkers = *b;
				}
			} else if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "bShow3DLabels")) {
				if (const auto b = NavmeshGuard::ParseIniBool(val)) {
					settings.show3DLabels = *b;
				}
			} else if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "sToggleKey") ||
			           NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "iToggleKey")) {
				if (const auto parsed = ParseToggleKeyVk(val)) {
					settings.toggleKeyVk = parsed->vk;
					settings.toggleKeyName = parsed->displayName;
				}
			} else if (NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(key, "sLanguage")) {
				if (!val.empty()) {
					settings.languageSetting.assign(val);
				}
			}
		}

		return settings;
	}

	[[nodiscard]] constexpr bool IsFiniteVec3(const Vec3f& a_v) noexcept
	{
		return std::isfinite(a_v.x) && std::isfinite(a_v.y) && std::isfinite(a_v.z) &&
		       std::fabs(a_v.x) <= 1.0e7f && std::fabs(a_v.y) <= 1.0e7f && std::fabs(a_v.z) <= 1.0e7f;
	}

	[[nodiscard]] inline Vec3f ComputeMarkerAnchor(const GeometrySnapshot& a_geom) noexcept
	{
		if (a_geom.hasTriangle) {
			if (a_geom.highlightEdge <= 2u) {
				const auto& a = a_geom.tri[a_geom.highlightEdge];
				const auto& b = a_geom.tri[(a_geom.highlightEdge + 1u) % 3u];
				return { (a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f };
			}
			return {
				(a_geom.tri[0].x + a_geom.tri[1].x + a_geom.tri[2].x) / 3.0f,
				(a_geom.tri[0].y + a_geom.tri[1].y + a_geom.tri[2].y) / 3.0f,
				(a_geom.tri[0].z + a_geom.tri[1].z + a_geom.tri[2].z) / 3.0f
			};
		}
		if (a_geom.hasBounds) {
			return {
				(a_geom.boundsMin.x + a_geom.boundsMax.x) * 0.5f,
				(a_geom.boundsMin.y + a_geom.boundsMax.y) * 0.5f,
				(a_geom.boundsMin.z + a_geom.boundsMax.z) * 0.5f
			};
		}
		return {};
	}

	struct TeleportPose
	{
		bool  valid{ false };
		Vec3f position{};
		float yawRad{ 0.0f };
		float pitchRad{ 0.25f };
	};

	/**
	 * Computes a safe player standing position and view angles facing the defect marker.
	 * For broken portals, stands strictly inside the healthy source triangle looking at the broken edge.
	 */
	[[nodiscard]] inline TeleportPose ComputeSafeTeleportPose(
		const GeometrySnapshot& a_geom,
		bool                    a_hasExteriorCoords,
		std::int32_t            a_cellX,
		std::int32_t            a_cellY) noexcept
	{
		TeleportPose out{};

		if (a_geom.hasTriangle) {
			if (a_geom.highlightEdge <= 2u) {
				const std::uint8_t e0 = a_geom.highlightEdge;
				const std::uint8_t e1 = static_cast<std::uint8_t>((e0 + 1u) % 3u);
				const std::uint8_t opp = static_cast<std::uint8_t>((e0 + 2u) % 3u);

				const Vec3f edgeMid{
					(a_geom.tri[e0].x + a_geom.tri[e1].x) * 0.5f,
					(a_geom.tri[e0].y + a_geom.tri[e1].y) * 0.5f,
					(a_geom.tri[e0].z + a_geom.tri[e1].z) * 0.5f
				};
				const Vec3f& vOpp = a_geom.tri[opp];

				const float inX = vOpp.x - edgeMid.x;
				const float inY = vOpp.y - edgeMid.y;
				const float inZ = vOpp.z - edgeMid.z;
				const float inLen2D = std::hypot(inX, inY);

				// Stand inside the healthy triangle (~55% toward opposite vertex, or at least 72 units back
				// along the inward vector for tiny sliver triangles so the broken edge is framed in front).
				if (inLen2D > 1e-3f) {
					const float targetDist = std::clamp(inLen2D * 0.55f, 72.0f, 160.0f);
					const float t = targetDist / inLen2D;
					const float zFrac = std::clamp(t, 0.0f, 1.0f);
					out.position = {
						edgeMid.x + inX * t,
						edgeMid.y + inY * t,
						edgeMid.z + inZ * zFrac + 24.0f
					};
					out.yawRad = std::atan2(edgeMid.x - out.position.x, edgeMid.y - out.position.y);
				} else {
					out.position = { edgeMid.x, edgeMid.y - 80.0f, edgeMid.z + 24.0f };
					out.yawRad = 0.0f;
				}
				out.pitchRad = 0.32f;
				out.valid = IsFiniteVec3(out.position);
				return out;
			}

			// Stand safely inside the navmesh footprint: if finite bounds exist, step inward toward the
			// AABB center (up to 88 units) and face back at the broken triangle so we never clip into walls.
			const Vec3f centroid = ComputeMarkerAnchor(a_geom);
			if (a_geom.hasBounds) {
				const float bcX = (a_geom.boundsMin.x + a_geom.boundsMax.x) * 0.5f;
				const float bcY = (a_geom.boundsMin.y + a_geom.boundsMax.y) * 0.5f;
				const float dx = bcX - centroid.x;
				const float dy = bcY - centroid.y;
				const float len2D = std::hypot(dx, dy);
				if (len2D > 16.0f) {
					const float step = (std::min)(len2D, 88.0f);
					const float invLen = 1.0f / len2D;
					out.position = {
						centroid.x + dx * invLen * step,
						centroid.y + dy * invLen * step,
						centroid.z + 28.0f
					};
					out.yawRad = std::atan2(centroid.x - out.position.x, centroid.y - out.position.y);
					out.pitchRad = 0.34f;
					out.valid = IsFiniteVec3(out.position);
					return out;
				}
			}
			// Fallback when triangle is at the center of the navmesh or bounds are absent: stand directly
			// over the triangle looking slightly downward so the glowing highlight is immediately visible.
			out.position = { centroid.x, centroid.y, centroid.z + 24.0f };
			out.yawRad = 0.0f;
			out.pitchRad = 0.52f;
			out.valid = IsFiniteVec3(out.position);
			return out;
		}

		if (a_geom.hasBounds) {
			out.position = {
				(a_geom.boundsMin.x + a_geom.boundsMax.x) * 0.5f,
				(a_geom.boundsMin.y + a_geom.boundsMax.y) * 0.5f,
				a_geom.boundsMax.z + 48.0f
			};
			out.pitchRad = 0.40f;
			out.valid = IsFiniteVec3(out.position);
			return out;
		}

		if (a_hasExteriorCoords) {
			out.position = {
				static_cast<float>(a_cellX) * kCellWorldSize + (kCellWorldSize * 0.5f),
				static_cast<float>(a_cellY) * kCellWorldSize + (kCellWorldSize * 0.5f),
				128.0f
			};
			out.pitchRad = 0.30f;
			out.valid = true;
		}

		return out;
	}

	struct ClipVec4
	{
		float x{ 0.0f };
		float y{ 0.0f };
		float z{ 0.0f };
		float w{ 0.0f };
	};

	[[nodiscard]] constexpr ClipVec4 TransformToClip(const float a_m[4][4], const Vec3f& a_pt) noexcept
	{
		return {
			a_m[0][0] * a_pt.x + a_m[0][1] * a_pt.y + a_m[0][2] * a_pt.z + a_m[0][3],
			a_m[1][0] * a_pt.x + a_m[1][1] * a_pt.y + a_m[1][2] * a_pt.z + a_m[1][3],
			a_m[2][0] * a_pt.x + a_m[2][1] * a_pt.y + a_m[2][2] * a_pt.z + a_m[2][3],
			a_m[3][0] * a_pt.x + a_m[3][1] * a_pt.y + a_m[3][2] * a_pt.z + a_m[3][3]
		};
	}

	[[nodiscard]] inline Vec2f ClipToScreen(
		const ClipVec4& a_clip,
		float           a_portLeft,
		float           a_portRight,
		float           a_portBottom,
		float           a_portTop,
		float           a_screenW,
		float           a_screenH) noexcept
	{
		const float invW = 1.0f / a_clip.w;
		const float ndcX = a_clip.x * invW;
		const float ndcY = a_clip.y * invW;
		const float normX = ndcX * ((a_portRight - a_portLeft) * 0.5f) + ((a_portLeft + a_portRight) * 0.5f);
		const float normY = ndcY * ((a_portTop - a_portBottom) * 0.5f) + ((a_portBottom + a_portTop) * 0.5f);
		return { normX * a_screenW, (1.0f - normY) * a_screenH };
	}

	[[nodiscard]] inline bool ProjectWorldPointToScreen(
		const float  a_worldToCam[4][4],
		float        a_portLeft,
		float        a_portRight,
		float        a_portBottom,
		float        a_portTop,
		float        a_screenW,
		float        a_screenH,
		const Vec3f& a_pt,
		Vec2f&       a_outScreen) noexcept
	{
		const ClipVec4 c = TransformToClip(a_worldToCam, a_pt);
		if (c.w < kNearClipW) {
			return false;
		}
		a_outScreen = ClipToScreen(c, a_portLeft, a_portRight, a_portBottom, a_portTop, a_screenW, a_screenH);
		return std::isfinite(a_outScreen.x) && std::isfinite(a_outScreen.y);
	}

	/**
	 * Projects a 3D line segment to 2D screen space with homogeneous near-plane clipping (w >= kNearClipW),
	 * preventing inverted lines when one endpoint passes behind the camera.
	 */
	[[nodiscard]] inline bool ProjectClippedSegment3D(
		const float  a_worldToCam[4][4],
		float        a_portLeft,
		float        a_portRight,
		float        a_portBottom,
		float        a_portTop,
		float        a_screenW,
		float        a_screenH,
		const Vec3f& a_p0,
		const Vec3f& a_p1,
		Vec2f&       a_outS0,
		Vec2f&       a_outS1) noexcept
	{
		ClipVec4 c0 = TransformToClip(a_worldToCam, a_p0);
		ClipVec4 c1 = TransformToClip(a_worldToCam, a_p1);

		const bool in0 = (c0.w >= kNearClipW);
		const bool in1 = (c1.w >= kNearClipW);
		if (!in0 && !in1) {
			return false;
		}
		if (in0 != in1) {
			const float denom = c1.w - c0.w;
			if (std::fabs(denom) < 1e-6f) {
				return false;
			}
			const float t = (kNearClipW - c0.w) / denom;
			const ClipVec4 clipped{
				c0.x + (c1.x - c0.x) * t,
				c0.y + (c1.y - c0.y) * t,
				c0.z + (c1.z - c0.z) * t,
				kNearClipW
			};
			if (!in0) {
				c0 = clipped;
			} else {
				c1 = clipped;
			}
		}

		Vec2f s0 = ClipToScreen(c0, a_portLeft, a_portRight, a_portBottom, a_portTop, a_screenW, a_screenH);
		Vec2f s1 = ClipToScreen(c1, a_portLeft, a_portRight, a_portBottom, a_portTop, a_screenW, a_screenH);
		if (!std::isfinite(s0.x) || !std::isfinite(s0.y) || !std::isfinite(s1.x) || !std::isfinite(s1.y)) {
			return false;
		}

		// Liang-Barsky 2D guard-band clip prevents extreme near-plane coordinates from overflowing
		// ImGui's miter/AA float32 math and skips completely off-screen segments cleanly.
		const float minX = -a_screenW;
		const float maxX = a_screenW * 2.0f;
		const float minY = -a_screenH;
		const float maxY = a_screenH * 2.0f;
		const float dx = s1.x - s0.x;
		const float dy = s1.y - s0.y;

		float t0 = 0.0f;
		float t1 = 1.0f;
		auto clipTest = [&](float a_p, float a_q) noexcept -> bool {
			if (std::fabs(a_p) < 1e-6f) {
				return a_q >= 0.0f;
			}
			const float r = a_q / a_p;
			if (a_p < 0.0f) {
				if (r > t1) {
					return false;
				}
				if (r > t0) {
					t0 = r;
				}
			} else {
				if (r < t0) {
					return false;
				}
				if (r < t1) {
					t1 = r;
				}
			}
			return true;
		};

		if (!clipTest(-dx, s0.x - minX) || !clipTest(dx, maxX - s0.x) ||
		    !clipTest(-dy, s0.y - minY) || !clipTest(dy, maxY - s0.y)) {
			return false;
		}

		a_outS0 = { s0.x + dx * t0, s0.y + dy * t0 };
		a_outS1 = { s0.x + dx * t1, s0.y + dy * t1 };
		return true;
	}

	[[nodiscard]] constexpr std::array<std::pair<Vec3f, Vec3f>, 12> BuildAabbEdges(
		const Vec3f& a_min,
		const Vec3f& a_max) noexcept
	{
		const Vec3f c000{ a_min.x, a_min.y, a_min.z };
		const Vec3f c100{ a_max.x, a_min.y, a_min.z };
		const Vec3f c110{ a_max.x, a_max.y, a_min.z };
		const Vec3f c010{ a_min.x, a_max.y, a_min.z };
		const Vec3f c001{ a_min.x, a_min.y, a_max.z };
		const Vec3f c101{ a_max.x, a_min.y, a_max.z };
		const Vec3f c111{ a_max.x, a_max.y, a_max.z };
		const Vec3f c011{ a_min.x, a_max.y, a_max.z };
		return { {
			{ c000, c100 }, { c100, c110 }, { c110, c010 }, { c010, c000 },
			{ c001, c101 }, { c101, c111 }, { c111, c011 }, { c011, c001 },
			{ c000, c001 }, { c100, c101 }, { c110, c111 }, { c010, c011 }
		} };
	}

	[[nodiscard]] constexpr bool ContainsIgnoreCaseAscii(std::string_view a_haystack, std::string_view a_needle) noexcept
	{
		if (a_needle.empty()) {
			return true;
		}
		if (a_needle.size() > a_haystack.size()) {
			return false;
		}
		const std::size_t limit = a_haystack.size() - a_needle.size();
		for (std::size_t i = 0; i <= limit; ++i) {
			bool ok = true;
			for (std::size_t j = 0; j < a_needle.size(); ++j) {
				if (NavmeshGuard::ini_detail::ToLowerAscii(a_haystack[i + j]) !=
				    NavmeshGuard::ini_detail::ToLowerAscii(a_needle[j])) {
					ok = false;
					break;
				}
			}
			if (ok) {
				return true;
			}
		}
		return false;
	}

	/**
	 * Determines whether a deferred post-CenterOnCell teleport has actually arrived in the target cell/region,
	 * avoiding premature snaps when source and destination share the same exterior worldspace (e.g. Tamriel).
	 */
	[[nodiscard]] inline bool HasArrivedAtPendingTeleport(
		bool          a_targetIsExterior,
		std::uint32_t a_targetCellId,
		std::uint32_t a_targetWorldId,
		const Vec3f&  a_targetPos,
		bool          a_currentIsExterior,
		std::uint32_t a_currentCellId,
		std::uint32_t a_currentWorldId,
		const Vec3f&  a_currentPos,
		bool          a_loadingMenuSeen,
		std::int64_t  a_elapsedMs) noexcept
	{
		if (a_targetCellId != 0 && a_currentCellId == a_targetCellId) {
			return true;
		}
		if (!a_targetIsExterior || !a_currentIsExterior) {
			return false;
		}
		if (a_targetWorldId == 0 || a_currentWorldId != a_targetWorldId) {
			return false;
		}
		// Require either a LoadingMenu cycle or a brief settle delay AND proximity within ~1.5 exterior cells
		// so distant teleports within Tamriel never snap before CenterOnCell moves the player.
		if (!a_loadingMenuSeen && a_elapsedMs < 250) {
			return false;
		}
		const float dist2D = std::hypot(a_targetPos.x - a_currentPos.x, a_targetPos.y - a_currentPos.y);
		return dist2D <= 6144.0f;
	}

	/**
	 * Computes crisp ImGui font pixel size scaled to the backbuffer height (19px at 1080p, ~25px at 1440p, ~32px at 4K).
	 */
	[[nodiscard]] inline float ComputeFontSizeForHeight(std::uint32_t a_backbufferHeight) noexcept
	{
		if (a_backbufferHeight == 0) {
			return 19.0f;
		}
		return std::clamp(std::round(static_cast<float>(a_backbufferHeight) / 57.0f), 16.0f, 34.0f);
	}

	/**
	 * Computes a screen-space top-left box origin for a floating 3D label centered above a_anchorScreen,
	 * clamping only slightly inward so labels near screen borders remain fully readable.
	 * Returns std::nullopt if the anchor is completely outside the visible viewport margin.
	 */
	[[nodiscard]] inline std::optional<Vec2f> ComputeClampedLabelBoxOrigin(
		const Vec2f& a_anchorScreen,
		float        a_boxW,
		float        a_boxH,
		float        a_screenW,
		float        a_screenH) noexcept
	{
		if (a_screenW <= 16.0f || a_screenH <= 16.0f) {
			return std::nullopt;
		}
		if (a_anchorScreen.x < -a_boxW * 0.5f || a_anchorScreen.x > a_screenW + a_boxW * 0.5f ||
		    a_anchorScreen.y < 0.0f || a_anchorScreen.y > a_screenH + a_boxH) {
			return std::nullopt;
		}
		constexpr float kPad = 8.0f;
		const float     maxX = (std::max)(kPad, a_screenW - a_boxW - kPad);
		const float     maxY = (std::max)(kPad, a_screenH - a_boxH - kPad);
		const float     x = std::clamp(a_anchorScreen.x - a_boxW * 0.5f, kPad, maxX);
		const float     y = std::clamp(a_anchorScreen.y - a_boxH, kPad, maxY);
		return Vec2f{ x, y };
	}

	/**
	 * Returns true if the Win32 virtual key is a printable character (A-Z, 0-9, Num0-9, Tilde)
	 * that should NOT toggle-close the overlay while the user is actively typing in the search field.
	 */
	[[nodiscard]] constexpr bool IsPrintableToggleVk(std::uint32_t a_vk) noexcept
	{
		return (a_vk >= 0x30u && a_vk <= 0x39u) ||  // '0'..'9'
		       (a_vk >= 0x41u && a_vk <= 0x5Au) ||  // 'A'..'Z'
		       (a_vk >= 0x60u && a_vk <= 0x6Fu) ||  // Numpad digits & operators
		       (a_vk == 0xC0u);                     // Tilde / Grave
	}

	struct ClippedScreenPoly
	{
		std::array<Vec2f, 4> pts{};
		std::size_t          count{ 0 };
	};

	/**
	 * Clips a 3D world triangle against the camera near plane (w >= kNearClipW) using
	 * Sutherland-Hodgman homogeneous clipping and projects the resulting 0, 3, or 4 vertices
	 * to screen space so translucent triangle fills never pop out when standing on/near them.
	 */
	[[nodiscard]] inline ClippedScreenPoly ProjectClippedTriangle3D(
		const float  a_worldToCam[4][4],
		float        a_portLeft,
		float        a_portRight,
		float        a_portBottom,
		float        a_portTop,
		float        a_screenW,
		float        a_screenH,
		const Vec3f& a_v0,
		const Vec3f& a_v1,
		const Vec3f& a_v2) noexcept
	{
		ClippedScreenPoly out{};
		const std::array<ClipVec4, 3> in{
			TransformToClip(a_worldToCam, a_v0),
			TransformToClip(a_worldToCam, a_v1),
			TransformToClip(a_worldToCam, a_v2)
		};

		std::array<ClipVec4, 4> clipped{};
		std::size_t             clipCount = 0;

		auto intersectNear = [](const ClipVec4& a_a, const ClipVec4& a_b) noexcept -> ClipVec4 {
			const float denom = a_b.w - a_a.w;
			const float t = (std::fabs(denom) < 1e-6f) ? 0.0f : std::clamp((kNearClipW - a_a.w) / denom, 0.0f, 1.0f);
			return {
				a_a.x + (a_b.x - a_a.x) * t,
				a_a.y + (a_b.y - a_a.y) * t,
				a_a.z + (a_b.z - a_a.z) * t,
				kNearClipW
			};
		};

		for (std::size_t i = 0; i < 3; ++i) {
			const ClipVec4& curr = in[i];
			const ClipVec4& next = in[(i + 1) % 3];
			const bool      currIn = (curr.w >= kNearClipW);
			const bool      nextIn = (next.w >= kNearClipW);

			if (currIn) {
				if (clipCount < clipped.size()) {
					clipped[clipCount++] = curr;
				}
				if (!nextIn && clipCount < clipped.size()) {
					clipped[clipCount++] = intersectNear(curr, next);
				}
			} else if (nextIn && clipCount < clipped.size()) {
				clipped[clipCount++] = intersectNear(curr, next);
			}
		}

		if (clipCount < 3) {
			return out;
		}

		const float guardMinX = -a_screenW * 2.0f;
		const float guardMaxX = a_screenW * 3.0f;
		const float guardMinY = -a_screenH * 2.0f;
		const float guardMaxY = a_screenH * 3.0f;
		bool        anyInside = false;

		for (std::size_t i = 0; i < clipCount; ++i) {
			const Vec2f sp = ClipToScreen(clipped[i], a_portLeft, a_portRight, a_portBottom, a_portTop, a_screenW, a_screenH);
			if (!std::isfinite(sp.x) || !std::isfinite(sp.y)) {
				out.count = 0;
				return out;
			}
			if (sp.x >= -a_screenW && sp.x <= a_screenW * 2.0f &&
			    sp.y >= -a_screenH && sp.y <= a_screenH * 2.0f) {
				anyInside = true;
			}
			out.pts[i] = {
				std::clamp(sp.x, guardMinX, guardMaxX),
				std::clamp(sp.y, guardMinY, guardMaxY)
			};
		}
		if (!anyInside) {
			return out;
		}

		// ImGui::AddConvexPolyFilled requires clockwise winding in Y-down screen space for crisp AA fringes.
		float signedArea2 = 0.0f;
		for (std::size_t i = 0; i < clipCount; ++i) {
			const Vec2f& a = out.pts[i];
			const Vec2f& b = out.pts[(i + 1) % clipCount];
			signedArea2 += (a.x * b.y) - (b.x * a.y);
		}
		if (signedArea2 < 0.0f) {
			std::reverse(out.pts.begin(), out.pts.begin() + static_cast<std::ptrdiff_t>(clipCount));
		}

		out.count = clipCount;
		return out;
	}

	/**
	 * Checks whether a target exterior world position lies safely inside Skyrim's default
	 * uGridsToLoad=5 loaded cell square around the player (worst-case 1.5 cells = 6144 units per axis).
	 */
	[[nodiscard]] inline bool IsWithinLoadedExteriorGrid(const Vec3f& a_playerPos, const Vec3f& a_targetPos) noexcept
	{
		constexpr float kSafeLoadedHalfExtent = 6144.0f;
		return std::fabs(a_targetPos.x - a_playerPos.x) <= kSafeLoadedHalfExtent &&
		       std::fabs(a_targetPos.y - a_playerPos.y) <= kSafeLoadedHalfExtent;
	}

	/**
	 * Scales Win32 client-area mouse coordinates to swapchain backbuffer coordinates when DPI scaling
	 * or borderless upscaling causes client dimensions to differ from the backbuffer dimensions.
	 */
	[[nodiscard]] inline Vec2f ScaleClientPointToBackbuffer(
		const Vec2f&  a_clientPt,
		float         a_clientW,
		float         a_clientH,
		std::uint32_t a_backbufferW,
		std::uint32_t a_backbufferH) noexcept
	{
		if (a_clientW <= 1.0f || a_clientH <= 1.0f || a_backbufferW == 0 || a_backbufferH == 0) {
			return a_clientPt;
		}
		return {
			a_clientPt.x * (static_cast<float>(a_backbufferW) / a_clientW),
			a_clientPt.y * (static_cast<float>(a_backbufferH) / a_clientH)
		};
	}

	/**
	 * Returns true if a Win32 key message is a fresh (non-repeat) key press without Alt held,
	 * accepting both WM_KEYDOWN and non-Alt WM_SYSKEYDOWN (so F10 works cleanly while Alt+F4/Alt+Tab pass through).
	 */
	[[nodiscard]] constexpr bool IsFreshNonAltKeyDown(
		std::uint32_t a_msg,
		std::int64_t  a_lparam,
		std::uint32_t a_wmKeyDown,
		std::uint32_t a_wmSysKeyDown) noexcept
	{
		const bool isRepeat = (a_lparam & (std::int64_t{ 1 } << 30)) != 0;
		if (isRepeat) {
			return false;
		}
		if (a_msg == a_wmKeyDown) {
			return true;
		}
		if (a_msg == a_wmSysKeyDown) {
			const bool altHeld = (a_lparam & (std::int64_t{ 1 } << 29)) != 0;
			return !altHeld;
		}
		return false;
	}

	/**
	 * Validates that a camera projection matrix and viewport port contain finite values and
	 * a non-degenerate projection before rendering 3D markers.
	 */
	[[nodiscard]] inline bool IsValidCameraMatrixAndPort(
		const float a_worldToCam[4][4],
		float       a_portLeft,
		float       a_portRight,
		float       a_portBottom,
		float       a_portTop) noexcept
	{
		if (!std::isfinite(a_portLeft) || !std::isfinite(a_portRight) ||
		    !std::isfinite(a_portBottom) || !std::isfinite(a_portTop) ||
		    a_portRight <= a_portLeft || a_portTop <= a_portBottom) {
			return false;
		}
		float wRowAbsSum = 0.0f;
		for (int r = 0; r < 4; ++r) {
			for (int c = 0; c < 4; ++c) {
				if (!std::isfinite(a_worldToCam[r][c])) {
					return false;
				}
			}
			wRowAbsSum += std::fabs(a_worldToCam[3][r]);
		}
		return wRowAbsSum > 1e-6f;
	}

	struct ScreenRect
	{
		float minX{ 0.0f };
		float minY{ 0.0f };
		float maxX{ 0.0f };
		float maxY{ 0.0f };
	};

	[[nodiscard]] constexpr bool RectsOverlap(const ScreenRect& a_lhs, const ScreenRect& a_rhs, float a_pad = 4.0f) noexcept
	{
		return (a_lhs.minX < a_rhs.maxX + a_pad) &&
		       (a_lhs.maxX + a_pad > a_rhs.minX) &&
		       (a_lhs.minY < a_rhs.maxY + a_pad) &&
		       (a_lhs.maxY + a_pad > a_rhs.minY);
	}

	/**
	 * Resolves screen-space overlaps among floating 3D labels (e.g. multiple broken portal edges
	 * along the same cell seam) by stacking colliding cards upward (or downward near top border)
	 * while staying inside the viewport.
	 */
	[[nodiscard]] inline ScreenRect ResolveOverlappingLabelBox(
		const Vec2f&       a_desiredOrigin,
		float              a_boxW,
		float              a_boxH,
		float              a_screenW,
		float              a_screenH,
		const ScreenRect*  a_placed,
		std::size_t        a_placedCount) noexcept
	{
		constexpr float kPad = 8.0f;
		constexpr float kGap = 6.0f;
		const float     maxX = (std::max)(kPad, a_screenW - a_boxW - kPad);
		const float     maxY = (std::max)(kPad, a_screenH - a_boxH - kPad);

		ScreenRect cur{
			std::clamp(a_desiredOrigin.x, kPad, maxX),
			std::clamp(a_desiredOrigin.y, kPad, maxY),
			0.0f,
			0.0f
		};
		cur.maxX = cur.minX + a_boxW;
		cur.maxY = cur.minY + a_boxH;

		if (!a_placed || a_placedCount == 0) {
			return cur;
		}

		// Nudge colliding cards cleanly upward, downward, or sideways inside screen bounds.
		for (int iter = 0; iter < 8; ++iter) {
			bool hit = false;
			for (std::size_t i = 0; i < a_placedCount; ++i) {
				if (RectsOverlap(cur, a_placed[i], 3.0f)) {
					const float nextY = a_placed[i].minY - a_boxH - kGap;
					if (nextY >= kPad) {
						cur.minY = nextY;
						cur.maxY = cur.minY + a_boxH;
						hit = true;
						break;
					}
					const float downY = a_placed[i].maxY + kGap;
					if (downY <= maxY) {
						cur.minY = downY;
						cur.maxY = cur.minY + a_boxH;
						hit = true;
						break;
					}
					const float rightX = a_placed[i].maxX + kGap;
					if (rightX <= maxX) {
						cur.minX = rightX;
						cur.maxX = cur.minX + a_boxW;
						hit = true;
						break;
					}
					const float leftX = a_placed[i].minX - a_boxW - kGap;
					if (leftX >= kPad) {
						cur.minX = leftX;
						cur.maxX = cur.minX + a_boxW;
						hit = true;
						break;
					}
				}
			}
			if (!hit) {
				break;
			}
		}
		return cur;
	}

	/**
	 * Returns true if screen point a_pt falls inside a_rect expanded by a_pad pixels.
	 */
	[[nodiscard]] constexpr bool IsPointInsideRect(
		const Vec2f&      a_pt,
		const ScreenRect& a_rect,
		float             a_pad = 0.0f) noexcept
	{
		return a_pt.x >= (a_rect.minX - a_pad) &&
		       a_pt.x <= (a_rect.maxX + a_pad) &&
		       a_pt.y >= (a_rect.minY - a_pad) &&
		       a_pt.y <= (a_rect.maxY + a_pad);
	}

	/**
	 * Determines whether Visual Debugger should draw its own foreground cursor over the ImGui frame.
	 * Skyrim's native Scaleform CursorMenu renders before MenuManager::Render returns (and before Present),
	 * so any interactive ImGui window/popup drawn afterward would hide it unless a foreground cursor is drawn.
	 */
	[[nodiscard]] inline bool ShouldDrawForegroundCursor(
		bool         a_interactiveNow,
		bool         a_overInteractiveUi,
		bool         a_skyrimCursorOpen,
		bool         a_osHardwareCursorVisible,
		const Vec2f& a_mousePos,
		float        a_screenW,
		float        a_screenH) noexcept
	{
		if (!a_interactiveNow || a_osHardwareCursorVisible) {
			return false;
		}
		if (!std::isfinite(a_mousePos.x) || !std::isfinite(a_mousePos.y) ||
		    a_screenW <= 1.0f || a_screenH <= 1.0f) {
			return false;
		}
		if (a_mousePos.x < -1.0f || a_mousePos.x > a_screenW + 1.0f ||
		    a_mousePos.y < -1.0f || a_mousePos.y > a_screenH + 1.0f) {
			return false;
		}
		return a_overInteractiveUi || !a_skyrimCursorOpen;
	}

	/**
	 * Computes crisp scale factor for the foreground pointer based on the active scaled UI font height.
	 */
	[[nodiscard]] constexpr float ComputeForegroundCursorScale(float a_fontSizePx) noexcept
	{
		return std::clamp(a_fontSizePx / 16.0f, 1.15f, 2.5f);
	}
}
