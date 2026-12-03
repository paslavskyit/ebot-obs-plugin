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

// Вигляд пульта на цьому ПК. Лежить окремо від токена (dock.json), тож
// «Від'єднати OBS від каналу» його не стирає.
struct DockPrefs {
	std::vector<std::string> hidden; // вкладки, сховані в основному пульті
	std::vector<std::string> docks;  // розділи, винесені окремими доками OBS
};
DockPrefs load_dock_prefs();
void save_dock_prefs(const DockPrefs &prefs);
} // namespace ebot
