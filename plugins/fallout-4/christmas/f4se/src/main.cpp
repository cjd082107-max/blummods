// BlumMods Christmas add-on for Fallout 4 (Carter's TikTok LIVE, December 2026).
//
// Everything here is a switch that can be flipped back: nothing is written into game records, nothing is spawned.
//   snow      forces BlumXmasSnowWeather (BlumModsChristmas.esl) as the weather override; off = override released.
//   lights    enables the per-settlement switch markers in BlumModsChristmas.esl for settlements the player owns.
//             The light strings, tree and 2 small non-shadow lights hang off those markers, and the game draws them
//             only when that settlement is loaded (i.e. Carter is nearby). Off = markers disabled again.
//             Also turns on Bethesda's own Diamond City Christmas decorations (they normally show only on the in-game
//             date Dec 25).
//   santa     while the player wears any armor or clothing (not power armor), a cosmetic copy of the Santa outfit
//             (spare slot, no armor rating) is worn and the real pieces are hidden. The real pieces stay equipped,
//             so their protection still counts. Nothing worn -> no Santa. Off -> Santa removed, pieces shown again.
//
// Switches: Documents\My Games\Fallout4\F4SE\BlumMods.Christmas.txt (made on first run, re-read every 2 seconds,
// so they work without restarting the game).
#include "pch.h"

namespace
{
	constexpr auto PLUGIN_VERSION = "1.0.3";
	constexpr auto ESL = "BlumModsChristmas.esl"sv;

	// ids inside BlumModsChristmas.esl (see tools/make_christmas.py)
	constexpr std::uint32_t LOCAL_WEATHER = 0x801;
	constexpr std::uint32_t LOCAL_SANTA_ARMO = 0x804;

	// Fallout4.esm
	constexpr std::uint32_t DMND_CHRISTMAS_MARKER = 0x4408C;
	constexpr std::uint32_t PLAYER_FACTION = 0x1C21C;
	constexpr std::uint32_t PLAYER_BASE = 0x7;
	constexpr std::uint32_t AV_WORKSHOP_POPULATION = 0x12723E;
	constexpr std::uint32_t KW_POWER_ARMOR = 0x4D8A1;  // ArmorTypePower

	struct Switches
	{
		bool christmas = true;
		bool snow = true;
		bool lights = true;
		bool santa = true;
	};

	std::mutex  g_lock;
	Switches    g_sw;
	std::atomic<bool> g_inGame{ false };
	std::atomic<bool> g_dataReady{ false };
	std::thread::id   g_mainThread;  // set in plugin load (the game's main thread)
	std::atomic<bool> g_resetPending{ false };  // set by the load messages; the reset itself runs in a main-thread task
	int g_settled = 0;                          // main-thread ticks in a row with the game fully loaded (4 per second)
	constexpr int SETTLE_TICKS = 20;            // 5 s after a load / death reload before anything is touched

	struct Settlement
	{
		std::uint32_t bench;   // workbench reference (Fallout4.esm)
		std::uint32_t marker;  // switch marker, id inside the ESL
		std::string   name;
		int           state = -1;  // what we last set: -1 unknown, 0 disabled, 1 enabled
	};
	std::vector<Settlement> g_settlements;

	bool g_weatherForced = false;
	bool g_dmndEnabledByUs = false;
	std::vector<RE::NiAVObject*> g_hidden;  // armor parts we culled (compared only, never dereferenced later)

