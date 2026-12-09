// BlumMods for Fallout 4 (F4SE plugin).
//
// Carter (2026-12-04): events must happen by themselves, with no console opening and nothing typed.
// The BlumMods app still decides WHAT happens (it fills in the lines from plugin.json, picks the random
// parts, runs the timers). This plugin only:
//   1. connects to the app at ws://127.0.0.1:21777/mods (like the BepInEx plugins),
//   2. runs each line it is sent inside the game with Console::ExecuteCommand, which needs no open console,
//   3. counts down timed events (freeze, jail) in Fallout's own top-left pop-up (2.6.3: no HUD field any more),
//
// Messages from the app:
//   {"type":"lines","lines":["player.placeatme 001423AD 1 300 0", ...]}
//   {"type":"timer","key":"god","label":"INVINCIBILITY","seconds":30}   (seconds 0 = remove)
//   {"type":"buffs","on":["speed","god"],"freeze":0,"jail":0}  (the switches that are on; sent on every change and connect)
//   {"type":"freeze","on":1}   {"type":"jail","on":1}
//   {"type":"ownedguns","names":[...]}  -> answered {"type":"ownedguns","owned":[...]}   {"type":"removegun","name":"..."}
//   {"type":"gun","weapon":"0001F669","mods":["000F1E37", ...],"ammo":60,"name":"","tweak":{...}}  (random / custom gun, equipped)
// Messages to the app: {"type":"hello",...} and {"type":"log","text":"..."}.

namespace
{
	constexpr auto PLUGIN_VERSION = "2.7.1";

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
	//
	// 2.6.1 (crash 2026-12-08 18:56, and again at 19:00): after he died, the reload ran our queued tasks on ANOTHER
	// thread (the log shows thread 7764 / 3896 instead of the game's 5156 / 29484), with no loading menu up yet, and
	// they changed his stats and the HUD mid-load; both logs end right there. A task now only runs on the game's
	// main thread (the one that loaded us), and never while he is dying or dead or his body isn't loaded. Otherwise
	// it waits (RetryLater hands it back every quarter second) until the main thread runs it at a safe moment.
	// Also: from the moment a load starts until 2 s after it has finished (F4SE's load messages only set this; all
	// the work after a load waits for it), so nothing lands while the game is still settling.
	std::thread::id g_mainThread;
	std::atomic<long long> g_settledAt{ 0 };  // steady-clock ms when the game counts as settled; max while loading
	long long NowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
	bool GameBusy()
	{
		if (std::this_thread::get_id() != g_mainThread) return true;
		if (NowMs() < g_settledAt.load()) return true;
		auto player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->GetParentCell() || !player->Get3D()) return true;
		const auto life = player->lifeState;  // 0 alive, 1 dying, 2 dead
		if (life == 1 || life == 2) return true;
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

