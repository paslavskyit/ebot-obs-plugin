// Чиста частина плагіна — без OBS і без Windows. Ганяється в CI на ubuntu.
#include "core.hpp"
#include "lifetime.hpp"
#include <future>
#include <map>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

using namespace ebot;

static void test_lifetimes()
{
	// Стара помилка після успішного повторного відкриття «Чат».
	std::map<std::string, Lifetime> panels;
	auto stale = panels["chat"].begin();
	panels.erase("chat");
	auto fresh = panels["chat"].begin();
	assert(panels["chat"].accepts(fresh));
	assert(!panels["chat"].accepts(stale));
	panels["chat"].begin();
	assert(!panels["chat"].accepts(fresh));

	// Поки перша дія зайняла потік, сокет закрився. Після 4002 немає
	// наступного з'єднання, після звичайного обриву — уже нове.
	for (bool reconnect : {false, true}) {
		Lifetime connection;
		auto session = connection.begin();
		std::promise<void> started, release;
		std::atomic<int> replies{0}, actions{0};
		BackgroundTasks tasks;
		tasks.launch([&] {
			started.set_value();
			release.get_future().wait();
			if (connection.accepts(session))
				++replies;
			if (connection.accepts(session))
				++actions;
		});
		started.get_future().wait();
		connection.end();
		assert(!connection.active());
		if (reconnect) {
			auto next = connection.begin();
			assert(connection.accepts(next));
		}
		release.set_value();
		tasks.close();
		assert(!actions && !replies);
	}

	BackgroundTasks tasks;
	std::promise<void> cancel;
	auto gate = cancel.get_future().share();
	std::atomic<int> finished{0};
	for (int i = 0; i < 5; ++i)
		tasks.launch([&] {
			gate.wait();
			++finished;
		});
	cancel.set_value();
	tasks.close();
	tasks.launch([&] { ++finished; });
	tasks.close();
	assert(finished == 5);
}

