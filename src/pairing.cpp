// Прив'язка кнопкою (device flow, api/routers/obs_pair.py основного репо):
// start → браузер → poll раз на interval секунд, поки стример не натисне «Дозволити».
#include "pairing.hpp"
#include "config.hpp"
#include "core.hpp"
#include "http.hpp"
#include "relay_client.hpp"
#include <obs.hpp>
#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>
#include <QObject>
#include <QDesktopServices>
#include <QMetaObject>
#include <QString>
#include <QUrl>
#include <windows.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <condition_variable>

namespace ebot {

static std::condition_variable g_cancel;
static std::mutex g_mutex;
static std::unique_ptr<QObject> g_callbacks;

static PairStatus g_status;
static std::string g_channel;
static std::string g_update_url;
static std::atomic<int> g_generation{0}; // «Скасувати» = новий номер, старий потік виходить

BackgroundTasks &background_tasks()
{
	static BackgroundTasks tasks;
	return tasks;
}

// Створюється з UI-потоку. Працівники передають сюди лише queued-виклики.
// Знищення після join прибере навіть недоставлені події до вивантаження DLL.
QObject *dock_callbacks()
{
	return g_callbacks.get();
}

void stop_background_tasks()
{
	pair_cancel();
	http_abort_all();
	background_tasks().close();
	g_callbacks.reset();
}

// Браузер — з UI-потоку OBS через Qt: ShellExecuteW з робочого потоку без COM
// і без права на передній план міг не відкрити вкладку або сховати її за OBS.
static void open_in_browser(const std::string &url, int generation)
{
	QString target = QString::fromStdString(url);
	QMetaObject::invokeMethod(
		dock_callbacks(),
		[target, generation] {
			if (generation == g_generation)
				QDesktopServices::openUrl(QUrl(target));
		},
		Qt::QueuedConnection);
}

static std::string computer_name()
{
	wchar_t name[MAX_COMPUTERNAME_LENGTH + 1];
	DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
	return GetComputerNameW(name, &size) ? narrow(std::wstring(name, size)) : "OBS";
}

static void set_status(int generation, PairStatus status)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (generation == g_generation)
		g_status = std::move(status);
}

static std::string body_with(const char *key, const std::string &value)
{
	return "{" + json_quote(key) + ":" + json_quote(value) + "}";
}

static void run_pairing(int generation)
{
	HttpResponse started = http_request(server_base(), L"POST", "/api/obs/pair/start",
					    body_with("device_name", computer_name()), 15000);
	OBSDataAutoRelease data = obs_data_create_from_json(started.body.c_str());
	if (started.status != 200 || !data) {
		set_status(generation, {"", obs_module_text(started.status == 429 ? "Pair.TooMany" : "Pair.NoServer"),
					false});
		return;
	}
	std::string device_code = obs_data_get_string(data, "device_code");
	std::string verify_url = obs_data_get_string(data, "verify_url");
	long long interval = (std::max)(1LL, (long long)obs_data_get_int(data, "interval"));
	long long expires = obs_data_get_int(data, "expires_in");
	bool safe_url = is_safe_verify_url(verify_url);
	set_status(generation, {obs_data_get_string(data, "user_code"), "", true, safe_url ? verify_url : ""});
	if (safe_url && generation == g_generation)
		open_in_browser(verify_url, generation);

	// Дедлайн за годинником, а не сумою пауз: без мережі кожен запит чекає ще
	// свої 15 с, і «10 хвилин» розтягувались на півтори години.
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(expires);
	std::string poll_body = body_with("device_code", device_code);
	while (std::chrono::steady_clock::now() < deadline && generation == g_generation) {
		{
			std::unique_lock<std::mutex> lock(g_mutex);
			if (g_cancel.wait_for(lock, std::chrono::seconds(interval),
					      [generation] { return generation != g_generation; }))
				return;
		}
		if (std::chrono::steady_clock::now() >= deadline)
			break;
		HttpResponse resp = http_request(server_base(), L"POST", "/api/obs/pair/poll", poll_body, 15000);
		if (resp.status == 202 || resp.status == 0 || resp.status == 429)
			continue; // ще чекаємо / мережа блимнула / забагато запитів — не «код протух»
		if (resp.status != 200)
			break;
		if (generation != g_generation)
			return; // «Скасувати», поки летіла відповідь: токен не зберігаємо
		OBSDataAutoRelease done = obs_data_create_from_json(resp.body.c_str());
		std::string token = done ? obs_data_get_string(done, "token") : "";
		if (!is_safe_token(token))
			break;
		Saved saved{token, done ? obs_data_get_string(done, "channel") : ""};
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			if (generation != g_generation)
				return;
			save_config(saved);
			g_channel = saved.channel;
			relay().set_token(token);
			g_status = {};
		}
		obs_log(LOG_INFO, "paired with channel %s", saved.channel.c_str());
		return;
	}
	set_status(generation, {"", obs_module_text("Pair.Expired"), false});
}

void start_background_tasks()
{
	g_callbacks = std::make_unique<QObject>();
}

static int reset_pairing(bool active)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_status = {"", "", active};
	++g_generation;
	g_cancel.notify_all();
	return g_generation;
}

void pair_begin()
{
	int generation = reset_pairing(true);
	background_tasks().launch([generation] { run_pairing(generation); });
}

void pair_cancel()
{
	reset_pairing(false);
}

PairStatus pair_status()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_status;
}

std::string channel_name()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_channel;
}

void set_channel_name(const std::string &channel)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_channel = channel;
}

std::string update_url()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_update_url;
}

std::string dock_handoff_code(unsigned long &http_status)
{
	http_status = 0;
	Saved saved = load_config();
	if (saved.token.empty())
		return "";
	HttpResponse resp = http_request(server_base(), L"POST", "/api/obs/dock/handoff", "", 15000, saved.token);
	http_status = resp.status;
	OBSDataAutoRelease data = obs_data_create_from_json(resp.body.c_str());
	std::string code = (resp.status == 200 && data) ? obs_data_get_string(data, "code") : "";
	if (!is_safe_token(code)) {
		obs_log(LOG_WARNING, "dock handoff failed (HTTP %lu)", resp.status);
		return "";
	}
	return code;
}

static bool installer_copy()
{
	char *dir = os_get_program_data_path_ptr("obs-studio/plugins");
	const char *dll = obs_get_module_binary_path(obs_current_module());
	bool ok = dir && dll && path_under(dll, dir);
	bfree(dir);
	return ok;
}

// latest.json з останнього релізу публічного репо: {"version","url"}. Кличе
// старт плагіна і таймер дока раз на добу — OBS часто працює днями.
void check_update_async()
{
	background_tasks().launch([] {
		HttpResponse resp = http_request("https://github.com", L"GET",
						 "/paslavskyit/ebot-obs-plugin/releases/latest/download/latest.json", "",
						 15000);
		OBSDataAutoRelease data = obs_data_create_from_json(resp.body.c_str());
		if (resp.status != 200 || !data)
			return;
		std::string url = obs_data_get_string(data, "url");
		if (is_newer_version(obs_data_get_string(data, "version"), PLUGIN_VERSION) &&
		    url.rfind("https://github.com/paslavskyit/ebot-obs-plugin/", 0) == 0) {
			std::lock_guard<std::mutex> lock(g_mutex);
			g_update_url = installer_copy() ? url : RELEASES_PAGE_URL;
		}
	});
}

} // namespace ebot
