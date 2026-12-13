#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace NavmeshInfoCrashFix::Localization
{
	enum class Language : std::uint8_t
	{
		kEnglish = 0,
		kGerman,
		kFrench,
		kSpanish,
		kItalian,
		kRussian,
		kPolish,
		kJapanese,
		kChineseSimplified,
		kChineseTraditional
	};

	namespace detail
	{
		[[nodiscard]] constexpr std::string_view Trim(std::string_view a_sv) noexcept
		{
			while (!a_sv.empty() && (a_sv.front() == ' ' || a_sv.front() == '\t' || a_sv.front() == '\r' || a_sv.front() == '\n')) {
				a_sv.remove_prefix(1);
			}
			while (!a_sv.empty() && (a_sv.back() == ' ' || a_sv.back() == '\t' || a_sv.back() == '\r' || a_sv.back() == '\n')) {
				a_sv.remove_suffix(1);
			}
			return a_sv;
		}

		[[nodiscard]] constexpr char ToLowerAscii(char a_ch) noexcept
		{
			return (a_ch >= 'A' && a_ch <= 'Z') ? static_cast<char>(a_ch - 'A' + 'a') : a_ch;
		}

		[[nodiscard]] constexpr bool EqualsIgnoreCaseAscii(std::string_view a_lhs, std::string_view a_rhs) noexcept
		{
			if (a_lhs.size() != a_rhs.size()) {
				return false;
			}
			for (std::size_t i = 0; i < a_lhs.size(); ++i) {
				if (ToLowerAscii(a_lhs[i]) != ToLowerAscii(a_rhs[i])) {
					return false;
				}
			}
			return true;
		}

		[[nodiscard]] constexpr bool StartsWithIgnoreCaseAscii(std::string_view a_text, std::string_view a_prefix) noexcept
		{
			if (a_prefix.size() > a_text.size()) {
				return false;
			}
			return EqualsIgnoreCaseAscii(a_text.substr(0, a_prefix.size()), a_prefix);
		}
	}

	[[nodiscard]] constexpr std::string_view LanguageCodeName(Language a_lang) noexcept
	{
		switch (a_lang) {
		case Language::kEnglish:
			return "English";
		case Language::kGerman:
			return "German";
		case Language::kFrench:
			return "French";
		case Language::kSpanish:
			return "Spanish";
		case Language::kItalian:
			return "Italian";
		case Language::kRussian:
			return "Russian";
		case Language::kPolish:
			return "Polish";
		case Language::kJapanese:
			return "Japanese";
		case Language::kChineseSimplified:
			return "Chinese (Simplified)";
		case Language::kChineseTraditional:
			return "Chinese (Traditional)";
		default:
			return "English";
		}
	}

	/**
	 * Parses a Skyrim `sLanguage:General` value or INI language override into Language.
	 * Returns std::nullopt if unrecognized.
	 */
	[[nodiscard]] constexpr std::optional<Language> ParseLanguageName(std::string_view a_name) noexcept
	{
		const auto t = detail::Trim(a_name);
		if (t.empty()) {
			return std::nullopt;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "english") || detail::EqualsIgnoreCaseAscii(t, "en") ||
		    detail::StartsWithIgnoreCaseAscii(t, "en-") || detail::StartsWithIgnoreCaseAscii(t, "en_")) {
			return Language::kEnglish;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "german") || detail::EqualsIgnoreCaseAscii(t, "deutsch") ||
		    detail::EqualsIgnoreCaseAscii(t, "de") || detail::StartsWithIgnoreCaseAscii(t, "de-") ||
		    detail::StartsWithIgnoreCaseAscii(t, "de_")) {
			return Language::kGerman;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "french") || detail::EqualsIgnoreCaseAscii(t, "francais") ||
		    t == "français" || detail::EqualsIgnoreCaseAscii(t, "fr") ||
		    detail::StartsWithIgnoreCaseAscii(t, "fr-") || detail::StartsWithIgnoreCaseAscii(t, "fr_")) {
			return Language::kFrench;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "spanish") || detail::EqualsIgnoreCaseAscii(t, "espanol") ||
		    t == "español" || detail::EqualsIgnoreCaseAscii(t, "es") ||
		    detail::StartsWithIgnoreCaseAscii(t, "es-") || detail::StartsWithIgnoreCaseAscii(t, "es_")) {
			return Language::kSpanish;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "italian") || detail::EqualsIgnoreCaseAscii(t, "italiano") ||
		    detail::EqualsIgnoreCaseAscii(t, "it") || detail::StartsWithIgnoreCaseAscii(t, "it-") ||
		    detail::StartsWithIgnoreCaseAscii(t, "it_")) {
			return Language::kItalian;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "russian") || t == "русский" ||
		    detail::EqualsIgnoreCaseAscii(t, "ru") || detail::StartsWithIgnoreCaseAscii(t, "ru-") ||
		    detail::StartsWithIgnoreCaseAscii(t, "ru_")) {
			return Language::kRussian;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "polish") || detail::EqualsIgnoreCaseAscii(t, "polski") ||
		    detail::EqualsIgnoreCaseAscii(t, "pl") || detail::StartsWithIgnoreCaseAscii(t, "pl-") ||
		    detail::StartsWithIgnoreCaseAscii(t, "pl_")) {
			return Language::kPolish;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "japanese") || t == "日本語" ||
		    detail::EqualsIgnoreCaseAscii(t, "ja") || detail::EqualsIgnoreCaseAscii(t, "jp") ||
		    detail::StartsWithIgnoreCaseAscii(t, "ja-") || detail::StartsWithIgnoreCaseAscii(t, "ja_")) {
			return Language::kJapanese;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "tchinese") || detail::EqualsIgnoreCaseAscii(t, "cht") ||
		    detail::EqualsIgnoreCaseAscii(t, "traditionalchinese") || detail::EqualsIgnoreCaseAscii(t, "zh-tw") ||
		    detail::EqualsIgnoreCaseAscii(t, "zh_tw") || detail::EqualsIgnoreCaseAscii(t, "zh-hk") ||
		    detail::EqualsIgnoreCaseAscii(t, "zh-hant") || t == "繁體中文") {
			return Language::kChineseTraditional;
		}
		if (detail::EqualsIgnoreCaseAscii(t, "chinese") || detail::EqualsIgnoreCaseAscii(t, "schinese") ||
		    detail::EqualsIgnoreCaseAscii(t, "chs") || detail::EqualsIgnoreCaseAscii(t, "simplifiedchinese") ||
		    detail::EqualsIgnoreCaseAscii(t, "zh") || detail::StartsWithIgnoreCaseAscii(t, "zh-") ||
		    detail::StartsWithIgnoreCaseAscii(t, "zh_") || t == "简体中文") {
			return Language::kChineseSimplified;
		}
		return std::nullopt;
	}

	/**
	 * Resolves active UI language: explicit INI override (if not "auto") -> Skyrim's `sLanguage:General` -> English fallback.
	 */
	[[nodiscard]] constexpr Language ResolveLanguage(
		std::string_view a_iniOverride,
		std::string_view a_skyrimLanguage) noexcept
	{
		const auto trimmedOverride = detail::Trim(a_iniOverride);
		if (!trimmedOverride.empty() && !detail::EqualsIgnoreCaseAscii(trimmedOverride, "auto")) {
			return ParseLanguageName(trimmedOverride).value_or(Language::kEnglish);
		}
		return ParseLanguageName(a_skyrimLanguage).value_or(Language::kEnglish);
	}

	struct UiStrings
	{
		const char* bannerSingle;       // "%zu issue found | %s for Overlay"
		const char* bannerPlural;       // "%zu issues found | %s for Overlay"
		const char* popupTitle;
		const char* popupHeaderSingle;
		const char* popupHeaderMulti;
		const char* popupDetailCell;
		const char* popupDetailPlugin;
		const char* popupDetailReason;
		const char* popupSummaryCounts; // "%zu broken NavMesh(es), %zu broken portal(s)"
		const char* popupQuestion;
		const char* btnYesTeleport;
		const char* btnOpenList;        // "Open List (%s)"
		const char* btnCancel;
		const char* listTitle;
		const char* chkShow3DMarkers;
		const char* chkShow3DLabels;
		const char* chkShowBanner;
		const char* chkBrokenNavmeshes;
		const char* chkBrokenPortals;
		const char* chkPromptOnFinding;
		const char* colType;
		const char* colPlugin;
		const char* colCell;
		const char* colFormId;
		const char* colReason;
		const char* colAction;
		const char* typeBrokenNavmesh;
		const char* typeBrokenPortal;
		const char* btnTeleport;
		const char* btnClose;
		const char* noFindings;
		const char* labelBrokenNavmesh;
		const char* labelBrokenPortal;
		const char* labelEdgeTarget;    // "Edge %u -> Triangle %u (0x%08X)"
		const char* labelCellPrefix;
		const char* hudTeleporting;
		const char* hudTeleportUnavailable;
		const char* hintEscClose;
		const char* searchHint;
		const char* btnReturn;
		const char* hudReturning;
	};

	[[nodiscard]] inline const UiStrings& GetStrings(Language a_lang) noexcept
	{
		static constexpr UiStrings kEnglish{
			"NavmeshInfoCrashFix: %zu issue found | %s for Overlay",
			"NavmeshInfoCrashFix: %zu issues found | %s for Overlay",
			"NavmeshInfoCrashFix v2.1.1 - Visual Debugger",
			"Broken NavMesh / Portal Detected!",
			"Broken NavMeshes / Portals Detected!",
			"Cell:",
			"Plugin:",
			"Issue:",
			"Safeguarded %zu broken NavMesh(es) and repaired %zu broken portal link(s).",
			"Do you want to teleport directly to this location to inspect it?",
			"Yes (Teleport)",
			"Open List (%s)",
			"Cancel",
			"NavmeshInfoCrashFix - Visual Debugger",
			"3D Markers",
			"3D Labels",
			"Status Banner",
			"Broken NavMeshes",
			"Broken Portals",
			"Popup on Finding",
			"Type",
			"Plugin",
			"Cell",
			"FormID",
			"Reason",
			"Action",
			"NavMesh",
			"Portal",
			"Teleport",
			"Close",
			"No broken NavMeshes or portals recorded in this session.",
			"NavmeshInfoCrashFix: Broken NavMesh",
			"NavmeshInfoCrashFix: Broken Portal",
			"Edge %u -> Target Tri %u (0x%08X)",
			"Cell:",
			"NavmeshInfoCrashFix: Teleporting to defect location...",
			"NavmeshInfoCrashFix: Cannot teleport (cell/coordinates unavailable).",
			"ESC or %s to close",
			"Filter (plugin, cell, FormID, reason)...",
			"Return",
			"NavmeshInfoCrashFix: Returning to previous location..."
		};

		static constexpr UiStrings kGerman{
			"NavmeshInfoCrashFix: %zu Fehler gefunden | %s für Overlay-Menü",
			"NavmeshInfoCrashFix: %zu Fehler gefunden | %s für Overlay-Menü",
			"NavmeshInfoCrashFix v2.1.1 - Visual Debugger",
			"Defektes NavMesh / Portal gefunden!",
			"Defekte NavMeshes / Portale gefunden!",
			"Zelle:",
			"Plugin:",
			"Fehler:",
			"%zu defekte NavMesh(es) abgesichert und %zu kaputte Portal-Kante(n) repariert.",
			"Möchtest du dich direkt dorthin teleportieren, um die Stelle zu inspizieren?",
			"Ja (Teleportieren)",
			"Liste öffnen (%s)",
			"Abbrechen",
			"NavmeshInfoCrashFix - Visual Debugger",
			"3D-Markierungen",
			"3D-Labels",
			"Status-Banner",
			"Defekte NavMeshes",
			"Kaputte Portale",
			"Popup bei Fund",
			"Typ",
			"Plugin",
			"Zelle",
			"FormID",
			"Grund",
			"Aktion",
			"NavMesh",
			"Portal",
			"Teleportieren",
			"Schließen",
			"Keine defekten NavMeshes oder Portale in dieser Sitzung gefunden.",
			"NavmeshInfoCrashFix: Defektes NavMesh",
			"NavmeshInfoCrashFix: Kaputtes Portal",
			"Kante %u -> Ziel-Dreieck %u (0x%08X)",
			"Zelle:",
			"NavmeshInfoCrashFix: Teleportiere zur fehlerhaften Stelle...",
			"NavmeshInfoCrashFix: Teleport nicht möglich (Zelle/Koordinaten fehlen).",
			"ESC oder %s zum Schließen",
			"Filter (Plugin, Zelle, FormID, Grund)...",
			"Zurück",
			"NavmeshInfoCrashFix: Kehre zur vorherigen Position zurück..."
		};

		static constexpr UiStrings kFrench{
			"NavmeshInfoCrashFix : %zu erreur détectée | %s pour le menu",
			"NavmeshInfoCrashFix : %zu erreurs détectées | %s pour le menu",
			"NavmeshInfoCrashFix v2.1.1 - Débogueur visuel",
			"NavMesh / Portail défectueux détecté !",
			"NavMeshes / Portails défectueux détectés !",
			"Cellule :",
			"Plugin :",
			"Erreur :",
			"%zu NavMesh(es) défectueux sécurisés et %zu portail(s) cassé(s) réparé(s).",
			"Voulez-vous vous téléporter directement à cet endroit pour l'inspecter ?",
			"Oui (Téléporter)",
			"Ouvrir la liste (%s)",
			"Annuler",
			"NavmeshInfoCrashFix - Débogueur visuel",
			"Marqueurs 3D",
			"Étiquettes 3D",
			"Bannière d'état",
			"NavMeshes cassés",
			"Portails cassés",
			"Fenêtre à la détection",
			"Type",
			"Plugin",
			"Cellule",
			"FormID",
			"Raison",
			"Action",
			"NavMesh",
			"Portail",
			"Téléporter",
			"Fermer",
			"Aucun NavMesh ou portail défectueux enregistré dans cette session.",
			"NavmeshInfoCrashFix : NavMesh défectueux",
			"NavmeshInfoCrashFix : Portail défectueux",
			"Arête %u -> Triangle cible %u (0x%08X)",
			"Cellule :",
			"NavmeshInfoCrashFix : Téléportation vers l'erreur...",
			"NavmeshInfoCrashFix : Téléportation impossible (cellule/coordonnées manquantes).",
			"ÉCHAP ou %s pour fermer",
			"Filtrer (plugin, cellule, FormID, raison)...",
			"Retour",
			"NavmeshInfoCrashFix : Retour à la position précédente..."
		};

		static constexpr UiStrings kSpanish{
			"NavmeshInfoCrashFix: %zu error detectado | %s para el menú",
			"NavmeshInfoCrashFix: %zu errores detectados | %s para el menú",
			"NavmeshInfoCrashFix v2.1.1 - Depurador visual",
			"¡NavMesh / Portal defectuoso detectado!",
			"¡NavMeshes / Portales defectuosos detectados!",
			"Celda:",
			"Plugin:",
			"Error:",
			"%zu NavMesh(es) defectuosos protegidos y %zu enlace(s) de portal reparado(s).",
			"¿Deseas teletransportarte directamente a este lugar para inspeccionarlo?",
			"Sí (Teletransportar)",
			"Abrir lista (%s)",
			"Cancelar",
			"NavmeshInfoCrashFix - Depurador visual",
			"Marcadores 3D",
			"Etiquetas 3D",
			"Barra de estado",
			"NavMeshes rotos",
			"Portales rotos",
			"Ventana al detectar",
			"Tipo",
			"Plugin",
			"Celda",
			"FormID",
			"Motivo",
			"Acción",
			"NavMesh",
			"Portal",
			"Teletransportar",
			"Cerrar",
			"No se han registrado NavMeshes ni portales rotos en esta sesión.",
			"NavmeshInfoCrashFix: NavMesh roto",
			"NavmeshInfoCrashFix: Portal roto",
			"Borde %u -> Triángulo %u (0x%08X)",
			"Celda:",
			"NavmeshInfoCrashFix: Teletransportando al error...",
			"NavmeshInfoCrashFix: No se puede teletransportar (sin celda/coordenadas).",
			"ESC o %s para cerrar",
			"Filtrar (plugin, celda, FormID, motivo)...",
			"Volver",
			"NavmeshInfoCrashFix: Volviendo a la ubicación anterior..."
		};

		static constexpr UiStrings kItalian{
			"NavmeshInfoCrashFix: %zu errore rilevato | %s per il menu",
			"NavmeshInfoCrashFix: %zu errori rilevati | %s per il menu",
			"NavmeshInfoCrashFix v2.1.1 - Debugger visivo",
			"NavMesh / Portale danneggiato rilevato!",
			"NavMesh / Portali danneggiati rilevati!",
			"Cella:",
			"Plugin:",
			"Errore:",
			"%zu NavMesh danneggiati messi in sicurezza e %zu portali riparati.",
			"Vuoi teletrasportarti direttamente in questo punto per ispezionarlo?",
			"Sì (Teletrasporta)",
			"Apri lista (%s)",
			"Annulla",
			"NavmeshInfoCrashFix - Debugger visivo",
			"Indicatori 3D",
			"Etichette 3D",
			"Banner di stato",
			"NavMesh danneggiati",
			"Portali danneggiati",
			"Avviso al rilevamento",
			"Tipo",
			"Plugin",
			"Cella",
			"FormID",
			"Motivo",
			"Azione",
			"NavMesh",
			"Portale",
			"Teletrasporta",
			"Chiudi",
			"Nessun NavMesh o portale danneggiato rilevato in questa sessione.",
			"NavmeshInfoCrashFix: NavMesh danneggiato",
			"NavmeshInfoCrashFix: Portale danneggiato",
			"Bordo %u -> Triangolo %u (0x%08X)",
			"Cella:",
			"NavmeshInfoCrashFix: Teletrasporto verso il punto dell'errore...",
			"NavmeshInfoCrashFix: Impossibile teletrasportarsi (cella/coordinate mancanti).",
			"ESC o %s per chiudere",
			"Filtra (plugin, cella, FormID, motivo)...",
			"Indietro",
			"NavmeshInfoCrashFix: Ritorno alla posizione precedente..."
		};

		static constexpr UiStrings kRussian{
			"NavmeshInfoCrashFix: найдена %zu ошибка | %s для меню",
			"NavmeshInfoCrashFix: найдено %zu ошибок | %s для меню",
			"NavmeshInfoCrashFix v2.1.1 - Визуальный отладчик",
			"Обнаружен повреждённый NavMesh / портал!",
			"Обнаружены повреждённые NavMesh / порталы!",
			"Ячейка:",
			"Плагин:",
			"Ошибка:",
			"Изолировано NavMesh: %zu, исправлено порталов: %zu.",
			"Телепортироваться прямо к этому месту для осмотра?",
			"Да (Телепорт)",
			"Открыть список (%s)",
			"Отмена",
			"NavmeshInfoCrashFix - Визуальный отладчик",
			"3D-маркеры",
			"3D-подписи",
			"Баннер статуса",
			"Сломанные NavMesh",
			"Сломанные порталы",
			"Окно при находке",
			"Тип",
			"Плагин",
			"Ячейка",
			"FormID",
			"Причина",
			"Действие",
			"NavMesh",
			"Портал",
			"Телепорт",
			"Закрыть",
			"В этой сессии повреждённых NavMesh или порталов не найдено.",
			"NavmeshInfoCrashFix: Повреждённый NavMesh",
			"NavmeshInfoCrashFix: Повреждённый портал",
			"Ребро %u -> Треуг. %u (0x%08X)",
			"Ячейка:",
			"NavmeshInfoCrashFix: Телепортация к месту ошибки...",
			"NavmeshInfoCrashFix: Телепортация невозможна (нет ячейки/координат).",
			"ESC или %s для закрытия",
			"Фильтр (плагин, ячейка, FormID, причина)...",
			"Назад",
			"NavmeshInfoCrashFix: Возвращение на прежнюю позицию..."
		};

		static constexpr UiStrings kPolish{
			"NavmeshInfoCrashFix: wykryto %zu błąd | %s aby otworzyć menu",
			"NavmeshInfoCrashFix: wykryto %zu błędów | %s aby otworzyć menu",
			"NavmeshInfoCrashFix v2.1.1 - Debugger wizualny",
			"Wykryto uszkodzony NavMesh / portal!",
			"Wykryto uszkodzone NavMeshe / portale!",
			"Komórka:",
			"Wtyczka:",
			"Błąd:",
			"Zabezpieczono %zu uszkodzonych NavMeshy i naprawiono %zu portali.",
			"Czy chcesz teleportować się bezpośrednio w to miejsce, aby je sprawdzić?",
			"Tak (Teleportuj)",
			"Otwórz listę (%s)",
			"Anuluj",
			"NavmeshInfoCrashFix - Debugger wizualny",
			"Znaczniki 3D",
			"Etykiety 3D",
			"Pasek statusu",
			"Uszkodzone NavMeshe",
			"Uszkodzone portale",
			"Okno po wykryciu",
			"Typ",
			"Wtyczka",
			"Komórka",
			"FormID",
			"Powód",
			"Akcja",
			"NavMesh",
			"Portal",
			"Teleportuj",
			"Zamknij",
			"Nie wykryto uszkodzonych NavMeshy ani portali w tej sesji.",
			"NavmeshInfoCrashFix: Uszkodzony NavMesh",
			"NavmeshInfoCrashFix: Uszkodzony portal",
			"Krawędź %u -> Trójkąt %u (0x%08X)",
			"Komórka:",
			"NavmeshInfoCrashFix: Teleportowanie do miejsca błędu...",
			"NavmeshInfoCrashFix: Nie można teleportować (brak komórki/współrzędnych).",
			"ESC lub %s aby zamknąć",
			"Filtruj (wtyczka, komórka, FormID, powód)...",
			"Powrót",
			"NavmeshInfoCrashFix: Powrót do poprzedniej pozycji..."
		};

		static constexpr UiStrings kJapanese{
			"NavmeshInfoCrashFix: %zu 件の不具合を検出 | %s でオーバーレイ表示",
			"NavmeshInfoCrashFix: %zu 件の不具合を検出 | %s でオーバーレイ表示",
			"NavmeshInfoCrashFix v2.1.1 - ビジュアルデバッガー",
			"破損した NavMesh / ポータルを検出しました！",
			"破損した NavMesh / ポータルを検出しました！",
			"セル:",
			"プラグイン:",
			"内容:",
			"破損 NavMesh %zu 件を保護し、破損ポータル %zu 件を修復しました。",
			"この場所へ直接テレポートして確認しますか？",
			"はい (テレポート)",
			"一覧を開く (%s)",
			"キャンセル",
			"NavmeshInfoCrashFix - ビジュアルデバッガー",
			"3D マーカー",
			"3D ラベル",
			"ステータス表示",
			"破損 NavMesh",
			"破損ポータル",
			"検出時に確認表示",
			"種類",
			"プラグイン",
			"セル",
			"FormID",
			"原因",
			"操作",
			"NavMesh",
			"ポータル",
			"テレポート",
			"閉じる",
			"このセッションでは破損した NavMesh やポータルは検出されていません。",
			"NavmeshInfoCrashFix: 破損 NavMesh",
			"NavmeshInfoCrashFix: 破損ポータル",
			"辺 %u -> 三角形 %u (0x%08X)",
			"セル:",
			"NavmeshInfoCrashFix: 不具合箇所へテレポートしています...",
			"NavmeshInfoCrashFix: テレポートできません（セル/座標不明）。",
			"ESC または %s で閉じる",
			"絞り込み (プラグイン・セル・FormID・原因)...",
			"元の場所へ戻る",
			"NavmeshInfoCrashFix: 元の場所へ戻っています..."
		};

		static constexpr UiStrings kChineseSimplified{
			"NavmeshInfoCrashFix: 发现 %zu 处错误 | 按 %s 打开菜单",
			"NavmeshInfoCrashFix: 发现 %zu 处错误 | 按 %s 打开菜单",
			"NavmeshInfoCrashFix v2.1.1 - 可视化调试器",
			"检测到损坏的 NavMesh / 传送门！",
			"检测到多处损坏的 NavMesh / 传送门！",
			"区域:",
			"插件:",
			"错误:",
			"已隔离 %zu 个损坏的 NavMesh，并修复 %zu 条损坏的传送门边缘。",
			"是否立即传送至该位置进行检查？",
			"是 (传送)",
			"打开列表 (%s)",
			"取消",
			"NavmeshInfoCrashFix - 可视化调试器",
			"3D 标记",
			"3D 标签",
			"状态栏",
			"损坏的 NavMesh",
			"损坏的传送门",
			"发现错误时弹窗",
			"类型",
			"插件",
			"区域",
			"FormID",
			"原因",
			"操作",
			"NavMesh",
			"传送门",
			"传送",
			"关闭",
			"本次会话未检测到损坏的 NavMesh 或传送门。",
			"NavmeshInfoCrashFix: 损坏的 NavMesh",
			"NavmeshInfoCrashFix: 损坏的传送门",
			"边 %u -> 目标三角形 %u (0x%08X)",
			"区域:",
			"NavmeshInfoCrashFix: 正在传送至错误位置...",
			"NavmeshInfoCrashFix: 无法传送（缺少区域或坐标）。",
			"按 ESC 或 %s 关闭",
			"筛选 (插件、区域、FormID、原因)...",
			"返回原位",
			"NavmeshInfoCrashFix: 正在返回之前的位置..."
		};

		static constexpr UiStrings kChineseTraditional{
			"NavmeshInfoCrashFix: 發現 %zu 處錯誤 | 按 %s 開啟選單",
			"NavmeshInfoCrashFix: 發現 %zu 處錯誤 | 按 %s 開啟選單",
			"NavmeshInfoCrashFix v2.1.1 - 視覺化除錯器",
			"偵測到損壞的 NavMesh / 傳送門！",
			"偵測到多處損壞的 NavMesh / 傳送門！",
			"區域:",
			"外掛:",
			"錯誤:",
			"已隔離 %zu 個損壞的 NavMesh，並修復 %zu 條損壞的傳送門邊緣。",
			"是否立即傳送至此位置進行檢查？",
			"是 (傳送)",
			"開啟清單 (%s)",
			"取消",
			"NavmeshInfoCrashFix - 視覺化除錯器",
			"3D 標記",
			"3D 標籤",
			"狀態列",
			"損壞的 NavMesh",
			"損壞的傳送門",
			"發現錯誤時彈窗",
			"類型",
			"外掛",
			"區域",
			"FormID",
			"原因",
			"操作",
			"NavMesh",
			"傳送門",
			"傳送",
			"關閉",
			"本次工作階段未偵測到損壞的 NavMesh 或傳送門。",
			"NavmeshInfoCrashFix: 損壞的 NavMesh",
			"NavmeshInfoCrashFix: 損壞的傳送門",
			"邊 %u -> 目標三角形 %u (0x%08X)",
			"區域:",
			"NavmeshInfoCrashFix: 正在傳送至錯誤位置...",
			"NavmeshInfoCrashFix: 無法傳送（缺少區域或座標）。",
			"按 ESC 或 %s 關閉",
			"篩選 (外掛、區域、FormID、原因)...",
			"返回原位",
			"NavmeshInfoCrashFix: 正在返回先前的位置..."
		};

		switch (a_lang) {
		case Language::kGerman:
			return kGerman;
		case Language::kFrench:
			return kFrench;
		case Language::kSpanish:
			return kSpanish;
		case Language::kItalian:
			return kItalian;
		case Language::kRussian:
			return kRussian;
		case Language::kPolish:
			return kPolish;
		case Language::kJapanese:
			return kJapanese;
		case Language::kChineseSimplified:
			return kChineseSimplified;
		case Language::kChineseTraditional:
			return kChineseTraditional;
		case Language::kEnglish:
		default:
			return kEnglish;
		}
	}
}
