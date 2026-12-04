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
//   {"type":"gun","weapon":"0001F669","mods":["000F1E37", ...],"ammo":60}  (random gun, parts forced on)
// Messages to the app: {"type":"hello",...} and {"type":"log","text":"..."}.

namespace
{
	constexpr auto PLUGIN_VERSION = "2.1.1";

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

	// ---------- random gun with forced parts ----------
	// Carter (2026-12-04): one random gun plus one random part from every section (scope, muzzle, barrel,
	// grip, magazine, receiver), taken from ANY gun and forced on even if it looks odd. The app picks the IDs;
	// here the parts are added with removeInvalidMods = false so the game doesn't throw away the ones that
	// were made for another gun.
	std::uint32_t HexId(const std::string& s)
	{
		try { return static_cast<std::uint32_t>(std::stoul(s, nullptr, 16)); } catch (...) { return 0; }
	}

	int AmmoAmount(std::uint32_t ammoId, int normal)
	{
		switch (ammoId) {
		case 0x000E6B2E: return 4;    // mini nuke
		case 0x000CABA3: return 8;    // missile
		case 0x00075FE4: return 2;    // fusion core
		case 0x000CAC78: return 400;  // flamer fuel
		default:         return normal;
		}
	}

	void GiveGun(std::uint32_t weaponId, std::vector<std::uint32_t> modIds, int ammoCount)
	{
		F4SE::GetTaskInterface()->AddTask([=]() {
			auto player = RE::PlayerCharacter::GetSingleton();
			auto weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(weaponId);
			if (!player || !weapon) { Say(std::format("Random gun: {:08X} is not a gun", weaponId)); return; }

			auto parts = new RE::BGSObjectInstanceExtra();
			int added = 0;
			for (auto id : modIds) {
				auto mod = RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(id);
				if (!mod) { REX::WARN("Random gun: {:08X} is not a weapon part", id); continue; }
				parts->AddMod(*mod, 0, 1, false);
				++added;
			}
			RE::BSTSmartPointer<RE::ExtraDataList> extra{ new RE::ExtraDataList() };
			extra->AddExtra(parts);
			auto instance = static_cast<RE::TESObjectWEAP::InstanceData*>(extra->CreateInstanceData(weapon, true));
			player->AddObjectToContainer(weapon, extra, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);

			// Ammo for whatever it fires now (a receiver from another gun can change that).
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
			if (found) {
				if (auto equip = RE::ActorEquipManager::GetSingleton()) {
					equipped = equip->EquipObject(player, RE::BGSObjectInstance(weapon, stackInstance), stackID, 1, nullptr, false, true, true, true, false);
				}
			}
			Say(std::format("Random gun {:08X} with {} forced part(s), ammo {:08X}, {}", weaponId, added, ammo ? ammo->GetFormID() : 0, equipped ? "equipped" : "NOT equipped"));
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
			fmt.SetMember("font", Scaleform::GFx::Value("$MAIN_Font_Bold"));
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
			stage.Invoke("addChild", args);
			g_fieldMenu = menu.get();
			REX::INFO("HUD timer added");
		}

		g_fieldText = text;
		g_field.SetMember("text", Scaleform::GFx::Value(g_fieldText.c_str()));
		g_field.SetMember("visible", Scaleform::GFx::Value(!text.empty()));
	}

	void TimerLoop()
	{
		for (;;) {
			std::this_thread::sleep_for(250ms);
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
			if (auto weapon = HexId(GetString(json, "weapon"))) GiveGun(weapon, std::move(mods), (int)GetNumber(json, "ammo", 60));
		} else if (type == "timer") {
			auto key = GetString(json, "key");
			auto label = GetString(json, "label");
			auto seconds = GetNumber(json, "seconds", 0);
			if (key.empty()) return;
			std::scoped_lock l{ g_timerLock };
			if (seconds <= 0) g_timers.erase(key);
			else g_timers[key] = Timer{ label.empty() ? key : label, std::chrono::steady_clock::now() + std::chrono::milliseconds((long long)(seconds * 1000)) };
		}
	}

	void OnF4SE(F4SE::MessagingInterface::Message* a_msg)
	{
		if (a_msg && a_msg->type == F4SE::MessagingInterface::kGameDataReady) {
			static bool started = false;
			if (started) return;
			started = true;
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
