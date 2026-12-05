#include "core.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <vector>

namespace ebot {

bool is_allowed_request(const std::string &request)
{
	return OBS_CALL_ALLOWED_REQUESTS.count(request) > 0;
}

bool is_allowed_profile_param(const std::string &category, const std::string &name)
{
	return OBS_PROFILE_PARAMS_ALLOWED.count({category, name}) > 0;
}

bool is_heavy_request(const std::string &method, const std::string &obs_request)
{
	return method == "get_screenshot" || (method == "obs_call" && obs_request == "GetStats");
}

bool is_safe_verify_url(const std::string &url)
{
	// «http://localhost» без двокрапки пропускав би http://localhost@evil.com/…
	for (const char *prefix : {"https://", "http://localhost:", "http://127.0.0.1:"})
		if (url.rfind(prefix, 0) == 0)
			return url.find('@') == std::string::npos;
	return false;
}

// base·2^attempt, розкид до +100 % від бази, і все — не вище стелі.
static int backoff_ms(int attempt, double jitter, int first, int cap)
{
	attempt = std::clamp(attempt, 0, 20);
	double base = std::min(double(cap), double(first) * std::pow(2.0, attempt));
	double with_jitter = base * (1.0 + std::clamp(jitter, 0.0, 1.0));
	return int(std::min(double(cap), with_jitter));
}

int reconnect_delay_ms(int attempt, double jitter)
{
	return int(std::clamp(jitter, 0.0, 1.0) * backoff_ms(attempt, 0.0, RECONNECT_FIRST_MS, RECONNECT_MAX_MS));
}

int rejected_retry_delay_ms(int attempt, double jitter)
{
	return backoff_ms(attempt, jitter, REJECTED_RETRY_FIRST_MS, REJECTED_RETRY_MAX_MS);
}

int dock_retry_delay_ms(int attempt)
{
	return backoff_ms(attempt, 0.0, DOCK_RETRY_FIRST_MS, DOCK_RETRY_MAX_MS);
}

bool dock_auto_retry(unsigned long http_status)
{
	return http_status != 429;
}

std::string url_host(const std::string &url)
{
	std::string lower;
	for (unsigned char ch : url)
		lower += (char)std::tolower(ch);
	size_t start = std::string::npos;
	for (const char *scheme : {"https://", "http://"})
		if (lower.rfind(scheme, 0) == 0)
			start = std::char_traits<char>::length(scheme);
	if (start == std::string::npos)
		return "";
	size_t end = lower.find_first_of("/?#", start);
	std::string authority = lower.substr(start, end == std::string::npos ? std::string::npos : end - start);
	if (authority.find('@') != std::string::npos)
		return "";
	return authority.substr(0, authority.find(':'));
}

std::string obs_error_text(const std::string &request, unsigned int code, const std::string &comment)
{
	std::string text = "Request " + request + " returned code " + std::to_string(code);
	return comment.empty() ? text : text + ". With message: " + comment;
}

std::pair<int, int> clamp_screenshot_size(long long width, long long height)
{
	long long w = width, h = height;
	if (w <= 0 || h <= 0) {
		w = SCREENSHOT_DEFAULT_WIDTH;
		h = SCREENSHOT_DEFAULT_HEIGHT;
	}
	long long longest = std::max(w, h);
	if (longest > SCREENSHOT_MAX_EDGE) {
		double scale = double(SCREENSHOT_MAX_EDGE) / double(longest);
		w = (long long)(double(w) * scale);
		h = (long long)(double(h) * scale);
	}
	w = std::clamp<long long>(w, SCREENSHOT_MIN_EDGE, SCREENSHOT_MAX_EDGE);
	h = std::clamp<long long>(h, SCREENSHOT_MIN_EDGE, SCREENSHOT_MAX_EDGE);
	return {int(w), int(h)};
}

std::string backup_filename(const std::string &trigger, const std::tm &when)
{
	std::string safe;
	for (char ch : trigger)
		if (std::isalnum((unsigned char)ch) || ch == '_')
			safe += ch;
	if (safe.empty())
		safe = "manual";
	char stamp[32];
	std::strftime(stamp, sizeof stamp, "%Y%m%d_%H%M", &when);
	return std::string("ebot_backup_") + stamp + "_" + safe + ".zip";
}

static bool parse_version(const std::string &text, std::vector<int> &out)
{
	std::stringstream ss(text);
	std::string part;
	while (std::getline(ss, part, '.')) {
		if (part.empty() || part.size() > 6 ||
		    !std::all_of(part.begin(), part.end(), [](char ch) { return std::isdigit((unsigned char)ch); }))
			return false;
		out.push_back(std::stoi(part));
	}
	return !out.empty();
}

bool is_newer_version(const std::string &latest, const std::string &current)
{
	std::vector<int> a, b;
	if (!parse_version(latest, a) || !parse_version(current, b))
		return false;
	return a > b;
}

bool path_under(const std::string &path, const std::string &dir)
{
	auto norm = [](std::string s) {
		for (char &ch : s)
			ch = ch == '\\' ? '/' : (char)std::tolower((unsigned char)ch);
		return s;
	};
	std::string p = norm(path), d = norm(dir);
	if (d.empty())
		return false;
	if (d.back() != '/')
		d += '/';
	return p.rfind(d, 0) == 0;
}

bool is_safe_token(const std::string &token)
{
	return !token.empty() && std::all_of(token.begin(), token.end(), [](char ch) {
		return std::isalnum((unsigned char)ch) || ch == '-' || ch == '_';
	});
}

std::string stream_targets_json(const std::vector<std::pair<bool, std::string>> &entries)
{
	std::vector<std::pair<bool, std::string>> merged;
	for (const auto &[active, hash] : entries) {
		if (hash.empty())
			continue;
		auto same = std::find_if(merged.begin(), merged.end(), [&](const auto &m) { return m.second == hash; });
		if (same == merged.end())
			merged.emplace_back(active, hash);
		else
			same->first = same->first || active;
	}
	std::stable_partition(merged.begin(), merged.end(), [](const auto &m) { return m.first; });
	std::string out = "{\"targets\":[";
	for (size_t i = 0; i < merged.size(); ++i) {
		if (i)
			out += ',';
		out += std::string("{\"active\":") + (merged[i].first ? "true" : "false") +
		       ",\"key_sha256\":" + json_quote(merged[i].second) + "}";
	}
	return out + "]}";
}

std::string json_quote(const std::string &text)
{
	std::string out = "\"";
	for (unsigned char ch : text) {
		if (ch == '"' || ch == '\\') {
			out += '\\';
			out += (char)ch;
		} else if (ch == '\n') {
			out += "\\n";
		} else if (ch < 0x20) {
			char buf[8];
			std::snprintf(buf, sizeof buf, "\\u%04x", ch);
			out += buf;
		} else {
			out += (char)ch;
		}
	}
	return out + "\"";
}

double peak_to_db(const float *peaks, int channels)
{
	double best = MIC_PEAK_FLOOR_DB;
	for (int i = 0; i < channels; ++i)
		if (std::isfinite(peaks[i]) && peaks[i] > best)
			best = peaks[i];
	return best;
}

int clamp_mask_px(double value)
{
	if (!(value > 0)) // і NaN
		return 0;
	if (value >= WEBCAM_MASK_MAX_PX)
		return WEBCAM_MASK_MAX_PX;
	return int(std::lround(value));
}

double mic_level_from_db(double peak_db)
{
	if (!(peak_db > MIC_LEVEL_FLOOR_DB)) // і NaN, і -inf (тиша, вимкнений мікрофон)
		return 0.0;
	double level = std::min(1.0, (peak_db - MIC_LEVEL_FLOOR_DB) / -MIC_LEVEL_FLOOR_DB);
	return std::round(level * 100.0) / 100.0;
}

std::string mic_level_frame(double level)
{
	long hundredths = std::lround(std::clamp(level, 0.0, 1.0) * 100.0);
	std::string cents = std::to_string(hundredths % 100);
	return "{\"type\":\"mic_level\",\"level\":" + std::to_string(hundredths / 100) + "." +
	       (cents.size() < 2 ? "0" : "") + cents + "}";
}

double MicLevelThrottle::feed(double now, double peak_db)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (window_start_ < 0)
		window_start_ = now;
	max_db_ = std::max(max_db_, peak_db);
	// 1e-6: 10.1 - 10.0 у double — трохи менше за 0.1
	if (now - window_start_ < MIC_LEVEL_PUSH_INTERVAL_SEC - 1e-6)
		return -1.0;
	double level = mic_level_from_db(max_db_);
	window_start_ = now;
	max_db_ = MIC_PEAK_FLOOR_DB;
	if (level == last_sent_)
		return -1.0;
	last_sent_ = level;
	return level;
}

