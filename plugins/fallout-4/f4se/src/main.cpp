// BlumMods for Fallout 4 (F4SE plugin).
//
// Carter (2026-12-04): events must happen by themselves, with no console opening and nothing typed.
// The BlumMods app still decides WHAT happens (it fills in the lines from plugin.json, picks the random
// parts, runs the timers). This plugin only:
//   1. connects to the app at ws://127.0.0.1:21777/mods (like the BepInEx plugins),
//   2. runs each line it is sent inside the game with Console::ExecuteCommand, which needs no open console,
//   3. draws a countdown for timed events (invincibility, freeze, jail) on Fallout's own HUD, in its font and
//      the player's HUD colour.
//
// Messages from the app:
//   {"type":"lines","lines":["player.placeatme 001423AD 1 300 0", ...]}
//   {"type":"timer","key":"god","label":"INVINCIBILITY","seconds":30}   (seconds 0 = remove)
//   {"type":"gun","weapon":"0001F669","mods":["000F1E37", ...],"ammo":60,"name":"","tweak":{...}}  (random / custom gun, equipped)
// Messages to the app: {"type":"hello",...} and {"type":"log","text":"..."}.

namespace
{
	constexpr auto PLUGIN_VERSION = "2.4.3";

	// ---------- tiny JSON helpers (the app's messages are small and flat) ----------
	std::string Unescape(const std::string& s)
	{
		std::string out;
		for (std::size_t i = 0; i < s.size(); ++i) {
			if (s[i] == '\\' && i + 1 < s.size()) {
				char c = s[++i];
				switch (c) {
				case 'n': out += ' '; break;
				case 't': out += ' '; break;
				case 'u': i += 4; out += '?'; break;
				default: out += c; break;
				}
			} else {
				out += s[i];
			}
		}
		return out;
	}

	// The string that starts at s[i] (s[i] == '"'); i ends just past the closing quote.
	std::string ReadString(const std::string& s, std::size_t& i)
	{
		std::string raw;
		for (++i; i < s.size(); ++i) {
			if (s[i] == '\\' && i + 1 < s.size()) { raw += s[i]; raw += s[++i]; continue; }
			if (s[i] == '"') { ++i; break; }
			raw += s[i];
		}
		return Unescape(raw);
	}

	std::size_t FindKey(const std::string& s, const char* key)
	{
		const auto needle = std::string("\"") + key + "\"";
		auto p = s.find(needle);
		if (p == std::string::npos) return p;
		p = s.find(':', p + needle.size());
		if (p == std::string::npos) return p;
		++p;
		while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
		return p;
	}

	std::string GetString(const std::string& s, const char* key)
	{
		auto p = FindKey(s, key);
		if (p == std::string::npos || p >= s.size() || s[p] != '"') return {};
		return ReadString(s, p);
	}

	double GetNumber(const std::string& s, const char* key, double fallback)
	{
		auto p = FindKey(s, key);
		if (p == std::string::npos) return fallback;
		try { return std::stod(s.substr(p, 32)); } catch (...) { return fallback; }
	}

	std::vector<std::string> GetStringArray(const std::string& s, const char* key)
	{
		std::vector<std::string> out;
		auto p = FindKey(s, key);
		if (p == std::string::npos || p >= s.size() || s[p] != '[') return out;
		for (++p; p < s.size() && s[p] != ']';) {
			if (s[p] == '"') out.push_back(ReadString(s, p));
			else ++p;
		}
		return out;
	}

	std::string Esc(const std::string& s)
	{
		std::string out;
		for (char c : s) {
			if (c == '"' || c == '\\') { out += '\\'; out += c; }
			else if (c == '\n' || c == '\r') out += ' ';
			else out += c;
		}
		return out;
	}

	// Lines from the app may only be plain console text (letters, digits, spaces, dots, colons, _ + -) and only
	// the commands BlumMods' Fallout 4 actions use (2.4.2 security pass): placeatme / additem / removeitem /
	// setav / modav / forceav / equipitem on the player, tgm, and setgs of the two knock-back settings. Anything
	// else (qqq, coc, save, load, bat, setini, kill...) is refused, even if a bad manifest or a fake app sent it.
	bool SafeLine(const std::string& l)
	{
		if (l.empty() || l.size() > 160) return false;
		for (unsigned char c : l)
			if (!(std::isalnum(c) || c == ' ' || c == '.' || c == ':' || c == '_' || c == '+' || c == '-')) return false;
		std::string s;
		for (unsigned char c : l) s += static_cast<char>(std::tolower(c));
		const bool onPlayer = s.starts_with("player.");
		const std::string rest = onPlayer ? s.substr(7) : s;
		const std::string verb = rest.substr(0, rest.find(' '));
		if (onPlayer) {
			static const std::set<std::string> PLAYER_VERBS{ "placeatme", "additem", "removeitem", "setav", "modav", "forceav", "equipitem" };
			return PLAYER_VERBS.contains(verb);
		}
		if (verb == "tgm") return rest == "tgm";
		if (verb == "setgs") return rest.starts_with("setgs fgameplayimpulsemultbiped ") || rest.starts_with("setgs fgameplayimpulsescale ");
		return false;
	}

	// ---------- connection to the BlumMods app (WinHTTP WebSocket, its own thread) ----------
	std::mutex       g_sendLock;
	HINTERNET        g_socket = nullptr;
	std::deque<std::string> g_outbox;
	std::mutex       g_outboxLock;

	void Queue(const std::string& json)
	{
		std::scoped_lock l{ g_outboxLock };
		if (g_outbox.size() < 200) g_outbox.push_back(json);
	}

	void Say(const std::string& text)
	{
		REX::INFO("{}", text);
		Queue("{\"type\":\"log\",\"text\":\"" + Esc(text) + "\"}");
	}

	bool SendNow(const std::string& json)
	{
		std::scoped_lock l{ g_sendLock };
		if (!g_socket) return false;
		return WinHttpWebSocketSend(g_socket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, (PVOID)json.data(), (DWORD)json.size()) == NO_ERROR;
	}

	void FlushOutbox()
	{
		for (;;) {
			std::string msg;
			{
				std::scoped_lock l{ g_outboxLock };
				if (g_outbox.empty()) return;
				msg = std::move(g_outbox.front());
				g_outbox.pop_front();
			}
			if (!SendNow(msg)) return;
		}
	}

