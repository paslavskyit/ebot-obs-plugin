#pragma once
#include <string>
#include <vector>

namespace ebot {
struct Saved {
	std::string token;
	std::string channel;
};
Saved load_config();
void save_config(const Saved &saved);
void clear_config();

// Вигляд доку на цьому ПК. Лежить окремо від токена (dock.json), тож
// «Від'єднати OBS від каналу» його не стирає.
struct DockPrefs {
	std::vector<std::string> hidden; // вкладки, сховані в основному доці
	std::vector<std::string> docks;  // розділи, винесені окремими доками OBS
	bool focus = false;               // «Режим фокусу»: док без онлайну й відписок
};
DockPrefs load_dock_prefs();
void save_dock_prefs(const DockPrefs &prefs);
} // namespace ebot