void MicLevelThrottle::reset()
{
	std::lock_guard<std::mutex> lock(mutex_);
	window_start_ = -1.0;
	max_db_ = MIC_PEAK_FLOOR_DB;
	last_sent_ = -1.0;
}

void Debouncer::touch(const Key &key, double now)
{
	std::lock_guard<std::mutex> lock(mutex_);
	deadlines_[key] = now + ITEM_TRANSFORM_DEBOUNCE_SEC;
}

std::vector<Debouncer::Key> Debouncer::due(double now)
{
	std::lock_guard<std::mutex> lock(mutex_);
	std::vector<Key> ready;
	for (auto it = deadlines_.begin(); it != deadlines_.end();) {
		if (it->second <= now) {
			ready.push_back(it->first);
			it = deadlines_.erase(it);
		} else {
			++it;
		}
	}
	return ready;
}

void Debouncer::clear()
{
	std::lock_guard<std::mutex> lock(mutex_);
	deadlines_.clear();
}

CloseKind classify_close(unsigned short code)
{
	if (code == RELAY_CLOSE_REJECTED)
		return CloseKind::Rejected;
	return code == RELAY_CLOSE_REPLACED ? CloseKind::Replaced : CloseKind::Retry;
}

CloseKind classify_handshake(unsigned long http_status)
{
	return (http_status == 401 || http_status == 403) ? CloseKind::Rejected : CloseKind::Retry;
}

