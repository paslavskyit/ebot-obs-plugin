#pragma once
#include <string>
#include "lifetime.hpp"

class QObject;

namespace ebot {
struct PairStatus {
	std::string user_code; // "ABCD-2345", поки чекаємо підтвердження
	std::string error;     // текст для дока
	bool active = false;
	std::string verify_url; // сторінка підтвердження — якщо браузер не відкрився сам
};
BackgroundTasks &background_tasks();
QObject *dock_callbacks();
void start_background_tasks();
void stop_background_tasks();
void pair_begin();
void pair_cancel();
PairStatus pair_status();
std::string channel_name();
void set_channel_name(const std::string &channel);
std::string update_url();
void check_update_async();
// Одноразовий код входу в док (POST /api/obs/dock/handoff relay-токеном): у
// посилання браузера доку йде код на хвилину, а не сам токен. "" — без токена
// чи збій (http_status — відповідь сервера, 0 — мережа). Блокує — кликати з
// робочого потоку.
std::string dock_handoff_code(unsigned long &http_status);
} // namespace ebot
