#include "gui/host/HostUI.h"
#include <imgui_internal.h>
#include "gui/host/HostPlatform.h"
#include "gui/host/HostApp.h"
#include "gui/host/HostControllers.h"
#include "gui/host/HostGamepad.h"
#include "gui/host/HostGraphicPacks.h"
#include "gui/host/HostIcons.h"
#include "gui/host/HostMusic.h"
#include "gui/host/HostSounds.h"
#include "gui/host/HostTools.h"
#include "gui/host/HostRemote.h"
#include "gui/host/HostCompanion.h"
#include "gui/host/HostStats.h"
#include "gui/host/HostOnline.h"
#include "gui/host/thirdparty/qrcodegen.hpp"
#include "gui/host/HostTitleInstaller.h"
#include "gui/host/HostTheme.h"
#include "gui/host/HostTranslation.h"

#include "Cafe/TitleList/TitleList.h"
#include "Cafe/TitleList/TitleId.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/Filesystem/FST/KeyCache.h"
#include "config/ActiveSettings.h"
#include "config/CemuConfig.h"
#include "Common/version.h"

#include <imgui.h>

#include <mutex>
#include <chrono>
#include <cmath>
#include <fstream>
#include <unordered_set>
#include <thread>
#include <atomic>
#include <boost/algorithm/string.hpp>

namespace
{
	struct GameEntry
	{
		std::string name;
		TitleId titleId;
		uint16 version; // of the update if one is installed
		bool hasUpdate = false;
		bool hasDLC = false;
		CafeConsoleRegion region = CafeConsoleRegion::Auto; // from meta.xml
		fs::path path;
		std::string location;
	};

	struct Message
	{
		std::string title;
		std::string text;
	};

	ImGuiContext* s_context = nullptr;
	fs::path s_fontFile;
	float s_scale = 1.0f;
	float s_builtScale = 0.0f;
	ImFont* s_fontNormal = nullptr;
	ImFont* s_fontLarge = nullptr;

	std::mutex s_mutex; // protects everything below that is touched from other threads
	std::vector<Message> s_messages;
	double s_fps = 0.0;
	bool s_refreshRequested = true;

	std::vector<GameEntry> s_games;
	bool s_wasScanning = false;
	int s_selectedGame = 0;
	enum Tab
	{
		kTabGames,
		kTabGraphicPacks,
		kTabControllers,
		kTabSettings,
		kTabAbout,
		kTabCount,
	};
	int s_tab = kTabGames;
	char s_newPathBuffer[1024]{};
	std::vector<std::function<void()>> s_deferred; // run after the frame (picker callbacks etc.)
	std::optional<fs::path> s_pendingLaunch; // set by the file picker
	std::function<void*(uint64, const uint8*, int, int)> s_textureProvider;
	std::optional<Message> s_lastSessionProblem; // shown above the game list
	bool s_updateDismissed = false;
	// #812: the crash notice has the controller's focus (its buttons), not the game list. Down leaves it, up comes back
	bool s_noticeFocused = true;
	bool s_noticeWantsNavFocus = true;
	// first launch: a setup screen (game folder, keys, graphic packs) instead of the tabs until it's finished once
	bool s_setupChecked = false;
	bool s_showSetup = false;

	// folders scanned for games without being added, when they exist (like danprice142/Cemu-UWP): the Xbox's Dev Mode
	// D:\DevelopmentFiles (which RetroArch users already use) and the usual layout on a USB drive E:
	void _AddDefaultScanPaths()
	{
		auto& configured = GetConfig().game_paths;
		for (const wchar_t* folder : { L"D:/DevelopmentFiles/Games/wiiu", L"D:/DevelopmentFiles/Games/WiiU", L"E:/Games/wiiu", L"E:/Games/WiiU", L"E:/WiiU/games" })
		{
			const fs::path path(folder);
			std::error_code ec;
			if (!fs::is_directory(path, ec))
				continue;
			const std::string utf8 = _pathToUtf8(path);
			if (std::any_of(configured.begin(), configured.end(), [&](const std::string& p) { return boost::iequals(p, utf8); }))
				continue;
			CafeTitleList::AddScanPath(path);
			cemuLog_log(LogType::Force, "Host: scanning the default game folder {}", utf8);
		}
	}

	fs::path _SetupMarkerPath()
	{
		return ActiveSettings::GetUserDataPath("setup_done.txt");
	}

	void _RebuildFonts()
	{
		ImGuiIO& io = ImGui::GetIO();
		io.Fonts->Clear();
		const float normalSize = std::round(26.0f * s_scale);
		const float largeSize = std::round(40.0f * s_scale);
		std::error_code ec;
		if (!s_fontFile.empty() && fs::exists(s_fontFile, ec))
		{
			const std::string path = _pathToUtf8(s_fontFile);
			s_fontNormal = io.Fonts->AddFontFromFileTTF(path.c_str(), normalSize);
			s_fontLarge = io.Fonts->AddFontFromFileTTF(path.c_str(), largeSize);
		}
		if (!s_fontNormal || !s_fontLarge)
		{
			// the embedded font is a bitmap font, scale it up instead
			ImFontConfig cfg;
			cfg.SizePixels = 13.0f * std::max(1.0f, std::round(2.0f * s_scale));
			s_fontNormal = io.Fonts->AddFontDefault(&cfg);
			cfg.SizePixels = 13.0f * std::max(1.0f, std::round(3.0f * s_scale));
			s_fontLarge = io.Fonts->AddFontDefault(&cfg);
		}
		s_builtScale = s_scale;
	}

	void _ApplyStyle()
	{
		ImGuiStyle style;
		ImGui::StyleColorsDark(&style);
		style.WindowRounding = 0.0f;
		style.FrameRounding = 6.0f;
		style.GrabRounding = 6.0f;
		style.TabRounding = 6.0f;
		style.FramePadding = ImVec2(14.0f, 10.0f);
		style.ItemSpacing = ImVec2(14.0f, 12.0f);
		style.WindowPadding = ImVec2(40.0f, 30.0f);
		style.ScrollbarSize = 22.0f;
		style.Colors[ImGuiCol_WindowBg] = ImVec4(0.08f, 0.09f, 0.11f, 1.0f);
		style.Colors[ImGuiCol_Header] = ImVec4(0.20f, 0.36f, 0.62f, 0.55f);
		style.Colors[ImGuiCol_HeaderHovered] = ImVec4(0.24f, 0.44f, 0.76f, 0.80f);
		style.Colors[ImGuiCol_HeaderActive] = ImVec4(0.26f, 0.50f, 0.86f, 1.00f);
		style.Colors[ImGuiCol_NavHighlight] = ImVec4(0.95f, 0.75f, 0.20f, 1.00f);
		style.ScaleAllSizes(s_scale);
		ImGui::GetStyle() = style;
	}

	// meta.xml regions are a bitmask, a game sold in several regions shows them all
	std::string _RegionName(CafeConsoleRegion region)
	{
		if (region == CafeConsoleRegion::Auto)
			return _TR("Region free");
		std::string name;
		const std::pair<CafeConsoleRegion, const char*> names[] = { { CafeConsoleRegion::JPN, "JPN" }, { CafeConsoleRegion::USA, _TR("USA") }, { CafeConsoleRegion::EUR, "EUR" },
			{ CafeConsoleRegion::AUS_DEPR, "AUS" }, { CafeConsoleRegion::CHN, "CHN" }, { CafeConsoleRegion::KOR, "KOR" }, { CafeConsoleRegion::TWN, "TWN" } };
		for (const auto& [flag, text] : names)
		{
			if (!HAS_FLAG(region, flag))
				continue;
			if (!name.empty())
				name += "/";
			name += text;
		}
		return name.empty() ? _TR("Unknown region") : name;
	}

	void _RefreshGameList()
	{
		std::vector<GameEntry> games;
		auto list = CafeTitleList::AcquireInternalList();
		for (TitleInfo* info : list)
		{
			if (!info || !info->IsValid())
				continue;
			const auto type = TitleIdParser(info->GetAppTitleId()).GetType();
			if (type != TitleIdParser::TITLE_TYPE::BASE_TITLE && type != TitleIdParser::TITLE_TYPE::BASE_TITLE_DEMO && type != TitleIdParser::TITLE_TYPE::HOMEBREW)
				continue;
			GameEntry e;
			e.titleId = info->GetAppTitleId();
			e.version = info->GetAppTitleVersion();
			e.name = info->GetMetaTitleName();
			if (e.name.empty())
				e.name = fmt::format("{:016x}", e.titleId);
			e.region = info->GetMetaRegion();
			e.path = info->GetPath();
			e.location = info->GetPrintPath();
			// the same title can be found in several locations, keep the first
			if (std::none_of(games.begin(), games.end(), [&](const GameEntry& g) { return g.titleId == e.titleId; }))
				games.emplace_back(std::move(e));
		}
		CafeTitleList::ReleaseInternalList();
		// the update and DLC are found separately (GetGameInfo locks the list, so after releasing it)
		for (GameEntry& e : games)
		{
			GameInfo2 info = CafeTitleList::GetGameInfo(e.titleId);
			e.hasUpdate = info.HasUpdate();
			e.hasDLC = info.HasAOC();
			if (e.hasUpdate)
				e.version = info.GetVersion();
		}
		std::sort(games.begin(), games.end(), [](const GameEntry& a, const GameEntry& b) { return boost::algorithm::ilexicographical_compare(a.name, b.name); });
		std::vector<TitleId> titleIds;
		for (const GameEntry& e : games)
			titleIds.emplace_back(e.titleId);
		HostIcons::Request(titleIds);
		s_games = std::move(games);
		s_selectedGame = std::clamp(s_selectedGame, 0, std::max(0, (int)s_games.size() - 1));
		// #954 the phone companion app lists the same games
		std::vector<HostCompanion::Entry> catalogue;
		for (const GameEntry& e : s_games)
			catalogue.push_back({ e.titleId, e.name, _RegionName(e.region), _pathToUtf8(e.path.filename()), e.version });
		HostCompanion::SetCatalogue(std::move(catalogue));
	}

	void _AddGamePath(const fs::path& path)
	{
		if (path.empty())
			return;
		auto& config = GetConfig();
		const std::string utf8 = _pathToUtf8(path);
		if (std::find(config.game_paths.begin(), config.game_paths.end(), utf8) != config.game_paths.end())
			return;
		config.game_paths.emplace_back(utf8);
		GetConfigHandle().Save();
		CafeTitleList::ClearScanPaths();
		for (auto& it : config.game_paths)
			CafeTitleList::AddScanPath(_utf8ToPath(it));
		_AddDefaultScanPaths();
		CafeTitleList::Refresh();
		HostUI::RequestGameListRefresh();
	}

	// the 32 digit disc keys in a keys.txt, with the same rules as KeyCache_Prepare: '#' or ';' starts a comment, spaces,
	// tabs, '-' and '_' are ignored
	std::vector<std::string> _ReadKeys(const fs::path& file)
	{
		std::vector<std::string> keys;
		std::ifstream in(file);
		std::string line;
		while (std::getline(in, line))
		{
			line = line.substr(0, line.find_first_of("#;"));
			std::erase_if(line, [](char c) { return c == ' ' || c == '\t' || c == '-' || c == '_' || c == '\r'; });
			if (line.size() == 32 && std::all_of(line.begin(), line.end(), [](char c) { return std::isxdigit((unsigned char)c) != 0; }))
			{
				boost::algorithm::to_lower(line);
				keys.emplace_back(line);
			}
		}
		return keys;
	}

	// adds the keys of the given keys.txt files that Cemu doesn't have yet to its own keys.txt. quiet: a message only
	// when keys were added (the automatic import of the keys.txt path at every start)
	void _ImportKeysFrom(const std::vector<fs::path>& sources, bool quiet);

	// the keys.txt set under Settings (host_keys_path): the file, or keys.txt in that folder. Empty if it isn't set
	fs::path _KeysPathFile()
	{
		const std::string setting = GetConfig().host_keys_path.GetValue();
		if (setting.empty())
			return {};
		std::error_code ec;
		fs::path path = _utf8ToPath(setting);
		if (fs::is_directory(path, ec))
			path /= "keys.txt";
		return path;
	}

	// imports the keys.txt path from the settings. quiet: at launcher start, only report new keys or a missing file
	void _ImportKeysPath(bool quiet)
	{
		const fs::path file = _KeysPathFile();
		if (file.empty())
			return;
		std::error_code ec;
		if (!fs::is_regular_file(file, ec))
		{
			cemuLog_log(LogType::Force, "Host: keys.txt path {} not found", _pathToUtf8(file));
			HostUI::PushMessage("keys.txt not found", fmt::format("The keys.txt set under Settings isn't there:\n{}\n\nCheck that the drive is connected, or change the path.", _pathToUtf8(file)));
			return;
		}
		if (fs::equivalent(file, ActiveSettings::GetUserDataPath("keys.txt"), ec))
			return; // Cemu's own file
		_ImportKeysFrom({ file }, quiet);
	}

	// looks for keys.txt in the game folders and the folders above them (a drive often has it next to the games folder)
	// and adds the keys Cemu doesn't have yet to its own keys.txt
	void _ImportKeys()
	{
		const fs::path target = ActiveSettings::GetUserDataPath("keys.txt");
		std::vector<fs::path> sources;
		std::error_code ec;
		for (const auto& gamePath : GetConfig().game_paths)
		{
			for (fs::path dir = _utf8ToPath(gamePath); !dir.empty(); dir = dir.parent_path())
			{
				const fs::path candidate = dir / "keys.txt";
				if (fs::is_regular_file(candidate, ec) && !fs::equivalent(candidate, target, ec) &&
					std::find(sources.begin(), sources.end(), candidate) == sources.end())
					sources.emplace_back(candidate);
				if (dir == dir.root_path() || dir.parent_path() == dir)
					break;
			}
		}
		if (sources.empty())
		{
			HostUI::PushMessage("No keys.txt found", "Put keys.txt in one of your game folders (or a folder above it, like the root of the drive) and try again.");
			return;
		}
		_ImportKeysFrom(sources, false);
	}

	void _ImportKeysFrom(const std::vector<fs::path>& sources, bool quiet)
	{
		const fs::path target = ActiveSettings::GetUserDataPath("keys.txt");
		const std::vector<std::string> existingList = _ReadKeys(target);
		std::unordered_set<std::string> known(existingList.begin(), existingList.end());
		std::ofstream out(target, std::ios::app);
		if (!out)
		{
			HostUI::PushMessage("Couldn't import keys", fmt::format("Cemu can't write {}", _pathToUtf8(target)));
			return;
		}
		size_t added = 0, total = 0;
		for (const auto& source : sources)
		{
			bool wroteHeader = false;
			for (const auto& key : _ReadKeys(source))
			{
				total++;
				if (!known.insert(key).second)
					continue;
				if (!wroteHeader)
				{
					out << "\n# imported from " << _pathToUtf8(source) << "\n";
					wroteHeader = true;
				}
				out << key << "\n";
				added++;
			}
		}
		out.close();
		KeyCache_Reload();
		cemuLog_log(LogType::Force, "Host: imported {} new disc key(s) from {} keys.txt file(s)", added, sources.size());
		std::string from;
		for (const auto& source : sources)
			from += "\n" + _pathToUtf8(source);
		std::string summary;
		if (added == 0)
			summary = fmt::format("All {} key(s) were already imported, nothing to add.", total);
		else if (added == total)
			summary = fmt::format("Added {} key(s).", added);
		else
			summary = fmt::format("Added {} new key(s), {} were already imported.", added, total - added);
		if (!quiet || added > 0)
			HostUI::PushMessage("keys.txt imported", fmt::format("{}\n\nRead from:{}", summary, from));
		if (added > 0)
		{
			CafeTitleList::Refresh(); // disc images that couldn't be read without their key show up now
			HostUI::RequestGameListRefresh();
		}
	}

	void _RemoveGamePath(size_t index)
	{
		auto& config = GetConfig();
		if (index >= config.game_paths.size())
			return;
		config.game_paths.erase(config.game_paths.begin() + index);
		GetConfigHandle().Save();
		CafeTitleList::ClearScanPaths();
		for (auto& it : config.game_paths)
			CafeTitleList::AddScanPath(_utf8ToPath(it));
		_AddDefaultScanPaths();
		CafeTitleList::Refresh();
		HostUI::RequestGameListRefresh();
	}

	// "save logs" / "back up saves" buttons, disabled while one of them runs
	void _DrawToolButtons(bool logs, bool saves)
	{
		const bool busy = HostTools::IsBusy();
		ImGui::BeginDisabled(busy);
		if (logs && ImGui::Button(_TR("Save logs to USB")))
			s_deferred.emplace_back([]() { HostTools::StartSaveLogs(); });
		if (logs && saves)
			ImGui::SameLine();
		if (saves && ImGui::Button(_TR("Back up saves to USB")))
			s_deferred.emplace_back([]() { HostTools::StartBackupSaves(); });
		ImGui::EndDisabled();
		if (busy)
		{
			ImGui::SameLine();
			ImGui::TextUnformatted(HostTools::GetBusyText().c_str());
		}
	}

