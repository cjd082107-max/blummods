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
	constexpr auto PLUGIN_VERSION = "2.4.1";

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

	// Only plain console text may run: letters, digits, spaces, dots, colons, + and -.
	bool SafeLine(const std::string& l)
	{
		if (l.empty() || l.size() > 160) return false;
		for (unsigned char c : l)
			if (!(std::isalnum(c) || c == ' ' || c == '.' || c == ':' || c == '_' || c == '+' || c == '-')) return false;
		return true;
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
				for (;;) {
					DWORD read = 0;
					WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
					if (WinHttpWebSocketReceive(socket, buf.data(), (DWORD)buf.size(), &read, &type) != NO_ERROR) break;
					if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
					message.append(buf.data(), read);
					if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
						if (message.size() < 256 * 1024) {
							try { HandleMessage(message); } catch (...) { REX::WARN("Skipped a message from the app"); }
						}
						message.clear();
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

	// ---------- running lines inside the game ----------
	void RunLines(std::vector<std::string> lines)
	{
		F4SE::GetTaskInterface()->AddTask([lines = std::move(lines)]() {
			int ran = 0;
			for (const auto& l : lines) {
				if (!SafeLine(l)) { REX::WARN("Refused line: {}", l); continue; }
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
	std::set<const void*>           g_ourRanged; // RangedData blocks we allocated (so we change them in place)
	std::set<const void*>           g_ourAim;    // aim models we copied (no-recoil copies for custom guns)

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
			if (f.size() < 5 || f[0].empty()) continue;
			Tweak t;
			t.projectile = HexId(f[1]);
			try { t.projectiles = std::stoi(f[2]); t.speed = std::stof(f[3]); t.damage = std::stoi(f[4]); } catch (...) {}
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
		if ((t.projectile || t.projectiles > 0) && inst->rangedData) {
			auto rd = inst->rangedData;
			if (!g_ourRanged.contains(rd)) {
				// The ranged data can be shared with every gun of this type: give this gun its own copy.
				auto copy = RE::malloc<RE::TESObjectWEAP::RangedData>();
				if (!copy) return;
				std::memcpy(copy, rd, sizeof(RE::TESObjectWEAP::RangedData));
				g_ourRanged.insert(copy);
				inst->rangedData = copy;
				rd = copy;
			}
			if (t.projectile) {
				if (auto proj = RE::TESForm::GetFormByID<RE::BGSProjectile>(t.projectile)) rd->overrideProjectile = proj;
			}
			if (t.projectiles > 0) rd->numProjectiles = static_cast<std::int8_t>(std::min(t.projectiles, 60));
		}
		if (t.speed > 0) inst->speed = weapon->weaponData.speed * t.speed;
		if (t.damage > 0) inst->attackDamage = static_cast<std::uint16_t>(std::min(t.damage, 60000));
		// Custom guns have no recoil (Carter 2026-12-04; normal random guns keep theirs). The aim model is shared by
		// every gun of this type, so this gun gets its own copy with the recoil zeroed. Spread (the cone) stays, so
		// shotguns still spread.
		if (inst->aimModel && !g_ourAim.contains(inst->aimModel)) {
			auto copy = RE::malloc<RE::BGSAimModel>();
			if (copy) {
				std::memcpy(copy, inst->aimModel, sizeof(RE::BGSAimModel));
				auto& a = copy->aimModelData;
				a.aimModelRecoilMaxDegPerShot = 0.0f;
				a.aimModelRecoilMinDegPerShot = 0.0f;
				a.aimModelRecoilHipMult = 0.0f;
				a.aimModelRecoilArcDeg = 0.0f;
				a.aimModelRecoilArcRotateDeg = 0.0f;
				a.aimModelRecoilShotsForRunaway = 0;
				g_ourAim.insert(copy);
				inst->aimModel = copy;
			}
		}
	}

	// Re-applies the tweaks to every custom gun in his inventory (game thread).
	void ReapplyTweaks()
	{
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
		F4SE::GetTaskInterface()->AddTask([=]() {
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
	// Carter (2026-12-04): a jail event teleports him into a cage in "our own" raider camp. The raiders walk
	// around and talk but never turn hostile; the app shows the countdown and ends it. The camp is built
	// in zUnusedCave (CELL 0002B954), a finished cave Bethesda cut from the game: it has navmesh, no NPCs
	// and no quests. Everything is spawned with silent console commands (Console::ExecuteCommand), found
	// again by scanning the cave for new (FF...) references, moved into place, and deleted when he leaves.
	// He returns to an XMarker placed where he stood.
	constexpr std::uint32_t JAIL_CELL = 0x0002B954;
	constexpr std::uint32_t JAIL_COC = 0x0002B977;     // COCMarkerHeading in the cave hall
	constexpr std::uint32_t XMARKER = 0x0000003B;
	constexpr std::uint32_t PLAYER_FACTION = 0x0001C21C;

	struct Prop
	{
		std::uint32_t base;
		float x, y, z, angle;
	};
	// The cave room spans about x 2290..3050, y 2400..3170, floor at z 113.
	constexpr float CAGE_X = 2670, CAGE_Y = 2700, FLOOR_Z = 113;
	const std::array<Prop, 9> JAIL_PROPS{ {
		{ 0x001EDEF2, CAGE_X, CAGE_Y, FLOOR_Z, 0 },   // RaiderCampCage01, he stands inside
		{ 0x00065585, 2470, 2560, FLOOR_Z, 0 },       // CampFireMed01_Off_Blocks
		{ 0x001DA025, 2470, 2560, FLOOR_Z + 12, 0 },  // FXFireMed01 (the flames)
		{ 0x0008ADF9, 2470, 2560, FLOOR_Z + 80, 0 },  // defaultLightFire01Flicker
		{ 0x0002FBF9, 2880, 2540, FLOOR_Z, 90 },      // NpcBedGroundSleep01 (raiders can lie on it)
		{ 0x0002FBF9, 2880, 2660, FLOOR_Z, 90 },
		{ 0x000DB85C, 2470, 2700, FLOOR_Z, 90 },      // NpcBenchStoneSit01 by the fire
		{ 0x002239CB, 2900, 3000, 81, 200 },          // Raider_Clutter01
		{ 0x001EDEF5, 2330, 2800, FLOOR_Z, 90 },      // RaiderCampBarbedWire03
	} };
	struct Spot
	{
		std::uint32_t npc;  // levelled raider list
		float x, y;
	};
	const std::array<Spot, 4> JAIL_RAIDERS{ {
		{ 0x00022E48, 2470, 2860 },  // LCharRaider
		{ 0x00022E48, 2880, 2860 },
		{ 0x00022E48, 2560, 2470 },
		{ 0x0007CE08, 2870, 2760 },  // LCharRaiderBoss
	} };

	std::mutex                 g_jailLock;
	bool                       g_inJail = false;
	std::uint32_t              g_returnMarker = 0;
	std::vector<std::uint32_t> g_jailRefs;  // everything we spawned in the cave

	void Console(const std::vector<std::string>& lines)  // game thread
	{
		for (const auto& l : lines) RE::Console::ExecuteCommand(l.c_str());
		RE::Console::RunQueuedCommands();
	}

	// The newest reference we made (FF... form ID) in this cell that isn't known yet, optionally of one base form or any actor.
	RE::TESObjectREFR* FindNew(RE::TESObjectCELL* cell, std::uint32_t base, bool anyActor, const std::vector<std::uint32_t>& known)
	{
		if (!cell) return nullptr;
		RE::TESObjectREFR* best = nullptr;
		cell->ForEachReference([&](RE::TESObjectREFR* ref) {
			if (!ref || ref->GetFormID() < 0xFF000000 || ref->IsPlayer()) return RE::BSContainer::ForEachResult::kContinue;
			if (std::find(known.begin(), known.end(), ref->GetFormID()) != known.end()) return RE::BSContainer::ForEachResult::kContinue;
			const bool actor = ref->GetFormType() == RE::ENUM_FORM_ID::kACHR;
			auto obj = ref->GetObjectReference();
			if (anyActor ? actor : (obj && obj->GetFormID() == base)) {
				if (!best || ref->GetFormID() > best->GetFormID()) best = ref;
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return best;
	}

	std::vector<std::string> PlaceLines(std::uint32_t id, float x, float y, float z, float angle)
	{
		return {
			std::format("{:08X}.setpos x {:.0f}", id, x), std::format("{:08X}.setpos y {:.0f}", id, y), std::format("{:08X}.setpos z {:.0f}", id, z),
			std::format("{:08X}.setangle z {:.0f}", id, angle),
			std::format("{:08X}.disable", id), std::format("{:08X}.enable", id),  // refresh collision after moving
		};
	}

	void BuildCamp()  // game thread, once he is in the cave
	{
		auto player = RE::PlayerCharacter::GetSingleton();
		auto cell = player ? player->GetParentCell() : nullptr;
		std::scoped_lock l{ g_jailLock };
		if (!g_inJail || !g_jailRefs.empty()) return;  // released already, or built already
		if (!cell || cell->GetFormID() != JAIL_CELL) {
			Say("Jail: he didn't arrive in the cave, sending him back");
			if (g_returnMarker) Console({ std::format("player.moveto {:08X}", g_returnMarker) });
			return;
		}
		for (const auto& p : JAIL_PROPS) {
			Console({ std::format("player.placeatme {:08X} 1", p.base) });
			if (auto ref = FindNew(cell, p.base, false, g_jailRefs)) {
				g_jailRefs.push_back(ref->GetFormID());
				Console(PlaceLines(ref->GetFormID(), p.x, p.y, p.z, p.angle));
			} else {
				REX::WARN("Jail: could not place {:08X}", p.base);
			}
		}
		for (const auto& s : JAIL_RAIDERS) {
			Console({ std::format("player.placeatme {:08X} 1", s.npc) });
			if (auto ref = FindNew(cell, 0, true, g_jailRefs)) {
				const auto id = ref->GetFormID();
				g_jailRefs.push_back(id);
				Console({
					std::format("{:08X}.removefromallfactions", id),
					std::format("{:08X}.addtofaction {:08X} 0", id, PLAYER_FACTION),
					std::format("{:08X}.setav aggression 0", id),
					std::format("{:08X}.setav confidence 0", id),
					std::format("{:08X}.stopcombat", id),
					std::format("{:08X}.setpos x {:.0f}", id, s.x), std::format("{:08X}.setpos y {:.0f}", id, s.y), std::format("{:08X}.setpos z {:.0f}", id, FLOOR_Z + 20),
				});
			}
		}
		// Him: in the middle of the cage, facing the fire.
		Console({ std::format("player.setpos x {:.0f}", CAGE_X), std::format("player.setpos y {:.0f}", CAGE_Y), std::format("player.setpos z {:.0f}", FLOOR_Z + 20), "player.setangle z 240" });
		Say(std::format("Jail: camp built ({} things)", g_jailRefs.size()));
	}

	void JailStart()
	{
		F4SE::GetTaskInterface()->AddTask([]() {
			auto player = RE::PlayerCharacter::GetSingleton();
			if (!player || !player->GetParentCell()) return;
			{
				std::scoped_lock l{ g_jailLock };
				if (g_inJail) return;
				g_inJail = true;
				g_jailRefs.clear();
				g_returnMarker = 0;
				Console({ std::format("player.placeatme {:08X} 1", XMARKER) });
				if (auto marker = FindNew(player->GetParentCell(), XMARKER, false, {})) g_returnMarker = marker->GetFormID();
			}
			if (!g_returnMarker) REX::WARN("Jail: no return marker, he'll be sent back with the jail anyway");
			Console({ std::format("player.moveto {:08X}", JAIL_COC) });
			Say("Jail: off to the raider camp");
		});
		std::thread([]() {
			std::this_thread::sleep_for(3500ms);  // the cave loads
			F4SE::GetTaskInterface()->AddTask([]() { try { BuildCamp(); } catch (...) { REX::WARN("Jail: building the camp failed"); } });
		}).detach();
	}

	void JailEnd()
	{
		F4SE::GetTaskInterface()->AddTask([]() {
			std::scoped_lock l{ g_jailLock };
			if (!g_inJail) return;
			g_inJail = false;
			std::vector<std::string> lines;
			if (g_returnMarker) lines.push_back(std::format("player.moveto {:08X}", g_returnMarker));
			for (auto id : g_jailRefs) { lines.push_back(std::format("{:08X}.disable", id)); lines.push_back(std::format("{:08X}.markfordelete", id)); }
			if (g_returnMarker) { lines.push_back(std::format("{:08X}.disable", g_returnMarker)); lines.push_back(std::format("{:08X}.markfordelete", g_returnMarker)); }
			Console(lines);
			Say(std::format("Jail: released, cleaned up {} things", g_jailRefs.size()));
			g_jailRefs.clear();
			g_returnMarker = 0;
		});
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

	Scaleform::GFx::Value g_field;          // our TextField inside the HUD
	const void*           g_fieldMenu = nullptr;  // which HUDMenu it lives in (the HUD is rebuilt on loads)
	std::string           g_fieldText;      // kept alive while Scaleform holds the pointer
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
		F4SE::GetTaskInterface()->AddTask([text = std::move(text)]() {
			try { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), "", false, false); } catch (...) {}
		});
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

		if (g_fieldMenu != menu.get() || !g_field.IsDisplayObject()) {
			if (text.empty()) return;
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
			g_fieldMenu = menu.get();
			g_fieldChecked = false;
			REX::INFO("HUD timer added (font {}, addChild {}, stage width {}, x {})", TIMER_FONTS[g_fontTry % TIMER_FONTS.size()], added, width, (width - 700.0) / 2.0);
		}

		g_fieldText = text;
		g_field.SetMember("text", Scaleform::GFx::Value(g_fieldText.c_str()));
		g_field.SetMember("visible", Scaleform::GFx::Value(!text.empty()));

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
				g_fieldMenu = nullptr;
				REX::WARN("HUD timer text measured 0 wide; trying font {}", TIMER_FONTS[g_fontTry]);
			}
		}
	}

	std::atomic<bool> g_inGame{ false };  // a save is loaded (custom gun tweaks get re-applied)

	void TimerLoop()
	{
		for (int tick = 0;; ++tick) {
			std::this_thread::sleep_for(250ms);
			if (tick % 12 == 0 && g_inGame) F4SE::GetTaskInterface()->AddTask([]() { try { ReapplyTweaks(); } catch (...) {} });
			bool any;
			{ std::scoped_lock l{ g_timerLock }; any = !g_timers.empty(); }
			static bool wasAny = false;
			if (any || wasAny) F4SE::GetTaskInterface()->AddTask([]() { try { DrawTimers(); } catch (...) {} });
			wasAny = any;
		}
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
			t.projectiles = (int)GetNumber(json, "projectiles", 0);
			t.speed = (float)GetNumber(json, "speed", 0);
			t.damage = (int)GetNumber(json, "damage", 0);
			auto name = GetString(json, "name");
			if (name.size() > 40) name.resize(40);
			if (auto weapon = HexId(GetString(json, "weapon"))) GiveGun(weapon, std::move(mods), (int)GetNumber(json, "ammo", 60), name, t);
		} else if (type == "jail") {
			if (GetNumber(json, "on", 0) > 0) JailStart(); else JailEnd();
		} else if (type == "timer") {
			auto key = GetString(json, "key");
			auto label = GetString(json, "label");
			auto seconds = GetNumber(json, "seconds", 0);
			if (key.empty()) return;
			if (label.empty()) label = key;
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
		if (a_msg->type == F4SE::MessagingInterface::kPreLoadGame) g_inGame = false;
		if (a_msg->type == F4SE::MessagingInterface::kPostLoadGame || a_msg->type == F4SE::MessagingInterface::kNewGame) {
			g_inGame = true;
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
