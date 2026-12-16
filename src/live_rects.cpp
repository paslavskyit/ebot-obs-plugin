#include "live_rects.hpp"
#include "core.hpp"
#include "http.hpp"
#include <graphics/matrix4.h>
#include <graphics/vec2.h>
#include <obs.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace ebot {

static std::mutex g_mutex; // g_pages, g_cam
static std::vector<OBSWeakSource> g_pages;
static std::string g_cam;

// Що вже надіслано сторінці. Лише потік відео; вказівник — ключ, його не розіменовуємо.
struct Sent {
	std::string json;
	double at = 0;
};
static std::map<const void *, Sent> g_sent;
static double g_next_walk = 0;

struct Scan {
	std::string own_host;
	std::vector<OBSWeakSource> pages;
	std::vector<std::string> cams;
};

static bool scan_source(void *param, obs_source_t *source)
{
	auto *scan = static_cast<Scan *>(param);
	const char *kind = obs_source_get_unversioned_id(source);
	if (!kind)
		return true;
	if (LIVE_WEBCAM_KINDS.count(kind)) {
		scan->cams.emplace_back(obs_source_get_name(source));
	} else if (std::strcmp(kind, "browser_source") == 0) {
		OBSDataAutoRelease settings = obs_source_get_settings(source);
		if (is_overlay_url(obs_data_get_string(settings, "url"), scan->own_host))
			scan->pages.push_back(OBSGetWeakRef(source));
	}
	return true;
}

// Адресу джерела читаємо лише тут, в UI-потоці, де її й міняють: obs_data без м'ютекса, і
// читання з потоку відео посеред правки адреси впало б.
void live_rects_refresh()
{
	Scan scan;
	scan.own_host = url_host(server_base());
	obs_enum_sources(scan_source, &scan);
	std::lock_guard<std::mutex> lock(g_mutex);
	g_pages.swap(scan.pages);
	g_cam = scan.cams.size() == 1 ? source_key(scan.cams[0]) : "";
}

struct Entry {
	ItemMap map;
	OBSSource source;
};

static int align_of(uint32_t align, uint32_t start, uint32_t end)
{
	return align & start ? -1 : align & end ? 1 : 0;
}

// false — повернутий елемент: осьовий прямокутник його не опише (сервер теж відмовляє).
static bool read_map(obs_sceneitem_t *item, obs_source_t *source, ItemMap &out)
{
	double rot = std::fmod(std::fabs(obs_sceneitem_get_rot(item)), 360.0);
	if (std::min(rot, 360.0 - rot) > LIVE_ROTATION_EPSILON)
		return false;
	matrix4 draw;
	obs_sceneitem_get_draw_transform(item, &draw);
	obs_sceneitem_crop crop{};
	obs_sceneitem_get_crop(item, &crop);
	ItemGeometry g;
	g.tx = draw.t.x;
	g.ty = draw.t.y;
	g.sx = draw.x.x;
	g.sy = draw.y.y;
	g.width = static_cast<int>(obs_source_get_width(source));
	g.height = static_cast<int>(obs_source_get_height(source));
	g.left = crop.left;
	g.top = crop.top;
	g.right = crop.right;
	g.bottom = crop.bottom;
	obs_bounds_type type = obs_sceneitem_get_bounds_type(item);
	g.crop_to_bounds = obs_sceneitem_get_bounds_crop(item) &&
			   (type == OBS_BOUNDS_SCALE_OUTER || type == OBS_BOUNDS_SCALE_TO_WIDTH ||
			    type == OBS_BOUNDS_SCALE_TO_HEIGHT);
	if (g.crop_to_bounds) {
		vec2 box;
		obs_sceneitem_get_bounds(item, &box);
		g.box_w = box.x;
		g.box_h = box.y;
		uint32_t align = obs_sceneitem_get_bounds_alignment(item);
		g.align_x = align_of(align, OBS_ALIGN_LEFT, OBS_ALIGN_RIGHT);
		g.align_y = align_of(align, OBS_ALIGN_TOP, OBS_ALIGN_BOTTOM);
	}
	out = item_map(g);
	return true;
}

// Під м'ютексом сцени: лише зняти стан. У групи й вкладені сцени заходимо після, без нього.
static bool collect_item(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	obs_source_t *source = obs_sceneitem_get_source(item);
	if (!source || !obs_sceneitem_visible(item) || !(obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO))
		return true;
	Entry entry;
	if (read_map(item, source, entry.map)) {
		entry.source = source;
		static_cast<std::vector<Entry> *>(param)->push_back(std::move(entry));
	}
	return true;
}

struct Walk {
	const std::vector<OBSWeakSource> &pages;
	std::map<obs_source_t *, Entry> overlays; // той самий оверлей двічі — місце верхнього
	std::map<std::string, RectD> rects;
};

static bool is_page(const std::vector<OBSWeakSource> &pages, obs_source_t *source)
{
	return std::any_of(pages.begin(), pages.end(), [source](const OBSWeakSource &weak) {
		return obs_weak_source_references_source(weak, source);
	});
}

// Елементи йдуть від нижнього шару до верхнього, тож верхній перезаписує нижній.
static void walk_scene(obs_scene_t *scene, const ItemMap *outer, int depth, Walk &walk)
{
	std::vector<Entry> entries;
	obs_scene_enum_items(scene, collect_item, &entries);
	for (Entry &entry : entries) {
		if (outer)
			entry.map = entry.map.then(*outer);
		if (obs_scene_t *inner = obs_group_or_scene_from_source(entry.source)) {
			if (depth < LIVE_MAX_DEPTH)
				walk_scene(inner, &entry.map, depth + 1, walk);
		} else if (is_page(walk.pages, entry.source)) {
			walk.overlays[entry.source] = entry;
		} else if (const char *name = obs_source_get_name(entry.source); name && !entry.map.visible.empty()) {
			walk.rects[name] = entry.map.visible;
		}
	}
}

static void dispatch(obs_source_t *page, const std::string &json)
{
	calldata_t cd;
	calldata_init(&cd);
	calldata_set_string(&cd, "eventName", LIVE_EVENT);
	calldata_set_string(&cd, "jsonString", json.c_str());
	proc_handler_call(obs_source_get_proc_handler(page), "javascript_event", &cd);
	calldata_free(&cd);
}

void live_rects_tick(obs_source_t *program, double now)
{
	if (now < g_next_walk)
		return;
	std::vector<OBSWeakSource> pages;
	std::string cam;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		pages = g_pages;
		cam = g_cam;
	}
	Walk walk{pages, {}, {}};
	obs_scene_t *scene = pages.empty() ? nullptr : obs_scene_from_source(program);
	if (scene)
		walk_scene(scene, nullptr, 0, walk);

	std::map<const void *, Sent> sent;
	for (const auto &[page, entry] : walk.overlays) {
		std::string json = live_rects_json(entry.map, obs_source_get_width(page),
						   obs_source_get_height(page), cam, walk.rects);
		const Sent &was = g_sent[page];
		if (json == was.json && now - was.at < LIVE_REPEAT_SEC) {
			sent[page] = was;
			continue;
		}
		dispatch(page, json);
		sent[page] = {std::move(json), now};
	}
	g_sent.swap(sent);
	g_next_walk = g_sent.empty() ? now + LIVE_REPEAT_SEC : 0;
}

void live_rects_stop()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_pages.clear();
}

} // namespace ebot
