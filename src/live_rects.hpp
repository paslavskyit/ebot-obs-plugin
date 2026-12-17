// Рамка оверлея наживо (0.7.3): прямокутники видимих джерел програмної сцени йдуть просто на
// сторінку нашого оверлея — локальною подією obs-browser, без сервера й мережі. Тому рамка
// облягає джерело, поки його тягнуть; зберігає місце сервер (item_transform, scene_watch).
#pragma once
#include <obs.h>

namespace ebot {
void live_rects_refresh();                                // UI-потік: наші сторінки оверлеїв і вебка
void live_rects_tick(obs_source_t *program, double now); // потік відео, кожен кадр
void live_rects_stop();
} // namespace ebot