std::string hex_color(int r, int g, int b)
{
	char out[8];
	std::snprintf(out, sizeof(out), "#%02x%02x%02x", std::clamp(r, 0, 255), std::clamp(g, 0, 255),
		      std::clamp(b, 0, 255));
	return out;
}

static std::string url_encode(const std::string &text)
{
	static const char *hex = "0123456789ABCDEF";
	std::string out;
	for (unsigned char c : text) {
		if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			out += static_cast<char>(c);
		} else {
			out += '%';
			out += hex[c >> 4];
			out += hex[c & 15];
		}
	}
	return out;
}

static bool is_hex_color(const std::string &value)
{
	return value.size() == 7 && value[0] == '#' &&
	       std::all_of(value.begin() + 1, value.end(), [](unsigned char c) { return std::isxdigit(c); });
}

bool is_dock_tab(const std::string &id)
{
	return std::find(DOCK_TABS.begin(), DOCK_TABS.end(), id) != DOCK_TABS.end();
}

std::vector<std::string> parse_dock_tabs(const std::string &csv)
{
	std::set<std::string> listed;
	std::stringstream stream(csv);
	for (std::string id; std::getline(stream, id, ',');)
		listed.insert(id);
	std::vector<std::string> tabs;
	for (const std::string &id : DOCK_TABS)
		if (listed.count(id))
			tabs.push_back(id);
	return tabs;
}

std::string join_dock_tabs(const std::vector<std::string> &tabs)
{
	std::string csv;
	for (const std::string &id : tabs)
		csv += (csv.empty() ? "" : ",") + id;
	return csv;
}

std::string dock_id(const std::string &tab)
{
	return "ebot-dock-" + tab;
}

std::string dock_view_text(const DockView &view)
{
	if (!view.exists)
		return "missing";
	std::string text = view.hidden ? "hidden" : (view.on_screen ? "shown" : "behind another tab");
	text += view.floating ? ", floating" : ", docked";
	if (view.width > 0 && view.height > 0)
		text += " " + std::to_string(view.width) + "x" + std::to_string(view.height);
	if (view.no_browser)
		return text + ", no obs-browser";
	if (view.failed)
		return text + ", handoff failed (retry " + std::to_string(view.retry_attempt) + ")";
	return text + (view.loaded ? ", loaded" : ", idle");
}

std::string dock_enter_path(const std::string &code, const DockTheme &theme, const std::string &only,
			    const std::vector<std::string> &hidden)
{
	std::string path = "/api/obs/dock/enter?code=" + url_encode(code);
	const std::pair<const char *, const std::string *> colors[] = {
		{"bg", &theme.bg},         {"panel", &theme.panel},   {"fg", &theme.fg},
		{"muted", &theme.muted},   {"border", &theme.border}, {"accent", &theme.accent},
	};
	for (const auto &[key, value] : colors)
		if (is_hex_color(*value))
			path += std::string("&") + key + "=" + url_encode(*value);
	if (theme.font_px >= DOCK_FONT_PX_MIN && theme.font_px <= DOCK_FONT_PX_MAX)
		path += "&fs=" + std::to_string(theme.font_px);
	if (is_dock_tab(only))
		return path + "&only=" + only;
	std::string hide = join_dock_tabs(parse_dock_tabs(join_dock_tabs(hidden)));
	if (!hide.empty())
		path += "&hide=" + url_encode(hide);
	return path;
}

void MicPeaks::add(const std::string &input, double now, double peak_db)
{
	std::lock_guard<std::mutex> lock(mutex_);
	auto &buf = buffers_[input];
	buf.emplace_back(now, peak_db);
	while (!buf.empty() && buf.front().first < now - MIC_PEAK_WINDOW_SEC)
		buf.pop_front();
}

MicLevel MicPeaks::read(const std::string &input, double now) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	MicLevel level;
	auto it = buffers_.find(input);
	if (it == buffers_.end())
		return level;
	for (const auto &[ts, peak] : it->second) {
		if (ts < now - MIC_PEAK_WINDOW_SEC)
			continue;
		level.peak_db = level.samples ? std::max(level.peak_db, peak) : peak;
		++level.samples;
	}
	return level;
}

} // namespace ebot