	// above the game list: the last session's crash and a newer build
	void _DrawNotices()
	{
		if (s_lastSessionProblem)
		{
			// #812: compact, the game list stays the main thing on the screen
			ImGui::SetWindowFontScale(0.8f);
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s_scale, 2.0f * s_scale));
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * s_scale, 3.0f * s_scale));
			ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.45f, 1.0f), "%s", s_lastSessionProblem->title.c_str());
			ImGui::TextWrapped("%s %s", s_lastSessionProblem->text.c_str(), _TR("To report it, save the logs to your USB drive and attach them to a bug report on GitHub."));
			// the focus goes here only once ImGui's navigation is on again (it's off while the carousel has the input)
			if (s_noticeFocused && s_noticeWantsNavFocus && (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_NavEnableGamepad))
			{
				ImGui::SetKeyboardFocusHere();
				s_noticeWantsNavFocus = false;
			}
			const size_t deferredBefore = s_deferred.size();
			_DrawToolButtons(true, false);
			if (s_deferred.size() != deferredBefore)
				s_noticeFocused = false; // logs are being saved: on to the game list
			ImGui::SameLine();
			if (ImGui::Button(_TR("Dismiss")))
				s_lastSessionProblem.reset();
			ImGui::Separator();
			ImGui::PopStyleVar(2);
			ImGui::SetWindowFontScale(1.0f);
		}
		const std::string newer = HostTools::GetNewerBuild();
		if (!newer.empty() && !s_updateDismissed && s_tab != kTabGames)
		{
			ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "A newer build is available: %s", newer.c_str());
			ImGui::TextDisabled("Download cemu-uwp-x64.zip from %s   (View hides this)", HostTools::GetDownloadUrl());
			// #947 EXPERIMENTAL
			ImGui::BeginDisabled(HostTools::IsBusy());
			if (ImGui::SmallButton(_TR("Update now (experimental)")))
				HostTools::StartUpdate();
			ImGui::EndDisabled();
			ImGui::SameLine();
			if (ImGui::SmallButton(_TR("Hide")))
				s_updateDismissed = true;
		}
	}

	// game carousel: one row of cover cards like a console dashboard (Dolphin UWP style). Left/right (D-pad, stick, arrow
	// keys) moves the selection, the row glides to it; A / Enter starts the game. ImGui's own navigation is off while the
	// carousel has the input, the cards aren't ImGui items
	bool s_carouselActive = false; // read at the start of the next frame
	float s_carouselScroll = 0.0f; // eased towards s_selectedGame
	std::chrono::steady_clock::time_point s_carouselLastFrame;

	bool _CarouselKey(ImGuiKey gamepad, ImGuiKey stick, ImGuiKey keyboard)
	{
		return ImGui::IsKeyPressed(gamepad, true) || ImGui::IsKeyPressed(stick, true) || ImGui::IsKeyPressed(keyboard, true);
	}

	// a Wii U cover: the title's box art from GameTDB (HostIcons::GetCover), or until it's downloaded (or offline) the blue
	// Wii U header band over the title's square icon. A soft shadow. Proportions of GameTDB's scans (768x1080, 350x500)
	constexpr float kCaseAspect = 0.70f;

	void _DrawCardCaption(ImDrawList* drawList, const GameEntry& game, ImVec2 min, ImVec2 max, float width, bool selected, float alpha);

	void _DrawCard(ImDrawList* drawList, const GameEntry& game, ImVec2 min, float width, bool selected, float alpha)
	{
		const float height = width / kCaseAspect;
		const ImVec2 max(min.x + width, min.y + height);
		const float r = 6.0f * s_scale;
		const ImU32 a = (ImU32)(alpha * 255.0f) << IM_COL32_A_SHIFT;
		auto rgb = [&](int cr, int cg, int cb) { return IM_COL32(cr, cg, cb, 0) | a; };
		// soft shadow: a few widening, fainter layers below the cover
		for (int i = 3; i >= 1; i--)
		{
			const float grow = i * 2.5f * s_scale;
			drawList->AddRectFilled(ImVec2(min.x - grow * 0.5f, min.y + grow), ImVec2(max.x + grow * 0.5f, max.y + grow * 1.2f), IM_COL32(0, 30, 70, (int)(22 * alpha)), r + grow);
		}
		const HostIcons::Icon* cover = s_textureProvider ? HostIcons::GetCover(game.titleId) : nullptr;
		void* coverTexture = cover ? s_textureProvider(cover->textureKey, cover->rgba.data(), cover->width, cover->height) : nullptr;
		if (coverTexture)
		{
			drawList->AddImageRounded(coverTexture, min, max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, 0) | a, r);
			_DrawCardCaption(drawList, game, min, max, width, selected, alpha);
			return;
		}
		// a flat cover: blue Wii U band on top, the title's art below
		drawList->AddRectFilled(min, max, rgb(232, 238, 245), r);
		const ImVec2 frontMin = min, frontMax = max;
		const float band = height * 0.085f;
		drawList->AddRectFilled(frontMin, ImVec2(frontMax.x, frontMin.y + band), rgb(0, 140, 215), r, ImDrawFlags_RoundCornersTop);
		{
			const char* label = "Wii U";
			const float size = band * 0.62f;
			const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
			drawList->AddText(ImGui::GetFont(), size, ImVec2(frontMin.x + (frontMax.x - frontMin.x - ts.x) * 0.5f, frontMin.y + (band - ts.y) * 0.5f), rgb(255, 255, 255), label);
		}
		const ImVec2 artMin(frontMin.x, frontMin.y + band), artMax = frontMax;
		void* texture = nullptr;
		if (const HostIcons::Icon* icon = HostIcons::Get(game.titleId); icon && s_textureProvider)
			texture = s_textureProvider(game.titleId, icon->rgba.data(), icon->width, icon->height);
		if (texture)
		{
			// crop the square icon to the portrait front
			const float aspect = (artMax.x - artMin.x) / (artMax.y - artMin.y);
			const float crop = (1.0f - aspect) * 0.5f;
			drawList->AddImageRounded(texture, artMin, artMax, ImVec2(crop, 0.0f), ImVec2(1.0f - crop, 1.0f), IM_COL32(255, 255, 255, 0) | a, r, ImDrawFlags_RoundCornersBottom);
		}
		else
		{
			drawList->AddRectFilled(artMin, artMax, rgb(60, 70, 90), r, ImDrawFlags_RoundCornersBottom);
			std::string initials;
			for (size_t i = 0; i < game.name.size() && initials.size() < 2; i++)
				if (std::isalnum((unsigned char)game.name[i]) && (i == 0 || game.name[i - 1] == ' '))
					initials += (char)std::toupper((unsigned char)game.name[i]);
			ImGui::PushFont(s_fontLarge);
			const ImVec2 ts = ImGui::CalcTextSize(initials.c_str());
			drawList->AddText(ImVec2((artMin.x + artMax.x - ts.x) * 0.5f, (artMin.y + artMax.y - ts.y) * 0.5f), rgb(200, 210, 225), initials.c_str());
			ImGui::PopFont();
		}
		_DrawCardCaption(drawList, game, min, max, width, selected, alpha);
	}

	// selection frame. No titles under the covers: the selected game's title is in the info line below the row
	void _DrawCardCaption(ImDrawList* drawList, const GameEntry& /*game*/, ImVec2 min, ImVec2 max, float /*width*/, bool selected, float /*alpha*/)
	{
		const float r = 6.0f * s_scale;
		if (selected)
			drawList->AddRect(ImVec2(min.x - 3.0f * s_scale, min.y - 3.0f * s_scale), ImVec2(max.x + 3.0f * s_scale, max.y + 3.0f * s_scale), IM_COL32(255, 255, 255, 255), r + 2.0f, 0, 3.5f * s_scale);
	}

	std::optional<fs::path> _DrawGamesTab()
	{
		std::optional<fs::path> launch;
		// the crash notice has buttons that need ImGui's navigation, the update notice is hidden with View
		const bool notices = s_lastSessionProblem.has_value() && s_noticeFocused;
		if (!HostTools::GetNewerBuild().empty() && !s_updateDismissed && ImGui::IsKeyPressed(ImGuiKey_GamepadBack, false))
			s_updateDismissed = true;
		_DrawNotices();
		if (CafeTitleList::IsScanning())
			ImGui::TextDisabled(_TR("Scanning game folders..."));
		if (s_games.empty())
		{
			s_carouselActive = false;
			ImGui::TextWrapped(_TR("No games found."));
			ImGui::Spacing();
			ImGui::TextWrapped(_TR("Add a folder that contains your games (WUD, WUX, WUA, RPX or extracted folders) under Settings, or install titles into the mlc folder:"));
			ImGui::TextWrapped("%s", _pathToUtf8(ActiveSettings::GetMlcPath()).c_str());
		}
		else
		{
			// the notices have buttons, ImGui's navigation reaches them only while the carousel lets go
			s_carouselActive = !notices;
			const int count = (int)s_games.size();
			s_selectedGame = std::clamp(s_selectedGame, 0, count - 1);
			const bool noPopup = !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
			// #812: down from the notice goes to the game list without dismissing it, up goes back
			if (noPopup && notices && _CarouselKey(ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadLStickDown, ImGuiKey_DownArrow))
			{
				s_noticeFocused = false;
				s_carouselActive = true;
			}
			else if (noPopup && !notices && s_lastSessionProblem && _CarouselKey(ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadLStickUp, ImGuiKey_UpArrow))
			{
				s_noticeFocused = true;
				s_noticeWantsNavFocus = true;
				s_carouselActive = false;
			}
			// while the notice has the focus, left/right only move between its buttons
			if (noPopup && !notices && s_carouselActive)
			{
				if (_CarouselKey(ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft, ImGuiKey_LeftArrow) && s_selectedGame > 0)
					s_selectedGame--;
				if (_CarouselKey(ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight, ImGuiKey_RightArrow) && s_selectedGame < count - 1)
					s_selectedGame++;
			}
			// #954 phone companion: arrow keys, highlighted game and launch requests from the app
			if (HostCompanion::IsRunning())
			{
				const uint32 nav = HostCompanion::TakeNav();
				if (noPopup && (nav & (HostCompanion::kNavLeft | HostCompanion::kNavUp)) && s_selectedGame > 0)
					s_selectedGame--;
				if (noPopup && (nav & (HostCompanion::kNavRight | HostCompanion::kNavDown)) && s_selectedGame < count - 1)
					s_selectedGame++;
				auto indexOf = [](uint64 titleId) {
					for (int i = 0; i < (int)s_games.size(); i++)
						if (s_games[i].titleId == titleId)
							return i;
					return -1;
				};
				if (const auto sel = HostCompanion::TakeSelection(); sel && indexOf(*sel) >= 0)
					s_selectedGame = indexOf(*sel);
				if (const auto req = HostCompanion::TakeLaunch(); req && indexOf(*req) >= 0)
				{
					s_selectedGame = indexOf(*req);
					launch = s_games[s_selectedGame].path;
					cemuLog_log(LogType::Force, "Companion: launching {}", s_games[s_selectedGame].name);
				}
				HostCompanion::SetSelection(s_games[s_selectedGame].titleId);
			}
			if (noPopup)
			{
				if (s_carouselActive && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false)))
					launch = s_games[s_selectedGame].path;
				if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false))
				{
					CafeTitleList::Refresh();
					HostUI::RequestGameListRefresh();
				}
			}

			// ease the row towards the selection (frame rate independent)
			const auto now = std::chrono::steady_clock::now();
			const float dt = std::clamp(std::chrono::duration<float>(now - s_carouselLastFrame).count(), 0.0f, 0.1f);
			s_carouselLastFrame = now;
			s_carouselScroll += ((float)s_selectedGame - s_carouselScroll) * (1.0f - std::exp(-dt * 12.0f));
			if (std::abs((float)s_selectedGame - s_carouselScroll) < 0.001f)
				s_carouselScroll = (float)s_selectedGame;

			ImVec2 area = ImGui::GetContentRegionAvail();
			const ImVec2 origin = ImGui::GetCursorScreenPos();
			ImDrawList* drawList = ImGui::GetWindowDrawList();
			const float infoFontSize = ImGui::GetFontSize() * 0.85f;
			const float footer = infoFontSize * 1.9f; // details of the selected game
			// the selected cover ~45% of the screen height, its neighbours ~37%, as far as the panel has room
			const float screenH = ImGui::GetIO().DisplaySize.y;
			const float selectedH = std::min(screenH * 0.45f, area.y - footer - 12.0f * s_scale);
			const float cardWidth = std::min(area.x / 5.6f, selectedH * kCaseAspect / 1.22f);
			const float spacing = cardWidth * 0.18f;
			const float centerX = origin.x + area.x * 0.5f;
			const float rowCenterY = origin.y + (area.y - footer) * 0.5f + 4.0f * s_scale;
			for (int i = 0; i < count; i++)
			{
				const float offset = (float)i - s_carouselScroll;
				const float x = centerX + offset * (cardWidth + spacing);
				if (x + cardWidth < origin.x - cardWidth || x - cardWidth > origin.x + area.x + cardWidth)
					continue;
				// #812: no selected look while the notice has the focus, no game can be started then
				const float closeness = s_carouselActive ? std::max(0.0f, 1.0f - std::abs(offset)) : 0.0f; // 1 for the selected card
				const float width = cardWidth * (1.0f + 0.2f * closeness);
				const float height = width / kCaseAspect;
				const float alpha = std::clamp(1.0f - std::abs(offset) * 0.12f, 0.45f, 1.0f);
				const ImVec2 min(x - width * 0.5f, rowCenterY - height * 0.5f);
				_DrawCard(drawList, s_games[i], min, width, s_carouselActive && i == s_selectedGame, alpha);
				// mouse/touch: a click selects, a click on the selected card starts it
				const ImVec2 max(min.x + width, min.y + height);
				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsMouseHoveringRect(min, max) && ImGui::IsWindowHovered())
				{
					if (i == s_selectedGame)
						launch = s_games[i].path;
					s_selectedGame = i;
				}
			}

			// details of the selected game at the bottom of the panel
			const GameEntry& game = s_games[s_selectedGame];
			// one line: the title (brighter, shortened with an ellipsis so the line never wraps), then region, ID, version
			{
				ImFont* font = ImGui::GetFont();
				std::string players; // #958/#963 counts from the stats server, hidden when zero or unreachable
				if (const auto c = HostStats::GetCounts(game.titleId))
					players = fmt::format("   {} playing now", c->now);
				const std::string details = fmt::format("   {}   {:016x}   v{}{}{}   {} / {}{}", _RegionName(game.region), game.titleId, game.version, game.hasUpdate ? " (update)" : "", game.hasDLC ? " + DLC" : "", s_selectedGame + 1, count, players);
				const float detailsW = font->CalcTextSizeA(infoFontSize, FLT_MAX, 0.0f, details.c_str()).x;
				const float maxTitleW = std::max(area.x * 0.95f - detailsW, area.x * 0.3f);
				std::string title = game.name;
				if (font->CalcTextSizeA(infoFontSize, FLT_MAX, 0.0f, title.c_str()).x > maxTitleW)
				{
					while (!title.empty() && font->CalcTextSizeA(infoFontSize, FLT_MAX, 0.0f, (title + "...").c_str()).x > maxTitleW)
					{
						title.pop_back();
						while (!title.empty() && ((unsigned char)title.back() & 0xC0) == 0x80)
							title.pop_back(); // whole UTF-8 characters
					}
					title += "...";
				}
				const float titleW = font->CalcTextSizeA(infoFontSize, FLT_MAX, 0.0f, title.c_str()).x;
				const float y = origin.y + area.y - footer + infoFontSize * 0.45f;
				const float x = centerX - (titleW + detailsW) * 0.5f;
				drawList->AddText(font, infoFontSize, ImVec2(x, y), HostTheme::PanelText(), title.c_str());
				drawList->AddText(font, infoFontSize, ImVec2(x + titleW, y), HostTheme::PanelTextDim(), details.c_str());
			}
			ImGui::Dummy(area);
		}
		if (s_games.empty())
		{
			if (ImGui::Button(_TR("Open file...")))
			{
				HostPlatform::PickFile([](const fs::path& path) {
					if (!path.empty())
						s_pendingLaunch = path;
				});
			}
			ImGui::SameLine();
			if (ImGui::Button(_TR("Refresh")))
			{
				CafeTitleList::Refresh();
				HostUI::RequestGameListRefresh();
			}
		}
		return launch;
	}

	// enable state and presets of one pack. Changes are saved right away and apply when the game starts
	void _DrawGraphicPack(const std::shared_ptr<GraphicPack2>& pack)
	{
		bool enabled = pack->IsEnabled();
		if (ImGui::Checkbox(pack->GetVirtualPath().c_str(), &enabled))
		{
			pack->SetEnabled(enabled);
			HostGraphicPacks::SaveToConfig();
		}
		if (ImGui::IsItemHovered() && !pack->GetDescription().empty())
			ImGui::SetTooltip("%s", pack->GetDescription().c_str());
		if (!enabled || pack->GetPresets().empty())
			return;

		ImGui::Indent(40.0f * s_scale);
		std::vector<std::string> order;
		auto categories = pack->GetCategorizedPresets(order);
		for (const std::string& category : order)
		{
			const auto& presets = categories[category];
			if (std::none_of(presets.begin(), presets.end(), [](const GraphicPack2::PresetPtr& p) { return p->visible; }))
				continue;
			const std::string active = pack->GetActivePreset(category);
			ImGui::PushID(category.c_str());
			ImGui::SetNextItemWidth(520.0f * s_scale);
			const std::string label = category.empty() ? std::string("Preset") : category;
			if (ImGui::BeginCombo(label.c_str(), active.c_str()))
			{
				for (const auto& preset : presets)
				{
					if (!preset->visible)
						continue;
					if (ImGui::Selectable(preset->name.c_str(), preset->name == active))
					{
						// presets can hide or show other presets, the combos are rebuilt next frame
						pack->SetActivePreset(category, preset->name);
						HostGraphicPacks::SaveToConfig();
					}
					if (preset->name == active)
						ImGui::SetItemDefaultFocus();
				}
				ImGui::EndCombo();
			}
			ImGui::PopID();
		}
		ImGui::Unindent(40.0f * s_scale);
	}

	// #824: the games row on top of the Graphic packs tab. Small covers of the same games as the Games tab, the selection is
	// shared with it (s_selectedGame). While the row has the focus ImGui's navigation is off (like the carousel) and
	// left/right change the game; down goes to the pack list, up from the top of the list comes back
	bool s_packsRowFocused = true; // read at the start of the next frame
	bool s_packsListWantsFocus = false;
	ImGuiID s_packsTopItem = 0; // the topmost focusable item below the row
	float s_packsRowScroll = 0.0f;
	int s_packsLastFrame = -10; // the tab wasn't drawn last frame: it was just opened

	void _DrawPacksGamesRow()
	{
		const int count = (int)s_games.size();
		s_selectedGame = std::clamp(s_selectedGame, 0, count - 1);
		const bool noPopup = !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
		if (noPopup)
		{
			if (s_packsRowFocused)
			{
				if (_CarouselKey(ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft, ImGuiKey_LeftArrow) && s_selectedGame > 0)
					s_selectedGame--;
				if (_CarouselKey(ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight, ImGuiKey_RightArrow) && s_selectedGame < count - 1)
					s_selectedGame++;
				if (_CarouselKey(ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadLStickDown, ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false))
				{
					s_packsRowFocused = false;
					s_packsListWantsFocus = true;
				}
			}
			else if (s_packsTopItem != 0 && ImGui::GetCurrentContext()->NavId == s_packsTopItem && _CarouselKey(ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadLStickUp, ImGuiKey_UpArrow))
				s_packsRowFocused = true;
		}

		const auto now = std::chrono::steady_clock::now();
		static std::chrono::steady_clock::time_point s_last = now;
		const float dt = std::clamp(std::chrono::duration<float>(now - s_last).count(), 0.0f, 0.1f);
		s_last = now;
		s_packsRowScroll += ((float)s_selectedGame - s_packsRowScroll) * (1.0f - std::exp(-dt * 12.0f));
		if (std::abs((float)s_selectedGame - s_packsRowScroll) < 0.001f)
			s_packsRowScroll = (float)s_selectedGame;

		const float stripH = ImGui::GetIO().DisplaySize.y * 0.15f;
		const ImVec2 min = ImGui::GetCursorScreenPos();
		const ImVec2 max(min.x + ImGui::GetContentRegionAvail().x, min.y + stripH);
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		const float r = 8.0f * s_scale;
		drawList->AddRectFilled(min, max, IM_COL32(0, 0, 0, 40), r);
		drawList->AddRect(min, max, s_packsRowFocused ? IM_COL32(255, 255, 255, 230) : IM_COL32(255, 255, 255, 70), r, 0, (s_packsRowFocused ? 3.0f : 1.5f) * s_scale);

		// the covers in the left part, the title and "N / M" on the right
		const float pad = 10.0f * s_scale;
		const float textW = (max.x - min.x) * 0.32f;
		const ImVec2 coversMin(min.x + pad, min.y + pad * 0.6f), coversMax(max.x - textW - pad, max.y - pad * 0.6f);
		const float cardH = (coversMax.y - coversMin.y) * 0.86f;
		const float cardW = cardH * kCaseAspect;
		const float spacing = cardW * 0.22f;
		const float centerX = (coversMin.x + coversMax.x) * 0.5f;
		const float centerY = (coversMin.y + coversMax.y) * 0.5f;
		drawList->PushClipRect(coversMin, coversMax, true);
		for (int i = 0; i < count; i++)
		{
			const float offset = (float)i - s_packsRowScroll;
			const float x = centerX + offset * (cardW + spacing);
			if (x + cardW < coversMin.x || x - cardW > coversMax.x)
				continue;
			const bool selected = i == s_selectedGame;
			const float width = selected ? cardW * 1.08f : cardW;
			const float alpha = selected ? 1.0f : (s_packsRowFocused ? 0.75f : 0.5f);
			const ImVec2 cmin(x - width * 0.5f, centerY - width / kCaseAspect * 0.5f);
			_DrawCard(drawList, s_games[i], cmin, width, selected, alpha);
			const ImVec2 cmax(cmin.x + width, cmin.y + width / kCaseAspect);
			if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsMouseHoveringRect(cmin, cmax) && ImGui::IsWindowHovered())
			{
				s_selectedGame = i;
				s_packsRowFocused = true;
			}
		}
		drawList->PopClipRect();

		{
			const GameEntry& game = s_games[s_selectedGame];
			ImFont* font = ImGui::GetFont();
			const float size = ImGui::GetFontSize();
			const float textX = max.x - textW;
			const float wrap = textW - pad * 2.0f;
			const ImVec2 titleSize = font->CalcTextSizeA(size, FLT_MAX, wrap, game.name.c_str());
			const std::string counter = fmt::format("{} / {}", s_selectedGame + 1, count);
			const float small = size * 0.8f;
			const float blockH = titleSize.y + small * 1.4f;
			const float y = std::max(min.y + pad, (min.y + max.y - blockH) * 0.5f);
			drawList->PushClipRect(ImVec2(textX, min.y), max, true);
			drawList->AddText(font, size, ImVec2(textX, y), HostTheme::PanelText(), game.name.c_str(), nullptr, wrap);
			drawList->AddText(font, small, ImVec2(textX, y + titleSize.y + small * 0.3f), HostTheme::PanelTextDim(),
				s_packsRowFocused ? fmt::format("{}   < > game   v packs", counter).c_str() : fmt::format("{}   ^ choose game", counter).c_str());
			drawList->PopClipRect();
		}
		ImGui::Dummy(ImVec2(max.x - min.x, stripH));
		ImGui::Spacing();
	}

	void _DrawGraphicPacksTab()
	{
		if (ImGui::GetFrameCount() - s_packsLastFrame > 1)
			s_packsRowFocused = !s_games.empty(); // the row has the focus when the tab opens
		s_packsLastFrame = ImGui::GetFrameCount();
		if (s_games.empty())
			s_packsRowFocused = false;
		else
			_DrawPacksGamesRow();
		// the first focusable item below the row; down from the row moves the focus there (once navigation is on again)
		const bool wantFocus = s_packsListWantsFocus && !s_packsRowFocused && (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_NavEnableGamepad);
		if (wantFocus)
		{
			ImGui::SetKeyboardFocusHere();
			s_packsListWantsFocus = false;
		}

		const auto status = HostGraphicPacks::GetStatus();
		const bool busy = HostGraphicPacks::IsBusy();
		const std::string installed = HostGraphicPacks::GetInstalledVersion();
		ImGui::BeginDisabled(busy);
		if (ImGui::Button(installed.empty() ? "Download community graphic packs" : "Check for updates"))
			HostGraphicPacks::StartUpdate();
		ImGui::EndDisabled();
		s_packsTopItem = ImGui::GetItemID();
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::TextDisabled("Community graphic packs: %s", installed.empty() ? "not downloaded" : installed.c_str());
		if (status.state != HostGraphicPacks::State::Idle)
		{
			ImGui::SameLine();
			if (status.state == HostGraphicPacks::State::Failed)
				ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", status.text.c_str());
			else
				ImGui::TextUnformatted(status.text.c_str());
			if (busy && status.progress >= 0.0f)
				ImGui::ProgressBar(status.progress, ImVec2(-1.0f, 0.0f));
		}

		if (s_games.empty())
		{
			ImGui::TextWrapped("Add a game first, the packs of the game selected under Games are listed here.");
			return;
		}
		const GameEntry& game = s_games[std::clamp(s_selectedGame, 0, (int)s_games.size() - 1)];
		std::vector<std::shared_ptr<GraphicPack2>> packs;
		for (const auto& pack : GraphicPack2::GetGraphicPacks())
		{
			if (pack->ContainsTitleId(game.titleId))
				packs.emplace_back(pack);
		}
		std::sort(packs.begin(), packs.end(), [](const auto& a, const auto& b) { return boost::algorithm::ilexicographical_compare(a->GetVirtualPath(), b->GetVirtualPath()); });

		ImGui::SeparatorText(fmt::format("{} packs ({})", game.name, packs.size()).c_str());
		if (packs.empty())
		{
			ImGui::TextWrapped(installed.empty() ? "Download the community graphic packs to get resolution, FPS and mod packs for this game." : "There are no graphic packs for this game.");
			ImGui::TextWrapped("Own packs go into: %s", _pathToUtf8(ActiveSettings::GetUserDataPath("graphicPacks")).c_str());
			return;
		}
		ImGui::TextDisabled("Applied when the game starts. Resolution packs render the game at a higher resolution (e.g. 3840x2160 for 4K).");
		// #937 one click: the curated packs/presets for this game and console, the list of changes stays until another game is picked
		static uint64 s_recommendTitle = 0;
		static std::vector<std::string> s_recommendChanges;
		if (s_recommendTitle != game.titleId)
		{
			s_recommendTitle = game.titleId;
			s_recommendChanges.clear();
		}
		if (HostGraphicPacks::HasRecommended(game.titleId))
		{
			if (ImGui::Button(_TR("Use recommended")))
			{
				s_recommendChanges = HostGraphicPacks::ApplyRecommended(game.titleId);
				if (s_recommendChanges.empty())
					s_recommendChanges.emplace_back(_TR("Already set as recommended."));
			}
			if (HostGraphicPacks::CanUndoRecommended(game.titleId))
			{
				ImGui::SameLine();
				if (ImGui::Button(_TR("Undo")))
				{
					HostGraphicPacks::UndoRecommended(game.titleId);
					s_recommendChanges = { _TR("Put back as before.") };
				}
			}
			for (const std::string& change : s_recommendChanges)
				ImGui::BulletText("%s", change.c_str());
		}
		if (ImGui::BeginChild("##packs", ImVec2(0.0f, 0.0f), true))
		{
			for (size_t i = 0; i < packs.size(); i++)
			{
				ImGui::PushID((int)i);
				_DrawGraphicPack(packs[i]);
				ImGui::PopID();
			}
		}
		ImGui::EndChild();
	}

	// the game folder list with Remove buttons, "Add folder..." and a path field (Settings and the setup screen)
	// #865: on-screen keyboard for the text fields. With a controller, A on an ImGui text field does nothing (ImGui 1.89
	// starts text input from a gamepad only with the 'input' button) and the Xbox shows no system keyboard for an ImGui
	// window, so the path fields couldn't be filled without a USB keyboard. A on a field opens this keyboard instead
	struct OnScreenKeyboard
	{
		bool open = false;
		bool justOpened = false;
		bool shift = false;
		ImGuiID fieldId = 0;
		ImGuiID committedId = 0; // the field whose text was just confirmed, it reports 'entered' once
		char* target = nullptr;
		size_t size = 0;
		std::string text;
		std::string title;
	};
	OnScreenKeyboard s_osk;

	void _OpenOnScreenKeyboard(ImGuiID fieldId, char* buffer, size_t size, const char* title)
	{
		s_osk.open = true;
		s_osk.justOpened = true;
		s_osk.shift = false;
		s_osk.fieldId = fieldId;
		s_osk.target = buffer;
		s_osk.size = size;
		s_osk.text = buffer;
		s_osk.title = title ? title : "";
		cemuLog_log(LogType::Force, "Host: on-screen keyboard opened");
	}

	// a text field that also works with a controller: A opens the on-screen keyboard. Returns true when the text was
	// confirmed (Enter on a keyboard, or Done on the on-screen keyboard)
	bool _TextField(const char* id, const char* hint, char* buffer, size_t size)
	{
		bool entered = ImGui::InputTextWithHint(id, hint, buffer, size, ImGuiInputTextFlags_EnterReturnsTrue);
		const ImGuiID itemId = ImGui::GetItemID();
		ImGuiContext& g = *ImGui::GetCurrentContext();
		if (!s_osk.open && g.NavActivateId == itemId && g.NavInputSource == ImGuiInputSource_Gamepad)
		{
			if (g.ActiveId == itemId)
				ImGui::ClearActiveID();
			_OpenOnScreenKeyboard(itemId, buffer, size, hint);
		}
		if (s_osk.committedId == itemId)
		{
			s_osk.committedId = 0;
			entered = true;
		}
		return entered;
	}

	// drawn as a modal popup at the end of the frame; A types the key, X deletes, Y is space, Menu is Done,
	// B cancels
	void _DrawOnScreenKeyboard()
	{
		if (!s_osk.open)
			return;
		if (s_osk.justOpened)
			ImGui::OpenPopup("##osk");
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f, viewport->WorkPos.y + viewport->WorkSize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		if (!ImGui::BeginPopupModal("##osk", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
		{
			s_osk.open = false;
			return;
		}
		bool done = false, cancel = false;
		auto type = [](const std::string& s) {
			if (s_osk.text.size() + s.size() < s_osk.size)
				s_osk.text += s;
		};
		auto backspace = []() {
			if (s_osk.text.empty())
				return;
			// whole UTF-8 sequence
			size_t n = s_osk.text.size() - 1;
			while (n > 0 && (s_osk.text[n] & 0xC0) == 0x80)
				n--;
			s_osk.text.erase(n);
		};
		if (!s_osk.title.empty())
			ImGui::TextDisabled("%s", s_osk.title.c_str());
		ImGui::PushFont(s_fontLarge);
		ImGui::Text("%s_", s_osk.text.c_str());
		ImGui::PopFont();
		ImGui::Separator();
		const float key = std::round(64.0f * s_scale);
		static const char* const kRows[] = { "1234567890", "qwertyuiop", "asdfghjkl:", "zxcvbnm.\\/", "-_()[]&'+," };
		for (int row = 0; row < (int)std::size(kRows); row++)
		{
			for (const char* c = kRows[row]; *c; c++)
			{
				char label[8] = { *c, 0 };
				if (s_osk.shift && *c >= 'a' && *c <= 'z')
					label[0] = (char)(*c - 'a' + 'A');
				ImGui::PushID(row * 64 + (int)(c - kRows[row]));
				if (ImGui::Button(label, ImVec2(key, key)))
					type(label);
				if (s_osk.justOpened && row == 1 && c == kRows[1])
					ImGui::SetKeyboardFocusHere(-1);
				ImGui::PopID();
				if (c[1])
					ImGui::SameLine();
			}
		}
		const float wide = key * 2.0f + ImGui::GetStyle().ItemSpacing.x;
		if (ImGui::Button(s_osk.shift ? "abc" : "ABC", ImVec2(wide, key)))
			s_osk.shift = !s_osk.shift;
		ImGui::SameLine();
		if (ImGui::Button(_TR("Space"), ImVec2(wide * 1.5f, key)))
			type(" ");
		ImGui::SameLine();
		if (ImGui::Button(_TR("Delete"), ImVec2(wide, key)))
			backspace();
		ImGui::SameLine();
		if (ImGui::Button(_TR("Clear"), ImVec2(wide, key)))
			s_osk.text.clear();
		ImGui::SameLine();
		if (ImGui::Button(_TR("Done"), ImVec2(wide, key)))
			done = true;
		ImGui::SameLine();
		if (ImGui::Button(_TR("Cancel"), ImVec2(wide, key)))
			cancel = true;
		ImGui::TextDisabled("%s", _TR("A: type   X: delete   Y: space   Menu: done   B: cancel"));
		if (!s_osk.justOpened)
		{
			if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, true))
				backspace();
			if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false))
				type(" ");
			if (ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false))
				done = true;
			if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
				cancel = true;
		}
		s_osk.justOpened = false;
		if (done || cancel)
		{
			if (done && s_osk.target)
			{
				const size_t n = std::min(s_osk.text.size(), s_osk.size - 1);
				memcpy(s_osk.target, s_osk.text.data(), n);
				s_osk.target[n] = 0;
				s_osk.committedId = s_osk.fieldId;
			}
			cemuLog_log(LogType::Force, "Host: on-screen keyboard {}", done ? "done" : "cancelled");
			s_osk.open = false;
			s_osk.target = nullptr;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	void _DrawGameFolderControls()
	{
		auto& config = GetConfig();
		for (size_t i = 0; i < config.game_paths.size(); i++)
		{
			ImGui::PushID((int)i);
			if (ImGui::Button(_TR("Remove")))
			{
				const size_t index = i;
				s_deferred.emplace_back([index]() { _RemoveGamePath(index); });
			}
			ImGui::SameLine();
			ImGui::TextUnformatted(config.game_paths[i].c_str());
			ImGui::PopID();
		}
		if (ImGui::Button(_TR("Add folder...")))
		{
			HostPlatform::PickFolder([](const fs::path& path) {
				if (!path.empty())
					s_deferred.emplace_back([path]() { _AddGamePath(path); });
			});
		}
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.6f);
		const bool entered = _TextField("##newpath", _TR("or type a path, e.g. E:\\WiiU\\games"), s_newPathBuffer, sizeof(s_newPathBuffer));
		if (ImGui::IsItemActivated())
			HostPlatform::ShowTextInput(true);
		if (ImGui::IsItemDeactivated())
			HostPlatform::ShowTextInput(false);
		ImGui::SameLine();
		if ((ImGui::Button(_TR("Add path")) || entered) && s_newPathBuffer[0])
		{
			const fs::path path = _utf8ToPath(s_newPathBuffer);
			s_newPathBuffer[0] = '\0';
			s_deferred.emplace_back([path]() { _AddGamePath(path); });
		}
	}

	void _FinishSetup()
	{
		std::ofstream(_SetupMarkerPath(), std::ios::trunc) << "first-time setup finished\n";
		s_showSetup = false;
		s_tab = kTabGames;
	}

	// first launch: the three things a new tester has to do before a game works well
	void _DrawSetup()
	{
		ImGui::PushFont(s_fontLarge);
		ImGui::TextUnformatted("Welcome! Three steps to get started");
		ImGui::PopFont();
		ImGui::TextDisabled(_TR("You can change all of this later under Settings and Graphic packs."));

		ImGui::SeparatorText(_TR("1. Your games"));
		ImGui::TextWrapped("Add the folder or USB drive with your games (decrypted dumps, .wua, or .wud/.wux disc images). Keep updates and DLC "
			"as their own folders next to the game, they're found automatically.");
		_DrawGameFolderControls();
		if (CafeTitleList::IsScanning())
			ImGui::TextDisabled(_TR("Scanning game folders..."));
		else if (!GetConfig().game_paths.empty())
			ImGui::TextColored(s_games.empty() ? ImVec4(1.0f, 0.6f, 0.45f, 1.0f) : ImVec4(0.4f, 0.85f, 0.4f, 1.0f), s_games.empty() ? "No games found in these folders yet" : "%d game(s) found", (int)s_games.size());

		ImGui::SeparatorText(_TR("2. Disc keys (only for .wud / .wux)"));
		ImGui::TextWrapped("Disc images need their key. Put keys.txt in your game folder or at the root of the drive, then import it. Skip this for decrypted dumps.");
		if (ImGui::Button(_TR("Import keys.txt from game folders")))
			s_deferred.emplace_back([]() { _ImportKeys(); });

		ImGui::SeparatorText(_TR("3. Community graphic packs"));
		ImGui::TextWrapped("Resolution packs (1440p / 4K) and fixes for games that crash without them, like New Super Mario Bros. U.");
		const auto status = HostGraphicPacks::GetStatus();
		const bool busy = HostGraphicPacks::IsBusy();
		const std::string installed = HostGraphicPacks::GetInstalledVersion();
		ImGui::BeginDisabled(busy);
		if (ImGui::Button(installed.empty() ? "Download community graphic packs" : "Check for updates"))
			HostGraphicPacks::StartUpdate();
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (status.state == HostGraphicPacks::State::Failed)
			ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", status.text.c_str());
		else if (status.state != HostGraphicPacks::State::Idle)
			ImGui::TextUnformatted(status.text.c_str());
		else if (!installed.empty())
			ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.4f, 1.0f), "Installed (%s)", installed.c_str());
		if (busy && status.progress >= 0.0f)
			ImGui::ProgressBar(status.progress, ImVec2(-1.0f, 0.0f));

		ImGui::Spacing();
		ImGui::Separator();
		if (ImGui::Button(_TR("Done")))
			s_deferred.emplace_back([]() { _FinishSetup(); });
		ImGui::SameLine();
		ImGui::TextDisabled("Tip: for Mario Kart 8 set Graphic packs > TV Resolution to 2560x1440.");
	}

	// install a game, update or DLC folder into the mlc (games that ask for a system or title update, e.g. BOTW)
	std::optional<HostTitleInstaller::InstallPlan> s_installPlan;
	std::string s_installError;
	bool s_installRefreshPending = false;

	// #831: on the Xbox the folder picker can't reach D:\DevelopmentFiles, so the section can search the usual places
	// itself: D:/DevelopmentFiles, the roots of USB drives E: to H: and the game folders. CEMU_HOST_INSTALL_ROOTS
	// (folders separated by ;) replaces that list, for tests on a PC
	struct InstallBrowse
	{
		std::mutex mutex;
		std::atomic_bool running{ false };
		bool done = false;
		std::vector<HostTitleInstaller::Candidate> candidates;
	};
	InstallBrowse s_installBrowse;

	std::vector<fs::path> _InstallSearchRoots()
	{
		std::vector<fs::path> roots;
		char* v = nullptr;
		size_t n = 0;
		if (_dupenv_s(&v, &n, "CEMU_HOST_INSTALL_ROOTS") == 0 && v)
		{
			std::vector<std::string> parts;
			boost::split(parts, std::string(v), boost::is_any_of(";"));
			free(v);
			for (auto& part : parts)
				if (!part.empty())
					roots.emplace_back(_utf8ToPath(part));
			return roots;
		}
		roots.emplace_back(L"D:/DevelopmentFiles");
		for (const wchar_t* drive : { L"E:/", L"F:/", L"G:/", L"H:/" })
			roots.emplace_back(drive);
		for (const auto& gamePath : GetConfig().game_paths)
			roots.emplace_back(_utf8ToPath(gamePath));
		return roots;
	}

	void _StartInstallSearch()
	{
		if (s_installBrowse.running)
			return;
		{
			std::unique_lock _l(s_installBrowse.mutex);
			s_installBrowse.done = false;
			s_installBrowse.candidates.clear();
		}
		s_installBrowse.running = true;
		std::thread([roots = _InstallSearchRoots()]() {
			auto found = HostTitleInstaller::FindCandidates(roots);
			cemuLog_log(LogType::Force, "Host: install search found {} title/update/DLC folders in {} places", found.size(), roots.size());
			for (size_t i = 0; i < found.size() && i < 64; i++)
				cemuLog_log(LogType::Force, "Host: install search: {} {} {:016x} v{} in {}", HostTitleInstaller::ContentTypeName(found[i].type), found[i].titleName, found[i].titleId, found[i].version, _pathToUtf8(found[i].folder));
			std::unique_lock _l(s_installBrowse.mutex);
			s_installBrowse.candidates = std::move(found);
			s_installBrowse.done = true;
			s_installBrowse.running = false;
		}).detach(); // detached: a search still running when Cemu closes must not terminate the process
	}

	void _PickInstallFolder(const fs::path& path)
	{
		using namespace HostTitleInstaller;
		PlanResult result = BuildPlan(path, ActiveSettings::GetMlcPath());
		s_installPlan = result.plan;
		s_installError = result.error;
	}

	void _DrawInstallBrowser()
	{
		using namespace HostTitleInstaller;
#if WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP)
		// automated PC test: with CEMU_HOST_INSTALL_ROOTS set the search starts by itself once the section is shown
		static bool s_autoSearch = false;
		if (!s_autoSearch)
		{
			s_autoSearch = true;
			size_t len = 0;
			if (getenv_s(&len, nullptr, 0, "CEMU_HOST_INSTALL_ROOTS") == 0 && len)
				_StartInstallSearch();
		}
#endif
		if (ImGui::Button(s_installBrowse.running ? _TR("Searching...") : _TR("Find updates / DLC on this console")) && !s_installBrowse.running)
			_StartInstallSearch();
		ImGui::SameLine();
		ImGui::TextDisabled("%s", "D:/DevelopmentFiles, USB drives, game folders");
		std::unique_lock _l(s_installBrowse.mutex);
		if (!s_installBrowse.done)
			return;
		if (s_installBrowse.candidates.empty())
		{
			ImGui::TextDisabled("%s", _TR("No folders with code, content and meta found."));
			return;
		}
		std::optional<fs::path> picked;
		for (size_t i = 0; i < s_installBrowse.candidates.size(); i++)
		{
			const Candidate& c = s_installBrowse.candidates[i];
			ImGui::PushID((int)i);
			const std::string label = fmt::format("{}  ({}, {:016x} v{})", c.titleName, ContentTypeName(c.type), c.titleId, c.version);
			if (ImGui::Selectable(label.c_str()))
				picked = c.folder;
			if (ImGui::IsItemHovered() || ImGui::IsItemFocused())
				ImGui::SetTooltip("%s", _pathToUtf8(c.folder).c_str());
			ImGui::PopID();
		}
		_l.unlock();
		if (picked)
			_PickInstallFolder(*picked);
	}

	void _DrawInstallSection()
	{
		using namespace HostTitleInstaller;
		const Snapshot snapshot = GetSnapshot();
		if (snapshot.state == State::Installing || snapshot.state == State::Cancelling)
		{
			const float progress = snapshot.requiredBytes ? (float)((double)snapshot.copiedBytes / (double)snapshot.requiredBytes) : 0.0f;
			ImGui::ProgressBar(progress, ImVec2(-1.0f, 0.0f), fmt::format("{} / {} files", snapshot.copiedFiles, snapshot.fileCount).c_str());
			ImGui::TextDisabled("%s", snapshot.currentFile.c_str());
			if (snapshot.state == State::Installing && ImGui::Button(_TR("Cancel install")))
				RequestCancel();
			s_installRefreshPending = true;
			return;
		}
		if (s_installRefreshPending)
		{
			// finished: the new content shows in the game list (update/DLC versions on the cards)
			s_installRefreshPending = false;
			CafeTitleList::Refresh();
			HostUI::RequestGameListRefresh();
		}
		if (snapshot.state != State::Idle && !snapshot.message.empty())
			ImGui::TextColored(snapshot.state == State::Succeeded ? ImVec4(0.55f, 0.9f, 0.55f, 1.0f) : ImVec4(1.0f, 0.6f, 0.45f, 1.0f), "%s", snapshot.message.c_str());
#if WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP)
		// CEMU_HOST_TEST_INSTALL=<folder>: as if that folder was picked (automated test on a PC, the dialog can't be driven)
		static bool s_testChecked = false;
		if (!s_testChecked)
		{
			s_testChecked = true;
			char* v = nullptr;
			size_t n = 0;
			if (_dupenv_s(&v, &n, "CEMU_HOST_TEST_INSTALL") == 0 && v)
			{
				PlanResult result = BuildPlan(_utf8ToPath(v), ActiveSettings::GetMlcPath());
				s_installPlan = result.plan;
				s_installError = result.error;
				free(v);
			}
		}
#endif
		if (!s_installPlan)
		{
			ImGui::TextWrapped(_TR("Copies a game, update or DLC folder (the one with code, content and meta in it) into Cemu's mlc folder, where games find their updates and DLC."));
			if (ImGui::Button(_TR("Install update / DLC from folder...")))
			{
				HostPlatform::PickFolder([](const fs::path& path) {
					if (path.empty())
						return;
					_PickInstallFolder(path);
				});
			}
			_DrawInstallBrowser();
			if (!s_installError.empty())
				ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.45f, 1.0f), "%s", s_installError.c_str());
			return;
		}
		const InstallPlan& plan = *s_installPlan;
		ImGui::Text("%s: %s", std::string(ContentTypeName(plan.type)).c_str(), plan.titleName.c_str());
		ImGui::TextDisabled("Title %016llx  v%u  %.1f MB, %llu files", (unsigned long long)plan.titleId, plan.version, plan.requiredBytes / 1048576.0, (unsigned long long)plan.fileCount);
		const char* existing = nullptr;
		switch (plan.existingState)
		{
		case ExistingState::Upgrade: existing = "Replaces the installed older version"; break;
		case ExistingState::SameVersion: existing = "This version is already installed, it will be replaced"; break;
		case ExistingState::Downgrade: existing = "A NEWER version is installed, this replaces it with an older one"; break;
		case ExistingState::DifferentType: existing = "Something else is installed at this title ID, it will be replaced"; break;
		case ExistingState::Invalid: existing = "A damaged install is at this title ID, it will be replaced"; break;
		default: break;
		}
		if (existing)
			ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.45f, 1.0f), "%s (installed: v%u)", existing, plan.existingVersion);
		if (plan.availableBytes && plan.availableBytes < plan.requiredBytes)
			ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.45f, 1.0f), "Not enough space: %.1f MB free", plan.availableBytes / 1048576.0);
		ImGui::TextDisabled("To %s", _pathToUtf8(plan.targetPath).c_str());
		if (ImGui::Button(_TR("Install")))
		{
			Start(plan);
			s_installPlan.reset();
		}
		ImGui::SameLine();
		if (ImGui::Button(_TR("Cancel")))
			s_installPlan.reset();
	}

	void _DrawSettingsTab()
	{
		auto& config = GetConfig();
		bool changed = false;
		ImGui::SeparatorText(_TR("Game folders"));
		_DrawGameFolderControls();

		ImGui::SeparatorText(_TR("Install updates and DLC"));
		_DrawInstallSection();

		ImGui::SeparatorText(_TR("Look"));
		{
			int panel = HostTheme::IsLightPanel() ? 0 : 1;
			if (ImGui::RadioButton(_TR("Light panel"), panel == 0))
				HostTheme::SetLightPanel(true);
			ImGui::SameLine();
			if (ImGui::RadioButton(_TR("Dark panel"), panel == 1))
				HostTheme::SetLightPanel(false);
			ImGui::TextDisabled("Background picture: put background.png or background.jpg into %s and restart Cemu", _pathToUtf8(ActiveSettings::GetUserDataPath("theme")).c_str());
			bool boxArt = config.host_box_art.GetValue();
			if (ImGui::Checkbox(_TR("Box art: download the games' covers from GameTDB"), &boxArt))
			{
				config.host_box_art = boxArt;
				changed = true;
				std::unique_lock _l(s_mutex);
				s_refreshRequested = true; // requests the covers
			}
			if (boxArt)
			{
				ImGui::SameLine();
				if (ImGui::Button(_TR("Download box art again")))
				{
					HostIcons::RefreshCovers();
					std::unique_lock _l(s_mutex);
					s_refreshRequested = true;
				}
			}
			changed |= HostMusic::DrawSettings();
			changed |= HostSounds::DrawSettings();
		}

		ImGui::SeparatorText(_TR("Language and region"));
		{
			// the Wii U system language: games pick their text and voices from it, it is read when a game starts
			const char* languages[] = { _TR("Japanese"), _TR("English"), _TR("French"), _TR("German"), _TR("Italian"), _TR("Spanish"), _TR("Chinese"), _TR("Korean"), _TR("Dutch"), _TR("Portuguese"), _TR("Russian"), _TR("Taiwanese") };
			int language = std::clamp<int>((int)config.console_language.GetValue(), 0, 11);
			ImGui::SetNextItemWidth(400.0f * s_scale);
			if (ImGui::Combo(_TR("Console language (next game start)"), &language, languages, 12))
			{
				config.console_language = (CafeConsoleLanguage)language;
				changed = true;
				// game names in the list come from meta.xml in the console language
				std::unique_lock _l(s_mutex);
				s_refreshRequested = true;
			}
			// Auto takes the region of the game, like Cemu always did. A fixed region only changes the console's region,
			// a game from another region can refuse to start or show the wrong languages
			const char* regions[] = { _TR("Auto (follow the game)"), _TR("Japan"), _TR("USA"), _TR("Europe") };
			const CafeConsoleRegion regionValues[] = { CafeConsoleRegion::Auto, CafeConsoleRegion::JPN, CafeConsoleRegion::USA, CafeConsoleRegion::EUR };
			int region = 0;
			for (int i = 0; i < 4; i++)
				if (config.console_region.GetValue() == regionValues[i])
					region = i;
			ImGui::SetNextItemWidth(400.0f * s_scale);
			if (ImGui::Combo(_TR("Console region (next game start)"), &region, regions, 4))
			{
				config.console_region = regionValues[region];
				changed = true;
			}
			ImGui::TextDisabled(_TR("Keep the region on Auto unless a game needs another one. Each game's region is shown under the game list."));
			// the texts of this frontend, _TR("Follow console language") picks Portuguese or Spanish when the console uses it
			const auto& uiLanguages = HostTranslation::GetLanguages();
			int uiLanguage = 0;
			for (size_t i = 0; i < uiLanguages.size(); i++)
				if (config.host_ui_language.GetValue() == uiLanguages[i].code)
					uiLanguage = (int)i;
			ImGui::SetNextItemWidth(400.0f * s_scale);
			auto uiLanguageName = [&](int i) { return i == 0 ? _TR(uiLanguages[0].name) : uiLanguages[i].name; };
			if (ImGui::BeginCombo(_TR("Interface language"), uiLanguageName(uiLanguage)))
			{
				for (int i = 0; i < (int)uiLanguages.size(); i++)
				{
					if (ImGui::Selectable(uiLanguageName(i), i == uiLanguage))
					{
						config.host_ui_language = std::string(uiLanguages[i].code);
						changed = true;
					}
				}
				ImGui::EndCombo();
			}
		}

		{
			// defaults for games without their own setting (the in-game menu changes it per game)
			ImGui::SeparatorText(_TR("GamePad screen overlay"));
			LatteScreenPiP pip = HostApp::GetOverlayDefaults();
			bool pipChanged = ImGui::Checkbox(_TR("Show the other screen as an overlay"), &pip.enabled);
			const char* positions[] = { _TR("Top left"), _TR("Top right"), _TR("Bottom left"), _TR("Bottom right"), _TR("Center (split screen)"), _TR("Side by side") };
			int position = std::clamp<int>(pip.corner, 0, LatteScreenPiP::kPositionCount - 1);
			ImGui::SetNextItemWidth(400.0f * s_scale);
			if (ImGui::Combo(_TR("Overlay position"), &position, positions, LatteScreenPiP::kPositionCount))
			{
				pip.corner = position;
				pipChanged = true;
			}
			const char* sizes[] = { _TR("Small"), _TR("Medium"), _TR("Large") };
			int size = std::clamp<int>(pip.size, 0, 2);
			ImGui::SetNextItemWidth(400.0f * s_scale);
			if (ImGui::Combo(_TR("Overlay size"), &size, sizes, 3))
			{
				pip.size = size;
				pipChanged = true;
			}
			if (pip.corner != LatteScreenPiP::kSideBySide)
			{
				int opacity = (int)std::lround(pip.opacity * 100.0f);
				ImGui::SetNextItemWidth(400.0f * s_scale);
				if (ImGui::SliderInt(_TR("Overlay opacity"), &opacity, 30, 100, "%d%%"))
				{
					pip.opacity = opacity / 100.0f;
					pipChanged = true;
				}
			}
			if (pipChanged)
				HostApp::SetOverlayDefaults(pip);
		}
		ImGui::SeparatorText(_TR("CPU"));
		{
			// the game's own profile (gameProfiles/<title id>.ini) still wins over this
			static const CPUMode cpuModes[] = { CPUMode::Auto, CPUMode::SinglecoreRecompiler, CPUMode::MulticoreRecompiler };
			const char* cpuModeNames[] = { _TR("Automatic (multi-core with 4+ cores)"), _TR("Single-core recompiler (most compatible)"), _TR("Multi-core recompiler (faster)") };
			int cpuMode = 0;
			for (int i = 0; i < 3; i++)
				if (config.cpu_mode.GetValue() == cpuModes[i])
					cpuMode = i;
			ImGui::SetNextItemWidth(620.0f * s_scale);
			if (ImGui::Combo(_TR("CPU mode"), &cpuMode, cpuModeNames, 3))
			{
				config.cpu_mode = cpuModes[cpuMode];
				changed = true;
			}
		}
		ImGui::SeparatorText(_TR("Graphics"));
		bool vsync = config.vsync.GetValue() != 0;
		if (ImGui::Checkbox("VSync", &vsync))
		{
			config.vsync = vsync ? 1 : 0;
			changed = true;
		}
		if (vsync)
		{
			bool interpolation = config.frame_interpolation.GetValue();
			ImGui::Indent(40.0f * s_scale);
			if (ImGui::Checkbox(_TR("Frame interpolation: 120 FPS from 60 (needs a 120 Hz TV, adds a little lag, can smear)"), &interpolation))
			{
				config.frame_interpolation = interpolation;
				changed = true;
			}
			ImGui::Unindent(40.0f * s_scale);
		}
		bool asyncCompile = config.async_compile.GetValue();
		if (ImGui::Checkbox(_TR("Compile shaders asynchronously (less stutter, brief glitches)"), &asyncCompile))
		{
			config.async_compile = asyncCompile;
			changed = true;
		}
		bool precompile = config.precompile_pipelines.GetValue();
		if (ImGui::Checkbox(_TR("Compile pipelines while the game loads (longer loading, less stutter)"), &precompile))
		{
			config.precompile_pipelines = precompile;
			changed = true;
		}
		if (precompile)
		{
			bool background = config.precompile_in_background.GetValue();
			ImGui::Indent(40.0f * s_scale);
			// quick start: the loading screen only creates the pipelines earlier sessions needed for the menus and the start
			// of a race, the rest are created in the background
			if (ImGui::Checkbox(_TR("Quick start: load menu and race-start pipelines first, the rest in the background"), &background))
			{
				config.precompile_in_background = background;
				changed = true;
			}
			ImGui::Unindent(40.0f * s_scale);
		}
		if (asyncCompile)
		{
			const char* waitModes[] = { _TR("Smooth: never wait, new effects can pop in"), _TR("Balanced: short waits, rarely misses an effect"), _TR("Accurate: always wait, stutters") };
			int waitMode = std::clamp<int>(config.pipeline_wait.GetValue(), 0, 2);
			ImGui::SetNextItemWidth(620.0f * s_scale);
			if (ImGui::Combo(_TR("New shaders"), &waitMode, waitModes, 3))
			{
				config.pipeline_wait = waitMode;
				changed = true;
			}
		}
		// DXIL (DXC) skips the driver's DXBC translation, which may make the Xbox's per session pipeline creation faster.
		// Each compiler has its own shader cache, so switching recompiles every shader once
#ifdef CEMU_UWP
		const char* compilers[] = { "FXC (slower game start)", "DXC (default, faster game start)" };
#else
		const char* compilers[] = { "FXC (default)", "DXC (experimental)" };
#endif
		int compiler = std::clamp<int>(config.d3d12_shader_compiler.GetValue(), 0, 1);
		ImGui::SetNextItemWidth(400.0f * s_scale);
		if (ImGui::Combo(_TR("Shader compiler (next game start)"), &compiler, compilers, 2))
		{
			config.d3d12_shader_compiler = compiler;
			changed = true;
		}
		const char* filters[] = { "Bilinear", "Bicubic", "Hermite", "Nearest neighbor" };
		int upscale = std::clamp<int>(config.upscale_filter.GetValue(), 0, 3);
		ImGui::SetNextItemWidth(400.0f * s_scale);
		if (ImGui::Combo(_TR("Upscale filter"), &upscale, filters, 4))
		{
			config.upscale_filter = upscale;
			changed = true;
		}
		// #910 anisotropic filtering override (at least this level, graphic packs win) and FXAA in the output pass
		const char* anisos[] = { _TR("Game default"), "2x", "4x", "8x", "16x" };
		int aniso = std::clamp<int>(config.anisotropic_filtering.GetValue(), 0, 4);
		ImGui::SetNextItemWidth(400.0f * s_scale);
		if (ImGui::Combo(_TR("Anisotropic filtering"), &aniso, anisos, 5))
		{
			config.anisotropic_filtering = aniso;
			changed = true;
		}
		const char* aas[] = { _TR("Off"), "FXAA" };
		int aa = std::clamp<int>(config.output_antialiasing.GetValue(), 0, 1);
		ImGui::SetNextItemWidth(400.0f * s_scale);
		if (ImGui::Combo(_TR("Anti-aliasing (replaces sharpening)"), &aa, aas, 2))
		{
			config.output_antialiasing = aa;
			changed = true;
		}
		// #909 AMD FidelityFX CAS sharpening in the output pass, applies immediately
		const char* sharpenings[] = { _TR("Off"), _TR("AMD CAS") };
		int sharpening = std::clamp<int>(config.output_sharpening.GetValue(), 0, 1);
		ImGui::SetNextItemWidth(400.0f * s_scale);
		if (ImGui::Combo(_TR("Sharpening"), &sharpening, sharpenings, 2))
		{
			config.output_sharpening = sharpening;
			changed = true;
		}
		if (sharpening == 1)
		{
			int sharpness = std::clamp<int>(config.output_sharpness.GetValue(), 0, 100);
			ImGui::SetNextItemWidth(400.0f * s_scale);
			if (ImGui::SliderInt(_TR("Sharpness"), &sharpness, 0, 100, "%d%%"))
			{
				config.output_sharpness = sharpness;
				changed = true;
			}
		}
		const char* scalings[] = { _TR("Keep aspect ratio"), _TR("Stretch") };
		int scaling = std::clamp<int>(config.fullscreen_scaling.GetValue(), 0, 1);
		ImGui::SetNextItemWidth(400.0f * s_scale);
		if (ImGui::Combo(_TR("Scaling"), &scaling, scalings, 2))
		{
			config.fullscreen_scaling = scaling;
			changed = true;
		}
		bool showFPS = config.overlay.position != ScreenPosition::kDisabled && config.overlay.fps;
		if (ImGui::Checkbox(_TR("Show FPS"), &showFPS))
		{
			config.overlay.position = showFPS ? ScreenPosition::kTopLeft : ScreenPosition::kDisabled;
			config.overlay.fps = showFPS;
			changed = true;
		}

		ImGui::SeparatorText(_TR("Phone remote"));
		{
			// #936: change these display settings from a phone on the same network while the game runs
			bool remote = HostRemote::IsRunning();
			if (ImGui::Checkbox(_TR("Phone remote (scan the code with a phone on the same network)"), &remote))
			{
				if (remote)
					HostRemote::Start();
				else
					HostRemote::Stop();
			}
			const std::string error = HostRemote::GetError();
			if (!remote && !error.empty())
				ImGui::TextWrapped("%s", error.c_str());
			const std::string url = HostRemote::GetUrl();
			if (remote && !url.empty())
			{
				static std::string s_qrUrl;
				static std::optional<qrcodegen::QrCode> s_qr;
				if (s_qrUrl != url)
				{
					s_qrUrl = url;
					s_qr = qrcodegen::QrCode::encodeText(url.c_str(), qrcodegen::QrCode::Ecc::MEDIUM);
				}
				const int size = s_qr->getSize();
				const float module = 6.0f * s_scale;
				const float quiet = 4 * module;
				const ImVec2 origin = ImGui::GetCursorScreenPos();
				ImDrawList* draw = ImGui::GetWindowDrawList();
				const float total = size * module + 2 * quiet;
				draw->AddRectFilled(origin, ImVec2(origin.x + total, origin.y + total), IM_COL32_WHITE);
				for (int y = 0; y < size; y++)
					for (int x = 0; x < size; x++)
						if (s_qr->getModule(x, y))
						{
							const ImVec2 a(origin.x + quiet + x * module, origin.y + quiet + y * module);
							draw->AddRectFilled(a, ImVec2(a.x + module, a.y + module), IM_COL32_BLACK);
						}
				ImGui::Dummy(ImVec2(total, total));
				ImGui::TextUnformatted(url.c_str());
				ImGui::TextWrapped("%s", _TR("Anyone on your network with this address can change these settings. Turn it off when you're done; the address changes every time."));
			}
		}

		ImGui::SeparatorText(_TR("Phone companion (DanP app)"));
		{
			// #954: DanP's companion app shows this game list with box art and starts games. The app can't send a
			// password, so this is off by default, not remembered, and only answers that phone and the local network
			static char s_companionIp[64]{};
			if (!s_companionIp[0])
				strncpy(s_companionIp, HostControllers::GetMotionServer(0).c_str(), sizeof(s_companionIp) - 1);
			bool companion = HostCompanion::IsRunning();
			if (!companion)
				_TextField("##companionip", "Phone IP (the app's DSU server)", s_companionIp, sizeof(s_companionIp));
			if (ImGui::Checkbox(_TR("Phone companion (DanP app)"), &companion))
			{
				const std::string ip = boost::trim_copy(std::string(s_companionIp));
				if (companion && !ip.empty())
					HostCompanion::Start(ip);
				else
					HostCompanion::Stop();
			}
			const std::string status = HostCompanion::GetStatus();
			if (!status.empty())
				ImGui::TextWrapped("%s", status.c_str());
			if (companion)
				ImGui::TextWrapped("%s", _TR("Anyone on your network can see your game list while this is on. Turn it off when you're done."));
		}

		ImGui::SeparatorText(_TR("Privacy"));
		if (!HostStats::IsAvailable())
			ImGui::TextWrapped("%s", _TR("Anonymous play stats: not active in this build."));
		else
		{
			bool share = HostStats::IsEnabled();
			if (ImGui::Checkbox(_TR("Share anonymous play stats (random ID, title ID, Cemu version, console type)"), &share))
				HostStats::SetConsent(share);
			if (share)
			{
				ImGui::SameLine();
				if (ImGui::Button(fmt::format("{} ({}...)", _TR("Delete my stats and reset ID"), HostStats::GetIdPrefix()).c_str()))
					HostStats::ResetId();
			}
		}
		ImGui::TextWrapped("%s", HostStats::kPrivacyUrl);
		ImGui::SeparatorText(_TR("Online play (experimental)"));
		{
			// #956: Pretendo with the files dumped from your own Wii U. Status is re-read every 2 s, not every frame
			static HostOnline::Status s_status;
			static std::vector<HostOnline::AccountInfo> s_accounts;
			static double s_nextRead = 0.0;
			static std::string s_importResult;
			if (ImGui::GetTime() >= s_nextRead)
			{
				s_nextRead = ImGui::GetTime() + 2.0;
				s_status = HostOnline::GetStatus();
				s_accounts = HostOnline::GetAccounts();
			}
			ImGui::TextWrapped("otp.bin: %s   seeprom.bin: %s   certificate files missing: %d", s_status.otp.c_str(), s_status.seeprom.c_str(), (int)s_status.missingCertificates);
			if (!HostOnline::IsReady(s_status))
				ImGui::TextWrapped("%s", fmt::format("Dump these from your own Wii U (see docs/ONLINE.md). otp.bin and seeprom.bin go in {}, the certificates in {}/sys/title/0005001b/10054000. "
					"Or put them on the USB drive in CemuOnline/ and use the button below.", s_status.otpPath, s_status.mlcPath).c_str());
			if (ImGui::Button(_TR("Find online files on USB (CemuOnline folder)")))
			{
				s_importResult = HostOnline::ImportFromUsb();
				s_nextRead = 0.0;
			}
			if (!s_importResult.empty())
				ImGui::TextWrapped("%s", s_importResult.c_str());
			const uint32 active = HostOnline::GetActiveAccount();
			std::string activeLabel = fmt::format("{:08x}", active);
			for (const auto& a : s_accounts)
				if (a.persistentId == active)
					activeLabel = fmt::format("{} ({:08x}){}", a.miiName, a.persistentId, a.onlineAccount ? "" : " - no online account linked");
			ImGui::SetNextItemWidth(500.0f * s_scale);
			if (ImGui::BeginCombo(_TR("Account"), activeLabel.c_str()))
			{
				for (const auto& a : s_accounts)
					if (ImGui::Selectable(fmt::format("{} ({:08x}){}", a.miiName, a.persistentId, a.onlineAccount ? "" : " - offline only").c_str(), a.persistentId == active))
						HostOnline::SetActiveAccount(a.persistentId);
				ImGui::EndCombo();
			}
			const bool hasCustom = !HostOnline::GetCustomUrl().empty();
			const char* serviceNames[] = { "Offline", "Pretendo", "Custom (network_services.xml)" };
			const int serviceIds[] = { 0, 2, 3 };
			const int service = HostOnline::GetService();
			int index = service == 2 ? 1 : (service == 3 && hasCustom) ? 2 : 0;
			ImGui::SetNextItemWidth(500.0f * s_scale);
			if (ImGui::Combo(_TR("Network service"), &index, serviceNames, hasCustom ? 3 : 2))
				HostOnline::SetService(serviceIds[index]);
			ImGui::TextWrapped("%s", _TR("Takes effect the next time a game starts. Nintendo's own servers are closed, so they aren't offered."));
		}

		ImGui::SeparatorText(_TR("Audio"));
		// games are told what the console outputs and mix for it (Mario Kart 8 mixes 5.1). On Xbox the console's own
		// audio setting decides what reaches the TV or receiver, a stereo setup gets a downmix
		// #964 one setting: Stereo / Surround (5.1 game mix) / Headphones (stereo mix in the output's own format)
		const char* outputNames[] = { _TR("Stereo"), _TR("Surround (5.1)"), _TR("Headphones") };
		int output = std::clamp<int>(config.audio_output_mode, CemuConfig::kAudioOutStereo, CemuConfig::kAudioOutHeadphones);
		ImGui::SetNextItemWidth(400.0f * s_scale);
		if (ImGui::Combo(_TR("Audio output (applies when a game starts)"), &output, outputNames, 3))
		{
			config.audio_output_mode = output;
			config.tv_channels = output == CemuConfig::kAudioOutSurround ? kSurround : kStereo;
			cemuLog_log(LogType::Force, "Audio: output set to {}", outputNames[output]);
			changed = true;
		}
		ImGui::TextDisabled("%s", _TR("Headphones: try this if games have no sound"));
		int volume = std::clamp<int>(config.tv_volume, 0, 100);
		ImGui::SetNextItemWidth(400.0f * s_scale);
		if (ImGui::SliderInt(_TR("Volume"), &volume, 0, 100, "%d%%"))
		{
			config.tv_volume = volume;
			changed = true;
		}

		ImGui::SeparatorText(_TR("Folders"));
		ImGui::TextWrapped("Data (settings, mlc01, shader caches, keys.txt): %s", _pathToUtf8(ActiveSettings::GetUserDataPath()).c_str());
		// WUD/WUX disc images need their disc key
		if (ImGui::Button(_TR("Import keys.txt from game folders")))
			s_deferred.emplace_back([]() { _ImportKeys(); });
		ImGui::SameLine();
		ImGui::TextDisabled(_TR("needed for WUD/WUX disc images"));
		{
			// a keys.txt anywhere (USB drive, another folder): imported now and at every start, new keys only
			static char s_keysPathBuffer[512] = {};
			static bool s_keysPathLoaded = false;
			if (!s_keysPathLoaded)
			{
				s_keysPathLoaded = true;
				strncpy(s_keysPathBuffer, config.host_keys_path.GetValue().c_str(), sizeof(s_keysPathBuffer) - 1);
			}
			ImGui::TextUnformatted(_TR("keys.txt file"));
			ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
			const bool entered = _TextField("##keyspath", _TR("path to keys.txt or its folder, e.g. E:\\keys.txt"), s_keysPathBuffer, sizeof(s_keysPathBuffer));
			ImGui::SameLine();
			if (ImGui::Button(_TR("Set and import")) || entered)
			{
				config.host_keys_path = std::string(s_keysPathBuffer);
				changed = true;
				s_deferred.emplace_back([]() { _ImportKeysPath(false); });
			}
			ImGui::SameLine();
			if (ImGui::Button(_TR("Pick file...")))
			{
				HostPlatform::PickFile([](const fs::path& path) {
					if (path.empty())
						return;
					const std::string utf8 = _pathToUtf8(path);
					strncpy(s_keysPathBuffer, utf8.c_str(), sizeof(s_keysPathBuffer) - 1);
					GetConfig().host_keys_path = utf8;
					GetConfigHandle().Save();
					s_deferred.emplace_back([]() { _ImportKeysPath(false); });
				});
			}
		}
		{
			// GitHub #6: mlc01 (saves, installed updates/DLC) on the USB drive, survives a Dev Mode reset and is shared
			// by all Xbox profiles
			static char s_saveFolderBuffer[512] = {};
			static bool s_saveFolderLoaded = false;
			if (!s_saveFolderLoaded)
			{
				s_saveFolderLoaded = true;
				strncpy(s_saveFolderBuffer, config.mlc_path.GetValue().c_str(), sizeof(s_saveFolderBuffer) - 1);
			}
			ImGui::TextUnformatted(_TR("Save folder"));
			ImGui::SameLine();
			ImGui::TextDisabled(_TR("(mlc01: saves, installed updates and DLC; empty = Cemu's own storage)"));
			ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
			const bool entered = _TextField("##savefolder", _TR("a folder on your USB drive, e.g. E:\\CemuSaves"), s_saveFolderBuffer, sizeof(s_saveFolderBuffer));
			ImGui::SameLine();
			if ((ImGui::Button(_TR("Set save folder")) || entered) && !HostTools::IsBusy())
			{
				const std::string value = s_saveFolderBuffer;
				s_deferred.emplace_back([value]() { HostTools::StartSetSaveFolder(_utf8ToPath(value)); });
			}
			ImGui::SameLine();
			if (ImGui::Button(_TR("Pick folder...##save")) && !HostTools::IsBusy())
			{
				HostPlatform::PickFolder([](const fs::path& path) {
					if (path.empty())
						return;
					const std::string utf8 = _pathToUtf8(path);
					strncpy(s_saveFolderBuffer, utf8.c_str(), sizeof(s_saveFolderBuffer) - 1);
					s_deferred.emplace_back([path]() { HostTools::StartSetSaveFolder(path); });
				});
			}
			// GitHub #12: a visible way back, same as clearing the box and pressing Set save folder
			if (!config.mlc_path.GetValue().empty())
			{
				ImGui::SameLine();
				if (ImGui::Button(_TR("Use Cemu's own storage")) && !HostTools::IsBusy())
				{
					s_saveFolderBuffer[0] = 0;
					s_deferred.emplace_back([]() { HostTools::StartSetSaveFolder({}); });
				}
			}
			if (HostTools::IsSaveFolderMissing())
				ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.45f, 1.0f), "%s", _TR("The save folder's drive wasn't found at start, this session uses Cemu's own storage."));
			ImGui::TextWrapped("mlc01 in use: %s", _pathToUtf8(ActiveSettings::GetMlcPath()).c_str());
			// #925: each game start backs up that game's save (last 3 kept, next to the save folder in CemuBackups/auto)
			static std::vector<HostTools::SaveBackup> s_backups;
			static auto s_backupsListed = std::chrono::steady_clock::time_point{};
			if (std::chrono::steady_clock::now() - s_backupsListed > std::chrono::seconds(5))
			{
				s_backupsListed = std::chrono::steady_clock::now();
				s_backups = HostTools::ListSaveBackups();
			}
			if (!s_backups.empty() && ImGui::TreeNode(_TR("Save backups (made at each game start)")))
			{
				for (const HostTools::SaveBackup& b : s_backups)
				{
					std::string name = fmt::format("{:016x}", b.titleId);
					for (const GameEntry& g : s_games)
						if (g.titleId == b.titleId)
							name = g.name;
					ImGui::PushID((int)(b.titleId & 0x7fffffff));
					ImGui::BeginDisabled(HostTools::IsBusy());
					if (ImGui::Button(_TR("Restore last save backup")))
					{
						const uint64 titleId = b.titleId;
						s_deferred.emplace_back([titleId]() { HostTools::StartRestoreSaveBackup(titleId); });
						s_backupsListed = {};
					}
					ImGui::EndDisabled();
					ImGui::SameLine();
					ImGui::Text("%s  (%s, %d backups)", name.c_str(), b.newest.c_str(), (int)b.count);
					ImGui::PopID();
				}
				ImGui::TreePop();
			}
			// #938 save manager: export a game's save to the USB drive, import one from it (exports, desktop Cemu mlc01 folders)
			if (!s_games.empty() && ImGui::TreeNode(_TR("Save manager (export / import a game's save on the USB drive)")))
			{
				static uint64 s_importTitle = 0;
				static std::vector<HostTools::ImportableSave> s_importList;
				static int s_importConfirm = -1;
				for (const GameEntry& g : s_games)
				{
					const uint64 titleId = g.titleId;
					ImGui::PushID((int)(titleId & 0x7fffffff));
					ImGui::BeginDisabled(HostTools::IsBusy());
					ImGui::BeginDisabled(!HostTools::HasTitleSave(titleId));
					if (ImGui::Button(_TR("Export save to USB")))
					{
						const std::string name = g.name;
						s_deferred.emplace_back([titleId, name]() { HostTools::StartExportSave(titleId, name); });
					}
					ImGui::EndDisabled();
					ImGui::SameLine();
					if (ImGui::Button(_TR("Import save from USB")))
					{
						s_importTitle = titleId;
						s_importList = HostTools::ListImportableSaves(titleId);
						s_importConfirm = -1;
					}
					ImGui::EndDisabled();
					ImGui::SameLine();
					ImGui::TextUnformatted(g.name.c_str());
					if (s_importTitle == titleId)
					{
						ImGui::Indent(40.0f * s_scale);
						if (s_importList.empty())
							ImGui::TextWrapped("%s", _TR("No save of this game on the USB drive (CemuSaves/<game> (<title id>), mlc01/usr/save/... or Cemu/mlc01/usr/save/...)."));
						for (int i = 0; i < (int)s_importList.size(); i++)
						{
							ImGui::PushID(i);
							const bool confirm = s_importConfirm == i;
							if (ImGui::Button(confirm ? _TR("Press again to replace the current save") : _TR("Import")))
							{
								if (!confirm)
									s_importConfirm = i;
								else
								{
									const fs::path from = s_importList[i].path;
									s_deferred.emplace_back([titleId, from]() { HostTools::StartImportSave(titleId, from); });
									s_importTitle = 0;
									s_backupsListed = {};
								}
							}
							ImGui::SameLine();
							ImGui::TextUnformatted(s_importList[i].label.c_str());
							ImGui::PopID();
						}
						if (ImGui::Button(_TR("Cancel")))
							s_importTitle = 0;
						ImGui::Unindent(40.0f * s_scale);
					}
					ImGui::PopID();
				}
				ImGui::TreePop();
			}
		}
		{
			// #849: shader caches, graphic packs, theme and figures on the USB drive too (settings, keys and logs stay)
			static char s_dataFolderBuffer[512] = {};
			static bool s_dataFolderLoaded = false;
			if (!s_dataFolderLoaded)
			{
				s_dataFolderLoaded = true;
				strncpy(s_dataFolderBuffer, config.host_data_path.GetValue().c_str(), sizeof(s_dataFolderBuffer) - 1);
			}
			ImGui::TextUnformatted(_TR("Cemu data folder"));
			ImGui::SameLine();
			ImGui::TextDisabled(_TR("(shader caches, graphic packs, theme, figures, screenshots; empty = Cemu's own storage)"));
			ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
			const bool entered = _TextField("##datafolder", _TR("a folder on your USB drive, e.g. E:\\CemuData"), s_dataFolderBuffer, sizeof(s_dataFolderBuffer));
			ImGui::SameLine();
			if ((ImGui::Button(_TR("Set data folder")) || entered) && !HostTools::IsBusy())
			{
				const std::string value = s_dataFolderBuffer;
				s_deferred.emplace_back([value]() { HostTools::StartSetDataFolder(_utf8ToPath(value)); });
			}
			ImGui::SameLine();
			if (ImGui::Button(_TR("Pick folder...##data")) && !HostTools::IsBusy())
			{
				HostPlatform::PickFolder([](const fs::path& path) {
					if (path.empty())
						return;
					const std::string utf8 = _pathToUtf8(path);
					strncpy(s_dataFolderBuffer, utf8.c_str(), sizeof(s_dataFolderBuffer) - 1);
					s_deferred.emplace_back([path]() { HostTools::StartSetDataFolder(path); });
				});
			}
			if (!config.host_data_path.GetValue().empty())
			{
				ImGui::SameLine();
				if (ImGui::Button(_TR("Use Cemu's own storage##data")) && !HostTools::IsBusy())
				{
					s_dataFolderBuffer[0] = 0;
					s_deferred.emplace_back([]() { HostTools::StartSetDataFolder({}); });
				}
			}
			if (HostTools::IsDataFolderMissing())
				ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.45f, 1.0f), "%s", _TR("The data folder's drive wasn't found at start, this session uses Cemu's own storage."));
			const fs::path external = ActiveSettings::GetExternalDataPath();
			ImGui::TextWrapped("Data in use: %s", external.empty() ? "Cemu's own storage" : _pathToUtf8(external).c_str());
		}

		ImGui::SeparatorText(_TR("Logs and backups"));
		const fs::path exportRoot = HostTools::GetExportRoot();
		ImGui::TextWrapped(_TR("Copies go to %s"), exportRoot.empty() ? "the drive of your game folder (add one first)" : _pathToUtf8(exportRoot).c_str());
		_DrawToolButtons(true, true);
		if (ImGui::Button(_TR("Run first-time setup again")))
			s_showSetup = true;
		if (changed)
			GetConfigHandle().Save();
	}

	int s_mappingPlayer = -1; // player whose button mapping is shown in the Controllers tab

	void _DrawButtonMapping(int player, const HostControllers::PlayerInfo& info, float columnWidth)
	{
		using namespace HostControllers;
		ImGui::Indent();
		ImGui::TextDisabled("Select a Wii U button, then press the Xbox button for it on controller %d. The button that had it before gets the old one.", info.pad + 1);
		const bool capturingHere = IsCapturing() && GetCapturePlayer() == player;
		if (ImGui::BeginTable("##mapping", 2, ImGuiTableFlags_SizingFixedFit))
		{
			for (const auto& button : GetMappableButtons(info.kind))
			{
				ImGui::PushID((int)button.id);
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::AlignTextToFramePadding();
				ImGui::TextUnformatted(button.name);
				ImGui::TableNextColumn();
				std::string label;
				if (capturingHere && GetCaptureButton() == button.id)
					label = fmt::format("Press an Xbox button... ({:.0f})", std::ceil(GetCaptureSecondsLeft()));
				else
				{
					label = GetButtonMappingName(player, button.id);
					if (label.empty())
						label = "(not mapped)";
				}
				if (ImGui::Button(label.c_str(), ImVec2(columnWidth, 0.0f)) && !IsCapturing())
				{
					const uint64 id = button.id;
					if (!info.padConnected)
						HostUI::PushMessage("Controller not connected", fmt::format("Turn on controller {} first, the new button is pressed on it.", info.pad + 1));
					else
						s_deferred.emplace_back([player, id]() { BeginCapture(player, id); });
				}
				ImGui::PopID();
			}
			ImGui::EndTable();
		}
		if (ImGui::Button(_TR("Nintendo layout (A<->B, X<->Y)")))
			s_deferred.emplace_back([player]() { UseNintendoLayout(player); });
		ImGui::SameLine();
		if (ImGui::Button(_TR("Reset to Xbox layout")))
			s_deferred.emplace_back([player]() { ResetButtonMapping(player); });
		// profile slots: the whole player setup, to keep a layout or move it to another player
		for (int slot = 0; slot < kProfileSlots; slot++)
		{
			ImGui::PushID(slot);
			if (ImGui::Button(fmt::format("Save to profile {}", slot + 1).c_str()))
				s_deferred.emplace_back([player, slot]() { SaveProfile(player, slot); });
			ImGui::SameLine();
			ImGui::BeginDisabled(!HasProfile(slot));
			if (ImGui::Button(fmt::format("Load profile {}", slot + 1).c_str()))
				s_deferred.emplace_back([player, slot]() { LoadProfile(player, slot); });
			ImGui::EndDisabled();
			if (slot + 1 < kProfileSlots)
				ImGui::SameLine(0.0f, 40.0f * s_scale);
			ImGui::PopID();
		}
		// #817: a profile slot for the game selected in the game list, loaded when that game boots
		if (!s_games.empty())
		{
			const GameEntry& game = s_games[std::clamp(s_selectedGame, 0, (int)s_games.size() - 1)];
			const int current = GetGameProfileSlot(game.titleId, player);
			std::string items[kProfileSlots + 1];
			const char* itemPtrs[kProfileSlots + 1];
			items[0] = _TR("Current mapping");
			for (int slot = 0; slot < kProfileSlots; slot++)
				items[slot + 1] = HasProfile(slot) ? fmt::format("Profile {}", slot + 1) : fmt::format("Profile {} (empty)", slot + 1);
			for (int i = 0; i <= kProfileSlots; i++)
				itemPtrs[i] = items[i].c_str();
			int choice = current + 1;
			ImGui::SetNextItemWidth(400.0f * s_scale);
			if (ImGui::Combo(fmt::format("For {}", game.name).c_str(), &choice, itemPtrs, kProfileSlots + 1) && choice != current + 1)
			{
				const uint64 titleId = game.titleId;
				const int slot = choice - 1;
				s_deferred.emplace_back([titleId, player, slot]() { SetGameProfileSlot(titleId, player, slot); });
			}
		}
		ImGui::Unindent();
	}

	void _DrawControllersTab()
	{
		using namespace HostControllers;
		if (IsPairing())
		{
			const int next = GetPairingPlayer();
			ImGui::PushFont(s_fontLarge);
			ImGui::Text(_TR("Press A on the controller for player %d"), next + 1);
			ImGui::PopFont();
			ImGui::TextWrapped(next > 0 ? "Press Menu (Start) when everyone is paired. Players without a controller are disconnected." : "Each controller becomes the next player when its A button is pressed.");
		}
		else if (ImGui::Button(_TR("Pair controllers (press A on each)")))
			s_deferred.emplace_back([]() { BeginPairing(false); });
		ImGui::Spacing();

		const float columnWidth = 360.0f * s_scale;
		for (int player = 0; player < kPlayerCount; player++)
		{
			ImGui::PushID(player);
			const PlayerInfo info = GetPlayer(player);
			const bool pairedNow = IsPairing() && player == GetPairingPlayer();
			ImGui::SeparatorText(fmt::format("Player {}{}", player + 1, pairedNow ? "  < waiting for A" : "").c_str());
			ImGui::BeginDisabled(IsPairing());

			ImGui::SetNextItemWidth(columnWidth);
			if (ImGui::BeginCombo("##kind", KindName(info.kind)))
			{
				for (int k = 0; k < (int)Kind::Count; k++)
				{
					const Kind kind = (Kind)k;
					if (!IsKindAllowed(player, kind))
						continue;
					// picking the current type again changes nothing (it used to rebuild the profile, #444)
					if (ImGui::Selectable(KindName(kind), kind == info.kind) && kind != info.kind)
					{
						// a newly connected player without a controller gets the one with the same number
						const int pad = info.pad >= 0 ? info.pad : player;
						s_deferred.emplace_back([player, kind, pad]() { SetPlayer(player, kind, pad); });
					}
				}
				ImGui::EndCombo();
			}
			if (info.kind != Kind::None)
			{
				ImGui::SameLine();
				ImGui::SetNextItemWidth(columnWidth);
				const std::string padLabel = info.pad >= 0 ? fmt::format("Controller {}", info.pad + 1) : std::string("No controller");
				if (ImGui::BeginCombo("##pad", padLabel.c_str()))
				{
					for (int pad = -1; pad < HostGamepad::kMaxPads; pad++)
					{
						const bool connected = pad >= 0 && HostGamepad::PollPad(pad).connected;
						const std::string label = pad < 0 ? std::string("No controller") : fmt::format("Controller {}{}", pad + 1, connected ? "" : " (not connected)");
						if (ImGui::Selectable(label.c_str(), pad == info.pad))
						{
							const Kind kind = info.kind;
							s_deferred.emplace_back([player, kind, pad]() { SetPlayer(player, kind, pad); });
						}
					}
					ImGui::EndCombo();
				}
				ImGui::SameLine();
				if (info.pad < 0)
					ImGui::TextDisabled(info.hasKeyboard ? "keyboard only" : "no input");
				else if (info.padConnected)
					ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.4f, 1.0f), info.hasKeyboard ? "connected (+ keyboard)" : "connected");
				else
					ImGui::TextDisabled(info.hasKeyboard ? "turn on controller %d (keyboard works)" : "turn on controller %d", info.pad + 1);
			}
			if (info.kind != Kind::None && info.pad >= 0)
			{
				// stick drift: a worn stick that doesn't return to the center moves the player, a larger deadzone hides it.
				// The live readout shows how far each stick is off center so the deadzone can be set just above the drift
				const HostGamepad::State pad = HostGamepad::PollPad(info.pad);
				for (int stick = 0; stick < 2; stick++)
				{
					const char* stickName = stick == 0 ? "Left" : "Right";
					const int percent = (int)std::lround(info.deadzone[stick] * 100.0f);
					if (stick > 0)
						ImGui::SameLine();
					ImGui::PushID(stick);
					ImGui::SetNextItemWidth(columnWidth);
					if (ImGui::BeginCombo("##deadzone", fmt::format("{} stick deadzone {}%", stickName, percent).c_str()))
					{
						for (int p = 0; p <= 90; p += 5)
						{
							if (ImGui::Selectable(fmt::format("{}%{}", p, p == 15 ? " (default)" : p >= 25 ? " (stick drift)" : "").c_str(), p == percent))
								s_deferred.emplace_back([player, stick, p]() { SetDeadzone(player, stick, p / 100.0f); });
						}
						ImGui::EndCombo();
					}
					ImGui::PopID();
				}
				for (int stick = 0; stick < 2; stick++)
				{
					const float x = stick == 0 ? pad.rawLeftX : pad.rawRightX;
					const float y = stick == 0 ? pad.rawLeftY : pad.rawRightY;
					const float offCenter = std::min(1.0f, std::sqrt(x * x + y * y));
					const bool drifting = offCenter > info.deadzone[stick];
					if (stick > 0)
						ImGui::SameLine(0.0f, 40.0f * s_scale);
					const std::string text = fmt::format("{} stick now {}% off center{}", stick == 0 ? "Left" : "Right", (int)std::lround(offCenter * 100.0f), drifting ? " (moves)" : "");
					if (drifting)
						ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", text.c_str());
					else
						ImGui::TextDisabled("%s", text.c_str());
				}
				// worn sticks no longer reach the edge, a larger range gets full tilt earlier
				const int rangePercent = (int)std::lround(info.range * 100.0f);
				ImGui::SetNextItemWidth(columnWidth);
				if (ImGui::BeginCombo("##range", fmt::format("Stick range {}%", rangePercent).c_str()))
				{
					for (int p = 100; p <= 150; p += 10)
					{
						if (ImGui::Selectable(fmt::format("{}%{}", p, p == 100 ? " (default)" : " (full tilt earlier)").c_str(), p == rangePercent))
							s_deferred.emplace_back([player, p]() { SetStickRange(player, p / 100.0f); });
					}
					ImGui::EndCombo();
				}
				ImGui::SameLine();
				if (info.kind == Kind::GamePad)
				{
					// gyro from a phone app (DSU / cemuhook, e.g. "Motion Source" or "DSU Controller"), the Xbox pad has none
					static char s_motionIp[kPlayerCount][64]{};
					static bool s_motionIpLoaded[kPlayerCount]{};
					if (!s_motionIpLoaded[player])
					{
						s_motionIpLoaded[player] = true;
						strncpy(s_motionIp[player], GetMotionServer(player).c_str(), sizeof(s_motionIp[player]) - 1);
					}
					ImGui::SetNextItemWidth(columnWidth);
					const bool entered = _TextField("##motionip", "Phone motion (DSU) IP", s_motionIp[player], sizeof(s_motionIp[player]));
					if (ImGui::IsItemActivated())
						HostPlatform::ShowTextInput(true);
					if (ImGui::IsItemDeactivated())
						HostPlatform::ShowTextInput(false);
					ImGui::SameLine();
					if (ImGui::Button("Use phone motion") || entered)
					{
						std::string ip = boost::trim_copy(std::string(s_motionIp[player]));
						s_deferred.emplace_back([player, ip]() { SetMotionServer(player, ip); });
					}
					ImGui::SameLine();
					if (GetMotionServer(player).empty())
						ImGui::TextDisabled("off (empty IP + button removes it)");
					else if (IsMotionServerConnected(player))
						ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.4f, 1.0f), "phone connected");
					else
						ImGui::TextDisabled("waiting for the phone app");
				}
				const bool open = s_mappingPlayer == player;
				if (ImGui::Button(open ? "Hide button mapping" : "Button mapping / Nintendo layout"))
					s_mappingPlayer = open ? -1 : player;
				if (s_mappingPlayer == player)
					_DrawButtonMapping(player, info, columnWidth);
			}
			ImGui::EndDisabled();
			ImGui::PopID();
		}
		ImGui::Spacing();
		ImGui::TextDisabled("Buttons use the Xbox button with the same name (Xbox A = Wii U A). For the Nintendo button positions or own mappings open Button mapping.");
	}

	void _DrawAboutTab()
	{
		ImGui::TextUnformatted(BUILD_VERSION_WITH_NAME_STRING);
		// #947 EXPERIMENTAL test build: installs the newest ci-latest package over this one
		ImGui::BeginDisabled(HostTools::IsBusy());
		if (ImGui::Button(_TR("Update to the newest build (experimental)")))
			HostTools::StartUpdate();
		ImGui::EndDisabled();
		if (HostTools::IsBusy())
			ImGui::TextDisabled("%s", HostTools::GetBusyText().c_str());
		ImGui::TextWrapped(_TR("Cemu UWP by PrismFox67 (github.com/PrismFox67/Cemu-UWP)"));
		ImGui::TextWrapped("Frontend: %s, renderer: Direct3D 12", HostPlatform::GetName());
		if (const uint32 online = HostStats::GetOnline()) // #963 from the stats server, hidden when 0 or unreachable
			ImGui::TextDisabled("%s", fmt::format("{} {} online", online, online == 1 ? "person" : "people").c_str());
		ImGui::Spacing();
		ImGui::TextWrapped("Controls");
		ImGui::BulletText("D-pad / left stick: move, A: select, B: back");
		ImGui::BulletText("In game: click both sticks (or hold View + Menu for one second) to open the menu, it has \"Exit to game list\"");
		ImGui::BulletText("Controller 1 is the Wii U GamePad, players 2-4 are off until you add them");
		ImGui::BulletText("Change this under Controllers, or pick \"Pair controllers\" in the in-game menu");
		ImGui::Spacing();
		ImGui::TextWrapped(_TR("Credits"));
		ImGui::BulletText("%s", _TR("Cemu and the Cemu logo by the Cemu team (cemu.info)"));
		ImGui::BulletText("%s", _TR("Title installer, texture allocation recovery and the flip pacing experiment adapted from danprice142/Cemu-UWP (MPL-2.0)"));
		ImGui::BulletText("%s", _TR("Box art from GameTDB (gametdb.com), downloaded for the games in your game folders"));
		ImGui::BulletText("%s", _TR("Menu sounds: Kenney (kenney.nl, CC0)"));
		ImGui::BulletText("%s", _TR("Launcher design inspired by SternXD's Dolphin UWP"));
		ImGui::TextWrapped(_TR("Cemu is not affiliated with Nintendo. Wii U is a trademark of Nintendo. Only play games you own."));
	}
}