int main()
{
	test_lifetimes();
	assert(OBS_CALL_ALLOWED_REQUESTS.size() == 19);
	assert(is_allowed_request("GetStreamStatus"));
	assert(is_allowed_request("GetVideoSettings"));
	assert(is_allowed_request("GetSceneItemList"));
	assert(is_allowed_request("GetGroupSceneItemList"));
	assert(!is_allowed_request("TriggerHotkeyByName"));

	assert(clamp_screenshot_size(0, 0) == std::make_pair(1280, 720));
	assert(clamp_screenshot_size(3840, 2160) == std::make_pair(1280, 720));
	assert(clamp_screenshot_size(-5, 100) == std::make_pair(1280, 720));
	assert(clamp_screenshot_size(4, 4) == std::make_pair(8, 8));
	assert(clamp_screenshot_size(640, 360) == std::make_pair(640, 360));

	std::tm when{};
	when.tm_year = 126;
	when.tm_mon = 9;
	when.tm_mday = 10;
	when.tm_hour = 7;
	when.tm_min = 5;
	assert(backup_filename("auto", when) == "ebot_backup_20261010_0705_auto.zip");
	assert(backup_filename("../evil", when) == "ebot_backup_20261010_0705_evil.zip");
	assert(backup_filename("", when) == "ebot_backup_20261010_0705_manual.zip");

	assert(is_newer_version("0.1.10", "0.1.9"));
	assert(!is_newer_version("0.1.0", "0.1.0"));
	assert(!is_newer_version("0.0.9", "0.1.0"));
	assert(!is_newer_version("garbage", "0.1.0"));

	// Шляхи, як їх дає OBS: ProgramData (31–32 і 33) — інсталятор; портативний — ні.
	const char *pd = "C:\\ProgramData\\obs-studio/plugins";
	assert(path_under("C:\\ProgramData\\obs-studio/plugins/ebot-obs/bin/64bit/ebot-obs.dll", pd));
	assert(path_under("c:/programdata/OBS-Studio/plugins/ebot-obs/ebot-obs.dll", pd));
	assert(!path_under("../../plugins/ebot-obs/ebot-obs.dll", pd));
	assert(!path_under("../../obs-plugins/64bit/ebot-obs.dll", pd));
	assert(!path_under("C:\\ProgramData\\obs-studio/plugins-old/ebot-obs.dll", pd));
	assert(!path_under("C:\\ProgramData\\obs-studio/plugins/ebot-obs.dll", ""));

	assert(is_safe_token("abc-DEF_123"));
	assert(!is_safe_token(""));
	assert(!is_safe_token("abc&x=1"));

	assert(json_quote("Mic") == "\"Mic\"");
	assert(json_quote("a\"b\\c\n") == "\"a\\\"b\\\\c\\n\"");
	assert(json_quote("\xD0\x84") == "\"\xD0\x84\""); // UTF-8 («Є») лишається як є

	const float silent[2] = {-std::numeric_limits<float>::infinity(), NAN};
	assert(peak_to_db(silent, 2) == -120.0);
	const float loud[2] = {-30.0f, -6.0f};
	assert(peak_to_db(loud, 2) == -6.0);

	MicPeaks peaks;
	assert(peaks.read("Mic", 100.0).samples == 0);
	peaks.add("Mic", 100.0, -40.0);
	peaks.add("Mic", 110.0, -12.0);
	MicLevel level = peaks.read("Mic", 115.0);
	assert(level.samples == 2 && level.peak_db == -12.0);
	assert(peaks.read("Mic", 135.0).samples == 1); // перший вийшов за 30 с
	assert(peaks.read("Other", 115.0).samples == 0);

	// 4001 — сервер не прийняв токен (перевипущено в кабінеті): не довбати сервер.
	assert(classify_close(4001) == CloseKind::Rejected);
	assert(classify_close(1006) == CloseKind::Retry);
	assert(classify_close(1000) == CloseKind::Retry);

	// Поганий токен uvicorn відхиляє ще на рукостисканні: HTTP 403, а не WS 4001.
	assert(classify_handshake(403) == CloseKind::Rejected);
	assert(classify_handshake(401) == CloseKind::Rejected);
	assert(classify_handshake(502) == CloseKind::Retry); // деплой Railway
	assert(classify_handshake(0) == CloseKind::Retry);   // мережа

	// 1013 «Try Again Later»: сервер не зміг перевірити токен (база зайнята) —
	// це не відмова, а звичайне перепідключення.
	assert(classify_close(1013) == CloseKind::Retry);

	// GetProfileParameter — лише пари, які читає сервер (VOD-доріжки), а не
	// будь-який ключ профілю (там лежать Twitch-токени входу OBS).
	assert(is_allowed_profile_param("AdvOut", "VodTrackIndex"));
	assert(is_allowed_profile_param("Output", "Mode"));
	assert(!is_allowed_profile_param("Twitch", "Token"));
	assert(!is_allowed_profile_param("AdvOut", "RecFilePath"));

	// Перепідключення — повний розкид: перша пауза від 0 до 5 с (деплой рве всіх
	// разом — не стукати в одну секунду), далі вікно вдвічі ширше до стелі.
	assert(reconnect_delay_ms(0, 0.0) == 0);
	assert(reconnect_delay_ms(0, 1.0) == RECONNECT_FIRST_MS);
	assert(reconnect_delay_ms(0, 0.5) == RECONNECT_FIRST_MS / 2);
	assert(reconnect_delay_ms(1, 1.0) == 2 * RECONNECT_FIRST_MS);
	assert(reconnect_delay_ms(30, 1.0) == RECONNECT_MAX_MS);
	assert(reconnect_delay_ms(30, 2.0) == RECONNECT_MAX_MS);
	assert(reconnect_delay_ms(-3, 1.0) == RECONNECT_FIRST_MS);

	// Док: повтор коду 5 → 10 → … → 60 с, а не двічі на секунду; 429 — без автоповтору.
	assert(dock_retry_delay_ms(0) == DOCK_RETRY_FIRST_MS);
	assert(dock_retry_delay_ms(1) == 2 * DOCK_RETRY_FIRST_MS);
	assert(dock_retry_delay_ms(10) == DOCK_RETRY_MAX_MS);
	assert(dock_auto_retry(503) && dock_auto_retry(0));
	assert(!dock_auto_retry(429));

	// GetInputSettings віддає адресу лише джерел єБота: URL алертів сторонніх
	// сервісів несуть їхні секретні токени й не мають іти на сервер.
	assert(url_host("https://API.ebot.live/widget/music_overlay.html?token=x") == "api.ebot.live");
	assert(url_host("http://localhost:8000/widget") == "localhost");
	assert(url_host("https://ebot.live") == "ebot.live");
	assert(url_host("https://api.ebot.live@evil.com/x") == "");
	assert(url_host("file:///C:/overlay.html") == "");
	assert(url_host("") == "");

	// 4002 — канал підключено з іншого ПК: не перепідключатись самим.
	assert(classify_close(4002) == CloseKind::Replaced);

	// «Токен не прийнято» теж пробуємо знову: 30 с, 60 с, … до 5 хв.
	assert(rejected_retry_delay_ms(0, 0.0) == REJECTED_RETRY_FIRST_MS);
	assert(rejected_retry_delay_ms(1, 0.0) == 2 * REJECTED_RETRY_FIRST_MS);
	assert(rejected_retry_delay_ms(20, 1.0) == REJECTED_RETRY_MAX_MS);

	// Текст помилки — формат obsws-python, який сервер уже розбирає.
	assert(obs_error_text("SetCurrentProgramScene", 600, "No source was found by the name of `X`.") ==
	       "Request SetCurrentProgramScene returned code 600. With message: No source was found by the name of `X`.");
	assert(obs_error_text("GetStats", 207, "") == "Request GetStats returned code 207");

	// Важкі запити — у свою чергу; решта (і всі зміни стану OBS) — по порядку.
	assert(is_heavy_request("get_screenshot", ""));
	assert(is_heavy_request("obs_call", "GetStats"));
	assert(!is_heavy_request("obs_call", "StartStream"));
	assert(!is_heavy_request("set_scene", ""));

	assert(is_safe_verify_url("https://ebot.live/widgets?tab=obs&pair=ABCD-2345"));
	assert(is_safe_verify_url("http://localhost:3000/widgets?pair=X"));
	assert(!is_safe_verify_url("http://localhost@evil.com/widgets"));
	assert(!is_safe_verify_url("https://ebot.live@evil.com/"));
	assert(!is_safe_verify_url("file:///C:/Windows/system32/calc.exe"));
	assert(!is_safe_verify_url("http://ebot.live/"));

	// Док: адреса входу з кольорами теми OBS (сервер приймає лише #rrggbb).
	assert(hex_color(30, 31, 36) == "#1e1f24");
	assert(hex_color(-5, 300, 255) == "#00ffff");
	DockTheme theme{"#1e1f24", "#26282e", "#d6d8dc", "#9aa0a8", "#33363e", "#3d68d8"};
	assert(dock_enter_path("abc_-9", theme) ==
	       "/api/obs/dock/enter?code=abc_-9&bg=%231e1f24&panel=%2326282e&fg=%23d6d8dc"
	       "&muted=%239aa0a8&border=%2333363e&accent=%233d68d8");
	DockTheme partial{"#000000", "red;}", "", "#ABCDEF", "#12345", "#123456"};
	assert(dock_enter_path("c", partial) == "/api/obs/dock/enter?code=c&bg=%23000000&muted=%23ABCDEF&accent=%23123456");
	assert(dock_enter_path("a b&c", DockTheme{}) == "/api/obs/dock/enter?code=a%20b%26c");

	// Діагностика доку: стан OBS і сторінки одним рядком.
	assert(dock_view_text(DockView{}) == "missing");
	DockView view;
	view.exists = true;
	view.hidden = true;
	view.floating = true;
	view.width = 420;
	view.height = 600;
	assert(dock_view_text(view) == "hidden, floating 420x600, idle");
	view.hidden = false;
	view.floating = false;
	view.on_screen = true;
	view.loaded = true;
	assert(dock_view_text(view) == "shown, docked 420x600, loaded");
	view.on_screen = false;
	view.failed = true;
	view.retry_attempt = 2;
	assert(dock_view_text(view) == "behind another tab, docked 420x600, handoff failed (retry 2)");
	DockTheme sized{"#000000", "", "", "", "", ""};
	sized.font_px = 13;
	assert(dock_enter_path("c", sized) == "/api/obs/dock/enter?code=c&bg=%23000000&fs=13");
	sized.font_px = 99; // поза межами — сторінка лишає свій розмір
	assert(dock_enter_path("c", sized) == "/api/obs/dock/enter?code=c&bg=%23000000");

	// Плагін 0.6: сховані вкладки доку й окремі доки. В адресу йдуть лише назви
	// вкладок сторінки /dock (дзеркало OBS_DOCK_TAB_IDS сервера) — решту він відкине.
	assert(DOCK_TABS.size() == 7);
	assert(is_dock_tab("music") && is_dock_tab("chat") && !is_dock_tab("admin") && !is_dock_tab(""));
	// «Чат» (04.12.2026) — одразу після «Подій», як на сторінці /dock.
	assert(parse_dock_tabs("music,chat,events") == (std::vector<std::string>{"events", "chat", "music"}));
	assert(parse_dock_tabs("raid,nope,music,raid, ") == (std::vector<std::string>{"music", "raid"}));
	assert(parse_dock_tabs("").empty());
	assert(join_dock_tabs({"music", "raid"}) == "music,raid");
	assert(join_dock_tabs({}).empty());
	assert(dock_id("music") == "ebot-dock-music");
	assert(dock_enter_path("c", sized, "music") == "/api/obs/dock/enter?code=c&bg=%23000000&only=music");
	assert(dock_enter_path("c", DockTheme{}, "admin") == "/api/obs/dock/enter?code=c");
	assert(dock_enter_path("c", DockTheme{}, "", {"viewers", "nope", "raid"}) ==
	       "/api/obs/dock/enter?code=c&hide=viewers%2Craid");
	// Окремий док показує один розділ: сховані вкладки основного доку його не стосуються.
	assert(dock_enter_path("c", DockTheme{}, "music", {"music"}) == "/api/obs/dock/enter?code=c&only=music");
	// «Режим фокусу» діє і на основний док зі схованими вкладками, і на окремий.
	assert(dock_enter_path("c", DockTheme{}, "", {"raid"}, true) == "/api/obs/dock/enter?code=c&focus=1&hide=raid");
	assert(dock_enter_path("c", DockTheme{}, "chat", {}, true) == "/api/obs/dock/enter?code=c&focus=1&only=chat");

	// Заокруглення камери: px з сервера — у межах, сміття — 0.
	assert(clamp_mask_px(24.4) == 24);
	assert(clamp_mask_px(24.6) == 25);
	assert(clamp_mask_px(-3) == 0);
	assert(clamp_mask_px(NAN) == 0);
	assert(clamp_mask_px(1e9) == WEBCAM_MASK_MAX_PX);

	// Рівень мікрофона: -60 dB і тихіше — 0, 0 dBFS — 1, посередині — лінійно в dB.
	assert(mic_level_from_db(-120.0) == 0.0);
	assert(mic_level_from_db(-60.0) == 0.0);
	assert(mic_level_from_db(0.0) == 1.0);
	assert(mic_level_from_db(6.0) == 1.0);
	assert(std::fabs(mic_level_from_db(-30.0) - 0.5) < 1e-9);
	assert(std::fabs(mic_level_from_db(-20.0) - 0.67) < 1e-9); // крок 0,01
	assert(mic_level_from_db(NAN) == 0.0);
	assert(mic_level_frame(0.45) == "{\"type\":\"mic_level\",\"level\":0.45}");
	assert(mic_level_frame(0.05) == "{\"type\":\"mic_level\",\"level\":0.05}");
	assert(mic_level_frame(1.0) == "{\"type\":\"mic_level\",\"level\":1.00}");
	assert(mic_level_frame(0.0) == "{\"type\":\"mic_level\",\"level\":0.00}");

	// Пуш рівня: не частіше 10/с, максимум піку за вікно, без повторів.
	MicLevelThrottle throttle;
	assert(throttle.feed(10.00, -30.0) < 0);              // вікно щойно почалось
	assert(throttle.feed(10.05, -6.0) < 0);               // гучний склад посеред вікна
	assert(std::fabs(throttle.feed(10.10, -40.0) - 0.9) < 1e-9); // пушимо максимум вікна (-6 dB)
	assert(throttle.feed(10.15, -120.0) < 0);             // нове вікно ще триває
	assert(throttle.feed(10.20, -120.0) == 0.0);          // тиша — один нуль
	assert(throttle.feed(10.30, -120.0) < 0);             // і більше не повторюється
	assert(throttle.feed(10.40, -30.0) == 0.5);
	throttle.reset();
	assert(throttle.feed(20.00, -30.0) < 0);
	assert(throttle.feed(20.10, -30.0) == 0.5); // після reset те саме значення знову йде

	// Дебаунс item_transform: подія — лише після 0,5 с тиші, окремо для кожного джерела.
	Debouncer debounce;
	Debouncer::Key cam{"Гра", "Камера"}, chat{"Гра", "Чат"};
	debounce.touch(cam, 1.0);
	debounce.touch(cam, 1.3); // ще тягнуть — дедлайн зсувається
	debounce.touch(chat, 1.1);
	assert(debounce.due(1.5).empty());
	auto ready = debounce.due(1.65);
	assert(ready.size() == 1 && ready[0] == chat);
	assert(debounce.due(1.75).empty()); // камера: 1.3 + 0.5 = 1.8
	ready = debounce.due(1.85);
	assert(ready.size() == 1 && ready[0] == cam);
	assert(debounce.due(9.0).empty()); // забрані ключі не повертаються
	debounce.touch(cam, 10.0);
	debounce.clear();
	assert(debounce.due(11.0).empty());

	// Відбитки ключів виходів: дубль зливається (активний виграє), порожні відкидаються, активні першими.
	assert(stream_targets_json({}) == "{\"targets\":[]}");
	assert(stream_targets_json({{false, "aa"}, {true, ""}, {true, "bb"}, {true, "aa"}}) ==
	       "{\"targets\":[{\"active\":true,\"key_sha256\":\"aa\"},{\"active\":true,\"key_sha256\":\"bb\"}]}");
	assert(stream_targets_json({{false, "aa"}, {true, "bb"}}) ==
	       "{\"targets\":[{\"active\":true,\"key_sha256\":\"bb\"},{\"active\":false,\"key_sha256\":\"aa\"}]}");

	// Рамка наживо: числа пораховано серверним кодом (services/obs_webcam_fit.py:item_map).
	auto near = [](double a, double b) { return std::fabs(a - b) < 0.001; };
	auto is_rect = [&](const RectD &r, double x, double y, double w, double h) {
		return near(r.x, x) && near(r.y, y) && near(r.w, w) && near(r.h, h);
	};
	ItemGeometry geo;
	geo.width = 1920;
	geo.height = 1080;
	geo.tx = 1280, geo.ty = 700, geo.sx = geo.sy = 0.25, geo.left = geo.right = 240;
	ItemMap item = item_map(geo); // обрізана з боків
	assert(near(item.ax, 1220) && is_rect(item.visible, 1280, 700, 360, 270));
	geo.tx = 1800, geo.ty = 40, geo.sx = -0.5, geo.sy = 0.5, geo.left = 100, geo.right = 0;
	item = item_map(geo); // віддзеркалена
	assert(near(item.ax, 1850) && is_rect(item.visible, 890, 40, 910, 540));
	geo.left = 0, geo.crop_to_bounds = true;
	geo.tx = 1400, geo.ty = 600, geo.sx = geo.sy = 400.0 / 1080, geo.box_w = geo.box_h = 400;
	item = item_map(geo); // «Обрізати за рамкою», по центру
	assert(near(item.ax, 1244.4444) && is_rect(item.visible, 1400, 600, 400, 400));
	geo.tx = 400.3333, geo.ty = 50, geo.sx = -300.0 / 1080, geo.sy = 300.0 / 1080, geo.box_w = geo.box_h = 300;
	geo.align_x = 1;
	item = item_map(geo); // праворуч і віддзеркалена
	assert(near(item.ax, 400.3333) && is_rect(item.visible, 100.3333, 50, 300, 300));
	geo.tx = 10, geo.ty = 20, geo.sx = geo.sy = 0.5, geo.top = 80, geo.box_w = 960, geo.box_h = 270;
	geo.align_x = 0, geo.align_y = 1;
	item = item_map(geo); // за шириною, зайве зрізано зверху
	assert(near(item.ay, -250) && is_rect(item.visible, 10, 20, 960, 270));

	// Камера в групі, що вдвічі менша і ріже її край; оверлей 1920×1080 на полотні 1280×720.
	ItemMap cam_in_group, group, page;
	cam_in_group.visible = {100, 100, 400, 300};
	group.ax = 600, group.bx = group.by = 0.5, group.ay = 200, group.visible = {600, 200, 200, 400};
	RectD on_canvas = cam_in_group.then(group).visible;
	assert(is_rect(on_canvas, 650, 250, 150, 150));
	page.bx = page.by = 2.0 / 3, page.visible = {0, 0, 1280, 720};
	assert(is_rect(page.invert(on_canvas), 975, 375, 225, 225));
	assert(live_rects_json(page, 1920, 1080, "0badcafe", {{"Камера", on_canvas}, {"Порожня", {}}}) ==
	       "{\"w\":1920,\"h\":1080,\"cam\":\"0badcafe\",\"rects\":{\"15f3ccdd\":[975,375,225,225]}}");
	assert(live_rects_json(page, 1920, 1080, "", {{"a", {-0.5, 1.0 / 3, 2, 2}}}) ==
	       "{\"w\":1920,\"h\":1080,\"cam\":\"\",\"rects\":{\"e40c292c\":[-0.75,0.50,3,3]}}");
	page.bx = 0; // стиснута в нуль сторінка — рахувати нема в чому
	assert(live_rects_json(page, 1920, 1080, "", {{"a", {0, 0, 2, 2}}}).find("[") == std::string::npos);

	// Відбиток назви — той самий, що services/frame_fit.py:source_key.
	assert(source_key("") == "811c9dc5");
	assert(source_key("Камера") == "15f3ccdd");

	assert(is_overlay_url("https://api.ebot.live/widget/overlays/abc?token=t", "api.ebot.live"));
	assert(is_overlay_url("https://API.ebot.live/widget/Overlays/overlay.html?layout=abc", "api.ebot.live"));
	assert(!is_overlay_url("https://api.ebot.live/widget/chat?token=t", "api.ebot.live"));
	assert(!is_overlay_url("https://evil.example/widget/overlays/abc", "api.ebot.live"));
	assert(!is_overlay_url("https://api.ebot.live", "api.ebot.live"));
	assert(!is_overlay_url("https://evil.example/widget/overlays/abc", ""));

	std::puts("core_test: ok");
	return 0;
}
