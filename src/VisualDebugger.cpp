#include "VisualDebugger.h"

#include "Localization.h"

#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace NavmeshInfoCrashFix::VisualDebugger
{
	namespace
	{
		using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);

		constexpr std::size_t kMaxStoredFindings = 512;
		constexpr std::size_t kMaxVisible3DLabels = 6;
		constexpr float       kMaxMarkerDist = 8192.0f;
		constexpr float       kMaxLabelDist = 2200.0f;

		// --------------------------------------------------------------------
		// Dependent-type template probes for CommonLibSSE-NG cross-version safety.
		// Using template parameters guarantees untaken `if constexpr` branches are
		// genuinely discarded per C++20/23 [stmt.if]/2 and never fail compilation.
		// --------------------------------------------------------------------
		namespace compat
		{
			template <class CtrlT>
			void ToggleControlsCompat(CtrlT* a_ctrl, std::uint32_t a_desiredMask, bool a_lock, std::atomic<std::uint32_t>& a_savedMask) noexcept
			{
				(void)a_desiredMask;
				(void)a_lock;
				(void)a_savedMask;
				if (!a_ctrl) {
					return;
				}
				using UEFlag = RE::UserEvents::USER_EVENT_FLAG;
				auto invokeToggle = [&](UEFlag a_flags, bool a_enable) noexcept {
					if constexpr (requires(CtrlT* c, UEFlag f, bool e) { c->ToggleControls(f, e); }) {
						a_ctrl->ToggleControls(a_flags, a_enable);
					} else if constexpr (requires(CtrlT* c, UEFlag f, bool e) { c->ToggleControls(f, e, false); }) {
						a_ctrl->ToggleControls(a_flags, a_enable, false);
					} else {
						(void)a_flags;
						(void)a_enable;
					}
				};
				if constexpr (requires(CtrlT* c, UEFlag f, bool e) { c->ToggleControls(f, e); } ||
				              requires(CtrlT* c, UEFlag f, bool e) { c->ToggleControls(f, e, false); }) {
					if (a_lock) {
						std::uint32_t toDisable = a_desiredMask;
						if constexpr (requires(CtrlT* c) { c->GetRuntimeData().enabledControls.underlying(); }) {
							toDisable = a_desiredMask & static_cast<std::uint32_t>(a_ctrl->GetRuntimeData().enabledControls.underlying());
						} else if constexpr (requires(CtrlT* c) { c->enabledControls.underlying(); }) {
							toDisable = a_desiredMask & static_cast<std::uint32_t>(a_ctrl->enabledControls.underlying());
						}
						a_savedMask.store(toDisable, std::memory_order_release);
						if (toDisable != 0) {
							invokeToggle(static_cast<UEFlag>(toDisable), false);
						}
					} else {
						const std::uint32_t toRestore = a_savedMask.exchange(0, std::memory_order_acq_rel);
						if (toRestore != 0) {
							invokeToggle(static_cast<UEFlag>(toRestore), true);
						}
					}
				}
			}

			template <class CtrlT>
			void SetAllowTextInputCompat(CtrlT* a_ctrl, bool a_allow) noexcept
			{
				(void)a_allow;
				if (!a_ctrl) {
					return;
				}
				if constexpr (requires(CtrlT* c, bool b) { c->AllowTextInput(b); }) {
					a_ctrl->AllowTextInput(a_allow);
				}
			}

			template <class CtrlT>
			[[nodiscard]] bool IsMovementEnabledCompat(const CtrlT* a_ctrl) noexcept
			{
				if (!a_ctrl) {
					return true;
				}
				if constexpr (requires(const CtrlT* c) { c->IsMovementControlsEnabled(); }) {
					return a_ctrl->IsMovementControlsEnabled();
				}
				return true;
			}

			template <class PlayerT>
			void ApplyPlayerPoseCompat(PlayerT* a_player, const VisualLogic::TeleportPose& a_pose) noexcept
			{
				if (!a_player || !a_pose.valid) {
					return;
				}
				const RE::NiPoint3 pos{ a_pose.position.x, a_pose.position.y, a_pose.position.z };
				if constexpr (requires(PlayerT* p, const RE::NiPoint3& pt) { p->SetPosition(pt, true); }) {
					a_player->SetPosition(pos, true);
				} else if constexpr (requires(PlayerT* p, const RE::NiPoint3& pt) { p->SetPosition(pt); }) {
					a_player->SetPosition(pos);
				} else if constexpr (requires(PlayerT* p) { p->SetPosition(pos.x, pos.y, pos.z); }) {
					a_player->SetPosition(pos.x, pos.y, pos.z);
				}

				if constexpr (requires(PlayerT* p, float a) {
								  p->SetRotationX(a);
								  p->SetRotationZ(a);
							  }) {
					a_player->SetRotationX(a_pose.pitchRad);
					a_player->SetRotationZ(a_pose.yawRad);
				} else if constexpr (requires(PlayerT* p, const RE::NiPoint3& ang) { p->SetAngle(ang); }) {
					a_player->SetAngle(RE::NiPoint3{ a_pose.pitchRad, 0.0f, a_pose.yawRad });
				} else if constexpr (requires(PlayerT* p) { p->data.angle; }) {
					a_player->data.angle = RE::NiPoint3{ a_pose.pitchRad, 0.0f, a_pose.yawRad };
				}

				if constexpr (requires(PlayerT* p) { p->Update3DPosition(true); }) {
					a_player->Update3DPosition(true);
				}
			}

			template <class PlayerT>
			void ApplyPlayerOrMountPoseCompat(PlayerT* a_player, const VisualLogic::TeleportPose& a_pose) noexcept
			{
				if (!a_player || !a_pose.valid) {
					return;
				}
				if constexpr (requires(PlayerT* p) {
								  p->IsOnMount();
								  { p->GetMount(std::declval<RE::ActorPtr&>()) };
							  }) {
					if (a_player->IsOnMount()) {
						RE::ActorPtr mount;
						if (a_player->GetMount(mount) && mount) {
							ApplyPlayerPoseCompat(mount.get(), a_pose);
						}
					}
				}
				ApplyPlayerPoseCompat(a_player, a_pose);
			}

			template <class PlayerT, class CellT>
			[[nodiscard]] bool CenterOnCellPtrCompat(PlayerT* a_player, CellT* a_cell) noexcept
			{
				if (!a_player || !a_cell) {
					return false;
				}
				if constexpr (requires(PlayerT* p, CellT* c) { p->CenterOnCell(c); }) {
					a_player->CenterOnCell(a_cell);
					return true;
				}
				return false;
			}

			template <class PlayerT>
			[[nodiscard]] bool CenterOnCellNameCompat(PlayerT* a_player, const char* a_editorId) noexcept
			{
				if (!a_player || !a_editorId || a_editorId[0] == '\0') {
					return false;
				}
				if constexpr (requires(PlayerT* p, const char* s) { p->CenterOnCell(s); }) {
					a_player->CenterOnCell(a_editorId);
					return true;
				}
				return false;
			}

			template <class MainT = RE::Main>
			[[nodiscard]] RE::NiCamera* WorldRootCameraCompat() noexcept
			{
				if constexpr (requires { MainT::WorldRootCamera(); }) {
					return MainT::WorldRootCamera();
				}
				return nullptr;
			}

			// RE::NiRect<float> declares left/right/top/bottom as protected in CommonLibSSE-NG v19.0.0.
			template <class RectT>
			struct NiRectProtectedAccess : RectT
			{
				static constexpr auto kLeft = &NiRectProtectedAccess::left;
				static constexpr auto kRight = &NiRectProtectedAccess::right;
				static constexpr auto kBottom = &NiRectProtectedAccess::bottom;
				static constexpr auto kTop = &NiRectProtectedAccess::top;
			};

			template <class RectT>
			void ReadNiRectCompat(
				const RectT& a_rect,
				float&       a_outLeft,
				float&       a_outRight,
				float&       a_outBottom,
				float&       a_outTop) noexcept
			{
				if constexpr (requires(const RectT& r) { r.left; r.right; r.bottom; r.top; }) {
					a_outLeft = a_rect.left;
					a_outRight = a_rect.right;
					a_outBottom = a_rect.bottom;
					a_outTop = a_rect.top;
				} else {
					a_outLeft = a_rect.*NiRectProtectedAccess<RectT>::kLeft;
					a_outRight = a_rect.*NiRectProtectedAccess<RectT>::kRight;
					a_outBottom = a_rect.*NiRectProtectedAccess<RectT>::kBottom;
					a_outTop = a_rect.*NiRectProtectedAccess<RectT>::kTop;
				}
			}

			template <class CamT>
			[[nodiscard]] bool ReadCameraMatrixCompat(
				CamT*  a_cam,
				float  a_outMatrix[4][4],
				float& a_outLeft,
				float& a_outRight,
				float& a_outBottom,
				float& a_outTop) noexcept
			{
				(void)a_outMatrix;
				(void)a_outLeft;
				(void)a_outRight;
				(void)a_outBottom;
				(void)a_outTop;
				if (!a_cam) {
					return false;
				}
				if constexpr (requires(CamT* c) {
								  c->worldToCam;
								  c->port;
							  }) {
					std::memcpy(a_outMatrix, a_cam->worldToCam, sizeof(float) * 16);
					ReadNiRectCompat(a_cam->port, a_outLeft, a_outRight, a_outBottom, a_outTop);
					return true;
				}
				return false;
			}

			template <class MenuCursorT = RE::MenuCursor, class RendererT = RE::BSGraphics::Renderer>
			[[nodiscard]] bool SyncMenuCursorCompat(ImGuiIO& a_io, float a_targetW, float a_targetH) noexcept
			{
				(void)a_io;
				if (a_targetW <= 1.0f || a_targetH <= 1.0f) {
					return false;
				}
				auto applyPos = [&](float a_posX, float a_posY, float a_spanX, float a_spanY) noexcept -> bool {
					if (a_spanX <= 1.0f || a_spanY <= 1.0f) {
						return false;
					}
					const float mx = std::clamp((a_posX / a_spanX) * a_targetW, 0.0f, a_targetW);
					const float my = std::clamp((a_posY / a_spanY) * a_targetH, 0.0f, a_targetH);
					if (std::isfinite(mx) && std::isfinite(my)) {
						a_io.AddMousePosEvent(mx, my);
						return true;
					}
					return false;
				};

				// CommonLibSSE-NG v19.0.0: MenuCursor fields live in GetRuntimeData()!
				if constexpr (requires {
								  MenuCursorT::GetSingleton()->GetRuntimeData().cursorPosX;
								  MenuCursorT::GetSingleton()->GetRuntimeData().cursorPosY;
								  MenuCursorT::GetSingleton()->GetRuntimeData().screenWidthX;
								  MenuCursorT::GetSingleton()->GetRuntimeData().screenWidthY;
							  }) {
					if (auto* mc = MenuCursorT::GetSingleton()) {
						const auto& rd = mc->GetRuntimeData();
						return applyPos(
							static_cast<float>(rd.cursorPosX),
							static_cast<float>(rd.cursorPosY),
							static_cast<float>(rd.screenWidthX),
							static_cast<float>(rd.screenWidthY));
					}
				} else if constexpr (requires {
										 MenuCursorT::GetSingleton()->cursorPosX;
										 MenuCursorT::GetSingleton()->cursorPosY;
										 MenuCursorT::GetSingleton()->screenWidthX;
										 MenuCursorT::GetSingleton()->screenWidthY;
									 }) {
					if (const auto* mc = MenuCursorT::GetSingleton()) {
						return applyPos(
							static_cast<float>(mc->cursorPosX),
							static_cast<float>(mc->cursorPosY),
							static_cast<float>(mc->screenWidthX),
							static_cast<float>(mc->screenWidthY));
					}
				} else if constexpr (requires {
										 MenuCursorT::GetSingleton()->cursorPosX;
										 MenuCursorT::GetSingleton()->cursorPosY;
										 RendererT::GetScreenSize();
									 }) {
					if (const auto* mc = MenuCursorT::GetSingleton()) {
						const auto sz = RendererT::GetScreenSize();
						return applyPos(
							static_cast<float>(mc->cursorPosX),
							static_cast<float>(mc->cursorPosY),
							static_cast<float>(sz.width),
							static_cast<float>(sz.height));
					}
				}
				return false;
			}

			template <class IoT>
			void DisableTrickleEventQueueCompat(IoT& a_io) noexcept
			{
				(void)a_io;
				if constexpr (requires(IoT& io) { io.ConfigInputTrickleEventQueue = false; }) {
					a_io.ConfigInputTrickleEventQueue = false;
				}
			}

			template <class IoT, class PlatformIoT>
			void DisablePlatformImeCompat(IoT& a_io, PlatformIoT& a_platformIo) noexcept
			{
				(void)a_io;
				(void)a_platformIo;
				if constexpr (requires(PlatformIoT& pio) { pio.Platform_SetImeDataFn = nullptr; }) {
					a_platformIo.Platform_SetImeDataFn = nullptr;
				}
				if constexpr (requires(IoT& io) { io.SetPlatformImeDataFn = nullptr; }) {
					a_io.SetPlatformImeDataFn = nullptr;
				}
			}

			template <class IoT>
			void ClearStuckInputsCompat(IoT& a_io) noexcept
			{
				if constexpr (requires(IoT& io) { io.ClearInputKeys(); }) {
					a_io.ClearInputKeys();
				}
				if constexpr (requires(IoT& io) { io.AddMouseButtonEvent(0, false); }) {
					a_io.AddMouseButtonEvent(0, false);
					a_io.AddMouseButtonEvent(1, false);
					a_io.AddMouseButtonEvent(2, false);
				} else {
					(void)a_io;
				}
			}

			template <class CellT>
			[[nodiscard]] bool IsCellAttachedCompat(const CellT* a_cell) noexcept
			{
				if (!a_cell) {
					return false;
				}
				if constexpr (requires(const CellT* c) { c->IsAttached(); }) {
					return a_cell->IsAttached();
				}
				return true;
			}

			template <class RendererT = RE::BSGraphics::Renderer>
			[[nodiscard]] IDXGISwapChain* GetSkyrimSwapChainCompat() noexcept
			{
				if constexpr (requires { RendererT::GetCurrentRenderWindow()->swapChain; }) {
					if (const auto* win = RendererT::GetCurrentRenderWindow(); win && win->swapChain) {
						return reinterpret_cast<IDXGISwapChain*>(win->swapChain);
					}
				}
				if constexpr (requires { RendererT::GetRendererData()->renderWindows[0].swapChain; }) {
					if (const auto* data = RendererT::GetRendererData(); data && data->renderWindows[0].swapChain) {
						return reinterpret_cast<IDXGISwapChain*>(data->renderWindows[0].swapChain);
					}
				}
				if constexpr (requires { RendererT::GetSingleton()->GetRuntimeData().renderWindows[0].swapChain; }) {
					if (const auto* r = RendererT::GetSingleton()) {
						if (const auto sc = r->GetRuntimeData().renderWindows[0].swapChain) {
							return reinterpret_cast<IDXGISwapChain*>(sc);
						}
					}
				}
				return nullptr;
			}
		}


		/**
		 * Native Skyrim pause/cursor menu registered with RE::UI so opening our Visual Debugger
		 * genuinely pauses the game simulation, stops 3D camera rotation, blocks background
		 * gameplay inputs, suppresses ESC/JournalMenu, and activates Skyrim's native MenuCursor.
		 */
		class OverlayPauseMenu final : public RE::IMenu
		{
		public:
			static constexpr std::string_view kMenuName = "NavmeshInfoCrashFixMenu";

			OverlayPauseMenu()
			{
				depthPriority = static_cast<RE::UI_DEPTH_PRIORITY>(10);
				menuFlags.set(
					RE::UI_MENU_FLAGS::kPausesGame,
					RE::UI_MENU_FLAGS::kUsesCursor,
					RE::UI_MENU_FLAGS::kUsesMenuContext,
					RE::UI_MENU_FLAGS::kModal,
					RE::UI_MENU_FLAGS::kDisablePauseMenu,
					RE::UI_MENU_FLAGS::kTopmostRenderedMenu,
					RE::UI_MENU_FLAGS::kDontHideCursorWhenTopmost);
				inputContext = Context::kMenuMode;
			}

			static RE::IMenu* Creator()
			{
				return new OverlayPauseMenu();
			}

			void AdvanceMovie(float, std::uint32_t) override {}
			void PostDisplay() override {}

			RE::UI_MESSAGE_RESULTS ProcessMessage(RE::UIMessage& a_message) override
			{
				if (a_message.type == RE::UI_MESSAGE_TYPE::kShow ||
				    a_message.type == RE::UI_MESSAGE_TYPE::kHide) {
					return RE::UI_MESSAGE_RESULTS::kHandled;
				}
				return RE::IMenu::ProcessMessage(a_message);
			}
		};

		struct PendingTeleport
		{
			bool                                  active{ false };
			bool                                  loadingMenuSeen{ false };
			bool                                  firstSnapDone{ false };
			std::uint32_t                         targetCellId{ 0 };
			std::uint32_t                         targetWorldId{ 0 };
			bool                                  isExterior{ false };
			VisualLogic::TeleportPose             pose{};
			std::chrono::steady_clock::time_point startedAt{};
			std::chrono::steady_clock::time_point firstSnapAt{};
		};

		struct SharedDebuggerState
		{
			std::mutex mutex;

			VisualLogic::VisualDebuggerSettings settings{};
			Localization::Language              language{ Localization::Language::kEnglish };

			std::unordered_map<std::uint32_t, VisualLogic::GeometrySnapshot> geometryByNavmesh;
			std::vector<FindingRecord>                                       findings;
			std::uint64_t                                                    findingsVersion{ 0 };

			bool                       overlayListOpen{ false };
			bool                       filterBrokenNavmesh{ true };
			bool                       filterBrokenPortal{ true };
			std::optional<std::size_t> activeFindingIndex{};
			bool                       popupOpen{ false };
			bool                       popupPending{ false };
			bool                       popupIsStartupSummary{ false };
			std::size_t                popupTargetIndex{ 0 };
			std::size_t                popupSummaryBrokenCount{ 0 };
			std::size_t                popupSummaryPortalCount{ 0 };

			struct ReturnLocation
			{
				bool                      valid{ false };
				std::uint32_t             cellFormId{ 0 };
				std::uint32_t             worldspaceFormId{ 0 };
				bool                      isExterior{ false };
				std::string               cellEditorId;
				VisualLogic::TeleportPose pose{};
			};

			PendingTeleport pendingTeleport{};
			ReturnLocation  returnLocation{};
		};

		// Intentionally leaked on process teardown so DXGI/WndProc threads never touch destroyed mutexes.
		[[nodiscard]] inline SharedDebuggerState& State() noexcept
		{
			static auto* instance = new SharedDebuggerState{};
			return *instance;
		}

		// Dedicated ImGui synchronization mutex (strict lock order: ImGuiMutex() -> State().mutex).
		// Recursive as defense-in-depth; t_inImGuiFrame additionally blocks any re-entrant WndProc
		// dispatch (e.g. from synchronous Win32 SendMessage during Imm*/Clipboard calls inside Present).
		[[nodiscard]] inline std::recursive_mutex& ImGuiMutex() noexcept
		{
			static auto* instance = new std::recursive_mutex{};
			return *instance;
		}

		thread_local bool t_inImGuiFrame = false;
		thread_local bool t_inRenderScreenspaceUi = false;

		struct ScopedImGuiFrameGuard
		{
			bool prev{ false };
			ScopedImGuiFrameGuard() noexcept : prev(t_inImGuiFrame) { t_inImGuiFrame = true; }
			~ScopedImGuiFrameGuard() noexcept { t_inImGuiFrame = prev; }
		};

		struct ScopedUiRenderGuard
		{
			bool prev{ false };
			ScopedUiRenderGuard() noexcept : prev(t_inRenderScreenspaceUi) { t_inRenderScreenspaceUi = true; }
			~ScopedUiRenderGuard() noexcept { t_inRenderScreenspaceUi = prev; }
		};

		// Render/hook globals (no persistent backbuffer RTV is ever held across frames, so
		// ResizeBuffers, ResizeBuffers1, and SetFullscreenState can never fail due to our refcount).
		std::atomic<bool>            g_enabled{ true };
		std::atomic<bool>            g_nativeUiHookActive{ false };
		std::atomic<bool>            g_dataLoadedReady{ false };
		std::atomic<bool>            g_hookInstalled{ false };
		std::atomic<bool>            g_overlayMenuRegistered{ false };
		std::atomic<bool>            g_bsInputRegistered{ false };
		std::atomic<bool>            g_textInputAllowed{ false };
		std::atomic<bool>            g_menuCursorWorking{ false };
		std::atomic<bool>            g_imguiReady{ false };
		std::atomic<bool>            g_initPermanentlyFailed{ false };
		std::atomic<bool>            g_inLoadTransition{ false };
		std::atomic<std::int64_t>    g_loadTransitionStartMs{ 0 };
		std::atomic<std::uint32_t>   g_backbufferWidth{ 0 };
		std::atomic<std::uint32_t>   g_backbufferHeight{ 0 };
		std::atomic<bool>            g_interactiveInputLocked{ false };

		[[nodiscard]] std::int64_t SteadyNowMs() noexcept
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(
					   std::chrono::steady_clock::now().time_since_epoch())
			    .count();
		}

		[[nodiscard]] bool IsInLoadTransitionNow() noexcept
		{
			if (!g_inLoadTransition.load(std::memory_order_acquire)) {
				return false;
			}
			const auto startMs = g_loadTransitionStartMs.load(std::memory_order_acquire);
			if (startMs > 0 && (SteadyNowMs() - startMs) > 3000) {
				if (auto* ui = RE::UI::GetSingleton()) {
					if (!ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) &&
					    !ui->IsMenuOpen(RE::MainMenu::MENU_NAME) &&
					    ui->GetMenu(RE::HUDMenu::MENU_NAME) != nullptr) {
						g_inLoadTransition.store(false, std::memory_order_release);
						return false;
					}
				}
			}
			return true;
		}
		std::atomic<std::uint32_t>   g_savedDisabledControlsMask{ 0 };
		std::atomic<bool>            g_teleportSnapQueued{ false };
		std::atomic<PresentFn>       g_origPresent{ nullptr };
		std::atomic<WNDPROC>         g_origWndProc{ nullptr };
		std::atomic<HWND>            g_gameHwnd{ nullptr };
		std::atomic<IDXGISwapChain*> g_expectedSwapChain{ nullptr };
		std::atomic<IDXGISwapChain*> g_gameSwapChain{ nullptr };

		Microsoft::WRL::ComPtr<ID3D11Device>        g_device;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> g_context;

		[[nodiscard]] bool CanTeleportToFinding(const FindingRecord& a_rec) noexcept
		{
			const auto pose = VisualLogic::ComputeSafeTeleportPose(
				a_rec.geometry,
				a_rec.hasExteriorCoords,
				a_rec.cellX,
				a_rec.cellY);
			return pose.valid || a_rec.cellFormId != 0 || !a_rec.cellEditorId.empty();
		}

		[[nodiscard]] std::string DetectSkyrimLanguageString() noexcept
		{
			try {
				if (const auto* setting = RE::GetINISetting("sLanguage:General")) {
					if (const char* str = setting->GetString(); str && str[0] != '\0') {
						return std::string(str);
					}
				}
				if (auto* ini = RE::INISettingCollection::GetSingleton()) {
					if (const auto* setting = ini->GetSetting("sLanguage:General")) {
						if (const char* str = setting->GetString(); str && str[0] != '\0') {
							return std::string(str);
						}
					}
				}
			} catch (...) {
			}
			return {};
		}

		/**
		 * Pauses or resumes the game via our registered modal OverlayPauseMenu, blocks all
		 * background keyboard/mouse gameplay inputs (via kPausesGame + kUsesMenuContext +
		 * ControlMap::AllowTextInput + ToggleControls), and activates Skyrim's native MenuCursor.
		 */
		void SetInteractiveModeActive(bool a_active) noexcept
		{
			const bool prev = g_interactiveInputLocked.exchange(a_active, std::memory_order_acq_rel);
			if (prev == a_active) {
				return;
			}
			try {
				if (const auto* tasks = SKSE::GetTaskInterface()) {
					tasks->AddTask([a_active]() {
						try {
							if (auto* queue = RE::UIMessageQueue::GetSingleton()) {
								if (g_overlayMenuRegistered.load(std::memory_order_acquire)) {
									queue->AddMessage(
										OverlayPauseMenu::kMenuName,
										a_active ? RE::UI_MESSAGE_TYPE::kShow : RE::UI_MESSAGE_TYPE::kHide,
										nullptr);
								} else {
									queue->AddMessage(
										RE::CursorMenu::MENU_NAME,
										a_active ? RE::UI_MESSAGE_TYPE::kShow : RE::UI_MESSAGE_TYPE::kHide,
										nullptr);
								}
							}
							if (auto* ctrl = RE::ControlMap::GetSingleton()) {
								const bool prevText = g_textInputAllowed.exchange(a_active, std::memory_order_acq_rel);
								if (prevText != a_active) {
									compat::SetAllowTextInputCompat(ctrl, a_active);
								}
								using UEFlag = RE::UserEvents::USER_EVENT_FLAG;
								const std::uint32_t desiredMask =
									static_cast<std::uint32_t>(UEFlag::kMovement) |
									static_cast<std::uint32_t>(UEFlag::kLooking) |
									static_cast<std::uint32_t>(UEFlag::kActivate) |
									static_cast<std::uint32_t>(UEFlag::kMenu) |
									static_cast<std::uint32_t>(UEFlag::kFighting) |
									static_cast<std::uint32_t>(UEFlag::kSneaking) |
									static_cast<std::uint32_t>(UEFlag::kPOVSwitch) |
									static_cast<std::uint32_t>(UEFlag::kWheelZoom);
								compat::ToggleControlsCompat(ctrl, desiredMask, a_active, g_savedDisabledControlsMask);
							}
						} catch (...) {
						}
					});
				}
			} catch (...) {
			}
		}

		[[nodiscard]] bool IsConsoleOrSystemMenuOpen() noexcept
		{
			if (IsInLoadTransitionNow()) {
				return true;
			}
			auto* ui = RE::UI::GetSingleton();
			if (!ui) {
				return true;
			}
			return ui->IsMenuOpen(RE::MainMenu::MENU_NAME) ||
			       ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) ||
			       ui->IsMenuOpen(RE::Console::MENU_NAME) ||
			       ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME);
		}

		[[nodiscard]] bool IsGameplayHudReady(bool a_requireMovementEnabled = false) noexcept
		{
			if (IsInLoadTransitionNow()) {
				return false;
			}
			auto* ui = RE::UI::GetSingleton();
			if (!ui || ui->GameIsPaused()) {
				return false;
			}
			if (IsConsoleOrSystemMenuOpen() ||
			    ui->IsMenuOpen(RE::MapMenu::MENU_NAME) ||
			    ui->IsMenuOpen(RE::BookMenu::MENU_NAME) ||
			    ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME) ||
			    ui->GetMenu(RE::HUDMenu::MENU_NAME) == nullptr) {
				return false;
			}
			if (a_requireMovementEnabled && !g_interactiveInputLocked.load(std::memory_order_acquire)) {
				if (const auto* ctrl = RE::ControlMap::GetSingleton()) {
					if (!compat::IsMovementEnabledCompat(ctrl)) {
						return false;
					}
				}
			}
			return true;
		}

		[[nodiscard]] bool IsPureGameplayRendering() noexcept
		{
			if (IsInLoadTransitionNow()) {
				return false;
			}
			auto* ui = RE::UI::GetSingleton();
			if (!ui) {
				return false;
			}
			return !ui->IsMenuOpen(RE::MainMenu::MENU_NAME) &&
			       !ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) &&
			       !ui->IsMenuOpen(RE::MapMenu::MENU_NAME) &&
			       !ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME) &&
			       ui->GetMenu(RE::HUDMenu::MENU_NAME) != nullptr;
		}

		void TryCompletePendingTeleportOnMainThread() noexcept
		{
			g_teleportSnapQueued.store(false, std::memory_order_release);
			try {
				PendingTeleport tp{};
				std::int64_t    elapsedMs = 0;
				{
					auto&            s = State();
					std::scoped_lock lock{ s.mutex };
					if (!s.pendingTeleport.active) {
						return;
					}
					elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
									std::chrono::steady_clock::now() - s.pendingTeleport.startedAt)
					                .count();
					if (elapsedMs > 20000) {
						s.pendingTeleport.active = false;
						return;
					}
					tp = s.pendingTeleport;
				}

				auto* ui = RE::UI::GetSingleton();
				if (!ui || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::MainMenu::MENU_NAME)) {
					return;
				}
				auto* player = RE::PlayerCharacter::GetSingleton();
				if (!player) {
					return;
				}
				const auto* cell = player->GetParentCell();
				if (!cell || !compat::IsCellAttachedCompat(cell)) {
					return;
				}

				const bool          currExt = cell->IsExteriorCell();
				const std::uint32_t currCellId = cell->GetFormID();
				const std::uint32_t currWorldId =
					(currExt && cell->GetRuntimeData().worldSpace) ?
					    cell->GetRuntimeData().worldSpace->GetFormID() :
					    0;
				const auto               pPos = player->GetPosition();
				const VisualLogic::Vec3f currPos{ pPos.x, pPos.y, pPos.z };

				const bool arrived = VisualLogic::HasArrivedAtPendingTeleport(
					tp.isExterior,
					tp.targetCellId,
					tp.targetWorldId,
					tp.pose.position,
					currExt,
					currCellId,
					currWorldId,
					currPos,
					tp.loadingMenuSeen,
					elapsedMs);
				if (!arrived) {
					return;
				}

				const auto now = std::chrono::steady_clock::now();
				if (!tp.firstSnapDone) {
					compat::ApplyPlayerOrMountPoseCompat(player, tp.pose);
					auto&            s = State();
					std::scoped_lock lock{ s.mutex };
					if (s.pendingTeleport.active) {
						s.pendingTeleport.firstSnapDone = true;
						s.pendingTeleport.firstSnapAt = now;
					}
					return;
				}

				const auto sinceFirstMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - tp.firstSnapAt).count();
				if (sinceFirstMs < 180) {
					return;
				}

				// If Skyrim's CenterOnCell finalizer pushed the player back to COCMarkerHeading, re-snap once cleanly.
				const float drift = std::hypot(tp.pose.position.x - currPos.x, tp.pose.position.y - currPos.y);
				if (drift > 64.0f) {
					compat::ApplyPlayerOrMountPoseCompat(player, tp.pose);
				}
				{
					auto&            s = State();
					std::scoped_lock lock{ s.mutex };
					s.pendingTeleport.active = false;
				}
			} catch (...) {
			}
		}

		void DispatchTeleportForFindingIndex(std::size_t a_index) noexcept
		{
			try {
				FindingRecord          rec{};
				Localization::Language lang = Localization::Language::kEnglish;
				{
					auto&            s = State();
					std::scoped_lock lock{ s.mutex };
					if (a_index >= s.findings.size()) {
						return;
					}
					rec = s.findings[a_index];
					lang = s.language;
					s.activeFindingIndex = a_index;
					s.popupOpen = false;
					s.popupPending = false;
					s.overlayListOpen = false;
				}

				SetInteractiveModeActive(false);

				const auto* tasks = SKSE::GetTaskInterface();
				if (!tasks) {
					return;
				}

				tasks->AddTask([rec = std::move(rec), lang]() {
					try {
						const auto& loc = Localization::GetStrings(lang);
						auto*       player = RE::PlayerCharacter::GetSingleton();
						if (!player || player->IsDead() || player->IsInKillMove()) {
							return;
						}

						const auto pose = VisualLogic::ComputeSafeTeleportPose(
							rec.geometry,
							rec.hasExteriorCoords,
							rec.cellX,
							rec.cellY);

						if (!pose.valid && rec.cellFormId == 0 && rec.cellEditorId.empty()) {
							RE::SendHUDMessage::ShowHUDMessage(loc.hudTeleportUnavailable, nullptr, false);
							return;
						}

						const auto*         currCell = player->GetParentCell();
						const std::uint32_t currCellId = currCell ? currCell->GetFormID() : 0;
						const std::uint32_t currWorldId =
							(currCell && currCell->IsExteriorCell() && currCell->GetRuntimeData().worldSpace) ?
							    currCell->GetRuntimeData().worldSpace->GetFormID() :
							    0;

						// Snapshot original player location once before first inspection teleport so "Return" restores it.
						if (currCell) {
							auto&            s = State();
							std::scoped_lock lock{ s.mutex };
							if (!s.returnLocation.valid) {
								const auto pPos = player->GetPosition();
								s.returnLocation.valid = true;
								s.returnLocation.cellFormId = currCellId;
								s.returnLocation.worldspaceFormId = currWorldId;
								s.returnLocation.isExterior = currCell->IsExteriorCell();
								if (const char* edid = currCell->GetFormEditorID(); edid && edid[0] != '\0') {
									s.returnLocation.cellEditorId.assign(edid);
								} else {
									s.returnLocation.cellEditorId.clear();
								}
								s.returnLocation.pose = VisualLogic::TeleportPose{
									true,
									{ pPos.x, pPos.y, pPos.z },
									player->GetAngleZ(),
									player->GetAngleX()
								};
							}
						}

						bool sameLoadedRegion = false;
						if (pose.valid && currCell) {
							if (!rec.isExterior && rec.cellFormId != 0 && currCellId == rec.cellFormId) {
								sameLoadedRegion = true;
							} else if (rec.isExterior && rec.worldspaceFormId != 0 && currWorldId == rec.worldspaceFormId) {
								const auto pPos = player->GetPosition();
								if (VisualLogic::IsWithinLoadedExteriorGrid({ pPos.x, pPos.y, pPos.z }, pose.position)) {
									sameLoadedRegion = true;
								}
							}
						}

						if (sameLoadedRegion) {
							compat::ApplyPlayerOrMountPoseCompat(player, pose);
							RE::SendHUDMessage::ShowHUDMessage(loc.hudTeleporting, nullptr, false);
							return;
						}

						RE::TESObjectCELL* targetCell =
							rec.cellFormId != 0 ? RE::TESForm::LookupByID<RE::TESObjectCELL>(rec.cellFormId) : nullptr;

						if (pose.valid) {
							auto&            s = State();
							std::scoped_lock lock{ s.mutex };
							s.pendingTeleport = PendingTeleport{
								true,
								false,
								false,
								rec.cellFormId,
								rec.worldspaceFormId,
								rec.isExterior,
								pose,
								std::chrono::steady_clock::now(),
								{}
							};
						}

						bool initiated = false;
						if (targetCell) {
							initiated = compat::CenterOnCellPtrCompat(player, targetCell);
						}
						if (!initiated && !rec.cellEditorId.empty()) {
							initiated = compat::CenterOnCellNameCompat(player, rec.cellEditorId.c_str());
						}
						const bool canDirectPosFallback =
							pose.valid && currCell &&
							((!rec.isExterior && (rec.cellFormId == 0 || rec.cellFormId == currCellId)) ||
							 (rec.isExterior && (rec.worldspaceFormId == 0 || rec.worldspaceFormId == currWorldId)));
						if (!initiated && canDirectPosFallback) {
							{
								auto&            s = State();
								std::scoped_lock lock{ s.mutex };
								s.pendingTeleport.active = false;
							}
							compat::ApplyPlayerOrMountPoseCompat(player, pose);
							initiated = true;
						} else if (!initiated) {
							auto&            s = State();
							std::scoped_lock lock{ s.mutex };
							s.pendingTeleport.active = false;
						}

						RE::SendHUDMessage::ShowHUDMessage(
							initiated ? loc.hudTeleporting : loc.hudTeleportUnavailable,
							nullptr,
							false);
					} catch (...) {
					}
				});
			} catch (...) {
			}
		}

		void DispatchReturnToSavedLocation() noexcept
		{
			try {
				SharedDebuggerState::ReturnLocation ret{};
				Localization::Language              lang = Localization::Language::kEnglish;
				{
					auto&            s = State();
					std::scoped_lock lock{ s.mutex };
					if (!s.returnLocation.valid) {
						return;
					}
					ret = s.returnLocation;
					lang = s.language;
					s.popupOpen = false;
					s.popupPending = false;
					s.overlayListOpen = false;
				}

				SetInteractiveModeActive(false);

				const auto* tasks = SKSE::GetTaskInterface();
				if (!tasks) {
					return;
				}

				tasks->AddTask([ret = std::move(ret), lang]() {
					try {
						const auto& loc = Localization::GetStrings(lang);
						auto*       player = RE::PlayerCharacter::GetSingleton();
						if (!player || player->IsDead() || player->IsInKillMove()) {
							return;
						}

						const auto*         currCell = player->GetParentCell();
						const std::uint32_t currCellId = currCell ? currCell->GetFormID() : 0;
						const std::uint32_t currWorldId =
							(currCell && currCell->IsExteriorCell() && currCell->GetRuntimeData().worldSpace) ?
							    currCell->GetRuntimeData().worldSpace->GetFormID() :
							    0;

						bool sameLoadedRegion = false;
						if (ret.pose.valid && currCell) {
							if (!ret.isExterior && ret.cellFormId != 0 && currCellId == ret.cellFormId) {
								sameLoadedRegion = true;
							} else if (ret.isExterior && ret.worldspaceFormId != 0 && currWorldId == ret.worldspaceFormId) {
								const auto pPos = player->GetPosition();
								if (VisualLogic::IsWithinLoadedExteriorGrid({ pPos.x, pPos.y, pPos.z }, ret.pose.position)) {
									sameLoadedRegion = true;
								}
							}
						}

						if (sameLoadedRegion) {
							{
								auto&            s = State();
								std::scoped_lock lock{ s.mutex };
								s.returnLocation = {};
							}
							compat::ApplyPlayerOrMountPoseCompat(player, ret.pose);
							RE::SendHUDMessage::ShowHUDMessage(loc.hudReturning, nullptr, false);
							return;
						}

						RE::TESObjectCELL* targetCell =
							ret.cellFormId != 0 ? RE::TESForm::LookupByID<RE::TESObjectCELL>(ret.cellFormId) : nullptr;

						if (ret.pose.valid) {
							auto&            s = State();
							std::scoped_lock lock{ s.mutex };
							s.pendingTeleport = PendingTeleport{
								true,
								false,
								false,
								ret.cellFormId,
								ret.worldspaceFormId,
								ret.isExterior,
								ret.pose,
								std::chrono::steady_clock::now(),
								{}
							};
						}

						bool initiated = false;
						if (targetCell) {
							initiated = compat::CenterOnCellPtrCompat(player, targetCell);
						}
						if (!initiated && !ret.cellEditorId.empty()) {
							initiated = compat::CenterOnCellNameCompat(player, ret.cellEditorId.c_str());
						}
						{
							auto&            s = State();
							std::scoped_lock lock{ s.mutex };
							if (initiated) {
								s.returnLocation = {};
							} else {
								s.pendingTeleport.active = false;
							}
						}

						RE::SendHUDMessage::ShowHUDMessage(
							initiated ? loc.hudReturning : loc.hudTeleportUnavailable,
							nullptr,
							false);
					} catch (...) {
					}
				});
			} catch (...) {
			}
		}

		// ---- D3D11 + ImGui setup ----

		struct FrameRenderTarget
		{
			Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
			std::uint32_t                                  width{ 0 };
			std::uint32_t                                  height{ 0 };
		};

		[[nodiscard]] FrameRenderTarget CreateFrameRenderTarget(IDXGISwapChain* a_swapChain) noexcept
		{
			FrameRenderTarget out{};
			if (!a_swapChain || !g_device) {
				return out;
			}
			Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
			if (FAILED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) || !backBuffer) {
				return out;
			}

			D3D11_TEXTURE2D_DESC bbDesc{};
			backBuffer->GetDesc(&bbDesc);

			if (SUCCEEDED(g_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &out.rtv)) && out.rtv) {
				out.width = bbDesc.Width;
				out.height = bbDesc.Height;
				return out;
			}

			// Fallback for typeless swapchain backbuffers used by some upscaler / proxy wrappers.
			D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
			rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			switch (bbDesc.Format) {
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				break;
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				rtvDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
				break;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				rtvDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
				break;
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				rtvDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				break;
			default:
				return out;
			}
			if (SUCCEEDED(g_device->CreateRenderTargetView(backBuffer.Get(), &rtvDesc, &out.rtv)) && out.rtv) {
				out.width = bbDesc.Width;
				out.height = bbDesc.Height;
			}
			return out;
		}

		// RAII backup/restore for all 8 MRT render targets + depth-stencil view (exception-safe, zero COM leaks).
		struct ScopedRenderTargetsGuard
		{
			ID3D11DeviceContext*                                                          ctx{ nullptr };
			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT>   prevRtvs{};
			Microsoft::WRL::ComPtr<ID3D11DepthStencilView>                                prevDsv;

			explicit ScopedRenderTargetsGuard(ID3D11DeviceContext* a_ctx) noexcept : ctx(a_ctx)
			{
				if (ctx) {
					ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs.data(), &prevDsv);
				}
			}

			~ScopedRenderTargetsGuard()
			{
				if (ctx) {
					ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs.data(), prevDsv.Get());
				}
				for (auto* rtv : prevRtvs) {
					if (rtv) {
						rtv->Release();
					}
				}
			}
		};

		void LoadLocalizedFont(ImGuiIO& a_io, Localization::Language a_lang, float a_fontSizePx) noexcept
		{
			try {
				wchar_t    winDir[MAX_PATH]{};
				const UINT len = GetWindowsDirectoryW(winDir, MAX_PATH);
				if (len == 0 || len >= MAX_PATH) {
					return;
				}
				const std::filesystem::path fontsDir = std::filesystem::path(winDir) / L"Fonts";

				auto tryLoadFont = [&](const wchar_t* a_fileName, float a_sizePx, const ImWchar* a_ranges) -> bool {
					const auto      path = fontsDir / a_fileName;
					std::error_code ec;
					if (!std::filesystem::exists(path, ec)) {
						return false;
					}
					const auto        u8 = path.u8string();
					const std::string utf8Path(reinterpret_cast<const char*>(u8.data()), u8.size());
					ImFontConfig fontCfg{};
					fontCfg.PixelSnapH = true;
					ImFont*      font = a_io.Fonts->AddFontFromFileTTF(utf8Path.c_str(), a_sizePx, &fontCfg, a_ranges);
					return font != nullptr;
				};

				// Covers English, German, French, Spanish, Italian, Polish, and Russian together.
				static constexpr ImWchar kLatinAndCyrillicRanges[] = {
					0x0020, 0x00FF,  // Basic Latin + Latin-1 Supplement
					0x0100, 0x017F,  // Latin Extended-A (Polish, etc.)
					0x0400, 0x052F,  // Cyrillic + Cyrillic Supplement (Russian)
					0x2010, 0x2026,  // Dashes & Ellipsis
					0
				};

				bool loaded = false;
				switch (a_lang) {
				case Localization::Language::kJapanese:
					loaded = tryLoadFont(L"YuGothM.ttc", a_fontSizePx, a_io.Fonts->GetGlyphRangesJapanese()) ||
					         tryLoadFont(L"meiryo.ttc", a_fontSizePx, a_io.Fonts->GetGlyphRangesJapanese()) ||
					         tryLoadFont(L"msgothic.ttc", a_fontSizePx, a_io.Fonts->GetGlyphRangesJapanese());
					break;
				case Localization::Language::kChineseSimplified:
					loaded = tryLoadFont(L"msyh.ttc", a_fontSizePx, a_io.Fonts->GetGlyphRangesChineseFull()) ||
					         tryLoadFont(L"simsun.ttc", a_fontSizePx, a_io.Fonts->GetGlyphRangesChineseFull());
					break;
				case Localization::Language::kChineseTraditional:
					loaded = tryLoadFont(L"msjh.ttc", a_fontSizePx, a_io.Fonts->GetGlyphRangesChineseFull()) ||
					         tryLoadFont(L"msyh.ttc", a_fontSizePx, a_io.Fonts->GetGlyphRangesChineseFull());
					break;
				default:
					loaded = tryLoadFont(L"segoeui.ttf", a_fontSizePx, kLatinAndCyrillicRanges) ||
					         tryLoadFont(L"arial.ttf", a_fontSizePx, kLatinAndCyrillicRanges);
					break;
				}

				if (!loaded) {
					ImFontConfig fallbackCfg{};
					fallbackCfg.PixelSnapH = true;
					a_io.Fonts->AddFontDefault(&fallbackCfg);
				}
			} catch (...) {
			}
		}

		void ApplySkyrimTheme() noexcept
		{
			ImGuiStyle& st = ImGui::GetStyle();
			st.WindowRounding = 6.0f;
			st.FrameRounding = 4.0f;
			st.PopupRounding = 6.0f;
			st.ScrollbarRounding = 4.0f;
			st.WindowBorderSize = 1.2f;
			st.FrameBorderSize = 1.0f;
			st.WindowPadding = ImVec2(16.0f, 14.0f);
			st.FramePadding = ImVec2(12.0f, 6.0f);
			st.ItemSpacing = ImVec2(10.0f, 8.0f);

			ImVec4* c = st.Colors;
			c[ImGuiCol_Text] = ImVec4(0.95f, 0.94f, 0.91f, 1.00f);
			c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.60f, 0.58f, 1.00f);
			c[ImGuiCol_WindowBg] = ImVec4(0.08f, 0.085f, 0.10f, 0.96f);
			c[ImGuiCol_Border] = ImVec4(0.45f, 0.44f, 0.42f, 0.65f);
			c[ImGuiCol_TitleBg] = ImVec4(0.10f, 0.11f, 0.13f, 0.94f);
			c[ImGuiCol_TitleBgActive] = ImVec4(0.14f, 0.15f, 0.18f, 0.96f);
			c[ImGuiCol_Button] = ImVec4(0.17f, 0.18f, 0.21f, 0.92f);
			c[ImGuiCol_ButtonHovered] = ImVec4(0.28f, 0.30f, 0.35f, 0.96f);
			c[ImGuiCol_ButtonActive] = ImVec4(0.36f, 0.38f, 0.44f, 1.00f);
			c[ImGuiCol_Header] = ImVec4(0.20f, 0.22f, 0.26f, 0.85f);
			c[ImGuiCol_HeaderHovered] = ImVec4(0.30f, 0.32f, 0.38f, 0.90f);
			c[ImGuiCol_HeaderActive] = ImVec4(0.36f, 0.38f, 0.45f, 0.95f);
			c[ImGuiCol_CheckMark] = ImVec4(0.98f, 0.78f, 0.25f, 1.00f);
			c[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.15f, 0.18f, 0.88f);
			c[ImGuiCol_FrameBgHovered] = ImVec4(0.22f, 0.24f, 0.28f, 0.92f);
			c[ImGuiCol_TableHeaderBg] = ImVec4(0.13f, 0.14f, 0.17f, 0.95f);
			c[ImGuiCol_TableRowBg] = ImVec4(0.09f, 0.095f, 0.11f, 0.55f);
			c[ImGuiCol_TableRowBgAlt] = ImVec4(0.12f, 0.125f, 0.145f, 0.55f);
		}

		LRESULT CALLBACK Hook_WndProc(HWND a_hwnd, UINT a_msg, WPARAM a_wparam, LPARAM a_lparam)
		{
			auto forwardOriginal = [&]() noexcept -> LRESULT {
				if (const auto orig = g_origWndProc.load(std::memory_order_relaxed)) {
					return CallWindowProcW(orig, a_hwnd, a_msg, a_wparam, a_lparam);
				}
				return DefWindowProcW(a_hwnd, a_msg, a_wparam, a_lparam);
			};

			// Never re-enter ImGui when a Win32 API (e.g. Clipboard/IME SendMessage) dispatches a
			// synchronous window message on the same thread mid-ImGui::NewFrame/Render!
			if (t_inImGuiFrame) {
				return forwardOriginal();
			}

			try {
				if ((a_msg == WM_KILLFOCUS || (a_msg == WM_ACTIVATEAPP && a_wparam == FALSE)) &&
				    g_imguiReady.load(std::memory_order_acquire)) {
					std::scoped_lock imguiLock{ ImGuiMutex() };
					compat::ClearStuckInputsCompat(ImGui::GetIO());
				}

				bool          interactiveOpen = false;
				bool          listCurrentlyOpen = false;
				std::uint32_t toggleVk = VisualLogic::kDefaultToggleVk;
				{
					auto&            s = State();
					std::scoped_lock lock{ s.mutex };
					listCurrentlyOpen = s.overlayListOpen;
					interactiveOpen = s.popupOpen || s.overlayListOpen;
					toggleVk = s.settings.toggleKeyVk;
				}

				if (VisualLogic::IsFreshNonAltKeyDown(a_msg, static_cast<std::int64_t>(a_lparam), WM_KEYDOWN, WM_SYSKEYDOWN)) {
					const auto vk = static_cast<std::uint32_t>(a_wparam);

					bool typingInSearch = false;
					if (listCurrentlyOpen && g_imguiReady.load(std::memory_order_acquire)) {
						std::scoped_lock imguiLock{ ImGuiMutex() };
						typingInSearch = ImGui::GetIO().WantTextInput;
					}

					const bool allowToggleNow =
						(vk == toggleVk) &&
						!(typingInSearch && VisualLogic::IsPrintableToggleVk(vk)) &&
						(interactiveOpen || IsGameplayHudReady());

					if (allowToggleNow) {
						bool nowOpen = false;
						{
							auto&            s = State();
							std::scoped_lock lock{ s.mutex };
							s.overlayListOpen = !s.overlayListOpen;
							if (s.overlayListOpen) {
								s.popupOpen = false;
								s.popupPending = false;
							}
							nowOpen = s.overlayListOpen || s.popupOpen;
						}
						SetInteractiveModeActive(nowOpen);
						return 0;
					}
					if (vk == VK_ESCAPE && interactiveOpen && !IsConsoleOrSystemMenuOpen()) {
						{
							auto&            s = State();
							std::scoped_lock lock{ s.mutex };
							s.popupOpen = false;
							s.popupPending = false;
							s.overlayListOpen = false;
						}
						SetInteractiveModeActive(false);
						return 0;
					}
				}

				if (interactiveOpen && g_imguiReady.load(std::memory_order_acquire) && !IsConsoleOrSystemMenuOpen()) {
					const bool isMouseMsg =
						a_msg == WM_MOUSEMOVE ||
						a_msg == WM_LBUTTONDOWN || a_msg == WM_LBUTTONUP || a_msg == WM_LBUTTONDBLCLK ||
						a_msg == WM_RBUTTONDOWN || a_msg == WM_RBUTTONUP || a_msg == WM_RBUTTONDBLCLK ||
						a_msg == WM_MBUTTONDOWN || a_msg == WM_MBUTTONUP || a_msg == WM_MBUTTONDBLCLK ||
						a_msg == WM_MOUSEWHEEL || a_msg == WM_MOUSEHWHEEL;

					const bool isKeyboardOrCharMsg =
						a_msg == WM_KEYDOWN || a_msg == WM_KEYUP ||
						a_msg == WM_SYSKEYDOWN || a_msg == WM_SYSKEYUP ||
						a_msg == WM_CHAR || a_msg == WM_SYSCHAR || a_msg == WM_UNICHAR;

					if (isMouseMsg || isKeyboardOrCharMsg) {
						bool skyrimCursorOpen = false;
						if (auto* ui = RE::UI::GetSingleton()) {
							skyrimCursorOpen = ui->IsMenuOpen(RE::CursorMenu::MENU_NAME) ||
							                   ui->IsMenuOpen(OverlayPauseMenu::kMenuName);
						}

						// When Skyrim's native MenuCursor + BSInputDeviceManager are active, skip Win32 mouse
						// forwarding so Windows' recentered cursor never injects stale positions ahead of clicks.
						const bool useNativeMouse = isMouseMsg && skyrimCursorOpen &&
						                            g_bsInputRegistered.load(std::memory_order_acquire) &&
						                            g_menuCursorWorking.load(std::memory_order_acquire);
						LRESULT    imguiHandled = 0;
						if (!useNativeMouse) {
							LPARAM           effectiveLParam = a_lparam;
							std::scoped_lock imguiLock{ ImGuiMutex() };
							const auto       bbW = g_backbufferWidth.load(std::memory_order_relaxed);
							const auto       bbH = g_backbufferHeight.load(std::memory_order_relaxed);
							bool             syncedMenuCursor = false;
							if (isMouseMsg && skyrimCursorOpen) {
								auto& io = ImGui::GetIO();
								syncedMenuCursor = compat::SyncMenuCursorCompat(
									io,
									bbW > 0 ? static_cast<float>(bbW) : io.DisplaySize.x,
									bbH > 0 ? static_cast<float>(bbH) : io.DisplaySize.y);
							}
							// For Win32 client mouse messages, scale lParam from client coords to backbuffer coords
							// so clicks and hovers stay pixel-accurate under Windows DPI scaling or BorderlessUpscale.
							if (isMouseMsg && !syncedMenuCursor && a_msg != WM_MOUSEWHEEL && a_msg != WM_MOUSEHWHEEL && bbW > 0 && bbH > 0) {
								RECT rc{};
								if (GetClientRect(a_hwnd, &rc)) {
									const float cw = static_cast<float>(rc.right - rc.left);
									const float ch = static_cast<float>(rc.bottom - rc.top);
									if (cw > 1.0f && ch > 1.0f &&
									    (std::fabs(cw - static_cast<float>(bbW)) > 1.0f ||
									     std::fabs(ch - static_cast<float>(bbH)) > 1.0f)) {
										const auto rawX = static_cast<float>(static_cast<std::int16_t>(LOWORD(a_lparam)));
										const auto rawY = static_cast<float>(static_cast<std::int16_t>(HIWORD(a_lparam)));
										const auto sc = VisualLogic::ScaleClientPointToBackbuffer({ rawX, rawY }, cw, ch, bbW, bbH);
										const auto sx = static_cast<std::int16_t>(std::clamp(std::lround(sc.x), -32768L, 32767L));
										const auto sy = static_cast<std::int16_t>(std::clamp(std::lround(sc.y), -32768L, 32767L));
										effectiveLParam = MAKELPARAM(static_cast<WORD>(sx), static_cast<WORD>(sy));
									}
								}
							}
							// If MenuCursor already supplied exact coords for WM_MOUSEMOVE, don't let Win32 overwrite them.
							if (!(syncedMenuCursor && a_msg == WM_MOUSEMOVE)) {
								imguiHandled = ImGui_ImplWin32_WndProcHandler(a_hwnd, a_msg, a_wparam, effectiveLParam);
							}
						}
						// Never block WM_KEYUP/WM_SYSKEYUP (prevents stuck movement keys) or WM_MOUSEMOVE
						// (keeps SSE Display Tweaks OS cursor updates flowing while OverlayPauseMenu pauses gameplay).
						if (imguiHandled && a_msg != WM_KEYUP && a_msg != WM_SYSKEYUP && a_msg != WM_MOUSEMOVE) {
							return 1;
						}
						switch (a_msg) {
						case WM_LBUTTONDOWN:
						case WM_LBUTTONUP:
						case WM_LBUTTONDBLCLK:
						case WM_RBUTTONDOWN:
						case WM_RBUTTONUP:
						case WM_RBUTTONDBLCLK:
						case WM_MBUTTONDOWN:
						case WM_MBUTTONUP:
						case WM_MBUTTONDBLCLK:
						case WM_MOUSEWHEEL:
						case WM_MOUSEHWHEEL:
						case WM_KEYDOWN:
						case WM_CHAR:
							return 1;
						default:
							break;
						}
					}
				}
			} catch (...) {
			}

			return forwardOriginal();
		}

		/**
		 * Native Skyrim DirectInput mouse listener: synchronizes RE::MenuCursor coordinates
		 * immediately before each mouse button/wheel event so clicks always land accurately in
		 * Exclusive Fullscreen, Borderless Windowed, and SSE Display Tweaks alike.
		 */
		class NativeMouseInputSink final : public RE::BSTEventSink<RE::InputEvent*>
		{
		public:
			[[nodiscard]] static NativeMouseInputSink& GetSingleton() noexcept
			{
				static auto* instance = new NativeMouseInputSink{};
				return *instance;
			}

			RE::BSEventNotifyControl ProcessEvent(
				RE::InputEvent* const* a_event,
				RE::BSTEventSource<RE::InputEvent*>*) override
			{
				try {
					if (!a_event || !*a_event || !g_imguiReady.load(std::memory_order_acquire)) {
						return RE::BSEventNotifyControl::kContinue;
					}
					bool interactiveOpen = false;
					{
						auto&            s = State();
						std::scoped_lock lock{ s.mutex };
						interactiveOpen = s.popupOpen || s.overlayListOpen;
					}
					if (!interactiveOpen || IsConsoleOrSystemMenuOpen()) {
						return RE::BSEventNotifyControl::kContinue;
					}
					bool skyrimCursorOpen = false;
					if (auto* ui = RE::UI::GetSingleton()) {
						skyrimCursorOpen = ui->IsMenuOpen(RE::CursorMenu::MENU_NAME) ||
						                   ui->IsMenuOpen(OverlayPauseMenu::kMenuName);
					}
					if (!skyrimCursorOpen) {
						return RE::BSEventNotifyControl::kContinue;
					}

					std::scoped_lock imguiLock{ ImGuiMutex() };
					ImGuiIO&         io = ImGui::GetIO();
					const auto bbW = static_cast<float>(g_backbufferWidth.load(std::memory_order_relaxed));
					const auto bbH = static_cast<float>(g_backbufferHeight.load(std::memory_order_relaxed));
					const bool cursorSynced = compat::SyncMenuCursorCompat(
						io,
						bbW > 1.0f ? bbW : io.DisplaySize.x,
						bbH > 1.0f ? bbH : io.DisplaySize.y);
					g_menuCursorWorking.store(cursorSynced, std::memory_order_release);
					if (!cursorSynced) {
						return RE::BSEventNotifyControl::kContinue;
					}

					for (auto* ev = *a_event; ev != nullptr; ev = ev->next) {
						if (ev->GetEventType() != RE::INPUT_EVENT_TYPE::kButton) {
							continue;
						}
						const auto* btn = ev->AsButtonEvent();
						if (!btn || btn->GetDevice() != RE::INPUT_DEVICE::kMouse) {
							continue;
						}
						const std::uint32_t id = btn->GetIDCode();
						if (id <= 2u) {
							if (btn->IsDown()) {
								io.AddMouseButtonEvent(static_cast<int>(id), true);
							} else if (btn->IsUp()) {
								io.AddMouseButtonEvent(static_cast<int>(id), false);
							}
						} else if (id == 8u && btn->IsDown()) {
							io.AddMouseWheelEvent(0.0f, 1.0f);
						} else if (id == 9u && btn->IsDown()) {
							io.AddMouseWheelEvent(0.0f, -1.0f);
						}
					}
				} catch (...) {
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		void ShutdownImGuiBackend() noexcept
		{
			const bool wasReady = g_imguiReady.exchange(false, std::memory_order_acq_rel);
			if (wasReady && ImGui::GetCurrentContext()) {
				ImGui_ImplDX11_Shutdown();
				ImGui_ImplWin32_Shutdown();
				ImGui::DestroyContext();
			}
			g_context.Reset();
			g_device.Reset();
			g_gameSwapChain.store(nullptr, std::memory_order_release);
		}

		[[nodiscard]] std::optional<std::pair<std::uint32_t, std::uint32_t>> QueryBoundRtvExtent(
			ID3D11DeviceContext*                      a_ctx,
			Microsoft::WRL::ComPtr<ID3D11RenderTargetView>& a_outRtv) noexcept
		{
			a_outRtv.Reset();
			if (!a_ctx) {
				return std::nullopt;
			}
			Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
			Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
			a_ctx->OMGetRenderTargets(1, &rtv, &dsv);
			if (!rtv) {
				return std::nullopt;
			}
			Microsoft::WRL::ComPtr<ID3D11Resource> res;
			rtv->GetResource(&res);
			if (!res) {
				return std::nullopt;
			}
			Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
			if (FAILED(res.As(&tex)) || !tex) {
				return std::nullopt;
			}
			D3D11_TEXTURE2D_DESC td{};
			tex->GetDesc(&td);
			if (td.Width < 320 || td.Height < 240) {
				return std::nullopt;
			}
			a_outRtv = std::move(rtv);
			return std::pair<std::uint32_t, std::uint32_t>{ td.Width, td.Height };
		}

		bool InitImGui(IDXGISwapChain* a_swapChain) noexcept
		{
			if (!a_swapChain || g_initPermanentlyFailed.load(std::memory_order_acquire)) {
				return false;
			}
			if (const auto expected = g_expectedSwapChain.load(std::memory_order_acquire); expected && expected != a_swapChain) {
				return false;
			}

			DXGI_SWAP_CHAIN_DESC desc{};
			if (FAILED(a_swapChain->GetDesc(&desc)) || !desc.OutputWindow) {
				return false;
			}
			DWORD wndPid = 0;
			GetWindowThreadProcessId(desc.OutputWindow, &wndPid);
			if (wndPid != GetCurrentProcessId() || desc.BufferDesc.Width < 320 || desc.BufferDesc.Height < 240) {
				return false;
			}

			auto cleanupOnFail = [&]() noexcept {
				if (ImGui::GetCurrentContext()) {
					ImGui::DestroyContext();
				}
				g_context.Reset();
				g_device.Reset();
				g_initPermanentlyFailed.store(true, std::memory_order_release);
			};

			if (FAILED(a_swapChain->GetDevice(IID_PPV_ARGS(&g_device))) || !g_device) {
				cleanupOnFail();
				return false;
			}
			g_device->GetImmediateContext(&g_context);
			if (!g_context) {
				cleanupOnFail();
				return false;
			}
			std::uint32_t actualW = desc.BufferDesc.Width;
			std::uint32_t actualH = desc.BufferDesc.Height;
			if (Microsoft::WRL::ComPtr<ID3D11RenderTargetView> boundRtv;
			    const auto boundExtent = QueryBoundRtvExtent(g_context.Get(), boundRtv)) {
				actualW = boundExtent->first;
				actualH = boundExtent->second;
			} else if (const auto probe = CreateFrameRenderTarget(a_swapChain); probe.rtv) {
				actualW = probe.width;
				actualH = probe.height;
			}
			g_backbufferWidth.store(actualW, std::memory_order_release);
			g_backbufferHeight.store(actualH, std::memory_order_release);

			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;  // Do not clutter Skyrim root with imgui.ini
			io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
			compat::DisableTrickleEventQueueCompat(io);

			Localization::Language lang = Localization::Language::kEnglish;
			{
				auto&            s = State();
				std::scoped_lock lock{ s.mutex };
				lang = s.language;
			}
			const float fontSize = VisualLogic::ComputeFontSizeForHeight(actualH);
			LoadLocalizedFont(io, lang, fontSize);
			ApplySkyrimTheme();

			if (!ImGui_ImplWin32_Init(desc.OutputWindow)) {
				cleanupOnFail();
				return false;
			}
			// Disable Win32 IMM32 composition callbacks from the render thread to avoid
			// synchronous SendMessage(WM_IME_*) re-entrancy and conflicts with TypeMode/Skyrim hooks.
			compat::DisablePlatformImeCompat(io, ImGui::GetPlatformIO());
			if (!ImGui_ImplDX11_Init(g_device.Get(), g_context.Get())) {
				ImGui_ImplWin32_Shutdown();
				cleanupOnFail();
				return false;
			}

			g_gameHwnd.store(desc.OutputWindow, std::memory_order_release);
			g_gameSwapChain.store(a_swapChain, std::memory_order_release);
			if (const auto currentProc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(desc.OutputWindow, GWLP_WNDPROC));
			    currentProc && currentProc != &Hook_WndProc) {
				g_origWndProc.store(currentProc, std::memory_order_release);
				const auto prevProc = reinterpret_cast<WNDPROC>(
					SetWindowLongPtrW(desc.OutputWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Hook_WndProc)));
				if (prevProc && prevProc != &Hook_WndProc) {
					g_origWndProc.store(prevProc, std::memory_order_release);
				}
			}

			g_imguiReady.store(true, std::memory_order_release);
			SKSE::log::info(
				"NavmeshInfoCrashFix: Visual Debugger initialized (ImGui DX11 {}x{}, font={:.0f}px, language={}, mode={}).",
				actualW,
				actualH,
				fontSize,
				Localization::LanguageCodeName(lang),
				g_nativeUiHookActive.load(std::memory_order_acquire) ? "MenuManager::Render" : "DXGI::Present");
			return true;
		}

		[[nodiscard]] RE::NiCamera* ResolveActiveWorldCamera() noexcept
		{
			if (auto* cam = compat::WorldRootCameraCompat()) {
				return cam;
			}
			if (const auto* pc = RE::PlayerCamera::GetSingleton(); pc && pc->cameraRoot) {
				for (auto& child : pc->cameraRoot->GetChildren()) {
					if (child) {
						if (auto* cam = netimmerse_cast<RE::NiCamera*>(child.get())) {
							return cam;
						}
					}
				}
			}
			return nullptr;
		}

		[[nodiscard]] bool ReadCameraMatrixAndPort(
			float               a_outMatrix[4][4],
			float&              a_outLeft,
			float&              a_outRight,
			float&              a_outBottom,
			float&              a_outTop,
			VisualLogic::Vec3f& a_outCamPos) noexcept
		{
			auto* cam = ResolveActiveWorldCamera();
			if (!cam) {
				return false;
			}
			a_outCamPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
			if (!VisualLogic::IsFiniteVec3(a_outCamPos)) {
				return false;
			}
			if (!compat::ReadCameraMatrixCompat(cam, a_outMatrix, a_outLeft, a_outRight, a_outBottom, a_outTop)) {
				return false;
			}
			return VisualLogic::IsValidCameraMatrixAndPort(a_outMatrix, a_outLeft, a_outRight, a_outBottom, a_outTop);
		}

		[[nodiscard]] bool IsOsHardwareCursorShowing() noexcept
		{
			CURSORINFO ci{};
			ci.cbSize = sizeof(ci);
			if (!GetCursorInfo(&ci)) {
				return false;
			}
			return (ci.flags & CURSOR_SHOWING) != 0 && ci.hCursor != nullptr;
		}

		/**
		 * Draws a pixel-snapped, DPI-scaled vector pointer strictly on ImGui's foreground draw list
		 * using 4 non-overlapping convex primitives so interactive windows never hide the cursor.
		 */
		void DrawForegroundVectorCursor(const ImVec2& a_mousePos, float a_fontSizePx) noexcept
		{
			ImDrawList* fg = ImGui::GetForegroundDrawList();
			if (!fg) {
				return;
			}
			const float scale = VisualLogic::ComputeForegroundCursorScale(a_fontSizePx);
			const float ox = std::floor(a_mousePos.x + 0.5f);
			const float oy = std::floor(a_mousePos.y + 0.5f);

			const ImVec2 pts[7]{
				{ ox + 0.0f * scale, oy + 0.0f * scale },   // 0: hotspot tip
				{ ox + 0.0f * scale, oy + 15.5f * scale },  // 1: left bottom edge
				{ ox + 4.0f * scale, oy + 12.2f * scale },  // 2: left stem notch
				{ ox + 6.7f * scale, oy + 17.8f * scale },  // 3: tail bottom-left
				{ ox + 9.1f * scale, oy + 16.7f * scale },  // 4: tail bottom-right
				{ ox + 6.3f * scale, oy + 11.2f * scale },  // 5: right stem notch
				{ ox + 11.4f * scale, oy + 11.2f * scale }  // 6: right wing tip
			};

			// Outer dark border drawn first (inward half cleanly overpainted by ivory fill).
			fg->AddPolyline(pts, 7, IM_COL32(8, 10, 14, 250), ImDrawFlags_Closed, std::clamp(2.6f * scale, 2.4f, 5.0f));

			constexpr ImU32 kFillCol = IM_COL32(250, 246, 234, 255);
			fg->AddTriangleFilled(pts[0], pts[1], pts[2], kFillCol);
			fg->AddTriangleFilled(pts[0], pts[2], pts[5], kFillCol);
			fg->AddTriangleFilled(pts[0], pts[5], pts[6], kFillCol);
			fg->AddQuadFilled(pts[2], pts[3], pts[4], pts[5], kFillCol);

			// Subtle inner highlight spine matching the Skyrim gold/ivory HUD theme.
			fg->AddLine(
				ImVec2(ox + 1.2f * scale, oy + 2.4f * scale),
				ImVec2(ox + 7.5f * scale, oy + 16.0f * scale),
				IM_COL32(215, 185, 110, 145),
				std::clamp(1.0f * scale, 1.0f, 2.0f));
		}

		void SyncSkyrimMenuCursorToImGui(ImGuiIO& a_io, bool a_interactiveNow, std::uint32_t a_rtvW, std::uint32_t a_rtvH) noexcept
		{
			const float prevClientW = a_io.DisplaySize.x;
			const float prevClientH = a_io.DisplaySize.y;
			if (a_rtvW > 0 && a_rtvH > 0) {
				g_backbufferWidth.store(a_rtvW, std::memory_order_release);
				g_backbufferHeight.store(a_rtvH, std::memory_order_release);
				// Match DisplaySize directly to swapchain backbuffer because imgui_impl_dx11 uses
				// DrawData->DisplaySize directly for D3D11_VIEWPORT (fixes DPI & BorderlessUpscale).
				a_io.DisplaySize = ImVec2(static_cast<float>(a_rtvW), static_cast<float>(a_rtvH));
				a_io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
			}

			// Disable ImGui's unscaled 1x atlas bitmap cursor; RenderUiWindows renders our crisp
			// DPI-scaled foreground pointer strictly above interactive windows when needed.
			a_io.MouseDrawCursor = false;

			if (!a_interactiveNow) {
				return;
			}

			bool skyrimCursorOpen = false;
			bool pauseMenuOpen = false;
			if (auto* ui = RE::UI::GetSingleton()) {
				skyrimCursorOpen = ui->IsMenuOpen(RE::CursorMenu::MENU_NAME);
				pauseMenuOpen = ui->IsMenuOpen(OverlayPauseMenu::kMenuName);
			}

			if (skyrimCursorOpen || pauseMenuOpen) {
				const bool ok = compat::SyncMenuCursorCompat(a_io, a_io.DisplaySize.x, a_io.DisplaySize.y);
				g_menuCursorWorking.store(ok, std::memory_order_release);
				if (ok) {
					return;
				}
			} else {
				g_menuCursorWorking.store(false, std::memory_order_release);
			}

			// Win32 mouse fallback: scale client cursor coordinates to backbuffer resolution when they differ.
			if (a_rtvW > 0 && a_rtvH > 0 && prevClientW > 1.0f && prevClientH > 1.0f &&
			    (std::fabs(prevClientW - static_cast<float>(a_rtvW)) > 1.0f ||
			     std::fabs(prevClientH - static_cast<float>(a_rtvH)) > 1.0f)) {
				const HWND hwnd = g_gameHwnd.load(std::memory_order_relaxed);
				POINT      pt{};
				if (hwnd && GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
					const auto scaled = VisualLogic::ScaleClientPointToBackbuffer(
						{ static_cast<float>(pt.x), static_cast<float>(pt.y) },
						prevClientW,
						prevClientH,
						a_rtvW,
						a_rtvH);
					a_io.AddMousePosEvent(scaled.x, scaled.y);
				}
			}
		}

		void DrawGlowLine(
			ImDrawList*   a_dl,
			const ImVec2& a_p0,
			const ImVec2& a_p1,
			ImU32         a_glowColor,
			ImU32         a_coreColor,
			float         a_coreThickness) noexcept
		{
			a_dl->AddLine(a_p0, a_p1, a_glowColor, a_coreThickness + 5.0f);
			a_dl->AddLine(a_p0, a_p1, a_coreColor, a_coreThickness);
		}

		void Render3DMarkers(
			const std::vector<FindingRecord>& a_findings,
			std::optional<std::size_t>        a_activeIdx,
			bool                              a_showMarkers,
			bool                              a_showLabels,
			bool                              a_filterNavmesh,
			bool                              a_filterPortal,
			const Localization::UiStrings&    a_loc,
			float                             a_screenW,
			float                             a_screenH) noexcept
		{
			if (!a_showMarkers || a_findings.empty() || !IsPureGameplayRendering()) {
				return;
			}

			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player) {
				return;
			}
			const auto* playerCell = player->GetParentCell();
			if (!playerCell || !compat::IsCellAttachedCompat(playerCell)) {
				return;
			}

			const bool          playerInExterior = playerCell->IsExteriorCell();
			const std::uint32_t playerCellId = playerCell->GetFormID();
			const std::uint32_t playerWorldId =
				(playerInExterior && playerCell->GetRuntimeData().worldSpace) ?
				    playerCell->GetRuntimeData().worldSpace->GetFormID() :
				    0;

			float              worldToCam[4][4]{};
			float              pLeft = 0.0f, pRight = 1.0f, pBottom = 0.0f, pTop = 1.0f;
			VisualLogic::Vec3f camPos{};
			if (!ReadCameraMatrixAndPort(worldToCam, pLeft, pRight, pBottom, pTop, camPos)) {
				return;
			}

			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			if (!dl) {
				return;
			}

			struct PendingLabel
			{
				std::size_t        findingIdx{ 0 };
				VisualLogic::Vec2f screenPos{};
				float              dist{ 0.0f };
				bool               isActive{ false };
			};
			static auto* labelCandidatesPtr = new std::vector<PendingLabel>{};
			auto&        labelCandidates = *labelCandidatesPtr;
			labelCandidates.clear();

			for (std::size_t idx = 0; idx < a_findings.size(); ++idx) {
				const auto& f = a_findings[idx];
				if (f.kind == FindingKind::kBrokenNavmesh && !a_filterNavmesh) {
					continue;
				}
				if (f.kind == FindingKind::kBrokenPortal && !a_filterPortal) {
					continue;
				}
				if (!f.geometry.hasTriangle && !f.geometry.hasBounds) {
					continue;
				}

				if (f.isExterior != playerInExterior) {
					continue;
				}
				if (!f.isExterior) {
					if (f.cellFormId != 0 && f.cellFormId != playerCellId) {
						continue;
					}
				} else {
					if (f.worldspaceFormId != 0 && f.worldspaceFormId != playerWorldId) {
						continue;
					}
				}

				const auto  anchor = VisualLogic::ComputeMarkerAnchor(f.geometry);
				const float distToCam = std::sqrt(
					(anchor.x - camPos.x) * (anchor.x - camPos.x) +
					(anchor.y - camPos.y) * (anchor.y - camPos.y) +
					(anchor.z - camPos.z) * (anchor.z - camPos.z));
				if (distToCam > kMaxMarkerDist) {
					continue;
				}

				const bool isPortal = (f.kind == FindingKind::kBrokenPortal);
				const bool isActive = a_activeIdx.has_value() && (*a_activeIdx == idx);

				// 1. Triangle fill & glowing edges
				if (f.geometry.hasTriangle) {
					VisualLogic::Vec2f sv[3]{};
					const bool         vis0 = VisualLogic::ProjectWorldPointToScreen(worldToCam, pLeft, pRight, pBottom, pTop, a_screenW, a_screenH, f.geometry.tri[0], sv[0]);
					const bool         vis1 = VisualLogic::ProjectWorldPointToScreen(worldToCam, pLeft, pRight, pBottom, pTop, a_screenW, a_screenH, f.geometry.tri[1], sv[1]);
					const bool         vis2 = VisualLogic::ProjectWorldPointToScreen(worldToCam, pLeft, pRight, pBottom, pTop, a_screenW, a_screenH, f.geometry.tri[2], sv[2]);

					const auto clippedPoly = VisualLogic::ProjectClippedTriangle3D(
						worldToCam, pLeft, pRight, pBottom, pTop, a_screenW, a_screenH,
						f.geometry.tri[0], f.geometry.tri[1], f.geometry.tri[2]);
					if (clippedPoly.count >= 3) {
						const ImU32 fillCol = isActive ?
						                          IM_COL32(255, 195, 55, 82) :
						                          (isPortal ? IM_COL32(255, 110, 45, 58) : IM_COL32(255, 50, 48, 62));
						std::array<ImVec2, 4> imPts{};
						for (std::size_t pi = 0; pi < clippedPoly.count; ++pi) {
							imPts[pi] = ImVec2(clippedPoly.pts[pi].x, clippedPoly.pts[pi].y);
						}
						dl->AddConvexPolyFilled(imPts.data(), static_cast<int>(clippedPoly.count), fillCol);
					}

					for (std::uint8_t e = 0; e < 3; ++e) {
						const auto&        a = f.geometry.tri[e];
						const auto&        b = f.geometry.tri[(e + 1u) % 3u];
						VisualLogic::Vec2f s0{}, s1{};
						if (!VisualLogic::ProjectClippedSegment3D(worldToCam, pLeft, pRight, pBottom, pTop, a_screenW, a_screenH, a, b, s0, s1)) {
							continue;
						}
						const bool isBrokenEdge = isPortal && (e == f.geometry.highlightEdge);
						if (isBrokenEdge) {
							DrawGlowLine(
								dl,
								ImVec2(s0.x, s0.y),
								ImVec2(s1.x, s1.y),
								isActive ? IM_COL32(255, 240, 80, 150) : IM_COL32(255, 210, 40, 110),
								IM_COL32(255, 238, 110, 255),
								isActive ? 5.2f : 4.2f);
						} else if (isPortal) {
							DrawGlowLine(
								dl,
								ImVec2(s0.x, s0.y),
								ImVec2(s1.x, s1.y),
								IM_COL32(255, 90, 45, 95),
								IM_COL32(255, 112, 68, 245),
								isActive ? 3.2f : 2.6f);
						} else {
							DrawGlowLine(
								dl,
								ImVec2(s0.x, s0.y),
								ImVec2(s1.x, s1.y),
								IM_COL32(255, 45, 45, 100),
								IM_COL32(255, 78, 72, 245),
								isActive ? 3.6f : 2.8f);
						}
					}

					for (int k = 0; k < 3; ++k) {
						const bool vOk = (k == 0) ? vis0 : ((k == 1) ? vis1 : vis2);
						if (vOk) {
							dl->AddCircleFilled(ImVec2(sv[k].x, sv[k].y), isActive ? 7.5f : 6.0f, IM_COL32(255, 120, 60, 115));
							dl->AddCircleFilled(ImVec2(sv[k].x, sv[k].y), isActive ? 3.8f : 3.0f, IM_COL32(255, 225, 160, 255));
						}
					}
				}

				// 2. Bounding box wireframe for broken NavMeshes
				if (!isPortal && f.geometry.hasBounds) {
					const auto  edges = VisualLogic::BuildAabbEdges(f.geometry.boundsMin, f.geometry.boundsMax);
					const ImU32 boxCol = isActive ? IM_COL32(255, 210, 80, 230) : IM_COL32(255, 68, 58, 195);
					const float boxThick = isActive ? 2.4f : 1.8f;
					for (const auto& [p0, p1] : edges) {
						VisualLogic::Vec2f s0{}, s1{};
						if (VisualLogic::ProjectClippedSegment3D(worldToCam, pLeft, pRight, pBottom, pTop, a_screenW, a_screenH, p0, p1, s0, s1)) {
							dl->AddLine(ImVec2(s0.x, s0.y), ImVec2(s1.x, s1.y), boxCol, boxThick);
						}
					}
				}

				// 3. Collect on-screen floating label candidate (nearest kMaxVisible3DLabels drawn, active always prioritized)
				if (a_showLabels && (distToCam <= kMaxLabelDist || isActive)) {
					const VisualLogic::Vec3f labelWorld{ anchor.x, anchor.y, anchor.z + 40.0f };
					VisualLogic::Vec2f       ls{};
					bool                     projected = VisualLogic::ProjectWorldPointToScreen(worldToCam, pLeft, pRight, pBottom, pTop, a_screenW, a_screenH, labelWorld, ls);
					if (!projected) {
						projected = VisualLogic::ProjectWorldPointToScreen(worldToCam, pLeft, pRight, pBottom, pTop, a_screenW, a_screenH, anchor, ls);
					}
					if (projected &&
					    ls.x >= -240.0f && ls.x <= a_screenW + 240.0f &&
					    ls.y >= 0.0f && ls.y <= a_screenH + 160.0f) {
						labelCandidates.push_back(PendingLabel{ idx, ls, distToCam, isActive });
					}
				}
			}

			if (labelCandidates.empty()) {
				return;
			}

			std::sort(
				labelCandidates.begin(),
				labelCandidates.end(),
				[](const PendingLabel& a, const PendingLabel& b) {
					if (a.isActive != b.isActive) {
						return a.isActive;
					}
					return a.dist < b.dist;
				});

			std::array<VisualLogic::ScreenRect, kMaxVisible3DLabels> placedLabels{};
			std::size_t                                              placedLabelCount = 0;

			const std::size_t labelsToDraw = (std::min)(labelCandidates.size(), kMaxVisible3DLabels);
			for (std::size_t li = 0; li < labelsToDraw; ++li) {
				const auto& lc = labelCandidates[li];
				const auto& f = a_findings[lc.findingIdx];
				const bool  isPortal = (f.kind == FindingKind::kBrokenPortal);

				char line1[160]{};
				char line2[192]{};
				char line3[192]{};
				char line4[192]{};

				std::snprintf(line1, sizeof(line1), "%s", isPortal ? a_loc.labelBrokenPortal : a_loc.labelBrokenNavmesh);
				std::snprintf(
					line2,
					sizeof(line2),
					"FormID: 0x%08X | %s",
					f.navmeshFormId,
					f.pluginName.empty() ? "<unknown>" : f.pluginName.c_str());

				if (f.hasExteriorCoords) {
					std::snprintf(
						line3,
						sizeof(line3),
						"%s %s (%d, %d)",
						a_loc.labelCellPrefix,
						f.cellDisplayName.empty() ? "<unnamed>" : f.cellDisplayName.c_str(),
						f.cellX,
						f.cellY);
				} else {
					std::snprintf(
						line3,
						sizeof(line3),
						"%s %s",
						a_loc.labelCellPrefix,
						f.cellDisplayName.empty() ? "<unnamed>" : f.cellDisplayName.c_str());
				}

				if (isPortal) {
					std::snprintf(
						line4,
						sizeof(line4),
						a_loc.labelEdgeTarget,
						static_cast<unsigned>(f.portalEdgeIndex),
						static_cast<unsigned>(f.targetTriangle),
						f.targetNavmeshId);
				} else {
					std::snprintf(line4, sizeof(line4), "%s", f.reason.c_str());
				}

				const ImVec2 sz1 = ImGui::CalcTextSize(line1);
				const ImVec2 sz2 = ImGui::CalcTextSize(line2);
				const ImVec2 sz3 = ImGui::CalcTextSize(line3);
				const ImVec2 sz4 = ImGui::CalcTextSize(line4);
				const float  boxW = (std::max)({ sz1.x, sz2.x, sz3.x, sz4.x }) + 20.0f;
				const float  lineH = ImGui::GetTextLineHeightWithSpacing();
				const float  boxH = lineH * 4.0f + 12.0f;

				const auto clampedOrigin = VisualLogic::ComputeClampedLabelBoxOrigin(lc.screenPos, boxW, boxH, a_screenW, a_screenH);
				if (!clampedOrigin.has_value()) {
					continue;
				}
				const auto finalRect = VisualLogic::ResolveOverlappingLabelBox(
					*clampedOrigin,
					boxW,
					boxH,
					a_screenW,
					a_screenH,
					placedLabels.data(),
					placedLabelCount);
				if (placedLabelCount < placedLabels.size()) {
					placedLabels[placedLabelCount++] = finalRect;
				}
				const ImVec2 bMin(finalRect.minX, finalRect.minY);
				const ImVec2 bMax(finalRect.maxX, finalRect.maxY);
				dl->AddRectFilled(bMin, bMax, IM_COL32(14, 16, 20, 215), 6.0f);
				dl->AddRect(
					bMin,
					bMax,
					lc.isActive ?
						IM_COL32(255, 235, 100, 250) :
						(isPortal ? IM_COL32(255, 195, 65, 220) : IM_COL32(255, 78, 72, 220)),
					6.0f,
					0,
					lc.isActive ? 2.2f : 1.5f);

				float       ty = std::floor(bMin.y + 7.0f);
				const float tx = std::floor(bMin.x + 10.0f);
				dl->AddText(ImVec2(tx, ty), isPortal ? IM_COL32(255, 210, 85, 255) : IM_COL32(255, 110, 100, 255), line1);
				ty += lineH;
				dl->AddText(ImVec2(tx, ty), IM_COL32(242, 240, 232, 255), line2);
				ty += lineH;
				dl->AddText(ImVec2(tx, ty), IM_COL32(225, 222, 215, 245), line3);
				ty += lineH;
				dl->AddText(ImVec2(tx, ty), IM_COL32(205, 202, 195, 235), line4);
			}
		}

		struct RenderFrameSnapshot
		{
			std::vector<FindingRecord>          findings;
			std::uint64_t                       findingsVersion{ 0 };
			VisualLogic::VisualDebuggerSettings settings{};
			Localization::Language              language{ Localization::Language::kEnglish };
			std::optional<std::size_t>          activeIdx{};
			bool                                popupOpen{ false };
			bool                                popupIsSummary{ false };
			std::size_t                         popupTargetIdx{ 0 };
			std::size_t                         summaryBroken{ 0 };
			std::size_t                         summaryPortals{ 0 };
			bool                                listOpen{ false };
			bool                                filterNav{ true };
			bool                                filterPort{ true };
			bool                                hasPendingTp{ false };
			bool                                hasReturnLocation{ false };
			char                                searchBuf[128]{};
			std::vector<std::size_t>            filteredIndices;
			std::uint64_t                       filteredVersion{ 0 };
			bool                                filteredNav{ true };
			bool                                filteredPort{ true };
			std::string                         filteredSearch;
			bool                                filterCacheValid{ false };
			bool                                wasInteractive{ false };
		};

		[[nodiscard]] RenderFrameSnapshot& RenderCache() noexcept
		{
			static auto* cache = new RenderFrameSnapshot{};
			return *cache;
		}

		void SyncRenderSnapshot(RenderFrameSnapshot& a_cache) noexcept
		{
			auto&            s = State();
			std::scoped_lock lock{ s.mutex };

			if (s.popupPending && !s.popupOpen && !s.overlayListOpen && IsGameplayHudReady(true)) {
				s.popupPending = false;
				s.popupOpen = true;
			}

			// Zero-allocation steady-state: only copy findings vector when new items are added.
			if (a_cache.findingsVersion != s.findingsVersion) {
				a_cache.findings = s.findings;
				a_cache.findingsVersion = s.findingsVersion;
			}
			a_cache.settings = s.settings;
			a_cache.language = s.language;
			a_cache.activeIdx = s.activeFindingIndex;
			a_cache.popupOpen = s.popupOpen;
			a_cache.popupIsSummary = s.popupIsStartupSummary;
			a_cache.popupTargetIdx = s.popupTargetIndex;
			a_cache.summaryBroken = s.popupSummaryBrokenCount;
			a_cache.summaryPortals = s.popupSummaryPortalCount;
			a_cache.listOpen = s.overlayListOpen;
			a_cache.filterNav = s.filterBrokenNavmesh;
			a_cache.filterPort = s.filterBrokenPortal;
			a_cache.hasPendingTp = s.pendingTeleport.active;
			a_cache.hasReturnLocation = s.returnLocation.valid;
		}

		void RenderUiWindows(RenderFrameSnapshot& a_cache, bool a_interactiveNow) noexcept
		{
			const auto& loc = Localization::GetStrings(a_cache.language);
			ImGuiIO&    io = ImGui::GetIO();
			const VisualLogic::Vec2f mousePos{ io.MousePos.x, io.MousePos.y };
			bool                     mouseOverUiWindow = false;

			// 1. 3D Markers & Labels
			Render3DMarkers(
				a_cache.findings,
				a_cache.activeIdx,
				a_cache.settings.show3DMarkers,
				a_cache.settings.show3DLabels,
				a_cache.filterNav,
				a_cache.filterPort,
				loc,
				io.DisplaySize.x,
				io.DisplaySize.y);

			// 2. Crisp integer-snapped top-left status pill when findings exist during gameplay
			if (a_cache.settings.showStatusBanner && !a_cache.findings.empty() && IsPureGameplayRendering()) {
				char banner[256]{};
				std::snprintf(
					banner,
					sizeof(banner),
					a_cache.findings.size() == 1 ? loc.bannerSingle : loc.bannerPlural,
					a_cache.findings.size(),
					a_cache.settings.toggleKeyName.c_str());

				if (ImDrawList* bg = ImGui::GetBackgroundDrawList()) {
					const ImVec2 sz = ImGui::CalcTextSize(banner);
					const float  padX = 10.0f;
					const float  padY = 6.0f;
					const float  x0 = 18.0f;
					const float  y0 = 16.0f;
					const float  x1 = std::floor(x0 + sz.x + padX * 2.0f + 0.5f);
					const float  y1 = std::floor(y0 + sz.y + padY * 2.0f + 0.5f);
					const ImVec2 p0(x0, y0);
					const ImVec2 p1(x1, y1);
					bg->AddRectFilled(p0, p1, IM_COL32(10, 12, 16, 240), 4.0f);
					bg->AddRect(p0, p1, IM_COL32(215, 195, 145, 225), 4.0f, 0, 1.0f);
					const float tx = std::floor(x0 + padX + 0.5f);
					const float ty = std::floor(y0 + padY + 0.5f);
					bg->AddText(ImVec2(tx + 1.0f, ty + 1.0f), IM_COL32(0, 0, 0, 235), banner);
					bg->AddText(ImVec2(tx, ty), IM_COL32(248, 246, 238, 255), banner);
				}
			}

			// 3. Confirmation Popup ("Yes (Teleport)" / "Open List" / "Cancel")
			if (a_cache.popupOpen && !a_cache.findings.empty() && !IsConsoleOrSystemMenuOpen()) {
				const std::size_t idx = (std::min)(a_cache.popupTargetIdx, a_cache.findings.size() - 1);
				const auto&       f = a_cache.findings[idx];
				const bool        canTeleport = CanTeleportToFinding(f);

				const ImVec2 center(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.50f);
				ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
				const float popupW = std::clamp(io.DisplaySize.x * 0.40f, 540.0f, 920.0f);
				ImGui::SetNextWindowSize(ImVec2(popupW, 0.0f), ImGuiCond_Always);

				constexpr ImGuiWindowFlags kPopupFlags =
					ImGuiWindowFlags_NoResize |
					ImGuiWindowFlags_NoCollapse |
					ImGuiWindowFlags_NoMove |
					ImGuiWindowFlags_NoSavedSettings;

				if (ImGui::Begin(loc.popupTitle, nullptr, kPopupFlags)) {
					ImGui::Spacing();
					const char* header = a_cache.popupIsSummary ? loc.popupHeaderMulti : loc.popupHeaderSingle;
					const float hdrW = ImGui::CalcTextSize(header).x;
					ImGui::SetCursorPosX((std::max)(16.0f, (ImGui::GetWindowWidth() - hdrW) * 0.5f));
					ImGui::TextColored(ImVec4(1.00f, 0.80f, 0.30f, 1.00f), "%s", header);

					ImGui::Spacing();
					ImGui::Separator();
					ImGui::Spacing();

					if (a_cache.popupIsSummary) {
						char summaryBuf[256]{};
						std::snprintf(summaryBuf, sizeof(summaryBuf), loc.popupSummaryCounts, a_cache.summaryBroken, a_cache.summaryPortals);
						ImGui::TextWrapped("%s", summaryBuf);
						ImGui::Spacing();
					}

					if (f.hasExteriorCoords) {
						ImGui::TextWrapped(
							"%s %s (%d, %d)   |   FormID: 0x%08X",
							loc.popupDetailCell,
							f.cellDisplayName.empty() ? "<unnamed>" : f.cellDisplayName.c_str(),
							f.cellX,
							f.cellY,
							f.navmeshFormId);
					} else {
						ImGui::TextWrapped(
							"%s %s   |   FormID: 0x%08X",
							loc.popupDetailCell,
							f.cellDisplayName.empty() ? "<unnamed>" : f.cellDisplayName.c_str(),
							f.navmeshFormId);
					}
					ImGui::TextWrapped(
						"%s %s",
						loc.popupDetailPlugin,
						f.pluginName.empty() ? "<unknown>" : f.pluginName.c_str());
					ImGui::TextWrapped("%s %s", loc.popupDetailReason, f.reason.c_str());

					ImGui::Spacing();
					ImGui::Separator();
					ImGui::Spacing();

					const float qW = ImGui::CalcTextSize(loc.popupQuestion).x;
					if (qW < ImGui::GetWindowWidth() - 32.0f) {
						ImGui::SetCursorPosX((ImGui::GetWindowWidth() - qW) * 0.5f);
					}
					ImGui::TextWrapped("%s", loc.popupQuestion);
					ImGui::Spacing();

					char openListBtn[128]{};
					std::snprintf(openListBtn, sizeof(openListBtn), loc.btnOpenList, a_cache.settings.toggleKeyName.c_str());

					const float w1 = ImGui::CalcTextSize(loc.btnYesTeleport).x + 28.0f;
					const float w2 = ImGui::CalcTextSize(openListBtn).x + 28.0f;
					const float w3 = ImGui::CalcTextSize(loc.btnCancel).x + 28.0f;
					const float totalW = w1 + w2 + w3 + 24.0f;
					ImGui::SetCursorPosX((std::max)(16.0f, (ImGui::GetWindowWidth() - totalW) * 0.5f));

					ImGui::BeginDisabled(!canTeleport);
					ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.36f, 0.24f, 0.95f));
					ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.48f, 0.32f, 1.00f));
					if (ImGui::Button(loc.btnYesTeleport, ImVec2(w1, 0.0f))) {
						DispatchTeleportForFindingIndex(idx);
					}
					ImGui::PopStyleColor(2);
					ImGui::EndDisabled();

					ImGui::SameLine(0.0f, 12.0f);
					if (ImGui::Button(openListBtn, ImVec2(w2, 0.0f))) {
						auto&            s = State();
						std::scoped_lock lock{ s.mutex };
						s.popupOpen = false;
						s.popupPending = false;
						s.overlayListOpen = true;
					}

					ImGui::SameLine(0.0f, 12.0f);
					if (ImGui::Button(loc.btnCancel, ImVec2(w3, 0.0f))) {
						{
							auto&            s = State();
							std::scoped_lock lock{ s.mutex };
							s.popupOpen = false;
							s.popupPending = false;
						}
						SetInteractiveModeActive(false);
					}
					ImGui::Spacing();
				}
				const ImVec2 popupPos = ImGui::GetWindowPos();
				const ImVec2 popupSize = ImGui::GetWindowSize();
				if (VisualLogic::IsPointInsideRect(
						mousePos,
						{ popupPos.x, popupPos.y, popupPos.x + popupSize.x, popupPos.y + popupSize.y },
						2.0f)) {
					mouseOverUiWindow = true;
				}
				ImGui::End();
			}

			// 4. Interactive Findings Overlay List (toggled via configurable hotkey, default F8)
			if (a_cache.listOpen && !IsConsoleOrSystemMenuOpen()) {
				const float listW = std::clamp(io.DisplaySize.x * 0.60f, 760.0f, 1440.0f);
				const float listH = std::clamp(io.DisplaySize.y * 0.56f, 440.0f, 900.0f);
				ImGui::SetNextWindowSize(ImVec2(listW, listH), ImGuiCond_FirstUseEver);
				ImGui::SetNextWindowPos(
					ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
					ImGuiCond_FirstUseEver,
					ImVec2(0.5f, 0.5f));

				bool openFlag = true;
				if (ImGui::Begin(loc.listTitle, &openFlag, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
					bool showMarkers = a_cache.settings.show3DMarkers;
					bool showLabels = a_cache.settings.show3DLabels;
					bool showBanner = a_cache.settings.showStatusBanner;
					bool promptOnFind = a_cache.settings.promptOnFinding;
					bool fNav = a_cache.filterNav;
					bool fPort = a_cache.filterPort;

					bool changed = false;
					changed |= ImGui::Checkbox(loc.chkShow3DMarkers, &showMarkers);
					ImGui::SameLine();
					changed |= ImGui::Checkbox(loc.chkShow3DLabels, &showLabels);
					ImGui::SameLine();
					changed |= ImGui::Checkbox(loc.chkShowBanner, &showBanner);
					ImGui::SameLine();
					changed |= ImGui::Checkbox(loc.chkBrokenNavmeshes, &fNav);
					ImGui::SameLine();
					changed |= ImGui::Checkbox(loc.chkBrokenPortals, &fPort);
					ImGui::SameLine();
					changed |= ImGui::Checkbox(loc.chkPromptOnFinding, &promptOnFind);

					if (changed) {
						auto&            s = State();
						std::scoped_lock lock{ s.mutex };
						s.settings.show3DMarkers = showMarkers;
						s.settings.show3DLabels = showLabels;
						s.settings.showStatusBanner = showBanner;
						s.settings.promptOnFinding = promptOnFind;
						s.filterBrokenNavmesh = fNav;
						s.filterBrokenPortal = fPort;
					}

					const float clearBtnW = 34.0f;
					ImGui::SetNextItemWidth((std::max)(120.0f, ImGui::GetContentRegionAvail().x - clearBtnW - 8.0f));
					ImGui::InputTextWithHint("##FindingsSearch", loc.searchHint, a_cache.searchBuf, sizeof(a_cache.searchBuf));
					ImGui::SameLine();
					if (ImGui::Button("X##ClearSearch", ImVec2(clearBtnW, 0.0f))) {
						a_cache.searchBuf[0] = '\0';
					}
					const std::string_view searchNeedle{ a_cache.searchBuf };

					ImGui::Separator();

					// Rebuild cached filtered index list only when findings or filter criteria change.
					if (!a_cache.filterCacheValid ||
					    a_cache.filteredVersion != a_cache.findingsVersion ||
					    a_cache.filteredNav != fNav ||
					    a_cache.filteredPort != fPort ||
					    a_cache.filteredSearch != searchNeedle) {
						a_cache.filteredIndices.clear();
						a_cache.filteredIndices.reserve(a_cache.findings.size());
						for (std::size_t i = 0; i < a_cache.findings.size(); ++i) {
							const auto& f = a_cache.findings[i];
							if (f.kind == FindingKind::kBrokenNavmesh && !fNav) {
								continue;
							}
							if (f.kind == FindingKind::kBrokenPortal && !fPort) {
								continue;
							}
							if (!searchNeedle.empty()) {
								char formIdBuf[16]{};
								std::snprintf(formIdBuf, sizeof(formIdBuf), "0x%08X", f.navmeshFormId);
								const bool matches =
									VisualLogic::ContainsIgnoreCaseAscii(f.pluginName, searchNeedle) ||
									VisualLogic::ContainsIgnoreCaseAscii(f.cellDisplayName, searchNeedle) ||
									VisualLogic::ContainsIgnoreCaseAscii(f.reason, searchNeedle) ||
									VisualLogic::ContainsIgnoreCaseAscii(formIdBuf, searchNeedle);
								if (!matches) {
									continue;
								}
							}
							a_cache.filteredIndices.push_back(i);
						}
						a_cache.filteredVersion = a_cache.findingsVersion;
						a_cache.filteredNav = fNav;
						a_cache.filteredPort = fPort;
						a_cache.filteredSearch.assign(searchNeedle);
						a_cache.filterCacheValid = true;
					}

					const std::size_t visibleRowCount = a_cache.filteredIndices.size();
					const float       closeBtnW = (std::max)(100.0f, ImGui::CalcTextSize(loc.btnClose).x + 28.0f);

					if (a_cache.findings.empty()) {
						ImGui::Spacing();
						ImGui::TextDisabled("%s", loc.noFindings);
					} else {
						constexpr ImGuiTableFlags kTableFlags =
							ImGuiTableFlags_Borders |
							ImGuiTableFlags_RowBg |
							ImGuiTableFlags_Resizable |
							ImGuiTableFlags_ScrollY |
							ImGuiTableFlags_SizingStretchProp;

						// Font-scaled fixed column widths so all 10 languages fit crisply at 1080p, 1440p, and 4K.
						const float typeColW = (std::max)({
							ImGui::CalcTextSize(loc.colType).x,
							ImGui::CalcTextSize(loc.typeBrokenNavmesh).x,
							ImGui::CalcTextSize(loc.typeBrokenPortal).x
						}) + 22.0f;
						const float formColW = (std::max)(
							ImGui::CalcTextSize(loc.colFormId).x,
							ImGui::CalcTextSize("0xFFFFFFFF").x) + 22.0f;
						const float actionColW = (std::max)(
							ImGui::CalcTextSize(loc.colAction).x,
							ImGui::CalcTextSize(loc.btnTeleport).x) + 32.0f;

						const float footerReserve = ImGui::GetFrameHeightWithSpacing() + 14.0f;
						const float tableH = (std::max)(180.0f, ImGui::GetContentRegionAvail().y - footerReserve);
						if (ImGui::BeginTable("NavmeshFindingsTable", 6, kTableFlags, ImVec2(0.0f, tableH))) {
							ImGui::TableSetupScrollFreeze(0, 1);
							ImGui::TableSetupColumn(loc.colType, ImGuiTableColumnFlags_WidthFixed, typeColW);
							ImGui::TableSetupColumn(loc.colPlugin, ImGuiTableColumnFlags_WidthStretch, 1.2f);
							ImGui::TableSetupColumn(loc.colCell, ImGuiTableColumnFlags_WidthStretch, 1.1f);
							ImGui::TableSetupColumn(loc.colFormId, ImGuiTableColumnFlags_WidthFixed, formColW);
							ImGui::TableSetupColumn(loc.colReason, ImGuiTableColumnFlags_WidthStretch, 1.5f);
							ImGui::TableSetupColumn(loc.colAction, ImGuiTableColumnFlags_WidthFixed, actionColW);
							ImGui::TableHeadersRow();

							ImGuiListClipper clipper;
							clipper.Begin(static_cast<int>(a_cache.filteredIndices.size()));
							while (clipper.Step()) {
								for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
									const std::size_t i = a_cache.filteredIndices[static_cast<std::size_t>(row)];
									const auto&       f = a_cache.findings[i];

									char formIdBuf[16]{};
									std::snprintf(formIdBuf, sizeof(formIdBuf), "0x%08X", f.navmeshFormId);

									const bool isSelected = a_cache.activeIdx.has_value() && (*a_cache.activeIdx == i);
									const bool rowCanTeleport = CanTeleportToFinding(f);

									ImGui::TableNextRow();
									if (isSelected) {
										ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, IM_COL32(90, 72, 24, 95));
									}
									ImGui::PushID(static_cast<int>(i));

									ImGui::TableNextColumn();
									const char* typeLabel = (f.kind == FindingKind::kBrokenPortal) ? loc.typeBrokenPortal : loc.typeBrokenNavmesh;
									ImGui::PushStyleColor(
										ImGuiCol_Text,
										(f.kind == FindingKind::kBrokenPortal) ?
											ImVec4(1.00f, 0.78f, 0.28f, 1.00f) :
											ImVec4(1.00f, 0.42f, 0.38f, 1.00f));
									if (ImGui::Selectable(typeLabel, isSelected, ImGuiSelectableFlags_None)) {
										auto&            s = State();
										std::scoped_lock lock{ s.mutex };
										if (s.activeFindingIndex.has_value() && *s.activeFindingIndex == i) {
											s.activeFindingIndex.reset();
										} else {
											s.activeFindingIndex = i;
										}
									}
									ImGui::PopStyleColor();

									ImGui::TableNextColumn();
									ImGui::TextUnformatted(f.pluginName.empty() ? "<unknown>" : f.pluginName.c_str());

									ImGui::TableNextColumn();
									if (f.hasExteriorCoords) {
										ImGui::Text("%s (%d, %d)", f.cellDisplayName.empty() ? "<unnamed>" : f.cellDisplayName.c_str(), f.cellX, f.cellY);
									} else {
										ImGui::TextUnformatted(f.cellDisplayName.empty() ? "<unnamed>" : f.cellDisplayName.c_str());
									}

									ImGui::TableNextColumn();
									if (ImGui::Selectable(formIdBuf, false, ImGuiSelectableFlags_None)) {
										ImGui::SetClipboardText(formIdBuf);
									}

									ImGui::TableNextColumn();
									ImGui::TextUnformatted(f.reason.c_str());
									if (ImGui::IsItemHovered() && !f.reason.empty()) {
										ImGui::SetTooltip("%s", f.reason.c_str());
									}

									ImGui::TableNextColumn();
									ImGui::BeginDisabled(!rowCanTeleport);
									if (ImGui::SmallButton(loc.btnTeleport)) {
										DispatchTeleportForFindingIndex(i);
									}
									ImGui::EndDisabled();

									ImGui::PopID();
								}
							}
							ImGui::EndTable();
						}
					}

					ImGui::Spacing();
					const float returnBtnW = (std::max)(100.0f, ImGui::CalcTextSize(loc.btnReturn).x + 28.0f);
					const float rightClusterW = returnBtnW + closeBtnW + 10.0f;

					char hintBuf[192]{};
					std::snprintf(hintBuf, sizeof(hintBuf), loc.hintEscClose, a_cache.settings.toggleKeyName.c_str());
					ImGui::TextDisabled("%s   (%zu / %zu)", hintBuf, visibleRowCount, a_cache.findings.size());
					ImGui::SameLine((std::max)(20.0f, ImGui::GetWindowWidth() - rightClusterW - 20.0f));

					ImGui::BeginDisabled(!a_cache.hasReturnLocation);
					if (ImGui::Button(loc.btnReturn, ImVec2(returnBtnW, 0.0f))) {
						DispatchReturnToSavedLocation();
					}
					ImGui::EndDisabled();

					ImGui::SameLine(0.0f, 10.0f);
					if (ImGui::Button(loc.btnClose, ImVec2(closeBtnW, 0.0f))) {
						openFlag = false;
					}
				}
				const ImVec2 listPos = ImGui::GetWindowPos();
				const ImVec2 listSize = ImGui::GetWindowSize();
				if (VisualLogic::IsPointInsideRect(
						mousePos,
						{ listPos.x, listPos.y, listPos.x + listSize.x, listPos.y + listSize.y },
						2.0f)) {
					mouseOverUiWindow = true;
				}
				ImGui::End();

				if (!openFlag) {
					{
						auto&            s = State();
						std::scoped_lock lock{ s.mutex };
						s.overlayListOpen = false;
					}
					SetInteractiveModeActive(false);
				}
			}

			// 5. Render foreground cursor strictly on top of interactive panels so Skyrim's pre-ImGui
			//    Scaleform CursorMenu can never disappear behind the list, popup, or tooltips.
			if (a_interactiveNow) {
				bool skyrimCursorOpen = false;
				if (auto* ui = RE::UI::GetSingleton()) {
					skyrimCursorOpen = ui->IsMenuOpen(RE::CursorMenu::MENU_NAME);
				}
				const bool overAnyUi =
					mouseOverUiWindow ||
					io.WantCaptureMouse ||
					ImGui::IsAnyItemActive() ||
					ImGui::IsWindowHovered(
						ImGuiHoveredFlags_AnyWindow |
						ImGuiHoveredFlags_AllowWhenBlockedByPopup |
						ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
				const bool osCursorVisible = IsOsHardwareCursorShowing();
				if (VisualLogic::ShouldDrawForegroundCursor(
						a_interactiveNow,
						overAnyUi,
						skyrimCursorOpen,
						osCursorVisible,
						mousePos,
						io.DisplaySize.x,
						io.DisplaySize.y)) {
					DrawForegroundVectorCursor(io.MousePos, ImGui::GetFontSize());
				}
			}
		}

		void RenderFrameOnSwapChain(IDXGISwapChain* a_swapChain, bool a_preferBoundRtv) noexcept
		{
			if (!g_enabled.load(std::memory_order_acquire) || !a_swapChain) {
				return;
			}

			std::scoped_lock      imguiLock{ ImGuiMutex() };
			ScopedImGuiFrameGuard frameGuard{};

			if (g_imguiReady.load(std::memory_order_acquire)) {
				const bool deviceRemoved = g_device && FAILED(g_device->GetDeviceRemovedReason());
				const bool swapChainChanged = a_swapChain != g_gameSwapChain.load(std::memory_order_relaxed);
				if (deviceRemoved || swapChainChanged) {
					SKSE::log::warn(
						"NavmeshInfoCrashFix: D3D11 device/swapchain reset detected (removed={}, swapped={}); reinitializing Visual Debugger ImGui context.",
						deviceRemoved ? "true" : "false",
						swapChainChanged ? "true" : "false");
					ShutdownImGuiBackend();
					g_initPermanentlyFailed.store(false, std::memory_order_release);
				}
			}

			if (!g_imguiReady.load(std::memory_order_acquire)) {
				if (!InitImGui(a_swapChain)) {
					return;
				}
			}

			if (!g_imguiReady.load(std::memory_order_acquire) ||
			    a_swapChain != g_gameSwapChain.load(std::memory_order_relaxed)) {
				return;
			}

			const HWND hwnd = g_gameHwnd.load(std::memory_order_relaxed);
			RECT       clientRc{};
			const bool windowVisible = hwnd && !IsIconic(hwnd) && GetClientRect(hwnd, &clientRc) &&
			                           (clientRc.right - clientRc.left) > 0 &&
			                           (clientRc.bottom - clientRc.top) > 0;
			if (!windowVisible) {
				return;
			}

			auto& cache = RenderCache();
			SyncRenderSnapshot(cache);

			// Advance pending cross-cell teleport polling even when no overlay UI is drawn.
			if (cache.hasPendingTp && !g_teleportSnapQueued.exchange(true, std::memory_order_acq_rel)) {
				if (const auto* tasks = SKSE::GetTaskInterface()) {
					tasks->AddTask([]() {
						TryCompletePendingTeleportOnMainThread();
					});
				} else {
					g_teleportSnapQueued.store(false, std::memory_order_release);
				}
			}

			const bool interactiveNow = (cache.popupOpen || cache.listOpen) && !IsConsoleOrSystemMenuOpen();
			if (cache.wasInteractive && !interactiveNow) {
				compat::ClearStuckInputsCompat(ImGui::GetIO());
			}
			cache.wasInteractive = interactiveNow;
			SetInteractiveModeActive(interactiveNow);

			// Fast-path bypass: zero ImGui or D3D11 work when there is nothing to draw.
			const bool anythingToDraw =
				interactiveNow || (!cache.findings.empty() && IsPureGameplayRendering());
			if (!anythingToDraw || !g_context) {
				return;
			}

			Microsoft::WRL::ComPtr<ID3D11RenderTargetView> boundRtv;
			std::uint32_t                                  targetW = 0;
			std::uint32_t                                  targetH = 0;
			if (a_preferBoundRtv) {
				if (const auto boundExtent = QueryBoundRtvExtent(g_context.Get(), boundRtv)) {
					targetW = boundExtent->first;
					targetH = boundExtent->second;
				}
			}

			FrameRenderTarget fallbackTarget{};
			if (!boundRtv) {
				fallbackTarget = CreateFrameRenderTarget(a_swapChain);
				if (!fallbackTarget.rtv) {
					return;
				}
				boundRtv = fallbackTarget.rtv;
				targetW = fallbackTarget.width;
				targetH = fallbackTarget.height;
			}

			ImGui_ImplDX11_NewFrame();
			ImGui_ImplWin32_NewFrame();
			SyncSkyrimMenuCursorToImGui(ImGui::GetIO(), interactiveNow, targetW, targetH);
			ImGui::NewFrame();

			RenderUiWindows(cache, interactiveNow);

			ImGui::Render();

			// RAII backup/restore of all 8 MRTs + DSV (exception-safe, zero COM leaks).
			ScopedRenderTargetsGuard rtvGuard{ g_context.Get() };
			ID3D11RenderTargetView*  rtvRaw = boundRtv.Get();
			g_context->OMSetRenderTargets(1, &rtvRaw, nullptr);
			ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
		}

		HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
		{
			try {
				if (!g_nativeUiHookActive.load(std::memory_order_acquire) &&
				    (a_flags & DXGI_PRESENT_TEST) == 0) {
					RenderFrameOnSwapChain(a_swapChain, false);
				}
			} catch (...) {
			}

			if (const auto orig = g_origPresent.load(std::memory_order_relaxed)) {
				return orig(a_swapChain, a_syncInterval, a_flags);
			}
			return S_OK;
		}

		bool PatchSwapChainVtable(IDXGISwapChain* a_swapChain) noexcept
		{
			if (!a_swapChain) {
				return false;
			}
			void** vtable = *reinterpret_cast<void***>(a_swapChain);
			if (!vtable) {
				return false;
			}

			constexpr std::size_t kPresentIndex = 8;

			// Guard against self-recursion if Present is already patched.
			if (vtable[kPresentIndex] == reinterpret_cast<void*>(&Hook_Present)) {
				return true;
			}

			DWORD oldProt = 0;
			if (!VirtualProtect(&vtable[kPresentIndex], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
				return false;
			}

			g_origPresent.store(reinterpret_cast<PresentFn>(vtable[kPresentIndex]), std::memory_order_release);
			const void* prevPresent = InterlockedExchangePointer(&vtable[kPresentIndex], reinterpret_cast<void*>(&Hook_Present));
			if (prevPresent && prevPresent != reinterpret_cast<void*>(&Hook_Present)) {
				g_origPresent.store(reinterpret_cast<PresentFn>(const_cast<void*>(prevPresent)), std::memory_order_release);
			}

			DWORD dummy = 0;
			(void)VirtualProtect(&vtable[kPresentIndex], sizeof(void*), oldProt, &dummy);
			return true;
		}

		bool InstallD3D11Hook() noexcept
		{
			if (g_hookInstalled.exchange(true, std::memory_order_acq_rel)) {
				return true;
			}

			if (IDXGISwapChain* liveSwapChain = compat::GetSkyrimSwapChainCompat()) {
				g_expectedSwapChain.store(liveSwapChain, std::memory_order_release);
				if (PatchSwapChainVtable(liveSwapChain)) {
					SKSE::log::info("NavmeshInfoCrashFix: hooked live Skyrim IDXGISwapChain vtable for Visual Debugger.");
					return true;
				}
			}

			WNDCLASSEXW wc{};
			wc.cbSize = sizeof(wc);
			wc.lpfnWndProc = DefWindowProcW;
			wc.hInstance = GetModuleHandleW(nullptr);
			wc.lpszClassName = L"NICF_DummyDXGIWnd";
			RegisterClassExW(&wc);

			HWND dummyHwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
			if (!dummyHwnd) {
				UnregisterClassW(wc.lpszClassName, wc.hInstance);
				g_hookInstalled.store(false, std::memory_order_release);
				return false;
			}

			DXGI_SWAP_CHAIN_DESC sd{};
			sd.BufferCount = 1;
			sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			sd.OutputWindow = dummyHwnd;
			sd.SampleDesc.Count = 1;
			sd.Windowed = TRUE;
			sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

			Microsoft::WRL::ComPtr<IDXGISwapChain>      dummySc;
			Microsoft::WRL::ComPtr<ID3D11Device>        dummyDev;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> dummyCtx;
			D3D_FEATURE_LEVEL                           fl = D3D_FEATURE_LEVEL_11_0;

			bool ok = false;
			if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(
					nullptr,
					D3D_DRIVER_TYPE_HARDWARE,
					nullptr,
					0,
					&fl,
					1,
					D3D11_SDK_VERSION,
					&sd,
					&dummySc,
					&dummyDev,
					nullptr,
					&dummyCtx)) &&
			    dummySc) {
				ok = PatchSwapChainVtable(dummySc.Get());
			}

			dummySc.Reset();
			dummyCtx.Reset();
			dummyDev.Reset();
			DestroyWindow(dummyHwnd);
			UnregisterClassW(wc.lpszClassName, wc.hInstance);

			if (ok) {
				SKSE::log::info("NavmeshInfoCrashFix: hooked DXGI SwapChain vtable (fallback) for Visual Debugger.");
				return true;
			}

			SKSE::log::warn("NavmeshInfoCrashFix: failed to hook IDXGISwapChain; Visual Debugger disabled.");
			g_hookInstalled.store(false, std::memory_order_release);
			return false;
		}
	}

	void Configure(const VisualLogic::VisualDebuggerSettings& a_settings) noexcept
	{
		try {
			auto&            s = State();
			std::scoped_lock lock{ s.mutex };
			s.settings = a_settings;
			g_enabled.store(a_settings.enabled, std::memory_order_release);
		} catch (...) {
		}
	}

	bool IsEnabled() noexcept
	{
		return g_enabled.load(std::memory_order_acquire);
	}

	void SetNativeUiHookActive(bool a_active) noexcept
	{
		g_nativeUiHookActive.store(a_active, std::memory_order_release);
	}

	void OnRenderScreenspaceUi() noexcept
	{
		if (!g_enabled.load(std::memory_order_acquire) ||
		    !g_dataLoadedReady.load(std::memory_order_acquire) ||
		    !g_nativeUiHookActive.load(std::memory_order_acquire) ||
		    t_inRenderScreenspaceUi) {
			return;
		}

		try {
			ScopedUiRenderGuard uiGuard{};
			if (IDXGISwapChain* liveSwapChain = compat::GetSkyrimSwapChainCompat()) {
				g_expectedSwapChain.store(liveSwapChain, std::memory_order_release);
				RenderFrameOnSwapChain(liveSwapChain, true);
			}
		} catch (...) {
		}
	}

	void OnDataLoaded() noexcept
	{
		try {
			const std::string      skyrimLang = DetectSkyrimLanguageString();
			bool                   shouldEnable = false;
			std::string            langSetting;
			Localization::Language resolved = Localization::Language::kEnglish;
			{
				auto&            s = State();
				std::scoped_lock lock{ s.mutex };
				shouldEnable = s.settings.enabled;
				langSetting = s.settings.languageSetting;
				resolved = Localization::ResolveLanguage(langSetting, skyrimLang);
				s.language = resolved;
			}

			SKSE::log::info(
				"NavmeshInfoCrashFix: Visual Debugger config (bEnabled={}, sLanguage='{}', Skyrim='{}' -> resolved={}).",
				shouldEnable ? "true" : "false",
				langSetting,
				skyrimLang.empty() ? "<undetected>" : skyrimLang,
				Localization::LanguageCodeName(resolved));

			if (shouldEnable) {
				if (auto* ui = RE::UI::GetSingleton()) {
					if (!g_overlayMenuRegistered.exchange(true, std::memory_order_acq_rel)) {
						ui->Register(OverlayPauseMenu::kMenuName, OverlayPauseMenu::Creator);
						SKSE::log::info("NavmeshInfoCrashFix: registered modal pause menu '{}' for Visual Debugger.", OverlayPauseMenu::kMenuName);
					}
				}
				if (auto* inputMgr = RE::BSInputDeviceManager::GetSingleton()) {
					if (!g_bsInputRegistered.exchange(true, std::memory_order_acq_rel)) {
						inputMgr->AddEventSink(&NativeMouseInputSink::GetSingleton());
					}
				}
				g_dataLoadedReady.store(true, std::memory_order_release);
				if (g_nativeUiHookActive.load(std::memory_order_acquire)) {
					SKSE::log::info("NavmeshInfoCrashFix: Visual Debugger rendering via native MenuManager::Render HUD pass (FrameGen-safe).");
				} else {
					(void)InstallD3D11Hook();
				}
			}
		} catch (...) {
		}
	}

	void OnLoadTransition() noexcept
	{
		try {
			g_loadTransitionStartMs.store(SteadyNowMs(), std::memory_order_release);
			g_inLoadTransition.store(true, std::memory_order_release);
			{
				auto&            s = State();
				std::scoped_lock lock{ s.mutex };
				s.popupOpen = false;
				s.overlayListOpen = false;
				s.pendingTeleport.active = false;
				s.returnLocation = {};
				// Keep popupPending intact so startup summary popup survives MainMenu -> Save Load!
			}
			SetInteractiveModeActive(false);
		} catch (...) {
		}
	}

	void OnPostLoadGame() noexcept
	{
		g_inLoadTransition.store(false, std::memory_order_release);
	}

	void OnMenuOpenClose(const RE::MenuOpenCloseEvent* a_event) noexcept
	{
		if (!a_event) {
			return;
		}
		if (a_event->menuName == RE::LoadingMenu::MENU_NAME) {
			if (a_event->opening) {
				g_loadTransitionStartMs.store(SteadyNowMs(), std::memory_order_release);
			}
			g_inLoadTransition.store(a_event->opening, std::memory_order_release);
			bool shouldCompleteNow = false;
			{
				auto&            s = State();
				std::scoped_lock lock{ s.mutex };
				if (s.pendingTeleport.active) {
					if (a_event->opening) {
						s.pendingTeleport.loadingMenuSeen = true;
					} else {
						s.pendingTeleport.loadingMenuSeen = true;
						shouldCompleteNow = true;
					}
				}
			}
			if (shouldCompleteNow) {
				if (const auto* tasks = SKSE::GetTaskInterface()) {
					tasks->AddTask([]() {
						TryCompletePendingTeleportOnMainThread();
					});
				}
			}
		} else if (!a_event->opening && a_event->menuName == OverlayPauseMenu::kMenuName) {
			// If Skyrim externally closed our pause menu (e.g. console coc / menu reset), mirror closed state cleanly.
			{
				auto&            s = State();
				std::scoped_lock lock{ s.mutex };
				s.popupOpen = false;
				s.overlayListOpen = false;
			}
			g_interactiveInputLocked.store(false, std::memory_order_release);
			if (auto* ctrl = RE::ControlMap::GetSingleton()) {
				if (g_textInputAllowed.exchange(false, std::memory_order_acq_rel)) {
					compat::SetAllowTextInputCompat(ctrl, false);
				}
				compat::ToggleControlsCompat(ctrl, 0u, false, g_savedDisabledControlsMask);
			}
		} else if ((!a_event->opening && a_event->menuName == RE::MainMenu::MENU_NAME) ||
		           (a_event->opening && a_event->menuName == RE::HUDMenu::MENU_NAME)) {
			g_inLoadTransition.store(false, std::memory_order_release);
		}
	}

	void RecordGeometrySnapshot(
		std::uint32_t                        a_navmeshFormId,
		const VisualLogic::GeometrySnapshot& a_geom) noexcept
	{
		if (a_navmeshFormId == 0 || (!a_geom.hasBounds && !a_geom.hasTriangle)) {
			return;
		}
		try {
			auto&            s = State();
			std::scoped_lock lock{ s.mutex };
			if (s.geometryByNavmesh.size() < 2048) {
				s.geometryByNavmesh[a_navmeshFormId] = a_geom;
			}
		} catch (...) {
		}
	}

	void EraseGeometrySnapshot(std::uint32_t a_navmeshFormId) noexcept
	{
		if (a_navmeshFormId == 0) {
			return;
		}
		try {
			auto&            s = State();
			std::scoped_lock lock{ s.mutex };
			s.geometryByNavmesh.erase(a_navmeshFormId);
		} catch (...) {
		}
	}

	void RegisterBrokenNavmeshFinding(FindingRecord a_record, bool a_isStartupPhase) noexcept
	{
		try {
			auto&            s = State();
			std::scoped_lock lock{ s.mutex };

			// Always prefer pre-neutralization geometry snapshot if one was recorded during LoadNVNM/Pass 1.
			if (const auto it = s.geometryByNavmesh.find(a_record.navmeshFormId); it != s.geometryByNavmesh.end()) {
				a_record.geometry = it->second;
				s.geometryByNavmesh.erase(it);
			}

			for (const auto& existing : s.findings) {
				if (existing.kind == FindingKind::kBrokenNavmesh && existing.navmeshFormId == a_record.navmeshFormId) {
					return;
				}
			}

			if (s.findings.size() >= kMaxStoredFindings) {
				return;
			}
			const std::size_t newIdx = s.findings.size();
			s.findings.push_back(std::move(a_record));
			++s.findingsVersion;

			if (!a_isStartupPhase && s.settings.enabled && s.settings.promptOnFinding && !s.popupOpen) {
				s.popupIsStartupSummary = false;
				s.popupTargetIndex = newIdx;
				s.popupPending = true;
			}
		} catch (...) {
		}
	}

	void RegisterBrokenPortalFinding(FindingRecord a_record, bool a_isStartupPhase) noexcept
	{
		try {
			auto&            s = State();
			std::scoped_lock lock{ s.mutex };

			for (const auto& existing : s.findings) {
				if (existing.kind == FindingKind::kBrokenPortal &&
				    existing.navmeshFormId == a_record.navmeshFormId &&
				    existing.sourceTriangle == a_record.sourceTriangle &&
				    existing.portalEdgeIndex == a_record.portalEdgeIndex) {
					return;
				}
			}

			if (s.findings.size() >= kMaxStoredFindings) {
				return;
			}
			const std::size_t newIdx = s.findings.size();
			s.findings.push_back(std::move(a_record));
			++s.findingsVersion;

			if (!a_isStartupPhase &&
			    s.settings.enabled &&
			    s.settings.promptOnFinding &&
			    s.settings.promptOnRepairedPortals &&
			    !s.popupOpen) {
				s.popupIsStartupSummary = false;
				s.popupTargetIndex = newIdx;
				s.popupPending = true;
			}
		} catch (...) {
		}
	}

	void OnStartupScanComplete(std::size_t a_brokenNavmeshCount, std::size_t a_repairedPortalCount) noexcept
	{
		if (a_brokenNavmeshCount == 0 && a_repairedPortalCount == 0) {
			return;
		}
		try {
			auto&            s = State();
			std::scoped_lock lock{ s.mutex };
			if (!s.settings.enabled || !s.settings.promptOnFinding || s.findings.empty()) {
				return;
			}
			// Do not interrupt regular gameplay with a modal teleport confirmation when only benign
			// cross-mesh portal links were auto-repaired (unless bPromptOnRepairedPortals = true).
			if (a_brokenNavmeshCount == 0 && !s.settings.promptOnRepairedPortals) {
				return;
			}

			// Prefer the highest-value inspectable finding: Broken NavMesh with 3D geometry > Portal with 3D geometry > any teleportable finding.
			std::size_t bestIdx = 0;
			int         bestRank = -1;
			for (std::size_t i = 0; i < s.findings.size(); ++i) {
				const auto& rec = s.findings[i];
				if (!CanTeleportToFinding(rec)) {
					continue;
				}
				const bool hasGeom = rec.geometry.hasTriangle || rec.geometry.hasBounds;
				int        rank = 1;
				if (hasGeom && rec.kind == FindingKind::kBrokenNavmesh) {
					rank = 3;
				} else if (hasGeom) {
					rank = 2;
				}
				if (rank > bestRank) {
					bestRank = rank;
					bestIdx = i;
					if (bestRank == 3) {
						break;
					}
				}
			}

			s.popupIsStartupSummary = (s.findings.size() > 1);
			s.popupTargetIndex = bestIdx;
			s.popupSummaryBrokenCount = a_brokenNavmeshCount;
			s.popupSummaryPortalCount = a_repairedPortalCount;
			s.popupPending = true;
		} catch (...) {
		}
	}
}