void HostUI::Initialize(ImGuiContext* context, const fs::path& fontFile, float uiScale)
{
	s_context = context;
	s_fontFile = fontFile;
	s_scale = std::max(0.5f, uiScale);
	HostTheme::Initialize();
	_AddDefaultScanPaths();
	_ImportKeysPath(true); // before the scan, so disc images of newly added keys are listed
	CafeTitleList::Refresh();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
	_RebuildFonts();
	_ApplyStyle();
}

bool HostUI::SetScale(float uiScale)
{
	uiScale = std::max(0.5f, uiScale);
	if (std::abs(uiScale - s_builtScale) < 0.05f)
		return false;
	s_scale = uiScale;
	_RebuildFonts();
	_ApplyStyle();
	return true;
}

namespace
{
	void* _ProvideTexture(uint64 key, const uint8* rgba, int width, int height)
	{
		return s_textureProvider ? s_textureProvider(key, rgba, width, height) : nullptr;
	}

	// a child window inside the panel. framed: a dark rounded area for regular ImGui widgets (readable on the light panel)
	void _BeginPanelContent(ImVec2 min, ImVec2 max, float pad, bool framed)
	{
		ImGui::SetCursorScreenPos(ImVec2(min.x + pad, min.y));
		const ImVec2 size(max.x - min.x - pad * 2.0f, max.y - min.y - pad * 0.6f);
		ImGui::PushStyleColor(ImGuiCol_ChildBg, framed ? ImVec4(0.07f, 0.09f, 0.13f, 0.92f) : ImVec4(0, 0, 0, 0));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 14.0f * s_scale);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, framed ? ImVec2(16.0f * s_scale, 12.0f * s_scale) : ImVec2(0, 0));
		ImGui::BeginChild("##panelcontent", size, false, framed ? ImGuiWindowFlags_AlwaysUseWindowPadding : (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse));
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor();
	}

	float _ShoulderHintWidth(float h, float unit)
	{
		return h * 0.6f + 8.0f * unit + h * 1.4f;
	}

	// "< (LB)" or "(RB) >": an arrow and a rounded shoulder-button pill; returns the right edge
	float _DrawShoulderHint(ImDrawList* dl, ImVec2 min, float h, const char* label, bool left, float unit)
	{
		const ImU32 col = HostTheme::PanelText();
		const float arrowW = h * 0.6f;
		const float pillW = h * 1.4f;
		const float cy = min.y + h * 0.5f;
		float x = min.x;
		auto arrow = [&](float ax, bool pointLeft) {
			const float s = h * 0.28f;
			if (pointLeft)
				dl->AddTriangleFilled(ImVec2(ax, cy), ImVec2(ax + s, cy - s), ImVec2(ax + s, cy + s), col);
			else
				dl->AddTriangleFilled(ImVec2(ax + arrowW, cy), ImVec2(ax + arrowW - s, cy - s), ImVec2(ax + arrowW - s, cy + s), col);
			dl->AddRectFilled(ImVec2(pointLeft ? ax + s : ax, cy - s * 0.3f), ImVec2(pointLeft ? ax + arrowW : ax + arrowW - s, cy + s * 0.3f), col);
		};
		if (left)
		{
			arrow(x, true);
			x += arrowW + 8.0f * unit;
		}
		const ImVec2 pMin(x, min.y + h * 0.1f), pMax(x + pillW, min.y + h * 0.9f);
		dl->AddRect(pMin, pMax, col, h * 0.4f, 0, 2.0f * unit);
		const ImVec2 ts = ImGui::CalcTextSize(label);
		dl->AddText(ImVec2(x + (pillW - ts.x) * 0.5f, cy - ts.y * 0.5f), col, label);
		x += pillW;
		if (!left)
		{
			x += 8.0f * unit;
			arrow(x, false);
			x += arrowW;
		}
		return x;
	}

	// "LS+RS" is drawn as two stick press glyphs, everything else as text in a circle or rounded box
	constexpr const char* kGlyphSticks = "LS+RS";

	float _GlyphWidth(const char* glyph, float h, float unit)
	{
		if (std::string_view(glyph) == kGlyphSticks)
			return h * 0.72f * 2.0f + ImGui::CalcTextSize("+").x + 12.0f * unit;
		return std::max(h * 0.72f, ImGui::CalcTextSize(glyph).x + 14.0f * unit);
	}

	// a stick like the Xbox's "left/right stick press" glyphs: a ring, the thumb cap with L or R on it, and a small
	// arrow above pointing down at it (pressed in)
	void _DrawStickGlyph(ImDrawList* dl, ImVec2 c, float h, char side, float unit)
	{
		const ImU32 color = IM_COL32(230, 235, 245, 255);
		const float ring = h * 0.30f;
		c.y += h * 0.05f;
		dl->AddCircle(c, ring, color, 24, 1.5f * unit);
		dl->AddCircleFilled(c, ring * 0.68f, color, 24);
		const char label[2] = { side, 0 };
		ImFont* font = ImGui::GetFont();
		const float size = ImGui::GetFontSize() * 0.62f;
		const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
		dl->AddText(font, size, ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), IM_COL32(20, 28, 40, 255), label);
		const float top = c.y - ring - 2.0f * unit;
		const float a = h * 0.09f;
		dl->AddTriangleFilled(ImVec2(c.x - a, top - a), ImVec2(c.x + a, top - a), ImVec2(c.x, top), color);
	}

	float _HintPillWidth(const char* glyph, const char* text, float h, float unit)
	{
		const float glyphW = _GlyphWidth(glyph, h, unit);
		return 12.0f * unit + glyphW + 10.0f * unit + ImGui::CalcTextSize(text).x + 16.0f * unit;
	}

	// a translucent pill with a controller button glyph (a coloured circle for face buttons) and a label
	void _DrawHintPill(ImDrawList* dl, ImVec2 min, float h, const char* glyph, ImU32 glyphColor, const char* text, float unit)
	{
		const float w = _HintPillWidth(glyph, text, h, unit);
		dl->AddRectFilled(min, ImVec2(min.x + w, min.y + h), IM_COL32(20, 28, 40, 170), h * 0.5f);
		dl->AddRect(min, ImVec2(min.x + w, min.y + h), IM_COL32(255, 255, 255, 60), h * 0.5f, 0, 1.0f * unit);
		const float cy = min.y + h * 0.5f;
		const float glyphW = _GlyphWidth(glyph, h, unit);
		const float gx = min.x + 12.0f * unit;
		const ImVec2 gts = ImGui::CalcTextSize(glyph);
		if (std::string_view(glyph) == kGlyphSticks)
		{
			const float stickW = h * 0.72f;
			const ImVec2 plus = ImGui::CalcTextSize("+");
			_DrawStickGlyph(dl, ImVec2(gx + stickW * 0.5f, cy), h, 'L', unit);
			dl->AddText(ImVec2(gx + stickW + 6.0f * unit, cy - plus.y * 0.5f), IM_COL32(230, 235, 245, 255), "+");
			_DrawStickGlyph(dl, ImVec2(gx + stickW * 1.5f + plus.x + 12.0f * unit, cy), h, 'R', unit);
		}
		else if (glyphColor != 0)
		{
			dl->AddCircleFilled(ImVec2(gx + glyphW * 0.5f, cy), h * 0.36f, IM_COL32(15, 15, 18, 255), 24);
			dl->AddText(ImVec2(gx + (glyphW - gts.x) * 0.5f, cy - gts.y * 0.5f), glyphColor, glyph);
		}
		else
		{
			dl->AddRect(ImVec2(gx, cy - h * 0.32f), ImVec2(gx + glyphW, cy + h * 0.32f), IM_COL32(230, 235, 245, 255), h * 0.3f, 0, 1.5f * unit);
			dl->AddText(ImVec2(gx + (glyphW - gts.x) * 0.5f, cy - gts.y * 0.5f), IM_COL32(230, 235, 245, 255), glyph);
		}
		const ImVec2 ts = ImGui::CalcTextSize(text);
		dl->AddText(ImVec2(gx + glyphW + 10.0f * unit, cy - ts.y * 0.5f), IM_COL32(240, 244, 250, 255), text);
	}
}