	std::wstring DocsFile(const wchar_t* name)
	{
		std::wstring out;
		PWSTR docs = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
			out = std::wstring(docs) + L"\\My Games\\Fallout4\\F4SE\\" + name;
			CoTaskMemFree(docs);
		}
		return out;
	}

	// ---------- switches file ----------
	std::filesystem::file_time_type g_switchTime{};

	void ReadSwitches(bool force)
	{
		const auto file = DocsFile(L"BlumMods.Christmas.txt");
		if (file.empty()) return;
		std::error_code ec;
		if (!std::filesystem::exists(file, ec)) {
			std::ofstream out(file);
			out << "# BlumMods Christmas theme for Fallout 4. 1 = on, 0 = off. Saved changes work within 2 seconds.\n"
			       "# christmas=0 switches everything below off at once.\n"
			       "christmas=1\n"
			       "# snowfall (a snowy overcast sky)\n"
			       "snow=1\n"
			       "# Christmas lights in the settlements you own + Diamond City's own decorations\n"
			       "lights=1\n"
			       "# Santa outfit shown over your armor or clothes (the armor's protection still counts)\n"
			       "santa=1\n";
		}
		const auto t = std::filesystem::last_write_time(file, ec);
		if (ec || (!force && t == g_switchTime)) return;
		g_switchTime = t;
		Switches s;
		std::ifstream in(file);
		std::string line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			const auto eq = line.find('=');
			if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
			const auto key = line.substr(0, eq);
			const bool on = line.substr(eq + 1).starts_with("1");
			if (key == "christmas") s.christmas = on;
			else if (key == "snow") s.snow = on;
			else if (key == "lights") s.lights = on;
			else if (key == "santa") s.santa = on;
		}
		std::scoped_lock l{ g_lock };
		g_sw = s;
		REX::INFO("Switches: christmas={} snow={} lights={} santa={}", s.christmas, s.snow, s.lights, s.santa);
	}

	Switches Sw()
	{
		std::scoped_lock l{ g_lock };
		return g_sw;
	}

	void ReadSettlements()
	{
		// next to this DLL: Data\F4SE\Plugins\BlumMods.Christmas.settlements.txt (written by make_christmas.py)
		std::ifstream in("Data\\F4SE\\Plugins\\BlumMods.Christmas.settlements.txt");
		std::string line;
		while (std::getline(in, line)) {
			if (line.empty() || line[0] == '#') continue;
			Settlement s;
			char name[128]{};
			if (std::sscanf(line.c_str(), "%x %x %127s", &s.bench, &s.marker, name) >= 2) {
				s.name = name;
				g_settlements.push_back(s);
			}
		}
		REX::INFO("{} settlements known", g_settlements.size());
	}

	// Fully loaded: no loading screen, player in a cell with 3D and alive. A death reload passes through all of these,
	// so nothing runs while the game is loading, dying or swapping the player's 3D.
	bool GameReady()
	{
		if (!g_inGame || !g_dataReady) return false;
		// during a death reload F4SE tasks can be drained by the loading thread: never act there
		if (std::this_thread::get_id() != g_mainThread) return false;
		auto ui = RE::UI::GetSingleton();
		if (!ui || ui->GetMenuOpen(RE::BSFixedString("LoadingMenu")) || ui->GetMenuOpen(RE::BSFixedString("FaderMenu")))
			return false;
		auto player = RE::PlayerCharacter::GetSingleton();
		return player && player->parentCell && player->Get3D() && player->lifeState == 0;  // 0 = alive
	}

	// main thread only (tasks): resets what the previous game left, after a load
	void ResetAfterLoad()
	{
		g_weatherForced = false;
		g_dmndEnabledByUs = false;
		g_hidden.clear();
		for (auto& s : g_settlements) s.state = -1;
	}

	template <class T>
	T* EslForm(std::uint32_t local)
	{
		auto dh = RE::TESDataHandler::GetSingleton();
		return dh ? dh->LookupForm<T>(local, ESL) : nullptr;
	}

	// ---------- snow ----------
	void Snow(const Switches& s)
	{
		auto sky = RE::Sky::GetSingleton();
		auto weather = EslForm<RE::TESWeather>(LOCAL_WEATHER);
		if (!sky || !weather) return;
		const bool want = s.christmas && s.snow;
		if (want) {
			if (sky->overrideWeather != weather) {
				sky->ForceWeather(weather, true);
				if (!g_weatherForced) REX::INFO("Snow on");
				g_weatherForced = true;
			}
		} else if (g_weatherForced || sky->overrideWeather == weather) {
			sky->ReleaseWeatherOverride();
			g_weatherForced = false;
			REX::INFO("Snow off");
		}
	}

	// ---------- lights ----------
	// WorkshopScript.SetOwnedByPlayer(true) does SetActorOwner(player base). (Settler count is NOT a sign: Covenant,
	// Bunker Hill, the farms... have people from the start; 1.0.0 lit those too.)
	bool OwnedByPlayer(RE::TESObjectREFR* bench, Settlement& st)
	{
		const auto owner = bench->GetOwner();
		const auto id = owner ? owner->GetFormID() : 0;
		if (st.state < 0) {
			static auto pop = RE::TESForm::GetFormByID<RE::ActorValueInfo>(AV_WORKSHOP_POPULATION);
			REX::INFO("{}: owner {:08X}, settlers {}", st.name, id, pop ? bench->GetActorValue(*pop) : -1.0F);
		}
		return id == PLAYER_BASE || id == PLAYER_FACTION;
	}

	void SetEnabled(RE::TESObjectREFR* ref, bool on)
	{
		const bool disabled = (ref->GetFormFlags() & 0x800) != 0;
		if (on && disabled) ref->Enable(false);
		if (!on && !disabled) ref->Disable();
	}

	void Lights(const Switches& s)
	{
		const bool want = s.christmas && s.lights;
		for (auto& st : g_settlements) {
			auto marker = EslForm<RE::TESObjectREFR>(st.marker);
			auto bench = RE::TESForm::GetFormByID<RE::TESObjectREFR>(st.bench);
			if (!marker || !bench) continue;
			const bool on = want && OwnedByPlayer(bench, st);
			if (st.state == (on ? 1 : 0) && ((marker->GetFormFlags() & 0x800) == 0) == on) continue;
			SetEnabled(marker, on);
			if (st.state != (on ? 1 : 0)) REX::INFO("Lights {} at {}", on ? "on" : "off", st.name);
			st.state = on ? 1 : 0;
		}
		if (auto dmnd = RE::TESForm::GetFormByID<RE::TESObjectREFR>(DMND_CHRISTMAS_MARKER)) {
			const bool disabled = (dmnd->GetFormFlags() & 0x800) != 0;
			if (want && disabled) {
				dmnd->Enable(false);
				g_dmndEnabledByUs = true;
				REX::INFO("Diamond City decorations on");
			} else if (!want && g_dmndEnabledByUs && !disabled) {
				dmnd->Disable();
				g_dmndEnabledByUs = false;
				REX::INFO("Diamond City decorations off");
			}
		}
	}

	// ---------- Santa over armor ----------
	bool HideSlot(std::size_t i)
	{
		// body (33), the under/over armor pieces (36-45); hats (30/46) stay as they are
		return i == 3 || (i >= 6 && i <= 15);
	}

	void ShowHidden(RE::BipedAnim* biped)
	{
		if (g_hidden.empty() || !biped) { g_hidden.clear(); return; }
		for (std::size_t i = 0; i < std::to_underlying(RE::BIPED_OBJECT::kTotal); ++i) {
			auto part = biped->object[i].partClone.get();
			if (part && std::find(g_hidden.begin(), g_hidden.end(), part) != g_hidden.end()) part->SetAppCulled(false);
		}
		g_hidden.clear();
	}

	void Santa(const Switches& s)
	{
		auto player = RE::PlayerCharacter::GetSingleton();
		auto santa = EslForm<RE::TESObjectARMO>(LOCAL_SANTA_ARMO);
		if (!player || !santa) return;
		auto biped = player->biped.get();
		if (!biped) return;

		static auto paKeyword = RE::TESForm::GetFormByID<RE::BGSKeyword>(KW_POWER_ARMOR);
		bool wearing = false, powerArmor = false, santaOn = false;
		for (std::size_t i = 0; i < std::to_underlying(RE::BIPED_OBJECT::kTotal); ++i) {
			auto form = biped->object[i].parent.object;
			auto armo = form ? form->As<RE::TESObjectARMO>() : nullptr;
			if (!armo) continue;
			if (armo == santa) { santaOn = true; continue; }
			if (paKeyword && armo->HasKeyword(paKeyword)) powerArmor = true;
			if (HideSlot(i)) wearing = true;
		}
		const bool want = s.christmas && s.santa && wearing && !powerArmor;
		auto equip = RE::ActorEquipManager::GetSingleton();
		if (!equip) return;

		if (want) {
			if (!santaOn) {
				if (player->GetInventoryObjectCount(santa) == 0)
					player->AddObjectToContainer(santa, nullptr, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);
				equip->EquipObject(player, RE::BGSObjectInstance(santa, nullptr), 0, 1, nullptr, false, true, false, true, false);
				REX::INFO("Santa on");
				return;  // the 3D is rebuilt; hide on the next tick
			}
			// hide every real piece in the armor/clothing slots (rebuilt by the game after each equip, so checked
			// again every tick)
			for (std::size_t i = 0; i < std::to_underlying(RE::BIPED_OBJECT::kTotal); ++i) {
				if (!HideSlot(i)) continue;
				auto& o = biped->object[i];
				auto form = o.parent.object;
				if (!form || form == santa || !form->As<RE::TESObjectARMO>()) continue;
				auto part = o.partClone.get();
				if (part && !part->GetAppCulled()) {
					part->SetAppCulled(true);
					if (std::find(g_hidden.begin(), g_hidden.end(), part) == g_hidden.end()) g_hidden.push_back(part);
				}
			}
		} else {
			ShowHidden(biped);
			if (player->GetInventoryObjectCount(santa) > 0) {
				if (santaOn) {
					RE::BGSObjectInstance inst(santa, nullptr);
					equip->UnequipObject(player, &inst, 1, nullptr, 0, false, true, false, true, nullptr);
				}
				RE::TESObjectREFR::RemoveItemData data(santa, 99);
				player->RemoveItem(data);
				REX::INFO("Santa off");
			}
		}
	}

	void Tick()
	{
		if (std::this_thread::get_id() != g_mainThread) return;  // not even the counters off the main thread
		if (!GameReady()) {
			g_settled = 0;
			return;
		}
		if (g_resetPending.exchange(false)) {
			ResetAfterLoad();
			g_settled = 0;
		}
		if (g_settled < SETTLE_TICKS) {
			if (++g_settled == SETTLE_TICKS) REX::INFO("Game settled, Christmas on");
			return;
		}
		const auto s = Sw();
		try { Snow(s); } catch (...) { REX::WARN("snow failed"); }
		try { Santa(s); } catch (...) { REX::WARN("santa failed"); }
	}

	void SlowTick()
	{
		if (!GameReady() || g_resetPending || g_settled < SETTLE_TICKS) return;
		try { Lights(Sw()); } catch (...) { REX::WARN("lights failed"); }
	}

	void Loop()
	{
		for (int tick = 0;; ++tick) {
			std::this_thread::sleep_for(250ms);
			try {
				if (tick % 8 == 0) ReadSwitches(false);
				if (auto tasks = F4SE::GetTaskInterface()) {
					tasks->AddTask([]() { Tick(); });
					if (tick % 20 == 5) tasks->AddTask([]() { SlowTick(); });  // every 5 s
				}
			} catch (...) {
			}
		}
	}

	void OnF4SE(F4SE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg) return;
		switch (a_msg->type) {
		case F4SE::MessagingInterface::kGameDataReady:
			{
				static bool started = false;
				if (started) return;
				started = true;
				if (!RE::TESDataHandler::GetSingleton()->LookupModByName(ESL)) {
					REX::WARN("{} is not loaded: Christmas add-on stays off", ESL);
					return;
				}
				ReadSettlements();
				ReadSwitches(true);
				g_dataReady = true;
				std::thread(Loop).detach();
				REX::INFO("BlumMods Christmas {} ready", PLUGIN_VERSION);
				break;
			}
		case F4SE::MessagingInterface::kPreLoadGame:
			// only flags here: this runs on the loading thread, the game objects are not ours to touch
			g_inGame = false;
			g_resetPending = true;
			break;
		case F4SE::MessagingInterface::kPostLoadGame:
		case F4SE::MessagingInterface::kNewGame:
			g_inGame = true;
			break;
		default:
			break;
		}
	}
}

namespace
{
	// keep the last 3 logs: BlumMods.Christmas.log -> .1.log -> .2.log -> .3.log (before the new log is opened)
	void KeepOldLogs()
	{
		const auto log = DocsFile(L"BlumMods.Christmas.log");
		if (log.empty()) return;
		const auto stem = log.substr(0, log.size() - 4);
		std::error_code ec;
		for (int i = 3; i >= 1; --i) {
			const auto from = i == 1 ? log : stem + L"." + std::to_wstring(i - 1) + L".log";
			const auto to = stem + L"." + std::to_wstring(i) + L".log";
			if (std::filesystem::exists(from, ec)) std::filesystem::rename(from, to, ec);
		}
	}
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
	g_mainThread = std::this_thread::get_id();
	KeepOldLogs();
	F4SE::Init(a_f4se);
	if (auto messaging = F4SE::GetMessagingInterface()) messaging->RegisterListener(OnF4SE);
	REX::INFO("BlumMods Christmas {} loaded", PLUGIN_VERSION);
	return true;
}