	// How many new dynamic (FF...) references are in the player's cell compared with "before".
	int NewRefs(RE::TESObjectCELL* cell, const std::set<std::uint32_t>& before)
	{
		int n = 0;
		if (!cell) return 0;
		cell->ForEachReference([&](RE::TESObjectREFR* ref) {
			if (ref && ref->GetFormID() >= 0xFF000000 && !before.contains(ref->GetFormID())) ++n;
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return n;
	}
	std::set<std::uint32_t> CellRefs(RE::TESObjectCELL* cell)
	{
		std::set<std::uint32_t> out;
		if (!cell) return out;
		cell->ForEachReference([&](RE::TESObjectREFR* ref) {
			if (ref && ref->GetFormID() >= 0xFF000000) out.insert(ref->GetFormID());
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return out;
	}

	// 2.4.8 (Carter 2026-12-04): after a jail, spawns ran ("Ran 1 line") but nothing appeared. Each spawn
	// ("player.placeatme X n 300 0", 300 units ahead) is now checked: if nothing new appeared in his cell, it is
	// spawned again right on him ("player.placeatme X n"), and the log says what happened either way.
	void RunLines(std::vector<std::string> lines)
	{
		WhenReady("Event", [lines = std::move(lines)]() {
			int ran = 0;
			auto player = RE::PlayerCharacter::GetSingleton();
			for (const auto& l : lines) {
				if (!SafeLine(l)) { Say("Refused a console line that BlumMods doesn't use: " + l); continue; }
				std::string lower;
				for (unsigned char c : l) lower += static_cast<char>(std::tolower(c));
				const bool spawn = lower.starts_with("player.placeatme ");
				auto cell = spawn && player ? player->GetParentCell() : nullptr;
				const auto before = CellRefs(cell);
				RE::Console::ExecuteCommand(l.c_str());
				RE::Console::RunQueuedCommands();
				++ran;
				if (!cell) continue;
				const int got = NewRefs(cell, before);
				if (got > 0) { REX::INFO("Spawn ok ({} new): {}", got, l); continue; }
				// Nothing new in his cell. Try again on top of him: "player.placeatme <id> <count>".
				std::vector<std::string> w;
				for (std::size_t s = 0, e; s < l.size(); s = e + 1) { e = l.find(' ', s); if (e == std::string::npos) e = l.size(); if (e > s) w.push_back(l.substr(s, e - s)); }
				if (w.size() > 3) {
					const auto retry = w[0] + " " + w[1] + " " + w[2];
					const auto before2 = CellRefs(cell);
					RE::Console::ExecuteCommand(retry.c_str());
					RE::Console::RunQueuedCommands();
					const int got2 = NewRefs(cell, before2);
					const auto pos = player->GetPosition();
					Say(std::format("Spawn: nothing appeared ahead of him, spawned on him instead ({} new) [cell {:08X}, at {:.0f} {:.0f} {:.0f}]", got2, cell->GetFormID(), pos.x, pos.y, pos.z));
				} else {
					Say(std::format("Spawn: nothing new appeared for \"{}\" [cell {:08X}]", l, cell->GetFormID()));
				}
			}
			std::string what;
			for (const auto& l : lines) { if (what.size() > 200) { what += " ..."; break; } what += (what.empty() ? "" : " ; ") + l; }
			REX::INFO("Ran {} line(s): {}", ran, what);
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
	// 2.6.0: Carter's game crashed about three times on 2026-12-06 right after he got blown up. No crash log exists
	// (F4SE writes none), but several custom guns fired mini-nukes in bulk: Nuke Buckshot 12 Fat Man nukes per shot,
	// the Armageddon Minigun a stream of them, the MIRV pistol 8 nukes per MIRV. Many nukes at once is the classic way
	// to crash Fallout 4 (explosions, debris and ragdolls). Nuke projectiles are now capped for every gun, including
	// guns he already owns (their saved tweaks pass through here too): at most 2 per shot, firing at most 0.15x speed.
	constexpr std::array<std::uint32_t, 4> NUKE_PROJECTILES{ 0x000E6B2F, 0x001C6BFE, 0x0017FCE4, 0x0010A33F };  // FatMan, MIRV, Liberty Prime bomb, nuke mine
	Tweak SafeTweak(Tweak t)
	{
		if (std::find(NUKE_PROJECTILES.begin(), NUKE_PROJECTILES.end(), t.projectile) == NUKE_PROJECTILES.end()) return t;
		const int most = t.projectile == 0x001C6BFE ? 1 : 2;
		t.projectiles = std::clamp(t.projectiles, 0, most);
		if (t.speed > 0.15f) t.speed = 0.15f;
		return t;
	}

	void ApplyTweak(RE::TESObjectWEAP* weapon, RE::TESObjectWEAP::InstanceData* inst, const Tweak& tweak)
	{
		const Tweak t = SafeTweak(tweak);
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

	void ReportGuns();  // below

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
					// 2.6.4 (Carter): not forced. forceEquip = true is Papyrus' "prevent removal", which kept the gift gun
					// stuck in his hands; now it is a normal equip that he can unequip or drop.
					equipped = equip->EquipObject(player, RE::BGSObjectInstance(weapon, stackInstance), stackID, 1, nullptr, false, false, true, true, false);
				}
			}
			Say(std::format("Gun {:08X} \"{}\" with {} part(s), ammo {:08X}, {}", weaponId, name, added, ammo ? ammo->GetFormID() : 0, equipped ? "equipped" : "NOT equipped"));
			if (!name.empty()) ReportGuns();
		});
	}

	// ---------- which modded guns he owns (2.7.0, Carter: no duplicate modded guns) ----------
	// The app knows the names of the custom guns (Nuke Buckshot Pistol...). It sends them once ("ownedguns"), and this
	// mod answers with the ones in his inventory: on connect, after every load, and after each gun is given or taken.
	// The inventory is the truth, so a reload, a drop or a sale is always reflected. "Remove modded weapon" takes one
	// named gun out of his inventory (unequipped first, removed through the game's own RemoveItem).
	std::mutex            g_gunNamesLock;
	std::set<std::string> g_gunNames;  // custom gun names the app asked about

	// Game thread. Every custom gun name in his inventory: name -> (weapon, stack id) of one copy.
	std::map<std::string, std::pair<RE::TESObjectWEAP*, std::uint32_t>> OwnedGuns()
	{
		std::map<std::string, std::pair<RE::TESObjectWEAP*, std::uint32_t>> out;
		std::set<std::string> names;
		{ std::scoped_lock l{ g_gunNamesLock }; names = g_gunNames; }
		auto player = RE::PlayerCharacter::GetSingleton();
		if (names.empty() || !player || !player->inventoryList) return out;
		RE::BSAutoReadLock l{ player->inventoryList->rwLock };
		for (auto& item : player->inventoryList->data) {
			auto weapon = item.object ? item.object->As<RE::TESObjectWEAP>() : nullptr;
			if (!weapon) continue;
			std::uint32_t id = 0;
			for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++id) {
				auto text = stack->extra ? stack->extra->GetByType<RE::ExtraTextDisplayData>() : nullptr;
				const char* name = text ? text->displayName.c_str() : nullptr;
				if (name && *name && names.contains(name) && !out.contains(name)) out[name] = { weapon, id };
			}
		}
		return out;
	}

	void ReportGuns()  // game thread
	{
		std::string list;
		for (const auto& [name, where] : OwnedGuns()) list += (list.empty() ? "\"" : ",\"") + Esc(name) + "\"";
		Queue("{\"type\":\"ownedguns\",\"owned\":[" + list + "]}");
	}

	void ReportGunsSoon()
	{
		WhenReady("Owned guns", []() { ReportGuns(); }, 2400);
	}

	void RemoveGun(std::string name)
	{
		WhenReady("Remove gun", [name = std::move(name)]() {
			auto player = RE::PlayerCharacter::GetSingleton();
			const auto owned = OwnedGuns();
			auto it = owned.find(name);
			if (!player || it == owned.end()) {
				Say("Remove gun: he no longer has \"" + name + "\"");
				ReportGuns();
				return;
			}
			auto [weapon, stackID] = it->second;
			// Not in his hands any more first (a removed weapon must never stay equipped).
			bool equipped = false;
			RE::TBO_InstanceData* instance = nullptr;
			if (player->inventoryList) {
				RE::BSAutoReadLock l{ player->inventoryList->rwLock };
				for (auto& item : player->inventoryList->data) {
					if (item.object != weapon) continue;
					std::uint32_t id = 0;
					for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++id) {
						if (id != stackID) continue;
						equipped = stack->IsEquipped();
						instance = item.GetInstanceData(id);
					}
				}
			}
			if (equipped) {
				if (auto equip = RE::ActorEquipManager::GetSingleton()) {
					const RE::BGSObjectInstance obj(weapon, instance);
					equip->UnequipObject(player, &obj, 1, nullptr, stackID, false, false, true, true, nullptr);
				}
			}
			// Unequipping can merge or reorder stacks: find the named copy again before removing it.
			const auto again = OwnedGuns();
			auto it2 = again.find(name);
			if (it2 == again.end()) { Say("Remove gun: lost track of \"" + name + "\""); ReportGuns(); return; }
			RE::TESObjectREFR::RemoveItemData data(it2->second.first, 1);
			data.stackData.push_back(it2->second.second);
			data.reason = RE::ITEM_REMOVE_REASON::kNone;
			player->RemoveItem(data);
			Say("Remove gun: took \"" + name + "\"");
			ReportGuns();
		});
	}

	// Guns given before 2.6.4 were equipped with "prevent removal", which the save keeps as the stack flag
	// kEquipStateLocked. After each load that lock is taken off his weapons, so old gift guns can be unequipped too.
	void UnlockWeapons()  // game thread
	{
		auto player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->inventoryList) return;
		int n = 0;
		{
			RE::BSAutoWriteLock l{ player->inventoryList->rwLock };
			for (auto& item : player->inventoryList->data) {
				if (!item.object || !item.object->As<RE::TESObjectWEAP>()) continue;
				for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
					if (stack->flags.all(RE::BGSInventoryItem::Stack::Flag::kEquipStateLocked)) {
						stack->flags.reset(RE::BGSInventoryItem::Stack::Flag::kEquipStateLocked);
						++n;
					}
				}
			}
		}
		if (n) Say(std::format("Guns: {} weapon(s) were locked in his hands; unlocked", n));
	}

	// ---------- jail ----------
	// Carter (2026-12-04, 2.4.4): "just trap me in a cage at the location I'm standing at, and make me invincible
	// while in jail, so entities can't aggro me". So the jail is ONE cage built around him where he stands: no
	// teleport (2.3.0-2.4.1 teleported him to a cut cave, and moving him during that loading screen broke the game),
	// no raider camp, no NPCs.
	//   - God mode: the app's timed lines (jail and Invincible share one god-mode switch, see console.js).
	//   - Nothing aggroes him: AI detection is switched off (tdetect) while jailed and anything fighting him
	//     stops. tdetect is a toggle, so we remember whether WE switched it, and switch it back exactly once:
	//     when the jail ends, or after a save load when he is no longer jailed. Never left on after the jail.
	//   - No way out: fast travel off; every second he is put back in the cage; after a save load the cage is
	//     built again if the app still has him jailed. Waiting doesn't help: the jail runs on real time.
	//   - Every step runs only when no loading screen is up (WhenReady), and a cage that can't be built doesn't
	//     leave the jail stuck "on".
	constexpr std::uint32_t JAIL_CAGE = 0x001EDEF2;   // RaiderCampCage01
	constexpr float         JAIL_HOLD = 120.0f;       // further than this from the cage centre: put back

	// Touched only by game tasks; the lock is just a guard.
	std::mutex                 g_jailLock;
	bool                       g_inJail = false;
	RE::NiPoint3               g_jailCenter;
	std::uint32_t              g_jailCell = 0;          // interior cell's form ID, 0 outside
	const void*                g_jailWorld = nullptr;   // outside: the worldspace
	std::vector<std::uint32_t> g_jailRefs;              // everything we spawned (the cage)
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


	std::atomic<bool> g_jailWanted{ false };  // the app says he is jailed (on until the app says off)
	std::uint32_t     g_jailCage = 0;         // the cage reference (pulled back to it)
	std::chrono::steady_clock::time_point g_jailLastPull{}, g_jailLastBuild{};
	bool              g_fastTravelOff = false;      // we switched fast travel off (and must switch it back on)
	bool              g_fastTravelEverOff = false;  // ...at some point this session (a save made in jail stores it off)
	bool              g_detectOff = false;          // we toggled AI detection off with tdetect (toggle it back once)

	// 2.4.5 (Carter: "if you can get the jail to actually teleport me... just make it still teleport me"): he is sent to
	// the jail cave first, and the cage is built where he arrives. The arrival is checked only once no loading
	// screen is up (2.4.0 checked after a fixed 3.5 s, mid-load, and moved him back during the load). If he isn't in
	// the cave 20 s later, the cage is built wherever he is instead, so a failed teleport can never leave him stuck.
	//
	// 2.4.6: 2.4.5 sent him with "player.moveto <the cave's COC marker>", which does nothing when that cell isn't
	// loaded (Carter: "it's not even attempting to teleport me"). Now he goes with "coc zUnusedCave" (centre on
	// cell, which loads the cell by its editor ID, checked in Fallout4.esm). He comes back the same way: "coc <his
	// cell>" from inside, or "cow <worldspace> <grid x> <grid y>" from outside, then setpos to his exact spot.
	constexpr std::uint32_t JAIL_CELL = 0x0002B954;   // zUnusedCave
	constexpr auto          JAIL_COC = "coc zUnusedCave";
	std::atomic<bool> g_travelling{ false };         // sent to the cave, cage not built yet (read by TimerLoop too)
	std::chrono::steady_clock::time_point g_travelStart{};

	// Where he was before the jail, so he can be sent back.
	struct Spot0
	{
		bool          valid = false;
		bool          interior = false;
		std::uint32_t cellId = 0;
		const void*   world = nullptr;
		std::string   go;  // the console line that takes him back to that cell / worldspace
		RE::NiPoint3  pos;
	};
	Spot0                                 g_from;
	std::atomic<bool>                     g_returning{ false };
	std::chrono::steady_clock::time_point g_returnStart{};

	bool PlainName(const std::string& n)
	{
		if (n.empty() || n.size() > 80) return false;
		for (unsigned char c : n) if (!(std::isalnum(c) || c == '_')) return false;
		return true;
	}

	Spot0 SpotOf(RE::PlayerCharacter* player, RE::TESObjectCELL* cell)
	{
		Spot0 s;
		s.pos = player->GetPosition();
		s.interior = cell->IsInterior();
		s.cellId = cell->GetFormID();
		if (s.interior) {
			const char* e = cell->GetFormEditorID();
			const std::string name = e ? e : "";
			if (PlainName(name)) { s.go = "coc " + name; s.valid = true; }
		} else if (cell->worldSpace) {
			s.world = cell->worldSpace;
			const char* e = cell->worldSpace->editorID.c_str();
			const std::string name = e ? e : "";
			const int gx = static_cast<int>(std::floor(s.pos.x / 4096.0f)), gy = static_cast<int>(std::floor(s.pos.y / 4096.0f));
			if (PlainName(name)) { s.go = std::format("cow {} {} {}", name, gx, gy); s.valid = true; }
		}
		return s;
	}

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

	// Anything fighting him stops (tdetect keeps new fights from starting).
	void CalmEnemies()  // game task
	{
		auto player = RE::PlayerCharacter::GetSingleton();
		auto lists = RE::ProcessLists::GetSingleton();
		if (!player || !lists) return;
		int calmed = 0;
		for (auto& handle : lists->highActorHandles) {
			auto actor = handle.get();
			if (!actor || actor.get() == player || !actor->IsInCombat()) continue;
			auto target = actor->currentCombatTarget.get();
			if (target && target.get() == player) { actor->StopCombat(); ++calmed; }
		}
		if (calmed) REX::INFO("Jail: {} enemy(s) stopped fighting him", calmed);
	}

	void SetDetection(bool on)  // caller holds g_jailLock; tdetect toggles, so only when it changes
	{
		if (!on && !g_detectOff) { Console({ "tdetect" }); g_detectOff = true; REX::INFO("Jail: AI detection off (tdetect)"); }
		else if (on && g_detectOff) { Console({ "tdetect" }); g_detectOff = false; REX::INFO("Jail: AI detection back on (tdetect)"); }
	}

	void JailBuild()  // game task, caller holds g_jailLock
	{
		auto player = RE::PlayerCharacter::GetSingleton();
		auto cell = player ? player->GetParentCell() : nullptr;
		if (!cell || g_inJail || !g_jailWanted) return;
		g_travelling = false;
		g_jailLastBuild = std::chrono::steady_clock::now();
		CleanOrphans();
		g_jailRefs.clear();
		g_jailBases.clear();
		g_jailCage = 0;
		const auto c = player->GetPosition();
		const auto id = PlaceNew(cell, JAIL_CAGE, false);
		if (!id) {
			Say("Jail: couldn't build the cage here, will try again in 30 s");
			return;  // not jailed: JailHold tries again
		}
		g_inJail = true;
		g_jailCage = id;
		g_jailRefs.push_back(id);
		g_jailBases.push_back(JAIL_CAGE);
		g_jailCenter = c;
		g_jailCell = cell->IsInterior() ? cell->GetFormID() : 0;
		g_jailWorld = cell->IsInterior() ? nullptr : static_cast<const void*>(cell->worldSpace);
		Console(PlaceLines(id, c.x, c.y, c.z, 0));
		Console({ std::format("player.setpos x {:.0f}", c.x), std::format("player.setpos y {:.0f}", c.y), std::format("player.setpos z {:.0f}", c.z + 10), "EnableFastTravel 0" });
		g_fastTravelOff = true;
		g_fastTravelEverOff = true;
		SetDetection(false);
		CalmEnemies();
		Say("Jail: cage built around him");
	}

	void BuffsSoon(bool god);  // below: god mode is on while he is jailed

	void JailStart()
	{
		g_jailWanted = true;
		BuffsSoon(true);
		WhenReady("Jail", []() {
			auto player = RE::PlayerCharacter::GetSingleton();
			auto cell = player ? player->GetParentCell() : nullptr;
			std::scoped_lock l{ g_jailLock };
			if (!cell || g_inJail || g_travelling || !g_jailWanted) return;  // already jailed: the app just adds time
			CleanOrphans();
			g_returning = false;
			g_from = SpotOf(player, cell);
			if (!g_from.valid || cell->GetFormID() == JAIL_CELL) {
				if (!g_from.valid) Say("Jail: this place has no name to come back to, so he is caged right here instead");
				g_from.valid = false;  // caged where he stands: when it ends the cage just goes
				JailBuild();
				return;
			}
			g_travelling = true;
			g_travelStart = std::chrono::steady_clock::now();
			Console({ JAIL_COC });
			Say(std::format("Jail: off to the jail cave (back later with \"{}\")", g_from.go));
		});
	}

	// Every second while the app says he is jailed: builds the cage if it isn't there (after a save load, or a
	// failed try 30 s ago), keeps enemies off him, and puts him back in the cage if he got out.
	void JailHold()
	{
		WhenReady("Jail hold", []() {
			auto player = RE::PlayerCharacter::GetSingleton();
			auto cell = player ? player->GetParentCell() : nullptr;
			std::scoped_lock l{ g_jailLock };
			if (!g_jailWanted || !cell) return;
			const auto now = std::chrono::steady_clock::now();
			if (!g_inJail) {
				if (g_travelling) {
					// Runs only with no loading screen up, so "not there" really means not there. 2.4.7 (Carter): if
					// the teleport didn't start (no loading screen 1.5 s after "coc"), the cage is built on him right
					// away instead of after 20 s, and it is a cage-in-place jail: when it ends the cage just goes,
					// no trip back (g_from.valid = false).
					if (cell->GetFormID() == JAIL_CELL) JailBuild();
					else if (now - g_travelStart > 1500ms) { Say("Jail: the teleport didn't start, caging him right here"); g_from.valid = false; JailBuild(); }
					return;
				}
				if (now - g_jailLastBuild > 30s) JailBuild();
				return;
			}
			CalmEnemies();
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

	// Undo everything the jail switched (fast travel, detection). Safe to call when nothing is switched.
	void JailRestore()  // caller holds g_jailLock
	{
		if (g_fastTravelOff) { Console({ "EnableFastTravel 1" }); g_fastTravelOff = false; }
		SetDetection(true);
	}

	// Is he in the cell / worldspace he came from, near his spot?
	bool InFromPlace(RE::TESObjectCELL* cell)
	{
		return g_from.interior ? cell->GetFormID() == g_from.cellId : (!cell->IsInterior() && static_cast<const void*>(cell->worldSpace) == g_from.world);
	}
	bool AtSpot(RE::TESObjectCELL* cell, RE::PlayerCharacter* player)
	{
		if (!InFromPlace(cell)) return false;
		const auto p = player->GetPosition();
		const float dx = p.x - g_from.pos.x, dy = p.y - g_from.pos.y;
		return dx * dx + dy * dy < 300.0f * 300.0f;
	}

	// Every second after a release that sent him back: once the load is over and he is in his old cell /
	// worldspace, put him on his exact spot. Gives up after 30 s (he just stays where coc/cow put him).
	void ReturnHold()
	{
		WhenReady("Jail return", []() {
			auto player = RE::PlayerCharacter::GetSingleton();
			auto cell = player ? player->GetParentCell() : nullptr;
			std::scoped_lock l{ g_jailLock };
			if (!g_returning || !cell) return;
			if (InFromPlace(cell)) {
				g_returning = false;
				Console({ std::format("player.setpos x {:.0f}", g_from.pos.x), std::format("player.setpos y {:.0f}", g_from.pos.y), std::format("player.setpos z {:.0f}", g_from.pos.z + 10) });
				Say("Jail: back where he was");
			} else if (std::chrono::steady_clock::now() - g_returnStart > 30s) {
				g_returning = false;
				Say("Jail: couldn't put him back on his exact spot");
			}
		}, -1);
	}

	void JailEnd()
	{
		g_jailWanted = false;
		BuffsSoon(true);
		// May wait up to 10 minutes for a loading screen; the cleanup must not be lost.
		WhenReady("Jail release", []() {
			std::scoped_lock l{ g_jailLock };
			if (g_jailWanted) return;  // jailed again meanwhile
			CleanOrphans();
			JailRestore();
			g_travelling = false;
			if (g_inJail) {
				std::vector<std::string> lines;
				for (auto id : g_jailRefs) { lines.push_back(std::format("{:08X}.disable", id)); lines.push_back(std::format("{:08X}.markfordelete", id)); }
				Console(lines);
			}
			// Back to where he stood: to his cell / worldspace, then (ReturnHold, after the load) to his exact spot.
			if (g_from.valid) {
				auto player = RE::PlayerCharacter::GetSingleton();
				auto cell = player ? player->GetParentCell() : nullptr;
				if (cell && !AtSpot(cell, player)) {
					g_returning = true;
					g_returnStart = std::chrono::steady_clock::now();
					Console({ g_from.go });
				}
				g_from.valid = false;
			}
			if (!g_inJail) return;
			g_inJail = false;
			Say("Jail: released, cage removed, sent back");
			g_jailRefs.clear();
			g_jailBases.clear();
			g_jailCage = 0;
		}, 2400);
	}

	// A save is being loaded (no console now: a loading screen is starting). The cage may or may not exist in the
	// loaded game, and its ID may mean something else there, so it is kept as an "orphan" and only removed if the
	// same ID still holds a cage. tdetect and fast travel are put right after the load (JailAfterLoad).
	void JailForget()
	{
		std::scoped_lock l{ g_jailLock };
		for (std::size_t i = 0; i < g_jailRefs.size() && i < g_jailBases.size(); ++i) g_jailOrphans.emplace_back(g_jailRefs[i], g_jailBases[i]);
		g_inJail = false;
		g_travelling = false;  // after the load the cage is built where he is (g_from is kept to send him back)
		g_returning = false;
		g_jailRefs.clear();
		g_jailBases.clear();
		g_jailCage = 0;
		g_jailLastBuild = {};
	}

	// After a load: still jailed -> JailHold builds the cage again. Not jailed -> switch back anything the jail
	// switched (tdetect lives for the whole session, and a save made in jail stores fast travel off).
	void JailAfterLoad()
	{
		WhenReady("Jail after load", []() {
			std::scoped_lock l{ g_jailLock };
			if (g_jailWanted) return;
			CleanOrphans();
			if (g_fastTravelEverOff) g_fastTravelOff = true;  // so JailRestore switches it on
			JailRestore();
		}, 2400);
	}

	// ---------- the HUD countdown ----------
	struct Timer
	{
		std::string label;
		std::chrono::steady_clock::time_point end;
	};
	std::mutex                   g_timerLock;
	std::map<std::string, Timer> g_timers;  // key -> timer, in the order of their keys

	// Fallout's own top-left pop-up ("INVINCIBILITY: 30 seconds"). Always shows; used when a timer starts and ends.
	void Notify(std::string text)
	{
		WhenReady("Notice", [text = std::move(text)]() { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), "", false, false); }, 40);
	}

	// ---------- buff switches: super speed, infinite stamina, super strength, invincible (2.5.0) ----------
	// Carter 2026-12-07: buffs stayed on for good. They were timers that ran "modav +X" at the start and
	// "modav -X" at the end, and god mode was "tgm" (a toggle) both times. modav is stored in the save, so a game
	// restart, a reload or a disconnect between the two left the +X in for ever (or stacked it), and an "off" tgm
	// that arrived after a restart (god mode had already gone) switched god mode back ON.
	// Now each buff is a switch (the gift turns it on, the same gift again turns it off) and this mod sets EXACT
	// values: it reads what is really on the player and changes only the difference, so running it twice changes
	// nothing, and a buff left in an old save is taken off when the app says it is off. Checked when the app says
	// anything, after every load, and every 5 seconds. The app sends the whole state each time the mod connects.
	std::atomic<bool> g_wantSpeed{ false }, g_wantStamina{ false }, g_wantStrength{ false }, g_wantGod{ false }, g_frozen{ false };
	std::mutex               g_switchLock;
	std::vector<std::string> g_switchLabels;  // labels of the switches that are ON, for the screen
	bool                     g_buffsHeard = false;  // the app has sent its state since the game started

	std::map<std::string, int> g_fixes;  // corrections per value since the last load (a runaway guard)

	constexpr float UNARMED_BOOST = 100000.0f;
	constexpr float AP_BOOST = 10000.0f, CARRY_BOOST = 100000.0f, STRENGTH_BOOST = 50.0f, FAST = 250.0f;

	// How many "boosts" are on the player for this value (modifiers only, so perks / level / SPECIAL don't count):
	// 0 if far below one boost, else the nearest whole number (two stacked +10000 = 2).
	long long Boosts(RE::PlayerCharacter* p, RE::ActorValueInfo* av, float unit)
	{
		auto& o = static_cast<RE::ActorValueOwner&>(*p);
		const float extra = o.GetModifier(RE::ACTOR_VALUE_MODIFIER::kPermanent, *av) + o.GetModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, *av);
		if (!std::isfinite(extra) || extra < unit * 0.8f) return 0;
		return std::llround(extra / unit);
	}

	float GameSetting(const char* name)
	{
		auto gs = RE::GameSettingCollection::GetSingleton();
		auto s = gs ? gs->GetSetting(name) : nullptr;
		return s && s->GetType() == RE::Setting::SETTING_TYPE::kFloat ? s->GetFloat() : -1.0f;
	}

	// Game thread. Makes the player match the switches. god: also put god mode right (on events and loads only, so
	// a "tgm" Carter types himself lasts until the next switch / load).
	void SetBuffs(bool god)
	{
		auto p = RE::PlayerCharacter::GetSingleton();
		auto avs = RE::ActorValue::GetSingleton();
		if (!p || !avs) return;
		std::vector<std::string> lines, did;
		// Changed straight on the permanent modifier (the same one Boosts reads), never typed as modav, so what is
		// read and what is changed always agree. At most 4 corrections per value per load: if the game ever didn't
		// take a change, it is logged instead of being added again and again.
		auto boost = [&](RE::ActorValueInfo* av, const char* name, float unit, bool want) {
			if (!av) return;
			const long long have = Boosts(p, av, unit), need = want ? 1 : 0;
			if (have == need) return;
			int& n = g_fixes[name];
			if (n >= 4) { if (n++ == 4) Say(std::format("Buffs: {} didn't change after 4 tries, leaving it alone until the next load", name)); return; }
			++n;
			static_cast<RE::ActorValueOwner&>(*p).ModActorValue(RE::ACTOR_VALUE_MODIFIER::kPermanent, *av, static_cast<float>(need - have) * unit);
			did.push_back(std::format("{} {}x -> {}x", name, have, need));
		};
		boost(avs->actionPoints, "actionpoints", AP_BOOST, g_wantStamina);
		boost(avs->carryWeight, "carryweight", CARRY_BOOST, g_wantStrength);
		boost(avs->strength, "strength", STRENGTH_BOOST, g_wantStrength);
		// 2.7.1 (Carter: "crazy" super strength): a bare-fist punch kills anything (+100000 unarmed damage), and the
		// knock-back below sends the body flying. Same exact-value boost, so it can't stack or stay behind.
		boost(avs->unarmedDamage, "unarmeddamage", UNARMED_BOOST, g_wantStrength);

		// Run speed is an exact value: frozen 0, fast 250, else 100. Only put back to 100 if it is one of ours.
		if (avs->speedMult) {
			const float base = static_cast<RE::ActorValueOwner&>(*p).GetBaseActorValue(*avs->speedMult);
			const float target = g_frozen ? 0.0f : g_wantSpeed ? FAST : 100.0f;
			const bool ours = std::fabs(base) < 0.5f || std::fabs(base - FAST) < 0.5f;
			if (std::fabs(base - target) > 0.5f && (target != 100.0f || ours)) {
				lines.push_back(std::format("player.setav speedmult {:.0f}", target));
				lines.push_back("player.modav carryweight 1");  // makes the new speed take effect
				lines.push_back("player.modav carryweight -1");
				did.push_back(std::format("speedmult {:.0f} -> {:.0f}", base, target));
			}
		}

		// Knock-back: game settings live only until the game closes, so they are set again whenever needed.
		// 2.7.1: much stronger for bodies (Biped 0.6 -> 150, was 40) and a higher knock-back cap. Bounded values, never
		// "infinite": huge physics impulses are a known way to crash Havok. Back to vanilla when the switch goes off.
		struct Knock { const char* name; float on; float off; };
		static constexpr std::array<Knock, 3> KNOCK{ { { "fGameplayImpulseMultBiped", 150.0f, 0.6f }, { "fGameplayImpulseScale", 40.0f, 5.0f }, { "fKnockbackForceMax", 1000.0f, 128.0f } } };
		for (const auto& k : KNOCK) {
			const float cur = GameSetting(k.name);
			if (cur < 0) continue;
			if (g_wantStrength) { if (cur != k.on) lines.push_back(std::format("setgs {} {}", k.name, k.on)); }
			else if (cur != k.off && (cur == k.on || cur == 40.0f)) lines.push_back(std::format("setgs {} {}", k.name, k.off));  // 40: our value before 2.7.1
		}

		// God mode: on while Invincible is on or he is jailed. Read first, so tgm is only typed to change it.
		const bool wantGod = g_wantGod || g_jailWanted;
		if (god || (wantGod && !p->IsGodMode())) {
			if (p->IsGodMode() != wantGod) {
				lines.push_back("tgm");
				did.push_back(wantGod ? "god mode on" : "god mode off");
			}
		}
		if (!lines.empty()) Console(lines);
		if (!did.empty()) {
			std::string text;
			for (const auto& d : did) text += (text.empty() ? "" : ", ") + d;
			Say("Buffs: " + text);
		}
	}

	// From any thread: set the buffs at the next safe moment (waits for a loading screen, up to 10 minutes).
	void BuffsSoon(bool god)
	{
		WhenReady("Buffs", [god]() { SetBuffs(god); }, 2400);
	}

	// A new state from the app: remember it, pop up what changed ("SUPER SPEED: ON"), then set the buffs.
	void SetSwitches(const std::vector<std::string>& on)
	{
		static const std::array<std::pair<const char*, std::atomic<bool>*>, 4> KEYS{ { { "speed", &g_wantSpeed }, { "stamina", &g_wantStamina }, { "strength", &g_wantStrength }, { "god", &g_wantGod } } };
		static const std::map<std::string, std::string> NAMES{ { "speed", "SUPER SPEED" }, { "stamina", "INFINITE STAMINA" }, { "strength", "SUPER STRENGTH" }, { "god", "INVINCIBLE" } };
		std::vector<std::string> changes;
		bool first;
		{
			std::scoped_lock l{ g_switchLock };
			first = !g_buffsHeard;
			g_buffsHeard = true;
			g_switchLabels.clear();
			for (const auto& [key, flag] : KEYS) {
				const bool want = std::find(on.begin(), on.end(), key) != on.end();
				if (want) g_switchLabels.push_back(NAMES.at(key));
				if (flag->exchange(want) != want || (first && want)) changes.push_back(NAMES.at(key) + (want ? ": ON" : ": OFF"));
			}
		}
		for (auto& c : changes) Notify(std::move(c));
		BuffsSoon(true);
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

	// ---------- always-on comfort settings (2.6.0, Carter 2026-12-07: "build the safest ones") ----------
	// Only game settings (GMSTs): they live in memory, are never written into a save, and go back to normal the
	// moment the plugin is gone. Nothing here touches quests, the player's stats or any record in a save.
	// Each one can be switched off in Documents\My Games\Fallout4\F4SE\BlumMods.settings.txt (made on first run).
	//   no_fall_damage=1        fJumpFallHeightMin 600 -> 100000 and fJumpFallVelocityMin 700 -> 100000 (player only;
	//                           NPCs use their own *NPC settings)
	//   carry_weight=1000       extra carry weight for everyone (fAVDCarryWeightBase 200 -> 200 + this), 0 = off
	//   sprint_longer=1         sprinting uses half the Action Points (fSprintActionPointsDrainMult 12 -> 6)
	//   vendor_restock_days=0   vendors restock after this many days (iDaysToRespawnVendor, normally 2), -1 = off
	// Skipped on purpose: faster sprint (sprint speed is a movement record, not a setting, and editing it is riskier;
	// Super speed already exists) and shorter loading screens (no setting makes loads shorter safely).
	struct Comfort
	{
		bool noFall = true;
		int  carry = 1000;
		bool sprint = true;
		int  restockDays = 0;
	};

	std::wstring SettingsFile()
	{
		std::wstring out;
		PWSTR docs = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
			out = std::wstring(docs) + L"\\My Games\\Fallout4\\F4SE\\BlumMods.settings.txt";
			CoTaskMemFree(docs);
		}
		return out;
	}

	Comfort LoadComfort()
	{
		Comfort c;
		const auto file = SettingsFile();
		if (file.empty()) return c;
		std::ifstream in(file);
		if (!in) {
			std::ofstream out(file);
			out << "# BlumMods comfort settings for Fallout 4. Change a value, then restart the game.\n"
			       "# 1 = on, 0 = off.\n"
			       "no_fall_damage=1\n"
			       "# extra carry weight (0 = off)\n"
			       "carry_weight=1000\n"
			       "# sprinting uses half the Action Points\n"
			       "sprint_longer=1\n"
			       "# vendors restock after this many days (game default 2, -1 = leave the game's own)\n"
			       "vendor_restock_days=0\n";
			return c;
		}
		std::string line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			const auto eq = line.find('=');
			if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
			const auto key = line.substr(0, eq);
			int v = 0;
			try { v = std::stoi(line.substr(eq + 1)); } catch (...) { continue; }
			if (key == "no_fall_damage") c.noFall = v != 0;
			else if (key == "carry_weight") c.carry = std::clamp(v, 0, 100000);
			else if (key == "sprint_longer") c.sprint = v != 0;
			else if (key == "vendor_restock_days") c.restockDays = std::clamp(v, -1, 30);
		}
		return c;
	}

	// Sets one game setting, logging old -> new the first time. Each value is a number we chose, so calling this
	// again changes nothing.
	void SetGameSetting(const char* name, float f, int i)
	{
		auto gs = RE::GameSettingCollection::GetSingleton();
		auto s = gs ? gs->GetSetting(name) : nullptr;
		if (!s) { REX::WARN("Comfort: no game setting {}", name); return; }
		if (s->GetType() == RE::Setting::SETTING_TYPE::kFloat) {
			if (s->GetFloat() == f) return;
			REX::INFO("Comfort: {} {} -> {}", name, s->GetFloat(), f);
			s->SetFloat(f);
		} else if (s->GetType() == RE::Setting::SETTING_TYPE::kInt) {
			if (s->GetInt() == i) return;
			REX::INFO("Comfort: {} {} -> {}", name, s->GetInt(), i);
			s->SetInt(i);
		}
	}

	void ApplyComfort()
	{
		static const Comfort c = LoadComfort();
		if (c.noFall) { SetGameSetting("fJumpFallHeightMin", 100000.0f, 0); SetGameSetting("fJumpFallVelocityMin", 100000.0f, 0); }
		if (c.carry > 0) SetGameSetting("fAVDCarryWeightBase", 200.0f + static_cast<float>(c.carry), 0);
		if (c.sprint) SetGameSetting("fSprintActionPointsDrainMult", 6.0f, 0);
		if (c.restockDays >= 0) SetGameSetting("iDaysToRespawnVendor", 0.0f, c.restockDays);
	}

	void DrawTimers()
	{
		if (GameBusy()) return;  // never touch the HUD movie during a loading screen

		// 2.4.9 (Carter: "can you add that timer that pops up on the screen"): he never saw the top-centre field,
		// but he does see Fallout's own top-left pop-up. So the countdown also goes there: every 10 seconds
		// ("JAIL: 20s left") and at 5 seconds. Not at the very start: the start already shows "JAIL: 30 seconds".
		{
			static std::map<std::string, long long> lastPopup;  // game thread only
			std::vector<std::string> popups;
			{
				std::scoped_lock l{ g_timerLock };
				const auto now = std::chrono::steady_clock::now();
				for (auto it = lastPopup.begin(); it != lastPopup.end();) it = g_timers.contains(it->first) ? std::next(it) : lastPopup.erase(it);
				for (const auto& [key, t] : g_timers) {
					const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t.end - now).count();
					if (ms <= 0) continue;
					const long long left = (ms + 999) / 1000;
					auto found = lastPopup.find(key);
					if (found == lastPopup.end()) { lastPopup[key] = left; continue; }  // just started
					if (found->second == left) continue;
					found->second = left;
					if (left % 10 == 0 || left == 5) popups.push_back(std::format("{}: {}s left", t.label, left));
				}
			}
			for (const auto& p : popups) RE::SendHUDMessage::ShowHUDMessage(p.c_str(), "", false, false);
		}

		// 2.6.3: the top-centre TextField this used to add into Fallout's HUDMenu is gone. Carter never saw it, and it
		// was the last thing in the log before the 2026-12-08 19:20 crash: it was added again into the HUD rebuilt
		// after a death reload (holding the old HUDMenu alive across the reload), then he opened the Pip-Boy and the
		// game crashed. The countdown is only the pop-ups above now, and nothing of ours lives inside a game menu.
		std::scoped_lock l{ g_timerLock };
		const auto now = std::chrono::steady_clock::now();
		std::erase_if(g_timers, [&](const auto& kv) { return kv.second.end <= now; });
	}

	std::atomic<bool> g_inGame{ false };  // a save is loaded (custom gun tweaks get re-applied)

	void TimerLoop()
	{
		for (int tick = 0;; ++tick) {
			std::this_thread::sleep_for(250ms);
			try {
				RetryLater();
				if (tick % 12 == 0 && g_inGame) F4SE::GetTaskInterface()->AddTask([]() { try { ReapplyTweaks(); } catch (...) {} });
				if ((tick % 4 == 0 || g_travelling) && g_inGame && g_jailWanted) JailHold();  // every 0.25 s while travelling
				if (tick % 4 == 2 && g_inGame && g_returning) ReturnHold();
				if (tick % 20 == 10 && g_inGame) WhenReady("Buffs check", []() { SetBuffs(false); }, -1);  // every 5 s
				std::vector<std::string> on;
				{ std::scoped_lock l{ g_switchLock }; on = g_switchLabels; }
				// Every minute while a switch is on: a pop-up that says which ("ON: SUPER SPEED, INVINCIBLE").
				if (tick % 240 == 120 && g_inGame && !on.empty()) {
					std::string text = "ON: ";
					for (std::size_t i = 0; i < on.size(); ++i) text += (i ? ", " : "") + on[i];
					Notify(std::move(text));
				}
				bool any = !on.empty();
				{ std::scoped_lock l{ g_timerLock }; any = any || !g_timers.empty(); }
				// Keep drawing until the field is really hidden (a draw skipped during a loading screen would
				// otherwise leave the last number on screen).
				if (any) F4SE::GetTaskInterface()->AddTask([]() { try { DrawTimers(); } catch (...) {} });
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
		} else if (type == "ownedguns") {
			// The custom gun names to look for; answered with the ones he has.
			auto names = GetStringArray(json, "names");
			if (names.size() > 200) names.resize(200);
			{
				std::scoped_lock l{ g_gunNamesLock };
				g_gunNames.clear();
				for (auto& n : names) if (!n.empty() && n.size() <= 40) g_gunNames.insert(n);
			}
			ReportGunsSoon();
		} else if (type == "notify") {
			auto text = GetString(json, "text");
			if (text.size() > 80) text.resize(80);
			if (!text.empty()) Notify(std::move(text));
		} else if (type == "removegun") {
			auto name = GetString(json, "name");
			if (!name.empty() && name.size() <= 40) RemoveGun(std::move(name));
		} else if (type == "freeze") {
			g_frozen = GetNumber(json, "on", 0) > 0;
			BuffsSoon(false);
		} else if (type == "buffs") {
			// The whole state (every change, and every time we connect): switches, freeze and jail.
			auto on = GetStringArray(json, "on");
			if (on.size() > 20) on.resize(20);
			g_frozen = GetNumber(json, "freeze", 0) > 0;
			const bool jail = GetNumber(json, "jail", 0) > 0;
			if (jail != g_jailWanted.load()) { if (jail) JailStart(); else JailEnd(); }
			SetSwitches(on);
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
			g_settledAt = std::numeric_limits<long long>::max();  // busy until the load is over
			g_inGame = false;
			JailForget();  // a jail from the old game must not touch the new one
		}
		if (a_msg->type == F4SE::MessagingInterface::kPostLoadGame || a_msg->type == F4SE::MessagingInterface::kNewGame) {
			g_settledAt = NowMs() + 2000;  // a 2 s grace after the load
			g_inGame = true;
			JailAfterLoad();  // put back anything a jail switched, unless he is still jailed
			// The loaded save may hold buffs (or old stuck ones from before 2.5.0): make it match the switches.
			WhenReady("Buffs after load", []() {
				g_fixes.clear();
				ApplyComfort();
				Console({ "player.modav carryweight 1", "player.modav carryweight -1" });  // carry weight recalculated
				SetBuffs(true);
				UnlockWeapons();
				ReportGuns();
			}, 2400);
			// (custom gun tweaks come back with the 3-second ReapplyTweaks task, never from this handler)
		}
		if (a_msg->type == F4SE::MessagingInterface::kGameDataReady) {
			static bool started = false;
			if (started) return;
			started = true;
			try { ToneDownEffects(); } catch (...) {}
			try { ApplyComfort(); } catch (...) {}
			std::thread(ConnectionLoop).detach();
			std::thread(TimerLoop).detach();
			REX::INFO("BlumMods plugin {} ready", PLUGIN_VERSION);
		}
	}
}

// 2.6.0: F4SE starts a fresh log every launch, so a crash's log was gone by the time anyone looked. Before the log is
// opened, the last three are kept: BlumMods.Fallout4.1.log is the session before this one (the one that crashed).
static void KeepOldLogs()
{
	PWSTR docs = nullptr;
	if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) return;
	const std::wstring dir = std::wstring(docs) + L"\\My Games\\Fallout4\\F4SE\\";
	CoTaskMemFree(docs);
	auto name = [&](int n) { return dir + (n ? L"BlumMods.Fallout4." + std::to_wstring(n) + L".log" : std::wstring(L"BlumMods.Fallout4.log")); };
	DeleteFileW(name(3).c_str());
	for (int n = 2; n >= 0; --n) MoveFileExW(name(n).c_str(), name(n + 1).c_str(), MOVEFILE_REPLACE_EXISTING);
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
	g_mainThread = std::this_thread::get_id();
	KeepOldLogs();
	F4SE::Init(a_f4se);
	if (auto messaging = F4SE::GetMessagingInterface()) messaging->RegisterListener(OnF4SE);
	REX::INFO("BlumMods plugin {} loaded", PLUGIN_VERSION);
	return true;
}