static std::atomic_bool s_messageSound = false; // any thread pushes messages, the error sound plays on the UI thread

std::optional<fs::path> HostUI::DrawLauncher()
{
	HostGraphicPacks::Update();
	{
		std::unique_lock _l(s_mutex);
		const bool scanning = CafeTitleList::IsScanning();
		if (s_refreshRequested || (s_wasScanning && !scanning))
		{
			s_refreshRequested = false;
			_l.unlock();
			_RefreshGameList();
		}
		s_wasScanning = scanning;
	}

	// menu sounds: compared with the state after this frame's input at the end
	const int soundTab = s_tab;
	const int soundGame = s_selectedGame;
	const ImGuiID soundFocus = ImGui::GetCurrentContext()->NavId;

	std::optional<fs::path> launch;
	{
		// the game carousel reads the D-pad and the arrow keys itself (s_carouselActive is from the last frame)
		ImGuiIO& io = ImGui::GetIO();
		const ImGuiConfigFlags nav = ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
		if (!s_showSetup && ((s_carouselActive && s_tab == kTabGames) || (s_packsRowFocused && s_tab == kTabGraphicPacks)))
			io.ConfigFlags &= ~nav;
		else
			io.ConfigFlags |= nav;
	}
	const ImGuiViewport* viewport = ImGui::GetMainViewport();
	const ImVec2 screenMin = viewport->WorkPos;
	const ImVec2 screenMax(viewport->WorkPos.x + viewport->WorkSize.x, viewport->WorkPos.y + viewport->WorkSize.y);
	HostTheme::DrawBackground(ImGui::GetBackgroundDrawList(), screenMin, screenMax, s_textureProvider ? &_ProvideTexture : nullptr);
	ImGui::SetNextWindowPos(viewport->WorkPos);
	ImGui::SetNextWindowSize(viewport->WorkSize);
	const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground;
	if (ImGui::Begin("##launcher", nullptr, flags))
	{
		ImDrawList* dl = ImGui::GetWindowDrawList();
		const float W = viewport->WorkSize.x, H = viewport->WorkSize.y;
		const float unit = H / 720.0f;

		// wordmark, top centre: the Cemu logo (resources/launcher_logo.png), or a blue pill with the name if it's missing
		static std::vector<uint8> s_logoRgba;
		static int s_logoW = 0, s_logoH = 0;
		static bool s_logoLoaded = false;
		if (!s_logoLoaded)
		{
			s_logoLoaded = true;
			if (!HostTheme::DecodeImageFile(ActiveSettings::GetDataPath("resources/launcher_logo.png"), s_logoRgba, s_logoW, s_logoH))
				cemuLog_log(LogType::Force, "Launcher: resources/launcher_logo.png missing, drawing the text wordmark");
		}
		constexpr uint64 kLogoTextureKey = 0x6C6F676F43656D75ull; // not a title ID
		void* logoTexture = (s_logoW > 0 && s_textureProvider) ? s_textureProvider(kLogoTextureKey, s_logoRgba.data(), s_logoW, s_logoH) : nullptr;
		if (logoTexture)
		{
			// as tall as the old pill (~64 px at 720p), never above the asset's own size so it stays sharp
			const float h = std::min(64.0f * unit, (float)s_logoH);
			const float w = h * s_logoW / s_logoH;
			const ImVec2 min(screenMin.x + (W - w) * 0.5f, screenMin.y + 16.0f * unit);
			const ImVec2 max(min.x + w, min.y + h);
			const float rounding = h * 0.25f;
			dl->AddRectFilled(ImVec2(min.x, min.y + 4.0f * unit), ImVec2(max.x, max.y + 4.0f * unit), IM_COL32(0, 40, 90, 70), rounding);
			dl->AddImage(logoTexture, min, max);
		}
		ImGui::PushFont(s_fontLarge);
		if (!logoTexture)
		{
			const char* mark = "Cemu";
			const float size = ImGui::GetFontSize() * 1.6f;
			const ImVec2 ts = ImGui::CalcTextSize(mark);
			const ImVec2 pos(screenMin.x + (W - ts.x * 1.6f) * 0.5f, screenMin.y + 22.0f * unit);
			// on a solid blue pill: white text alone got lost against the white background shapes
			const ImVec2 padding(26.0f * unit, 6.0f * unit);
			const ImVec2 pillMin(pos.x - padding.x, pos.y - padding.y);
			const ImVec2 pillMax(pos.x + ts.x * 1.6f + padding.x, pos.y + ts.y * 1.6f + padding.y);
			const float rounding = (pillMax.y - pillMin.y) * 0.5f;
			dl->AddRectFilled(ImVec2(pillMin.x, pillMin.y + 4.0f * unit), ImVec2(pillMax.x, pillMax.y + 4.0f * unit), IM_COL32(0, 40, 90, 70), rounding);
			dl->AddRectFilled(pillMin, pillMax, IM_COL32(10, 111, 208, 255), rounding);
			dl->AddText(ImGui::GetFont(), size, ImVec2(pos.x + 2.0f * unit, pos.y + 3.0f * unit), IM_COL32(0, 60, 120, 90), mark);
			dl->AddText(ImGui::GetFont(), size, pos, IM_COL32(255, 255, 255, 255), mark);
		}
		ImGui::PopFont();

		// update badge, top right
		const std::string newer = HostTools::GetNewerBuild();
		if (!newer.empty() && !s_updateDismissed)
		{
			const std::string badge = fmt::format("Update available: {}", newer);
			const ImVec2 ts = ImGui::CalcTextSize(badge.c_str());
			const ImVec2 max(screenMax.x - 20.0f * unit, screenMin.y + 20.0f * unit + ts.y + 12.0f * unit);
			const ImVec2 min(max.x - ts.x - 24.0f * unit, screenMin.y + 20.0f * unit);
			dl->AddRectFilled(min, max, IM_COL32(20, 30, 45, 190), (max.y - min.y) * 0.5f);
			dl->AddText(ImVec2(min.x + 12.0f * unit, min.y + 6.0f * unit), IM_COL32(140, 210, 255, 255), badge.c_str());
			if (ImGui::IsMouseHoveringRect(min, max))
				ImGui::SetTooltip("Download cemu-uwp-x64.zip from %s\nView (Back) hides this", HostTools::GetDownloadUrl());
		}

		// the panel
		const ImVec2 panelMin(screenMin.x + W * 0.04f, screenMin.y + H * 0.16f);
		const ImVec2 panelMax(screenMax.x - W * 0.04f, screenMin.y + H * 0.84f);
		const float panelRounding = 22.0f * unit;
		dl->AddRectFilled(ImVec2(panelMin.x + 4.0f * unit, panelMin.y + 8.0f * unit), ImVec2(panelMax.x + 4.0f * unit, panelMax.y + 8.0f * unit), IM_COL32(0, 40, 90, 40), panelRounding);
		dl->AddRectFilled(panelMin, panelMax, HostTheme::PanelFill(), panelRounding);
		dl->AddRect(panelMin, panelMax, HostTheme::PanelBorder(), panelRounding, 0, 1.5f * unit);

		// the setup screen is shown until it's finished once. Existing setups (games and packs present) skip it
		if (!s_setupChecked)
		{
			s_setupChecked = true;
			std::error_code ec;
			if (!fs::exists(_SetupMarkerPath(), ec))
			{
				if (GetConfig().game_paths.empty() || HostGraphicPacks::GetInstalledVersion().empty())
					s_showSetup = true;
				else
					_FinishSetup();
			}
		}
		const float pad = 26.0f * unit;
		if (s_showSetup && !HostControllers::IsPairing())
		{
			_BeginPanelContent(panelMin, panelMax, pad, true);
			_DrawSetup();
			ImGui::EndChild();
		}
		else
		{
			// LB/RB switch tabs (not while pairing, every button press belongs to the pairing then)
			const bool pairing = HostControllers::IsPairing();
			if (!pairing && !s_osk.open && (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_PageUp, false)))
				s_tab = (s_tab + kTabCount - 1) % kTabCount;
			if (!pairing && !s_osk.open && (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_PageDown, false)))
				s_tab = (s_tab + 1) % kTabCount;
			if (!pairing && !s_osk.open && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false))
				s_tab = kTabSettings;
			if (pairing)
				s_tab = kTabControllers;
			if (!pairing && !newer.empty() && ImGui::IsKeyPressed(ImGuiKey_GamepadBack, false))
				s_updateDismissed = true;

			// category bar: < [LB] previous   CURRENT   next [RB] >
			const char* tabNames[kTabCount] = { _TR("Games"), _TR("Graphic packs"), _TR("Controllers"), _TR("Settings"), _TR("About") };
			const float barY = panelMin.y + pad;
			const float barH = 34.0f * unit;
			const int prev = (s_tab + kTabCount - 1) % kTabCount, next = (s_tab + 1) % kTabCount;
			{
				ImGui::PushFont(s_fontLarge);
				const ImVec2 ts = ImGui::CalcTextSize(tabNames[s_tab]);
				dl->AddText(ImVec2(screenMin.x + (W - ts.x) * 0.5f, barY + (barH - ts.y) * 0.5f), HostTheme::PanelText(), tabNames[s_tab]);
				ImGui::PopFont();
				// left: arrow + LB pill + name, right: name + RB pill + arrow
				const ImVec2 lMin(panelMin.x + pad, barY);
				const float x1 = _DrawShoulderHint(dl, lMin, barH, "LB", true, unit);
				const ImVec2 pts = ImGui::CalcTextSize(tabNames[prev]);
				dl->AddText(ImVec2(x1 + 14.0f * unit, barY + (barH - pts.y) * 0.5f), HostTheme::PanelTextDim(), tabNames[prev]);
				const ImVec2 nts = ImGui::CalcTextSize(tabNames[next]);
				const float rightPillW = _ShoulderHintWidth(barH, unit);
				const ImVec2 rMin(panelMax.x - pad - rightPillW, barY);
				_DrawShoulderHint(dl, rMin, barH, "RB", false, unit);
				dl->AddText(ImVec2(rMin.x - 14.0f * unit - nts.x, barY + (barH - nts.y) * 0.5f), HostTheme::PanelTextDim(), tabNames[next]);
				// mouse/touch on the two sides
				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				{
					if (ImGui::IsMouseHoveringRect(lMin, ImVec2(x1 + 14.0f * unit + pts.x, barY + barH)))
						s_tab = prev;
					else if (ImGui::IsMouseHoveringRect(ImVec2(rMin.x - 14.0f * unit - nts.x, barY), ImVec2(panelMax.x - pad, barY + barH)))
						s_tab = next;
				}
			}

			const ImVec2 contentMin(panelMin.x, barY + barH + 10.0f * unit);
			if (s_tab == kTabGames)
			{
				_BeginPanelContent(contentMin, panelMax, pad * 0.5f, false);
				launch = _DrawGamesTab();
				ImGui::EndChild();
			}
			else
			{
				_BeginPanelContent(contentMin, panelMax, pad, true);
				if (s_tab == kTabGraphicPacks)
					_DrawGraphicPacksTab();
				else if (s_tab == kTabControllers)
					_DrawControllersTab();
				else if (s_tab == kTabSettings)
					_DrawSettingsTab();
				else
					_DrawAboutTab();
				ImGui::EndChild();
			}
		}

		// hint pills along the bottom
		{
			const float pillH = 40.0f * unit;
			const float y = screenMax.y - 24.0f * unit - pillH;
			struct Hint { const char* glyph; ImU32 color; const char* text; };
			std::vector<Hint> hints;
			if (s_tab == kTabGames && !s_showSetup)
				hints = { { "A", IM_COL32(40, 170, 60, 255), s_carouselActive ? _TR("Start") : _TR("Select") }, { "X", IM_COL32(30, 110, 220, 255), _TR("Refresh") }, { kGlyphSticks, 0, _TR("In-Game Menu") }, { "Y", IM_COL32(220, 170, 20, 255), _TR("Settings") } };
			else
				hints = { { "A", IM_COL32(40, 170, 60, 255), _TR("Select") }, { "B", IM_COL32(210, 50, 50, 255), _TR("Back") }, { "LB/RB", 0, _TR("Switch") } };
			float total = 0.0f;
			std::vector<float> widths;
			for (const Hint& hint : hints)
			{
				const float w = _HintPillWidth(hint.glyph, hint.text, pillH, unit);
				widths.push_back(w);
				total += w;
			}
			total += 16.0f * unit * (hints.size() - 1);
			float x = screenMin.x + (W - total) * 0.5f;
			for (size_t i = 0; i < hints.size(); i++)
			{
				_DrawHintPill(dl, ImVec2(x, y), pillH, hints[i].glyph, hints[i].color, hints[i].text, unit);
				x += widths[i] + 16.0f * unit;
			}
		}

		_DrawOnScreenKeyboard();

		// messages
		{
			std::unique_lock _l(s_mutex);
			if (!s_messages.empty())
			{
				const Message msg = s_messages.front();
				_l.unlock();
				if (!ImGui::IsPopupOpen("##message"))
					ImGui::OpenPopup("##message");
				ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x * 0.6f, 0.0f));
				if (ImGui::BeginPopupModal("##message", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
				{
					ImGui::PushFont(s_fontLarge);
					ImGui::TextUnformatted(msg.title.c_str());
					ImGui::PopFont();
					ImGui::TextWrapped("%s", msg.text.c_str());
					ImGui::Spacing();
					if (ImGui::Button(_TR("OK")) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false))
					{
						std::unique_lock _l2(s_mutex);
						if (!s_messages.empty())
							s_messages.erase(s_messages.begin());
						ImGui::CloseCurrentPopup();
					}
					ImGui::EndPopup();
				}
			}
			// #963 one-time, non-blocking notice (stats are on by default): a small panel at the bottom, any button
			// (pad, key or click) dismisses it and still does what it normally does
			else if (HostStats::IsAvailable() && HostStats::NeedsNotice())
			{
				_l.unlock();
				const float width = viewport->WorkSize.x * 0.5f;
				ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + (viewport->WorkSize.x - width) * 0.5f, viewport->WorkPos.y + viewport->WorkSize.y * 0.78f), ImGuiCond_Always);
				ImGui::SetNextWindowSize(ImVec2(width, 0.0f));
				ImGui::SetNextWindowBgAlpha(0.92f);
				if (ImGui::Begin("##statsnotice", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings))
				{
					ImGui::TextWrapped("%s", _TR("Cemu shares anonymous play counts (random ID, game, version, console). Turn off in Settings > Privacy."));
					ImGui::TextDisabled("%s", HostStats::kPrivacyUrl);
				}
				ImGui::End();
				bool pressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
				for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END && !pressed; k++)
				{
					if ((k >= ImGuiKey_GamepadLStickLeft && k <= ImGuiKey_GamepadRStickDown) || (k >= ImGuiKey_MouseLeft && k <= ImGuiKey_MouseWheelY))
						continue; // stick drift and mouse moves aren't presses
					pressed = ImGui::IsKeyPressed((ImGuiKey)k, false);
				}
				if (pressed)
					HostStats::DismissNotice();
			}
		}
	}
	ImGui::End();

	if (s_messageSound.exchange(false))
		HostSounds::Play(HostSounds::Sfx::Error);
	else if (launch || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false))
		HostSounds::Play(HostSounds::Sfx::Select);
	else if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		HostSounds::Play(HostSounds::Sfx::Back);
	else if (s_tab != soundTab)
		HostSounds::Play(HostSounds::Sfx::Tab);
	else if (s_selectedGame != soundGame || (ImGui::GetCurrentContext()->NavId != soundFocus && soundFocus != 0))
		HostSounds::Play(HostSounds::Sfx::Move);

	auto deferred = std::move(s_deferred);
	s_deferred.clear();
	for (auto& fn : deferred)
		fn();
	if (!launch && s_pendingLaunch)
	{
		launch = s_pendingLaunch;
		s_pendingLaunch.reset();
	}
	return launch;
}

void HostUI::PushMessage(std::string title, std::string text)
{
	s_messageSound = true;
	std::unique_lock _l(s_mutex);
	s_messages.emplace_back(Message{ std::move(title), std::move(text) });
}

void HostUI::SetStatus(bool /*isIdle*/, bool /*isLoading*/, double fps)
{
	std::unique_lock _l(s_mutex);
	s_fps = fps;
}

double HostUI::GetFPS()
{
	std::unique_lock _l(s_mutex);
	return s_fps;
}

void HostUI::RequestGameListRefresh()
{
	std::unique_lock _l(s_mutex);
	s_refreshRequested = true;
}

bool HostUI::HandleBack()
{
	if (s_tab != 0)
	{
		s_tab = 0;
		return true;
	}
	return false;
}

void HostUI::SetLastSessionProblem(std::string title, std::string text)
{
	s_lastSessionProblem = Message{ std::move(title), std::move(text) };
	s_noticeFocused = true;
	s_noticeWantsNavFocus = true;
}

void HostUI::SetTextureProvider(std::function<void*(uint64 key, const uint8* rgba, int width, int height)> provider)
{
	s_textureProvider = std::move(provider);
}
