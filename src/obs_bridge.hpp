#pragma once
#include <obs.h>
#include <string>

namespace ebot {
inline constexpr const char *PLUGIN_CLIENT = "plugin";
// Метод релею → JSON-рядок результату; помилка — std::runtime_error.
std::string dispatch(const std::string &method, obs_data_t *params);
// Поточна програмна сцена (у studio mode — програма, не прев'ю); "" — сцени нема.
std::string current_scene_name();
// Один раз у post_load: знаходить proc-хендлер obs-websocket.
void bridge_init();
// Від'єднує всі лічильники мікрофона (вихід OBS, зміна колекції сцен, кінець
// етеру — наступний стрім поставить їх знову з першого get_mic_level).
// keep_push_meter — кінець етеру: лічильник входу, чий рівень іде пушем
// (set_mic_level_push), лишається — ефект оверлея працює й поза етером.
void bridge_shutdown(bool keep_push_meter = false);
// Нова колекція сцен: знову ставить лічильник входу пуш-рівня (та сама назва).
void bridge_resume_push();
// Пуш рівня мікрофона вимкнено — на кожне (пере)підключення до сервера.
void mic_push_stop();
// Пуш стану виходів: {"type":"outputs","stream":…,"record":…}. Сервер за ним не
// опитує OBS поза етером і будить сторожа одразу на старті стріму.
std::string outputs_frame();
} // namespace ebot