	void HandleMessage(const std::string& json);

	void ConnectionLoop()
	{
		bool announced = false;
		for (;;) {
			HINTERNET session = WinHttpOpen(L"BlumMods-Fallout4", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
			HINTERNET connect = session ? WinHttpConnect(session, L"127.0.0.1", 21777, 0) : nullptr;
			HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", L"/mods", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0) : nullptr;
			HINTERNET socket = nullptr;
			if (request &&
				WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) &&
				WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
				WinHttpReceiveResponse(request, nullptr)) {
				socket = WinHttpWebSocketCompleteUpgrade(request, 0);
			}
			if (request) WinHttpCloseHandle(request);

			if (socket) {
				{ std::scoped_lock l{ g_sendLock }; g_socket = socket; }
				announced = false;
				REX::INFO("Connected to the BlumMods app");
				SendNow(std::string("{\"type\":\"hello\",\"game\":\"Fallout 4\",\"plugin\":\"") + PLUGIN_VERSION + "\"}");

				std::atomic<bool> open{ true };
				std::thread sender([&open] {
					while (open) { FlushOutbox(); std::this_thread::sleep_for(100ms); }
				});

				std::vector<char> buf(64 * 1024);
				std::string message;
				bool tooBig = false;
				for (;;) {
					DWORD read = 0;
					WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
					if (WinHttpWebSocketReceive(socket, buf.data(), (DWORD)buf.size(), &read, &type) != NO_ERROR) break;
					if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
					// A message too big for us is dropped as it arrives, so it can't eat memory.
					if (!tooBig && message.size() + read <= 256 * 1024) message.append(buf.data(), read);
					else { tooBig = true; message.clear(); }
					if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
						if (!tooBig) {
							try { HandleMessage(message); } catch (...) { REX::WARN("Skipped a message from the app"); }
						} else {
							REX::WARN("Skipped a message from the app that was too big");
						}
						message.clear();
						tooBig = false;
					}
				}
				open = false;
				sender.join();
				{ std::scoped_lock l{ g_sendLock }; g_socket = nullptr; }
				WinHttpCloseHandle(socket);
				REX::INFO("Lost the BlumMods app, reconnecting");
			} else if (!announced) {
				REX::INFO("BlumMods app not reachable yet, will keep trying");
				announced = true;
			}
			if (connect) WinHttpCloseHandle(connect);
			if (session) WinHttpCloseHandle(session);
			std::this_thread::sleep_for(3s);
		}
	}

	// ---------- running things inside the game, only when it is safe ----------
	// 2.4.2: the 2.4.1 jail broke the game because a task ran WHILE a loading screen was up (the log showed it on
	// the loading thread, not the game's main thread) and moved the player in the middle of the load. Now every
	// game task first checks that a save is loaded and no loading screen is up; if the game is busy, the task
	// waits (TimerLoop tries it again every quarter second) instead of running at a bad moment.
	bool GameBusy()
	{
		auto player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->GetParentCell()) return true;
		auto ui = RE::UI::GetSingleton();
		return !ui || ui->GetMenuOpen(RE::BSFixedString("LoadingMenu"));
	}

	struct Later
	{
		std::string           what;
		std::function<void()> fn;
		int                   tries;
	};
	std::mutex         g_laterLock;
	std::vector<Later> g_later;  // tasks waiting for a loading screen to end

	// tries: how many quarter seconds it may wait (240 = 1 minute); -1 = if the game is busy, just skip it.
	void WhenReady(std::string what, std::function<void()> fn, int tries = 240)
	{
		F4SE::GetTaskInterface()->AddTask([what = std::move(what), fn = std::move(fn), tries]() mutable {
			bool busy = true;
			try { busy = GameBusy(); } catch (...) {}
			if (busy) {
				if (tries < 0) return;
				if (tries == 0) { Say(what + " skipped: the game was loading for too long"); return; }
				std::scoped_lock l{ g_laterLock };
				if (g_later.size() < 500) g_later.push_back(Later{ std::move(what), std::move(fn), tries - 1 });
				return;
			}
			try { fn(); } catch (...) { REX::WARN("{} failed", what); }
		});
	}

	// Called by TimerLoop: hands the waiting tasks back to the game.
	void RetryLater()
	{
		std::vector<Later> later;
		{ std::scoped_lock l{ g_laterLock }; later.swap(g_later); }
		for (auto& t : later) WhenReady(std::move(t.what), std::move(t.fn), t.tries);
	}

	void RunLines(std::vector<std::string> lines)
	{
		WhenReady("Event", [lines = std::move(lines)]() {
			int ran = 0;
			for (const auto& l : lines) {
				if (!SafeLine(l)) { Say("Refused a console line that BlumMods doesn't use: " + l); continue; }
				RE::Console::ExecuteCommand(l.c_str());
				++ran;
			}
			RE::Console::RunQueuedCommands();
			REX::INFO("Ran {} line(s)", ran);
		});
	}

	// ---------- guns ----------
	// "Give random gun": one random gun with a random part in each of its own slots (the app picks only parts
	// made for that gun; forced foreign parts glitched the model and the firing, Carter 2026-12-04).
	// "Give random modded gun": a named custom gun (parts + legendary parts) plus a tweak the mod applies on
	// top: another projectile, more projectiles per shot, faster firing, more damage. Instance data is rebuilt
	// by the game on loads and workbench edits, so the tweaks are kept in BlumMods.guns.txt (by gun name) and
	// re-applied every few seconds to any gun in his inventory with that name.
	std::uint32_t HexId(const std::string& s)
	{
		try { return static_cast<std::uint32_t>(std::stoul(s, nullptr, 16)); } catch (...) { return 0; }
	}

	int AmmoAmount(std::uint32_t ammoId, int normal)
	{
		switch (ammoId) {
		case 0x000E6B2E: return 4;    // mini nuke
		case 0x000CABA3: return 8;    // missile
		case 0x00075FE4: return std::max(2, normal);  // fusion core
		case 0x000CAC78: return 400;  // flamer fuel
		default:         return normal;
		}
	}

	struct Tweak
	{
		std::uint32_t projectile = 0;   // BGSProjectile form ID, 0 = keep
		int           projectiles = 0;  // per shot, 0 = keep
		float         speed = 0;        // multiplier on the base gun's firing speed, 0 = keep
		int           damage = 0;       // base damage, 0 = keep
		[[nodiscard]] bool Any() const { return projectile || projectiles > 0 || speed > 0 || damage > 0; }
	};
	std::mutex                      g_tweakLock;
	std::map<std::string, Tweak>    g_tweaks;   // custom gun name -> tweak
	bool                            g_tweaksLoaded = false;

	std::wstring TweakFile()
	{
		std::wstring out;
		PWSTR docs = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
			out = std::wstring(docs) + L"\\My Games\\Fallout4\\F4SE\\BlumMods.guns.txt";
			CoTaskMemFree(docs);
		}
		return out;
	}

	void LoadTweaks()  // caller holds g_tweakLock
	{
		if (g_tweaksLoaded) return;
		g_tweaksLoaded = true;
		std::ifstream in(TweakFile());
		std::string line;
		while (std::getline(in, line)) {
			std::vector<std::string> f;
			std::size_t start = 0, bar;
			while ((bar = line.find('|', start)) != std::string::npos) { f.push_back(line.substr(start, bar - start)); start = bar + 1; }
			f.push_back(line.substr(start));
			if (f.size() < 5 || f[0].empty() || f[0].size() > 40 || g_tweaks.size() >= 200) continue;
			if (!f[4].empty() && f[4].back() == '\r') f[4].pop_back();
			Tweak t;
			t.projectile = HexId(f[1]);
			try { t.projectiles = std::stoi(f[2]); t.speed = std::stof(f[3]); t.damage = std::stoi(f[4]); } catch (...) {}
			// The file can be edited by hand: keep every value in the same range the app allows.
			t.projectiles = std::clamp(t.projectiles, 0, 60);
			t.speed = std::isfinite(t.speed) ? std::clamp(t.speed, 0.0f, 10.0f) : 0.0f;
			t.damage = std::clamp(t.damage, 0, 60000);
			g_tweaks[f[0]] = t;
		}
	}

	void SaveTweaks()  // caller holds g_tweakLock
	{
		std::ofstream out(TweakFile(), std::ios::trunc);
		for (const auto& [name, t] : g_tweaks)
			out << name << '|' << std::format("{:08X}", t.projectile) << '|' << t.projectiles << '|' << t.speed << '|' << t.damage << '\n';
	}

	// Sets the tweak on one gun's instance data. Safe to call again and again (absolute values).
	void ApplyTweak(RE::TESObjectWEAP* weapon, RE::TESObjectWEAP::InstanceData* inst, const Tweak& t)
	{
		if (!weapon || !inst || !t.Any()) return;
		// 2.4.2: the ranged data and aim model can be shared by every gun of this type, so they are never changed in
		// place: when they don't already hold our values, this gun gets its own copy with them. (2.4.1 remembered
		// "our" copies by address, but once the game freed one, a shared block could reuse that address and then be
		// changed for every gun of that type.) Re-applying is a no-op once the values match.
		if ((t.projectile || t.projectiles > 0) && inst->rangedData) {
			auto rd = inst->rangedData;
			auto proj = t.projectile ? RE::TESForm::GetFormByID<RE::BGSProjectile>(t.projectile) : nullptr;
			using Count = decltype(rd->numProjectiles);
			const Count count = t.projectiles > 0 ? static_cast<Count>(std::min(t.projectiles, 60)) : rd->numProjectiles;
			if ((proj && rd->overrideProjectile != proj) || rd->numProjectiles != count) {
				auto copy = RE::malloc<RE::TESObjectWEAP::RangedData>();
				if (copy) {
					std::memcpy(copy, rd, sizeof(RE::TESObjectWEAP::RangedData));
					if (proj) copy->overrideProjectile = proj;
					copy->numProjectiles = count;
					inst->rangedData = copy;
				}
			}
		}
		if (t.speed > 0) inst->speed = weapon->weaponData.speed * t.speed;
		if (t.damage > 0) inst->attackDamage = static_cast<std::uint16_t>(std::min(t.damage, 60000));
		// Custom guns have no recoil (Carter 2026-12-04; normal random guns keep theirs): this gun gets its own copy of
		// the aim model with the recoil zeroed. Spread (the cone) stays, so shotguns still spread.
		if (auto aim = inst->aimModel) {
			const auto& cur = aim->aimModelData;
			const bool noRecoil = cur.aimModelRecoilMaxDegPerShot == 0.0f && cur.aimModelRecoilMinDegPerShot == 0.0f &&
			                      cur.aimModelRecoilHipMult == 0.0f && cur.aimModelRecoilArcDeg == 0.0f;
			if (!noRecoil) {
				auto copy = RE::malloc<RE::BGSAimModel>();
				if (copy) {
					std::memcpy(copy, aim, sizeof(RE::BGSAimModel));
					auto& a = copy->aimModelData;
					a.aimModelRecoilMaxDegPerShot = 0.0f;
					a.aimModelRecoilMinDegPerShot = 0.0f;
					a.aimModelRecoilHipMult = 0.0f;
					a.aimModelRecoilArcDeg = 0.0f;
					a.aimModelRecoilArcRotateDeg = 0.0f;
					a.aimModelRecoilShotsForRunaway = 0;
					inst->aimModel = copy;
				}
			}
		}
	}

	// Re-applies the tweaks to every custom gun in his inventory (game thread).
	void ReapplyTweaks()
	{
		if (GameBusy()) return;
		std::scoped_lock tl{ g_tweakLock };
		LoadTweaks();
		if (g_tweaks.empty()) return;
		auto player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->inventoryList) return;
		RE::BSAutoReadLock l{ player->inventoryList->rwLock };
		for (auto& item : player->inventoryList->data) {
			auto weapon = item.object ? item.object->As<RE::TESObjectWEAP>() : nullptr;
			if (!weapon) continue;
			std::uint32_t id = 0;
			for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++id) {
				auto text = stack->extra ? stack->extra->GetByType<RE::ExtraTextDisplayData>() : nullptr;
				const char* name = text ? text->displayName.c_str() : nullptr;
				if (!name || !*name) continue;
				auto it = g_tweaks.find(name);
				if (it == g_tweaks.end()) continue;
				ApplyTweak(weapon, static_cast<RE::TESObjectWEAP::InstanceData*>(item.GetInstanceData(id)), it->second);
			}
		}
	}

	void GiveGun(std::uint32_t weaponId, std::vector<std::uint32_t> modIds, int ammoCount, std::string name, Tweak tweak)
	{
		WhenReady("Gun", [=]() {
			auto player = RE::PlayerCharacter::GetSingleton();
			auto weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(weaponId);
			if (!player || !weapon) { Say(std::format("Gun: {:08X} is not a gun", weaponId)); return; }

			auto parts = new RE::BGSObjectInstanceExtra();
			int added = 0;
			for (auto id : modIds) {
				auto mod = RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(id);
				if (!mod) { REX::WARN("Gun: {:08X} is not a weapon part", id); continue; }
				parts->AddMod(*mod, 0, 1, false);
				++added;
			}
			RE::BSTSmartPointer<RE::ExtraDataList> extra{ new RE::ExtraDataList() };
			extra->AddExtra(parts);
			auto instance = static_cast<RE::TESObjectWEAP::InstanceData*>(extra->CreateInstanceData(weapon, name.empty()));
			if (!name.empty()) extra->SetOverrideName(name.c_str());
			if (!name.empty() && tweak.Any()) {
				std::scoped_lock tl{ g_tweakLock };
				LoadTweaks();
				g_tweaks[name] = tweak;
				SaveTweaks();
				ApplyTweak(weapon, instance, tweak);
			}
			player->AddObjectToContainer(weapon, extra, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);

			// Ammo for whatever it fires.
			RE::TESAmmo* ammo = instance && instance->ammo ? instance->ammo : weapon->weaponData.ammo;
			if (ammo && ammoCount > 0) {
				player->AddObjectToContainer(ammo, nullptr, AmmoAmount(ammo->GetFormID(), ammoCount), nullptr, RE::ITEM_REMOVE_REASON::kNone);
			}
			// Carter (2026-12-04): the new gun replaces the one in his hands. Find the exact stack we just added
			// (same ExtraDataList; else the newest stack of that gun) and equip it. The old gun stays in his inventory.
			bool equipped = false;
			std::uint32_t stackID = 0;
			RE::TBO_InstanceData* stackInstance = nullptr;
			bool found = false;
			if (player->inventoryList) {
				RE::BSAutoReadLock l{ player->inventoryList->rwLock };
				for (auto& item : player->inventoryList->data) {
					if (item.object != weapon) continue;
					std::uint32_t id = 0, last = 0;
					for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++id) {
						last = id;
						if (stack->extra.get() == extra.get()) { stackID = id; found = true; break; }
					}
					if (!found) stackID = last;
					stackInstance = item.GetInstanceData(stackID);
					found = true;
					break;
				}
			}
			if (stackInstance && stackInstance != instance && !name.empty() && tweak.Any()) {
				std::scoped_lock tl{ g_tweakLock };
				ApplyTweak(weapon, static_cast<RE::TESObjectWEAP::InstanceData*>(stackInstance), tweak);
			}
			if (found) {
				if (auto equip = RE::ActorEquipManager::GetSingleton()) {
					equipped = equip->EquipObject(player, RE::BGSObjectInstance(weapon, stackInstance), stackID, 1, nullptr, false, true, true, true, false);
				}
			}
			Say(std::format("Gun {:08X} \"{}\" with {} part(s), ammo {:08X}, {}", weaponId, name, added, ammo ? ammo->GetFormID() : 0, equipped ? "equipped" : "NOT equipped"));
		});
	}

	// ---------- jail ----------
	// Carter (2026-12-04): a jail event locks him in a cage in a little raider camp; the raiders hang around and
	// never turn hostile; the app shows the countdown and ends it.
	//
	// 2.4.2: the jail is built AROUND HIM, where he stands. 2.3.0-2.4.1 teleported him to zUnusedCave (a cave
	// Bethesda cut from the game) and built the camp there 3.5 s later. In Carter's game (2026-12-04) the cave
	// was still loading after 3.5 s, so the "he didn't arrive, send him back" step ran during the loading screen
	// (on the loading thread) and moved him in the middle of the load. He landed back where he was, but nothing
	// spawned any more after that, and the jail stayed "on" for good (a failed jail never reset itself), so a
	// second jail did nothing. Now there is no teleport and no loading screen at all, every step runs only when
	// no loading screen is up, and a jail that can't be built resets itself.
	constexpr std::uint32_t PLAYER_FACTION = 0x0001C21C;

	struct Prop
	{
		std::uint32_t base;
		float dx, dy, dz, angle;  // offset from where he stands
	};
	const std::array<Prop, 6> JAIL_PROPS{ {
		{ 0x001EDEF2, 0, 0, 0, 0 },          // RaiderCampCage01, around him
		{ 0x00065585, -230, 150, 0, 0 },     // CampFireMed01_Off_Blocks
		{ 0x001DA025, -230, 150, 12, 0 },    // FXFireMed01 (the flames)
		{ 0x0008ADF9, -230, 150, 80, 0 },    // defaultLightFire01Flicker
		{ 0x000DB85C, -230, 300, 0, 90 },    // NpcBenchStoneSit01 by the fire
		{ 0x002239CB, 260, 260, 0, 200 },    // Raider_Clutter01
	} };
	struct Spot
	{
		std::uint32_t npc;  // levelled raider list
		float dx, dy;
	};
	const std::array<Spot, 4> JAIL_RAIDERS{ {
		{ 0x00022E48, -330, -40 },  // LCharRaider
		{ 0x00022E48, 280, 120 },
		{ 0x00022E48, 40, -320 },
		{ 0x0007CE08, 300, -200 },  // LCharRaiderBoss
	} };
	constexpr float JAIL_HOLD = 160.0f;  // if he gets further than this from the cage centre, he is put back

	// Touched only by game tasks; the lock is just a guard.
	std::mutex                 g_jailLock;
	bool                       g_inJail = false;
	RE::NiPoint3               g_jailCenter;
	std::uint32_t              g_jailCell = 0;          // interior cell's form ID, 0 outside
	const void*                g_jailWorld = nullptr;   // outside: the worldspace
	std::vector<std::uint32_t> g_jailRefs;              // everything we spawned
	std::vector<std::uint32_t> g_jailBases;             // and what each one is (its base form)

	void Console(const std::vector<std::string>& lines)  // game thread, our own trusted lines
	{
		for (const auto& l : lines) RE::Console::ExecuteCommand(l.c_str());
		RE::Console::RunQueuedCommands();
	}

	std::set<std::uint32_t> DynamicRefs(RE::TESObjectCELL* cell)
	{
		std::set<std::uint32_t> out;
		cell->ForEachReference([&](RE::TESObjectREFR* ref) {
			if (ref && ref->GetFormID() >= 0xFF000000) out.insert(ref->GetFormID());
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return out;
	}

	// placeatme at him, then finds the one reference that wasn't in his cell before (dynamic form IDs get
	// reused, so "the highest ID" isn't always the newest). Returns its form ID, 0 if not found.
	std::uint32_t PlaceNew(RE::TESObjectCELL* cell, std::uint32_t base, bool actor)
	{
		const auto before = DynamicRefs(cell);
		Console({ std::format("player.placeatme {:08X} 1", base) });
		std::uint32_t found = 0;
		cell->ForEachReference([&](RE::TESObjectREFR* ref) {
			if (!ref || ref->GetFormID() < 0xFF000000 || ref->IsPlayerRef() || before.contains(ref->GetFormID())) return RE::BSContainer::ForEachResult::kContinue;
			const bool isActor = ref->GetFormType() == RE::ENUM_FORM_ID::kACHR;
			auto obj = ref->GetObjectReference();
			if (actor ? isActor : (obj && obj->GetFormID() == base)) {
				found = ref->GetFormID();
				return RE::BSContainer::ForEachResult::kStop;
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return found;
	}

	std::vector<std::string> PlaceLines(std::uint32_t id, float x, float y, float z, float angle)
	{
		return {
			std::format("{:08X}.setpos x {:.0f}", id, x), std::format("{:08X}.setpos y {:.0f}", id, y), std::format("{:08X}.setpos z {:.0f}", id, z),
			std::format("{:08X}.setangle z {:.0f}", id, angle),
			std::format("{:08X}.disable", id), std::format("{:08X}.enable", id),  // refresh collision after moving
		};
	}

	// 2.4.3 (Carter): no way out until the timer runs out. Fast travel is switched off while jailed. Every second
	// he is checked: if he got out of the cage he is put straight back (setpos when close, moveto the cage when he
	// is far away or went through a door / fast travel). Waiting or sleeping doesn't help: the jail runs on real
	// time in the app, and there is no bed in the cage. Loading a save doesn't help either: the app's jail is still
	// on (g_jailWanted), so the cage is built again around him after the load. God mode while jailed is run by the
	// app (the jail's timed "on"/"off" lines share the god-mode group with Invincible).
	std::atomic<bool> g_jailWanted{ false };  // the app says he is jailed (on until the app says off)
	std::uint32_t     g_jailCage = 0;         // the cage reference (pulled back to it)
	std::chrono::steady_clock::time_point g_jailLastPull{}, g_jailLastBuild{};
	bool              g_fastTravelOff = false;  // we switched fast travel off (and must switch it back on)
	bool              g_fastTravelEverOff = false;  // ...at some point this session (a save made in jail stores it off)

	// Refs from before a save load: only touched again if the ID still holds the same kind of object.
	std::vector<std::pair<std::uint32_t, std::uint32_t>> g_jailOrphans;  // ref id, base id

	std::uint32_t BaseOf(std::uint32_t refId)
	{
		auto ref = RE::TESForm::GetFormByID<RE::TESObjectREFR>(refId);
		auto obj = ref ? ref->GetObjectReference() : nullptr;
		return obj ? obj->GetFormID() : 0;
	}

	void CleanOrphans()  // caller holds g_jailLock
	{
		std::vector<std::string> lines;
		for (const auto& [id, base] : g_jailOrphans)
			if (base && BaseOf(id) == base) { lines.push_back(std::format("{:08X}.disable", id)); lines.push_back(std::format("{:08X}.markfordelete", id)); }
		if (!lines.empty()) { Console(lines); REX::INFO("Jail: removed {} thing(s) left from before the load", lines.size() / 2); }
		g_jailOrphans.clear();
	}

	void JailBuild()  // game task, caller holds g_jailLock
	{
		auto player = RE::PlayerCharacter::GetSingleton();
		auto cell = player ? player->GetParentCell() : nullptr;
		if (!cell || g_inJail || !g_jailWanted) return;
		g_jailLastBuild = std::chrono::steady_clock::now();
		CleanOrphans();
		g_inJail = true;
		g_jailRefs.clear();
		g_jailBases.clear();
		g_jailCage = 0;
		const auto c = player->GetPosition();
		g_jailCenter = c;
		g_jailCell = cell->IsInterior() ? cell->GetFormID() : 0;
		g_jailWorld = cell->IsInterior() ? nullptr : static_cast<const void*>(cell->worldSpace);

		int missing = 0;
		for (const auto& p : JAIL_PROPS) {
			if (auto id = PlaceNew(cell, p.base, false)) {
				g_jailRefs.push_back(id);
				g_jailBases.push_back(p.base);
				if (p.base == JAIL_PROPS[0].base && !g_jailCage) g_jailCage = id;
				Console(PlaceLines(id, c.x + p.dx, c.y + p.dy, c.z + p.dz, p.angle));
			} else {
				++missing;
				REX::WARN("Jail: could not place {:08X}", p.base);
			}
		}
		for (const auto& s : JAIL_RAIDERS) {
			if (auto id = PlaceNew(cell, s.npc, true)) {
				g_jailRefs.push_back(id);
				g_jailBases.push_back(BaseOf(id));
				Console({
					std::format("{:08X}.removefromallfactions", id),
					std::format("{:08X}.addtofaction {:08X} 0", id, PLAYER_FACTION),
					std::format("{:08X}.setav aggression 0", id),
					std::format("{:08X}.setav confidence 0", id),
					std::format("{:08X}.stopcombat", id),
					std::format("{:08X}.setpos x {:.0f}", id, c.x + s.dx), std::format("{:08X}.setpos y {:.0f}", id, s.dy + c.y), std::format("{:08X}.setpos z {:.0f}", id, c.z + 40),
				});
			} else {
				++missing;
				REX::WARN("Jail: could not place raider {:08X}", s.npc);
			}
		}
		if (g_jailRefs.empty()) {
			g_inJail = false;  // nothing could be built: don't stay "jailed"; TimerLoop tries again in 30 s
			Say("Jail: couldn't build the cage here, will try again");
			return;
		}
		Console({ "EnableFastTravel 0" });
		g_fastTravelOff = true;
		g_fastTravelEverOff = true;
		Say(std::format("Jail: cage built around him ({} things{})", g_jailRefs.size(), missing ? std::format(", {} missing", missing) : ""));
	}

	void JailStart()
	{
		g_jailWanted = true;
		WhenReady("Jail", []() {
			std::scoped_lock l{ g_jailLock };
			JailBuild();  // already jailed: nothing (the app just adds time)
		});
	}

	// Every second while the app says he is jailed: builds the cage if it isn't there (after a save load, or a
	// failed try 30 s ago), and puts him back in it if he got out.
	void JailHold()
	{
		WhenReady("Jail hold", []() {
			auto player = RE::PlayerCharacter::GetSingleton();
			auto cell = player ? player->GetParentCell() : nullptr;
			std::scoped_lock l{ g_jailLock };
			if (!g_jailWanted || !cell) return;
			const auto now = std::chrono::steady_clock::now();
			if (!g_inJail) {
				if (now - g_jailLastBuild > 30s) JailBuild();
				return;
			}
			const bool samePlace = cell->IsInterior() ? cell->GetFormID() == g_jailCell : (g_jailCell == 0 && static_cast<const void*>(cell->worldSpace) == g_jailWorld);
			const auto p = player->GetPosition();
			const float dx = p.x - g_jailCenter.x, dy = p.y - g_jailCenter.y, dz = p.z - g_jailCenter.z;
			const float far2 = dx * dx + dy * dy;
			if (samePlace && far2 <= JAIL_HOLD * JAIL_HOLD && std::fabs(dz) <= 400.0f) return;  // in the cage
			if (samePlace && far2 < 3000.0f * 3000.0f) {
				Console({ std::format("player.setpos x {:.0f}", g_jailCenter.x), std::format("player.setpos y {:.0f}", g_jailCenter.y), std::format("player.setpos z {:.0f}", g_jailCenter.z + 10) });
				return;
			}
			// Gone far, or through a door: back to the cage (a normal loading screen; never during one, see WhenReady).
			if (g_jailCage && now - g_jailLastPull > 5s) {
				g_jailLastPull = now;
				Say("Jail: he got out, putting him back in the cage");
				Console({ std::format("player.moveto {:08X}", g_jailCage) });
			}
		}, -1);
	}

	void JailEnd()
	{
		g_jailWanted = false;
		// May wait up to 10 minutes for a loading screen; the cleanup must not be lost.
		WhenReady("Jail release", []() {
			std::scoped_lock l{ g_jailLock };
			if (g_jailWanted) return;  // jailed again meanwhile
			CleanOrphans();
			if (g_fastTravelOff) { Console({ "EnableFastTravel 1" }); g_fastTravelOff = false; }
			if (!g_inJail) return;
			g_inJail = false;
			std::vector<std::string> lines;
			for (auto id : g_jailRefs) { lines.push_back(std::format("{:08X}.disable", id)); lines.push_back(std::format("{:08X}.markfordelete", id)); }
			Console(lines);
			Say(std::format("Jail: released, cleaned up {} things", g_jailRefs.size()));
			g_jailRefs.clear();
			g_jailBases.clear();
			g_jailCage = 0;
		}, 2400);
	}

	// A save is being loaded. The camp's references may or may not exist in the loaded game, and their IDs may
	// mean other things there, so they are kept as "orphans" and only removed if the same ID still holds the same
	// object. If the app still has him jailed, JailHold builds a new cage after the load.
	void JailForget()
	{
		std::scoped_lock l{ g_jailLock };
		for (std::size_t i = 0; i < g_jailRefs.size() && i < g_jailBases.size(); ++i) g_jailOrphans.emplace_back(g_jailRefs[i], g_jailBases[i]);
		g_inJail = false;
		g_jailRefs.clear();
		g_jailBases.clear();
		g_jailCage = 0;
		g_jailLastBuild = {};
	}

	// ---------- the HUD countdown ----------
	struct Timer
	{
		std::string label;
		std::chrono::steady_clock::time_point end;
	};
	std::mutex                   g_timerLock;
	std::map<std::string, Timer> g_timers;  // key -> timer, in the order of their keys

	std::uint32_t HudColor()
	{
		// The player's own HUD colour from Fallout4Prefs.ini ([Interface] iHUDColorR/G/B); default Pip-Boy green.
		std::uint32_t r = 18, g = 255, b = 21;
		PWSTR docs = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
			std::wstring ini = std::wstring(docs) + L"\\My Games\\Fallout4\\Fallout4Prefs.ini";
			CoTaskMemFree(docs);
			r = GetPrivateProfileIntW(L"Interface", L"iHUDColorR", (INT)r, ini.c_str());
			g = GetPrivateProfileIntW(L"Interface", L"iHUDColorG", (INT)g, ini.c_str());
			b = GetPrivateProfileIntW(L"Interface", L"iHUDColorB", (INT)b, ini.c_str());
		}
		return ((r & 255) << 16) | ((g & 255) << 8) | (b & 255);
	}

	// Our TextField inside the HUD, and the HUDMenu it lives in. 2.4.2: the menu is held (a counted pointer), so if
	// the HUD is ever rebuilt the old movie stays alive until our field in it is released first (2.4.1 kept only its
	// address, so the field could outlive its movie). Both are made once and never freed, so nothing runs at exit.
	Scaleform::GFx::Value&     g_field = *new Scaleform::GFx::Value();
	Scaleform::Ptr<RE::IMenu>& g_fieldMenu = *new Scaleform::Ptr<RE::IMenu>();
	std::string           g_fieldText;      // kept alive while Scaleform holds the pointer
	std::atomic<bool>     g_fieldShown{ false };  // the countdown is on screen (TimerLoop keeps drawing until it is hidden)
	// 2.3.0 made the field but Carter saw nothing (2026-12-04). An embedded-font TextField draws nothing when the
	// font isn't in that movie, so if the text measures 0 wide we try the next font. Logged so the log shows which.
	int                   g_fontTry = 0;
	bool                  g_fieldChecked = false;
	constexpr std::array<const char*, 3> TIMER_FONTS{ "$MAIN_Font_Bold", "$MAIN_Font", "$ConsoleFont" };

	double NumberOf(Scaleform::GFx::Value& obj, const char* member)
	{
		Scaleform::GFx::Value v;
		return obj.GetMember(member, &v) && v.IsNumber() ? v.GetNumber() : -1.0;
	}

	// Fallout's own top-left pop-up ("INVINCIBILITY: 30 seconds"). Always shows; used when a timer starts and ends.
	void Notify(std::string text)
	{
		WhenReady("Notice", [text = std::move(text)]() { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), "", false, false); }, 40);
	}

	// ---------- stream-friendly effects (Carter 2026-12-04: nukes made the whole screen white and shook it) ----------
	void ToneDownEffects()
	{
		// Fat Man, MIRV, Liberty Prime and car nukes: no full-screen flash (image space modifier) and no blinding light.
		int changed = 0;
		for (std::uint32_t id : { 0x001A7FF2u, 0x00246741u, 0x001D9C16u, 0x001DE7E2u, 0x00248435u, 0x00023D3Bu }) {
			if (auto e = RE::TESForm::GetFormByID<RE::BGSExplosion>(id)) {
				e->formImageSpaceModifying = nullptr;
				e->data.imageSpaceRadius = 0.0f;
				e->data.light = nullptr;
				++changed;
			}
		}
		// Shorter explosion camera shake.
		if (auto gs = RE::GameSettingCollection::GetSingleton()) {
			if (auto s = gs->GetSetting("fCameraShakeTime"sv); s && s->GetType() == RE::Setting::SETTING_TYPE::kFloat) {
				REX::INFO("fCameraShakeTime {} -> {}", s->GetFloat(), s->GetFloat() * 0.35f);
				s->SetFloat(s->GetFloat() * 0.35f);
			}
		}
		REX::INFO("Toned down {} nuke explosion(s)", changed);
	}

	void DrawTimers()
	{
		if (GameBusy()) return;  // never touch the HUD movie during a loading screen
		auto ui = RE::UI::GetSingleton();
		if (!ui) return;
		auto menu = ui->GetMenu("HUDMenu"sv);
		if (!menu || !menu->uiMovie) return;
		auto& root = menu->uiMovie;  // GFx::Movie has GetVariable / CreateObject

		// Build the text: one line per running timer.
		std::string text;
		{
			std::scoped_lock l{ g_timerLock };
			const auto now = std::chrono::steady_clock::now();
			for (auto it = g_timers.begin(); it != g_timers.end();) {
				auto left = std::chrono::duration_cast<std::chrono::seconds>(it->second.end - now).count() + 1;
				if (left <= 0) { it = g_timers.erase(it); continue; }
				if (!text.empty()) text += "\n";
				text += it->second.label + "  " + std::to_string(left);
				++it;
			}
		}

		if (g_fieldMenu.get() != menu.get() || !g_field.IsDisplayObject()) {
			if (text.empty()) { g_fieldShown = false; return; }
			g_field = Scaleform::GFx::Value();  // let go of the old field while its movie is still held
			g_fieldMenu = menu;
			Scaleform::GFx::Value stage;
			if (!root->GetVariable(&stage, "root") || !stage.IsDisplayObject()) return;
			Scaleform::GFx::Value fmt;
			root->CreateObject(&g_field, "flash.text.TextField");
			root->CreateObject(&fmt, "flash.text.TextFormat");
			if (!g_field.IsDisplayObject()) { REX::WARN("Could not make the HUD timer"); return; }
			fmt.SetMember("font", Scaleform::GFx::Value(TIMER_FONTS[g_fontTry % TIMER_FONTS.size()]));
			fmt.SetMember("size", Scaleform::GFx::Value(26.0));
			fmt.SetMember("color", Scaleform::GFx::Value(HudColor()));
			fmt.SetMember("align", Scaleform::GFx::Value("center"));
			fmt.SetMember("letterSpacing", Scaleform::GFx::Value(1.5));
			g_field.SetMember("defaultTextFormat", fmt);
			g_field.SetMember("embedFonts", Scaleform::GFx::Value(true));
			g_field.SetMember("selectable", Scaleform::GFx::Value(false));
			g_field.SetMember("mouseEnabled", Scaleform::GFx::Value(false));
			g_field.SetMember("multiline", Scaleform::GFx::Value(true));
			g_field.SetMember("width", Scaleform::GFx::Value(700.0));
			g_field.SetMember("height", Scaleform::GFx::Value(140.0));
			// Centre at the top. The HUD movie is laid out for 1920 wide; read its real width when we can.
			double width = 1920.0;
			Scaleform::GFx::Value st, w;
			if (stage.GetMember("stage", &st) && st.IsObject() && st.GetMember("stageWidth", &w) && w.IsNumber()) width = w.GetNumber();
			g_field.SetMember("x", Scaleform::GFx::Value((width - 700.0) / 2.0));
			g_field.SetMember("y", Scaleform::GFx::Value(48.0));
			// Fallout's HUD text has a soft dark shadow behind it.
			Scaleform::GFx::Value shadow, filters;
			root->CreateObject(&shadow, "flash.filters.DropShadowFilter");
			root->CreateArray(&filters);
			if (shadow.IsObject() && filters.IsArray()) {
				shadow.SetMember("distance", Scaleform::GFx::Value(2.0));
				shadow.SetMember("blurX", Scaleform::GFx::Value(4.0));
				shadow.SetMember("blurY", Scaleform::GFx::Value(4.0));
				shadow.SetMember("alpha", Scaleform::GFx::Value(0.75));
				shadow.SetMember("color", Scaleform::GFx::Value(0u));
				filters.PushBack(shadow);
				g_field.SetMember("filters", filters);
			}
			std::array<Scaleform::GFx::Value, 1> args{ g_field };
			const bool added = stage.Invoke("addChild", args);
			g_fieldChecked = false;
			REX::INFO("HUD timer added (font {}, addChild {}, stage width {}, x {})", TIMER_FONTS[g_fontTry % TIMER_FONTS.size()], added, width, (width - 700.0) / 2.0);
		}

		g_fieldText = text;
		g_field.SetMember("text", Scaleform::GFx::Value(g_fieldText.c_str()));
		g_field.SetMember("visible", Scaleform::GFx::Value(!text.empty()));
		g_fieldShown = !text.empty();

		// First draw with this field: does the text actually have width? If not, the font is missing: try the next.
		if (!g_fieldChecked && !text.empty()) {
			g_fieldChecked = true;
			const double tw = NumberOf(g_field, "textWidth");
			REX::INFO("HUD timer text width {} (y {}, alpha {})", tw, NumberOf(g_field, "y"), NumberOf(g_field, "alpha"));
			if (tw == 0.0 && g_fontTry + 1 < (int)TIMER_FONTS.size()) {
				Scaleform::GFx::Value stage;
				if (root->GetVariable(&stage, "root") && stage.IsDisplayObject()) {
					std::array<Scaleform::GFx::Value, 1> args{ g_field };
					stage.Invoke("removeChild", args);
				}
				++g_fontTry;
				g_field = Scaleform::GFx::Value();
				g_fieldMenu.reset();
				REX::WARN("HUD timer text measured 0 wide; trying font {}", TIMER_FONTS[g_fontTry]);
			}
		}
	}

	std::atomic<bool> g_inGame{ false };  // a save is loaded (custom gun tweaks get re-applied)

	void TimerLoop()
	{
		for (int tick = 0;; ++tick) {
			std::this_thread::sleep_for(250ms);
			try {
				RetryLater();
				if (tick % 12 == 0 && g_inGame) F4SE::GetTaskInterface()->AddTask([]() { try { ReapplyTweaks(); } catch (...) {} });
				if (tick % 4 == 0 && g_inGame && g_jailWanted) JailHold();
				bool any;
				{ std::scoped_lock l{ g_timerLock }; any = !g_timers.empty(); }
				// Keep drawing until the field is really hidden (a draw skipped during a loading screen would
				// otherwise leave the last number on screen).
				if (any || g_fieldShown) F4SE::GetTaskInterface()->AddTask([]() { try { DrawTimers(); } catch (...) {} });
			} catch (...) {
				// never let this thread die: it is what retries waiting events
			}
		}
	}

	int GetInt(const std::string& json, const char* key, int fallback, int lo, int hi)
	{
		const double v = GetNumber(json, key, fallback);
		if (!std::isfinite(v)) return fallback;
		return static_cast<int>(std::clamp(v, static_cast<double>(lo), static_cast<double>(hi)));
	}

	void HandleMessage(const std::string& json)
	{
		const auto type = GetString(json, "type");
		if (type == "lines") {
			RunLines(GetStringArray(json, "lines"));
		} else if (type == "gun") {
			std::vector<std::uint32_t> mods;
			for (const auto& m : GetStringArray(json, "mods")) if (auto id = HexId(m)) mods.push_back(id);
			Tweak t;
			t.projectile = HexId(GetString(json, "projectile"));
			t.projectiles = GetInt(json, "projectiles", 0, 0, 60);
			const double speed = GetNumber(json, "speed", 0);
			t.speed = std::isfinite(speed) ? static_cast<float>(std::clamp(speed, 0.0, 10.0)) : 0.0f;
			t.damage = GetInt(json, "damage", 0, 0, 60000);
			auto name = GetString(json, "name");
			if (name.size() > 40) name.resize(40);
			if (mods.size() > 40) mods.resize(40);
			if (auto weapon = HexId(GetString(json, "weapon"))) GiveGun(weapon, std::move(mods), GetInt(json, "ammo", 60, 0, 1000), name, t);
		} else if (type == "jail") {
			if (GetNumber(json, "on", 0) > 0) JailStart(); else JailEnd();
		} else if (type == "timer") {
			auto key = GetString(json, "key");
			auto label = GetString(json, "label");
			auto seconds = std::clamp(GetNumber(json, "seconds", 0), -1.0, 36000.0);
			if (!std::isfinite(seconds)) seconds = 0;
			if (key.empty() || key.size() > 40) return;
			if (label.empty()) label = key;
			if (label.size() > 40) label.resize(40);
			std::string note;
			{
				std::scoped_lock l{ g_timerLock };
				const bool had = g_timers.contains(key);
				if (seconds <= 0) {
					if (had) note = label + " ended";
					g_timers.erase(key);
				} else {
					if (!had) note = label + ": " + std::to_string((long long)(seconds + 0.5)) + " seconds";
					g_timers[key] = Timer{ label, std::chrono::steady_clock::now() + std::chrono::milliseconds((long long)(seconds * 1000)) };
				}
			}
			if (!note.empty()) Notify(std::move(note));
		}
	}

	void OnF4SE(F4SE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg) return;
		if (a_msg->type == F4SE::MessagingInterface::kPreLoadGame) {
			g_inGame = false;
			JailForget();  // a jail from the old game must not touch the new one
		}
		if (a_msg->type == F4SE::MessagingInterface::kPostLoadGame || a_msg->type == F4SE::MessagingInterface::kNewGame) {
			g_inGame = true;
			// A save made while jailed has fast travel switched off in it: switch it back on unless he is jailed now.
			WhenReady("Fast travel", []() {
				std::scoped_lock l{ g_jailLock };
				if (g_fastTravelEverOff && !g_jailWanted) { Console({ "EnableFastTravel 1" }); g_fastTravelOff = false; }
			});
			try { ReapplyTweaks(); } catch (...) {}
		}
		if (a_msg->type == F4SE::MessagingInterface::kGameDataReady) {
			static bool started = false;
			if (started) return;
			started = true;
			try { ToneDownEffects(); } catch (...) {}
			std::thread(ConnectionLoop).detach();
			std::thread(TimerLoop).detach();
			REX::INFO("BlumMods plugin {} ready", PLUGIN_VERSION);
		}
	}
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
	F4SE::Init(a_f4se);
	if (auto messaging = F4SE::GetMessagingInterface()) messaging->RegisterListener(OnF4SE);
	REX::INFO("BlumMods plugin {} loaded", PLUGIN_VERSION);
	return true;
}
