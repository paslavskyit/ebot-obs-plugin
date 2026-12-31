// Док «єБот»: зверху — шапка (логотип-кнопка в кабінет, канал і стан, «Оновити док»,
// «⋯») і прив'язка, нижче — док: сторінка /dock сайту у вбудованому браузері OBS
// (obs-browser). Розділ доку можна винести окремим доком OBS («⋯ → Окремий док») —
// там лише сторінка одного розділу. Стан читається таймером раз на 0,5 с і одразу
// після кожного кліку.
#include "dock.hpp"
#include "browser-panel.hpp"
#include "config.hpp"
#include "core.hpp"
#include "http.hpp"
#include "live_rects.hpp"
#include "pairing.hpp"
#include "relay_client.hpp"
#include <obs-frontend-api.h>
#include <obs-module.h>
#include <plugin-support.h>
#include <util/config-file.h>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QDockWidget>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineF>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QSysInfo>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPointer>
#include <QPushButton>
#include <QStyle>
#include <QStyleOptionButton>
#include <QStylePainter>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace ebot {

// Док — основний (усі вкладки сторінки) чи окремий (один розділ). У кожного
// свій браузер і свій одноразовий код; сховище cookies спільне, тож сесія доку одна.
struct Panel {
	std::string only;             // "" — основний док; інакше розділ із DOCK_TABS
	QPointer<QWidget> root;       // вміст дока (його знищить OBS разом з доком)
	QPointer<QVBoxLayout> layout; // сюди стає браузер
	QPointer<QLabel> note;        // підказка: «Відкриваємо док…», збій, «не підключено»
	QPointer<QCefWidget> browser;
	Lifetime request;           // лише UI-потік
	bool loaded = false;   // док відкрито для поточного токена
	bool failed = false;   // код не отримали — спробуємо, щойно релей підключиться
	int retry_attempt = 0; // невдалі автоповтори коду поспіль
	qint64 retry_at = 0;   // не раніше (мс, QDateTime); 0 — без автоповтору (429)
	std::string logged;    // останній стан доку в лозі: пишемо лише зміну
};

// QCef живе весь час роботи OBS; віджети браузера — діти доків.
static QCef *g_cef = nullptr;
static QCefCookieManager *g_cookies = nullptr;
static Panel g_main;
static std::map<std::string, Panel> g_extra; // окремі доки за назвою розділу
static DockPrefs g_prefs;                    // сховані вкладки й окремі доки цього ПК
static bool g_frontend_ready = false;        // FINISHED_LOADING: можна піднімати CEF
static bool g_no_browser = false;            // OBS без obs-browser — доку нема де жити

static QString t(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

static QString state_text(LinkState state)
{
	QString channel = QString::fromStdString(channel_name());
	switch (state) {
	case LinkState::Connected:
		return channel.isEmpty() ? t("State.Connected") : "@" + channel + " · " + t("State.Connected");
	case LinkState::Connecting:
		return t("State.Connecting");
	case LinkState::Offline:
		return t("State.Offline");
	case LinkState::Rejected:
		return t("State.Rejected");
	case LinkState::Replaced:
		return t("State.Replaced");
	default:
		return t("State.NoToken");
	}
}

// Стан, що потребує уваги, — ще й кольором теми OBS (класи text-warning і
// text-danger тем 30+), а не лише словами: «підключено» й «немає зв'язку»
// виглядали однаково. Тема без цих класів просто лишає колір тексту.
static const char *state_class(LinkState state, bool pair_error)
{
	if (pair_error || state == LinkState::Rejected)
		return "text-danger";
	if (state == LinkState::Offline || state == LinkState::Replaced)
		return "text-warning";
	return "";
}

// Зелений «● підключено» в шапці: світліший на темній темі OBS, темніший на світлій.
static QString live_color()
{
	return QApplication::palette().color(QPalette::Window).lightness() < 128 ? QStringLiteral("#6fd08c")
										  : QStringLiteral("#1a7f37");
}

// Розмір шрифту OBS (Налаштування → Вигляд) задає тема стилем, тож
// QApplication::font() його не знає — питаємо полірований віджет дока.
static int obs_font_px()
{
	if (!g_main.note)
		return 0;
	g_main.note->ensurePolished();
	QFont f = g_main.note->font();
	return f.pixelSize() > 0 ? f.pixelSize() : qRound(f.pointSizeF() * 96.0 / 72.0);
}

// Кольори й шрифт поточної теми OBS: док малюється ними й не вирізняється серед доків.
static DockTheme current_theme()
{
	QPalette p = QApplication::palette();
	auto hex = [&p](QPalette::ColorRole role) {
		QColor c = p.color(role);
		return hex_color(c.red(), c.green(), c.blue());
	};
	DockTheme theme{hex(QPalette::Window),          hex(QPalette::Button), hex(QPalette::WindowText),
			hex(QPalette::PlaceholderText), hex(QPalette::Mid),    hex(QPalette::Highlight)};
	theme.font_px = obs_font_px();
	return theme;
}

// Підказка доку; rich — текст з посиланням (уже екранований). Той самий текст не
// переписуємо: окремий док показує свою підказку щотіку таймера, а setText скидав би
// наведення на посилання.
static void show_note(Panel &panel, const QString &text, bool rich = false)
{
	if (!panel.note)
		return;
	QString html = rich ? text : text.toHtmlEscaped();
	if (panel.note->text() != html)
		panel.note->setText(html);
	panel.note->setVisible(!text.isEmpty());
}

// CEF — лише після FINISHED_LOADING: його піднімає obs-browser, і чекати на нього
// в post_load означало б затримати старт OBS.
static bool ensure_cef()
{
	if (g_cef)
		return true;
	if (!g_frontend_ready || !g_main.root || g_no_browser)
		return false;
	g_cef = obs_browser_init_panel();
	// closeBrowser (його кличе вихід) з'явився у версії 2 — як у BrowserDock самого OBS.
	if (!g_cef || obs_browser_qcef_version() < 2) {
		g_cef = nullptr;
		g_no_browser = true;
		show_note(g_main, t("Dock.NoBrowser"));
		obs_log(LOG_WARNING, "obs-browser is unavailable: the dock stays without the control panel");
		return false;
	}
	g_cef->init_browser();
	g_cef->wait_for_browser_init();
	// Своє сховище cookies: сесія доку не змішується з іншими браузерними
	// доками й не чіпає вхід у кабінет у звичайному браузері.
	g_cookies = g_cef->create_cookie_manager("ebot_dock", true);
	return true;
}

// Перша адреса йде в create_widget, а не в setURL: QCefWidget::setURL лише
// запам'ятовує її, поки CreateBrowserSync не повернувся, і браузер лишається на
// тій адресі, з якою створювався. На старті OBS CEF зайнятий джерелами, код
// приходив раніше, і док стояв сірим на about:blank до ручного «Оновити»
// (04.11.2026: handoff без enter у логах сервера).
static void open_url(Panel &panel, const std::string &url)
{
	if (panel.browser) {
		panel.browser->setURL(url);
		return;
	}
	panel.browser = g_cef->create_widget(panel.root, url, g_cookies);
	panel.layout->addWidget(panel.browser, 1);
}

static Panel *panel_for(const std::string &only)
{
	if (only.empty())
		return &g_main;
	auto it = g_extra.find(only);
	return it == g_extra.end() ? nullptr : &it->second;
}

// Кожне відкриття — новий одноразовий код: сервер не пускає код двічі.
// manual — кнопка «Оновити док», нова тема чи інший набір вкладок: паузи автоповтору з нуля.
static void load_panel(Panel &panel, bool manual = true)
{
	if (!panel.root || !panel.layout || !ensure_cef())
		return;
	auto gen = panel.request.begin();
	std::string only = panel.only;
	std::vector<std::string> hidden = g_prefs.hidden;
	bool focus = g_prefs.focus;
	DockTheme theme = current_theme(); // палітра — лише з UI-потоку
	panel.loaded = true;
	panel.failed = false;
	if (manual)
		panel.retry_attempt = 0;
	show_note(panel, t("Dock.Opening"));
	background_tasks().launch([gen, only, hidden, focus, theme] {
		unsigned long status = 0;
		std::string code = dock_handoff_code(status);
		QMetaObject::invokeMethod(
			dock_callbacks(),
			[gen, only, hidden, focus, theme, code, status] {
				// Окремий док за цей час могли прибрати — шукаємо док заново.
				Panel *target = panel_for(only);
				if (!target || !target->request.accepts(gen) || !g_cef || !target->root || !target->layout)
					return;
				if (code.empty()) {
					// Повтор — з паузою 5 → 60 с, а після 429 лише вручну:
					// інакше док стукав двічі на секунду, і ліміт сервера на
					// адресу закривав док усім за тим самим NAT.
					target->failed = true;
					target->retry_at = dock_auto_retry(status)
								   ? QDateTime::currentMSecsSinceEpoch() +
									     dock_retry_delay_ms(target->retry_attempt++)
								   : 0;
					// Дія тут же, а не «натисніть ↻»: іконка без підпису, і назви
					// «Оновити док» на екрані не видно (аудит 25.10.2026).
					show_note(*target,
						  t("Dock.Failed").toHtmlEscaped() +
							  QString(" <a href=\"retry\">%1</a>").arg(t("Dock.Retry").toHtmlEscaped()),
						  true);
					return;
				}
				target->retry_attempt = 0;
				show_note(*target, "");
				open_url(*target, server_base() + dock_enter_path(code, theme, only, hidden, focus));
			},
			Qt::QueuedConnection);
	});
}

// «Від'єднати» — док закривається і його сесія стирається з цього сховища.
static void unload_panel(Panel &panel)
{
	panel.loaded = false;
	panel.failed = false;
	panel.request.end();
	if (panel.browser)
		panel.browser->setURL("about:blank");
	if (g_cookies)
		g_cookies->DeleteCookies("", "");
	show_note(panel, "");
}

// Браузер доку знищується: вихід з OBS, окремий док прибрали чи закрили хрестиком.
static void close_browser(Panel &panel)
{
	panel.request.end();
	panel.loaded = false;
	panel.failed = false;
	if (!panel.browser)
		return;
	panel.browser->closeBrowser();
	delete panel.browser.data();
}

// Док OBS, у якому лежить наш віджет (OBS загортає його у свій QDockWidget).
static QDockWidget *dock_of(QWidget *widget)
{
	for (; widget; widget = widget->parentWidget())
		if (auto *dock = qobject_cast<QDockWidget *>(widget))
			return dock;
	return nullptr;
}

static DockView view_of(const Panel &panel)
{
	DockView view;
	QDockWidget *dock = dock_of(panel.root);
	if (!dock)
		return view;
	view.exists = true;
	view.hidden = dock->isHidden();
	view.floating = dock->isFloating();
	view.on_screen = panel.root->isVisible();
	view.width = dock->width();
	view.height = dock->height();
	view.no_browser = g_no_browser;
	view.loaded = panel.loaded;
	view.failed = panel.failed;
	view.retry_attempt = panel.retry_attempt;
	return view;
}

static std::string panel_name(const Panel &panel)
{
	return panel.only.empty() ? std::string("ebot-dock") : dock_id(panel.only);
}

// Сховали чи від'єднали док — рядок у журнал OBS (лише зміна): з журналу видно, коли
// й чому док зник, а не лише «зник» зі слів стримера (05.12.2026).
static void log_dock_change(Panel &panel)
{
	DockView view = view_of(panel);
	std::string now = !view.exists ? "missing" : std::string(view.hidden ? "hidden" : "shown") +
							     (view.floating ? ", floating" : ", docked");
	if (now == panel.logged)
		return;
	obs_log(LOG_INFO, "dock %s: %s", panel_name(panel).c_str(), now.c_str());
	panel.logged = now;
}

// Таймер веде кожен док однаково: відкрити, коли канал прив'язано й док на екрані,
// повторити після збою, закрити після «Від'єднати».
static void drive_panel(Panel &panel, bool linked, LinkState state)
{
	if (!panel.root)
		return;
	log_dock_change(panel);
	bool extra = !panel.only.empty();
	QDockWidget *dock = extra ? dock_of(panel.root) : nullptr;
	// Окремий док закрили хрестиком OBS — браузера не тримаємо. Відкриють знову
	// (меню «Доки» OBS чи «⋯ → Окремий док») — зайде з новим кодом.
	if (dock && dock->isHidden() && panel.browser)
		close_browser(panel);
	bool retry_due = panel.failed && panel.retry_at && QDateTime::currentMSecsSinceEpoch() >= panel.retry_at;
	// Схований док (вкладка позаду іншої) браузера не створить, а код живе 60 с:
	// відкриваємо, коли док на екрані, інакше сторінка отримала б прострочений код.
	bool on_screen = panel.root->isVisible();
	if (linked && g_frontend_ready && !panel.loaded && on_screen)
		load_panel(panel);
	else if (linked && retry_due && state == LinkState::Connected && on_screen)
		load_panel(panel, false);
	else if (!linked && panel.loaded)
		unload_panel(panel);
	if (panel.browser)
		panel.browser->setVisible(linked);
	// В окремому доці шапки нема — чому він порожній, каже підказка.
	if (extra && g_no_browser)
		show_note(panel, t("Dock.NoBrowser"));
	else if (extra && !linked)
		show_note(panel, t("Dock.NotLinked"));
}

// «Оновити док» і нова тема OBS — для всіх відкритих доків: в окремих доків
// своєї кнопки нема.
static void reload_all()
{
	load_panel(g_main);
	for (auto &entry : g_extra)
		if (entry.second.loaded)
			load_panel(entry.second);
}

// Список вкладок з доданою чи прибраною — у порядку DOCK_TABS.
static std::vector<std::string> with_tab(std::vector<std::string> tabs, const std::string &tab, bool listed)
{
	tabs.erase(std::remove(tabs.begin(), tabs.end(), tab), tabs.end());
	if (listed)
		tabs.push_back(tab);
	return parse_dock_tabs(join_dock_tabs(tabs));
}

// Окремий док — лише сторінка одного розділу (і місце для підказки, поки її нема).
// Назва доку стала: за нею OBS повертає док на його місце після перезапуску, тому
// доки з налаштувань створюються ще в post_load — до того, як OBS розставить доки.
static bool add_extra_dock(const std::string &tab)
{
	if (g_extra.count(tab))
		return true;
	auto *root = new QWidget();
	auto *layout = new QVBoxLayout(root);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(0);
	auto *note = new QLabel();
	note->setWordWrap(true);
	note->setTextFormat(Qt::RichText);
	note->setAlignment(Qt::AlignLeft | Qt::AlignTop);
	note->setContentsMargins(8, 6, 8, 6);
	note->setVisible(false);
	QObject::connect(note, &QLabel::linkActivated, [tab](const QString &link) {
		Panel *target = panel_for(tab);
		if (target && link == "retry")
			load_panel(*target);
	});
	layout->addWidget(note);
	QString title = t("Dock.Title") + QStringLiteral(" · ") + t(("Tab." + tab).c_str());
	if (!obs_frontend_add_dock_by_id(dock_id(tab).c_str(), title.toUtf8().constData(), root)) {
		obs_log(LOG_WARNING, "could not add the dock %s", dock_id(tab).c_str());
		delete root;
		return false;
	}
	Panel &panel = g_extra[tab];
	panel.only = tab;
	panel.root = root;
	panel.layout = layout;
	panel.note = note;
	return true;
}

// OBS додає новий док плаваючим і схованим. Щойно створений ставимо вкладкою поруч з
// основним доком «єБот»; уже наявний (закритий хрестиком) просто показуємо на його місці.
static void show_extra_dock(const std::string &tab, bool fresh)
{
	Panel *panel = panel_for(tab);
	QDockWidget *dock = panel ? dock_of(panel->root) : nullptr;
	if (!dock)
		return;
	auto *window = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	QDockWidget *anchor = dock_of(g_main.root);
	if (fresh && window) {
		dock->setFloating(false);
		if (anchor && !anchor->isFloating() && !anchor->isHidden())
			window->tabifyDockWidget(anchor, dock);
	}
	dock->setVisible(true);
	dock->raise();
}

static void remove_extra_dock(const std::string &tab)
{
	auto it = g_extra.find(tab);
	if (it == g_extra.end())
		return;
	close_browser(it->second);
	g_extra.erase(it);
	obs_frontend_remove_dock(dock_id(tab).c_str()); // OBS знищує док разом з нашим віджетом
}

// Галочка в меню «Окремий док»: док розділу є і його не закрито хрестиком.
static bool extra_dock_open(const std::string &tab)
{
	Panel *panel = panel_for(tab);
	QDockWidget *dock = panel ? dock_of(panel->root) : nullptr;
	return dock && !dock->isHidden();
}

// Меню «⋯ → Окремий док»: поставили галочку — розділ відкривається ще одним доком OBS,
// зняли — док зникає з OBS разом з браузером. Розділ в основному доці лишається.
static void set_extra_dock(const std::string &tab, bool on)
{
	if (on) {
		bool fresh = g_extra.count(tab) == 0;
		if (!add_extra_dock(tab))
			return;
		show_extra_dock(tab, fresh);
	} else {
		remove_extra_dock(tab);
	}
	g_prefs.docks = with_tab(g_prefs.docks, tab, on);
	save_dock_prefs(g_prefs);
}

// Іконки lucide (ті самі, що в кабінеті): сітка 24×24, штрих 2 з круглими кінцями.
// Малюємо самі: архів плагіна несе лише data/locale, а гліфів ↗ чи ● потрібного вигляду
// у шрифті теми OBS може не бути (так було з ↻ і ✕, 11.10.2026).
static void draw_lucide(QPainter &painter, const QRectF &box, const QColor &color, const QPainterPath &path)
{
	painter.save();
	painter.translate(box.topLeft());
	painter.scale(box.width() / 24.0, box.height() / 24.0);
	painter.setPen(QPen(color, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
	painter.setBrush(Qt::NoBrush);
	painter.drawPath(path);
	painter.restore();
}

static QPainterPath bot_path() // lucide «bot» — знак кабінету (LogoMark)
{
	QPainterPath path;
	path.moveTo(12, 8);
	path.lineTo(12, 4);
	path.lineTo(8, 4);
	path.addRoundedRect(QRectF(4, 8, 16, 12), 2, 2);
	for (const QLineF &line :
	     {QLineF(2, 14, 4, 14), QLineF(20, 14, 22, 14), QLineF(15, 13, 15, 15), QLineF(9, 13, 9, 15)}) {
		path.moveTo(line.p1());
		path.lineTo(line.p2());
	}
	return path;
}

static QPainterPath external_link_path() // lucide «external-link» — «відкриється в браузері»
{
	QPainterPath path;
	path.moveTo(15, 3);
	path.lineTo(21, 3);
	path.lineTo(21, 9);
	path.moveTo(10, 14);
	path.lineTo(21, 3);
	path.moveTo(18, 13);
	path.lineTo(18, 19);
	path.quadTo(18, 21, 16, 21);
	path.lineTo(5, 21);
	path.quadTo(3, 21, 3, 19);
	path.lineTo(3, 8);
	path.quadTo(3, 6, 5, 6);
	path.lineTo(11, 6);
	return path;
}

// Логотип-кнопка шапки «[знак] єБот ↗»: клік відкриває кабінет. Рамку й тло малює тема
// OBS (звичайна кнопка), вміст — ми: знак кабінету (чорний скруглений квадрат з білим
// роботом), назва жирним і стрілка «назовні» кольором тексту кнопки.
class BrandButton : public QPushButton {
public:
	QSize sizeHint() const override
	{
		ensurePolished();
		const Art a = art();
		return QSize(a.width + 2 * PAD, qMax(a.mark + 6, QPushButton::sizeHint().height()));
	}
	QSize minimumSizeHint() const override { return sizeHint(); }

protected:
	void paintEvent(QPaintEvent *) override
	{
		QStylePainter painter(this);
		QStyleOptionButton option;
		initStyleOption(&option);
		painter.drawControl(QStyle::CE_PushButton, option);
		const Art a = art();
		const QString name = t("Dock.Title");
		const QColor ink = palette().color(QPalette::ButtonText);
		painter.setRenderHint(QPainter::Antialiasing);
		painter.translate((width() - a.width) / 2, (height() - a.mark) / 2);
		painter.setPen(QPen(QColor(255, 255, 255, 60), 1));
		painter.setBrush(Qt::black);
		painter.drawRoundedRect(QRectF(0.5, 0.5, a.mark - 1, a.mark - 1), a.mark * 0.23, a.mark * 0.23);
		const qreal bot = a.mark * 0.64;
		draw_lucide(painter, QRectF((a.mark - bot) / 2, (a.mark - bot) / 2, bot, bot), Qt::white, bot_path());
		painter.setPen(ink);
		painter.setFont(a.face);
		painter.drawText(QRect(a.mark + GAP, 0, a.text, a.mark), Qt::AlignLeft | Qt::AlignVCenter, name);
		draw_lucide(painter, QRectF(a.mark + GAP + a.text + GAP - 2, (a.mark - a.arrow) / 2.0, a.arrow, a.arrow),
			    ink, external_link_path());
	}

private:
	static constexpr int GAP = 6;
	static constexpr int PAD = 7;
	struct Art {
		QFont face;
		int mark = 0;  // сторона знака
		int arrow = 0; // сторона стрілки
		int text = 0;  // ширина назви
		int width = 0; // усе разом
	};
	// Розміри — від шрифту OBS: знак росте разом з текстом доку.
	Art art() const
	{
		Art a;
		a.face = font();
		a.face.setBold(true);
		QFontMetrics metrics(a.face);
		a.mark = qRound(metrics.height() * 1.35);
		a.arrow = qRound(metrics.height() * 0.75);
		a.text = metrics.horizontalAdvance(t("Dock.Title"));
		a.width = a.mark + GAP + a.text + GAP - 2 + a.arrow;
		return a;
	}
};

// «@нік» у шапці: жирним; у вузькому доці скорочується трьома крапками й не розпирає
// док (QLabel без переносу вужчим за свій текст не стає).
class NickLabel : public QLabel {
public:
	QSize sizeHint() const override
	{
		ensurePolished();
		return QSize(QFontMetrics(bold()).horizontalAdvance(text()) + 2, fontMetrics().height());
	}
	QSize minimumSizeHint() const override { return QSize(0, sizeHint().height()); }

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter painter(this);
		const QFont face = bold();
		painter.setFont(face);
		painter.drawText(rect(), Qt::AlignLeft | Qt::AlignVCenter,
				 QFontMetrics(face).elidedText(text(), Qt::ElideRight, width()));
	}

private:
	QFont bold() const
	{
		QFont face = font();
		face.setBold(true);
		return face;
	}
};

static const char *state_name(LinkState state)
{
	switch (state) {
	case LinkState::Connected:
		return "connected";
	case LinkState::Connecting:
		return "connecting";
	case LinkState::Offline:
		return "offline";
	case LinkState::Rejected:
		return "rejected (4001)";
	case LinkState::Replaced:
		return "replaced by another PC (4002)";
	default:
		return "not linked";
	}
}

static std::string or_dash(const std::string &value)
{
	return value.empty() ? std::string("-") : value;
}

// Для підтримки: версії, стан, налаштування доку й теми, стан кожного доку. Без токена й кодів.
static std::string diagnostics_text()
{
	RelayDiagnostics d = relay().diagnostics();
	config_t *user = obs_frontend_get_user_config();
	const char *obs_theme = user ? config_get_string(user, "Appearance", "Theme") : nullptr;
	bool docks_locked = user && config_get_bool(user, "BasicWindow", "DocksLocked");
	PairStatus pair = pair_status();
	DockTheme theme = current_theme();

	const char *locale = obs_get_locale();
	std::string text = std::string("eBot OBS plugin ") + PLUGIN_VERSION;
	text += "\nOBS " + std::string(obs_get_version_string()) + ", Qt " + qVersion() + ", obs-browser qcef " +
		std::to_string(obs_browser_qcef_version());
	text += "\nSystem: " + QSysInfo::prettyProductName().toStdString() + ", locale " + or_dash(locale ? locale : "");
	text += "\nServer: " + server_base() + "\nChannel: " + or_dash(channel_name());
	text += "\nState: " + std::string(state_name(d.state)) + "\nLast error: ";
	text += d.last_error.empty() ? "-" : d.last_error + " (" + std::to_string(d.error_age_sec) + " s ago)";
	text += "\nPairing: " + std::string(pair.active ? "waiting for confirmation" : "-");
	if (!pair.error.empty())
		text += ", error: " + pair.error;
	text += "\nUpdate: " + std::string(update_url().empty() ? "no newer version found" : "newer version available");
	text += "\nOBS theme: " + or_dash(obs_theme ? obs_theme : "") + ", docks locked: " + (docks_locked ? "yes" : "no");
	text += "\nDock colors: bg " + theme.bg + " panel " + theme.panel + " fg " + theme.fg + " muted " + theme.muted +
		" border " + theme.border + " accent " + theme.accent + ", font " + std::to_string(theme.font_px) + " px";
	text += "\nHidden tabs: " + or_dash(join_dock_tabs(g_prefs.hidden));
	text += "\nOwn docks: " + or_dash(join_dock_tabs(g_prefs.docks));
	text += "\nFocus mode: " + std::string(g_prefs.focus ? "on" : "off");
	text += "\nDock ebot-dock: " + dock_view_text(view_of(g_main));
	for (const auto &entry : g_extra)
		text += "\nDock " + dock_id(entry.first) + ": " + dock_view_text(view_of(entry.second));
	return text + "\n";
}

void create_dock()
{
	g_prefs = load_dock_prefs();
	// Док (сторінка) — врівень із краями доку, як браузерні доки самого OBS:
	// у доку свої поля, і поля дока навколо давали подвійну рамку. Поля має
	// лише смуга стану й кнопок над ним.
	auto *root = new QWidget();
	auto *layout = new QVBoxLayout(root);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(0);
	auto *strip = new QWidget();
	auto *strip_layout = new QVBoxLayout(strip);
	strip_layout->setContentsMargins(8, 6, 8, 6);
	strip_layout->setSpacing(6);
	auto *status = new QLabel();
	status->setWordWrap(true);
	// Код читають з екрана і звіряють із сайтом: моноширинний, з проміжками
	// між знаками, щоб 0/O і 1/I не плутались. Системний моноширинний Windows —
	// тонкий Courier New із засічками; Cascadia Mono / Consolas читаються краще.
	auto *code = new QLabel();
	QFont big = QFontDatabase::systemFont(QFontDatabase::FixedFont);
	big.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas"), big.family()});
	big.setPointSizeF(code->font().pointSizeF() > 0 ? code->font().pointSizeF() * 2 : 20);
	big.setBold(true);
	big.setLetterSpacing(QFont::AbsoluteSpacing, 3);
	code->setFont(big);
	code->setAlignment(Qt::AlignCenter);
	code->setTextInteractionFlags(Qt::TextSelectableByMouse);
	// Посилання — на випадок, коли браузер не відкрився сам (немає браузера за
	// замовчуванням, вкладка сховалась за OBS): без нього код нікуди було ввести.
	auto *hint = new QLabel();
	hint->setWordWrap(true);
	hint->setTextFormat(Qt::RichText);
	hint->setOpenExternalLinks(true);
	auto *connect_btn = new QPushButton(t("Button.Connect"));
	auto *cancel_btn = new QPushButton(t("Button.Cancel"));
	auto *update = new QLabel();
	update->setOpenExternalLinks(true);
	auto *note = new QLabel();
	note->setWordWrap(true);
	note->setTextFormat(Qt::RichText);
	note->setVisible(false);
	QObject::connect(note, &QLabel::linkActivated, [](const QString &link) {
		if (link == "retry")
			load_panel(g_main);
	});
	g_main.root = root;
	g_main.layout = layout;
	g_main.note = note;

	// Шапка прив'язаного каналу — один рядок (03.12.2026): ліворуч «@нік» зі станом під
	// ним, праворуч три кнопки — логотип «єБот ↗» у кабінет, «Оновити док» і «⋯».
	// Доку нижче потрібне місце, тож окремого рядка стану в спокійному стані нема.
	// Оновити й «⋯» — квадратні кнопки з іконками самої теми OBS (класи
	// icon-refresh / icon-dots-vert: тема малює їх сама, світла й темна). Гліфи
	// шрифту (↻ ✕) тема не мала — кнопки були порожні (11.10.2026). Тема без
	// цих класів — стандартна іконка Qt.
	auto *linked_row = new QWidget();
	auto *row = new QHBoxLayout(linked_row);
	row->setContentsMargins(0, 0, 0, 0);
	row->setSpacing(6);
	auto icon_button = [](const char *obs_class, QStyle::StandardPixmap fallback, const char *tip_key) {
		auto *b = new QPushButton();
		b->setProperty("class", obs_class);
		b->setToolTip(t(tip_key));
		b->setAccessibleName(t(tip_key));
		b->ensurePolished();
		if (b->icon().isNull())
			b->setIcon(b->style()->standardIcon(fallback));
		return b;
	};
	auto *brand_btn = new BrandButton();
	brand_btn->setToolTip(t("Button.Cabinet"));
	brand_btn->setAccessibleName(t("Button.Cabinet"));
	brand_btn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
	auto *nick = new NickLabel();
	auto *link_state = new QLabel();
	link_state->setTextFormat(Qt::RichText);
	link_state->setMinimumWidth(1); // у вузькому доці обрізається, а не розпирає його
	auto *who = new QVBoxLayout();
	who->setContentsMargins(0, 0, 0, 0);
	who->setSpacing(0);
	who->addStretch(1);
	who->addWidget(nick);
	who->addWidget(link_state);
	who->addStretch(1);
	auto *refresh_btn = icon_button("icon-refresh", QStyle::SP_BrowserReload, "Button.RefreshDock");
	// Рідкісне — під «⋯» (аудит 25.10.2026): діагностика потрібна раз на місяць, а
	// її ⓘ означало «інформація», не «копіювати»; ✕ «Від'єднати» поруч з ↻
	// читався як «закрити док».
	auto *more_btn = icon_button("icon-dots-vert", QStyle::SP_ToolBarHorizontalExtensionButton, "Button.More");
	auto *more_menu = new QMenu(more_btn);
	QAction *diag_action = more_menu->addAction(t("Button.CopyDiagnostics"));
	// «Вкладки доку»: знята галочка прибирає вкладку з навігації основного доку.
	// «Окремий док»: розділ відкривається ще одним доком OBS; галочка — док відкрито.
	QMenu *tabs_menu = more_menu->addMenu(t("Menu.Tabs"));
	QMenu *docks_menu = more_menu->addMenu(t("Menu.OwnDock"));
	for (const std::string &tab : DOCK_TABS) {
		QString label = t(("Tab." + tab).c_str());
		QAction *shown = tabs_menu->addAction(label);
		shown->setCheckable(true);
		shown->setChecked(std::find(g_prefs.hidden.begin(), g_prefs.hidden.end(), tab) == g_prefs.hidden.end());
		QObject::connect(shown, &QAction::triggered, [shown, tab](bool on) {
			std::vector<std::string> hidden = with_tab(g_prefs.hidden, tab, !on);
			// Останню вкладку не ховаємо: порожній док нічим було б закрити.
			if (hidden.size() >= DOCK_TABS.size()) {
				shown->setChecked(true);
				return;
			}
			g_prefs.hidden = hidden;
			save_dock_prefs(g_prefs);
			if (g_main.loaded)
				load_panel(g_main);
		});
		QAction *own = docks_menu->addAction(label);
		own->setCheckable(true);
		QObject::connect(own, &QAction::triggered, [tab](bool on) { set_extra_dock(tab, on); });
		// Док могли закрити хрестиком OBS — галочку звіряємо щоразу, як меню відкривають.
		QObject::connect(docks_menu, &QMenu::aboutToShow, own, [own, tab] { own->setChecked(extra_dock_open(tab)); });
	}
	// «Режим фокусу»: усі відкриті доки без онлайну й відписок.
	QAction *focus_action = more_menu->addAction(t("Menu.Focus"));
	focus_action->setCheckable(true);
	focus_action->setToolTip(t("Menu.FocusHint"));
	more_menu->setToolTipsVisible(true); // без цього QMenu підказок не показує
	focus_action->setChecked(g_prefs.focus);
	QObject::connect(focus_action, &QAction::triggered, [](bool on) {
		g_prefs.focus = on;
		save_dock_prefs(g_prefs);
		if (g_main.loaded)
			reload_all();
	});
	more_menu->addSeparator();
	// «…» — далі ще питання; так пише й OBS у своїх меню.
	QAction *disconnect_action = more_menu->addAction(t("Button.Disconnect") + QStringLiteral("…"));
	row->addLayout(who, 1);
	row->addWidget(brand_btn);
	row->addWidget(refresh_btn);
	row->addWidget(more_btn);
	// 4002: канал перейшов на інший ПК — повертаємо лише кнопкою.
	auto *here_btn = new QPushButton(t("Button.ConnectHere"));

	for (QWidget *w : {linked_row, static_cast<QWidget *>(status), static_cast<QWidget *>(code),
			   static_cast<QWidget *>(hint), static_cast<QWidget *>(connect_btn),
			   static_cast<QWidget *>(cancel_btn), static_cast<QWidget *>(here_btn),
			   static_cast<QWidget *>(update), static_cast<QWidget *>(note)})
		strip_layout->addWidget(w);
	layout->addWidget(strip);
	// Поки доку нема (не прив'язано, OBS без браузера) — кнопки притиснуті догори.
	auto *filler = new QWidget();
	layout->addWidget(filler, 1);

	// Одна функція оновлення: таймер підхоплює зміни з інших потоків, а клік
	// оновлює док одразу — інакше кнопка «Підключити канал» лишалась на
	// пів секунди, і подвійний клік відкривав дві прив'язки.
	auto refresh = [=] {
		PairStatus pair = pair_status();
		LinkState state = relay().state();
		bool linked = state != LinkState::NoToken;
		bool header = linked && !pair.active;
		// Спокійний стан живе в шапці, під ніком. Те, що потребує уваги (немає зв'язку,
		// канал від'єднано, помилка прив'язки), — повним текстом окремим рядком.
		bool calm = header && pair.error.empty() && state == LinkState::Connected;
		status->setText(pair.error.empty() ? state_text(state) : QString::fromStdString(pair.error));
		status->setVisible(!calm);
		QString cls = state_class(state, !pair.error.empty());
		if (status->property("class").toString() != cls) {
			status->setProperty("class", cls);
			status->style()->unpolish(status);
			status->style()->polish(status);
		}
		QString channel = QString::fromStdString(channel_name());
		nick->setText(channel.isEmpty() ? QString() : "@" + channel);
		nick->setToolTip(nick->text());
		QString brief = QString("<span style=\"color:%1\">● %2</span>")
					.arg(live_color(), t("State.Connected").toHtmlEscaped());
		if (link_state->text() != brief)
			link_state->setText(brief);
		link_state->setVisible(calm);
		// Три кнопки шапки — однієї висоти, «Оновити» і «⋯» квадратні; тема чи розмір
		// шрифту OBS могли змінитись.
		int side = brand_btn->sizeHint().height();
		if (refresh_btn->maximumHeight() != side) {
			brand_btn->setFixedHeight(side);
			refresh_btn->setFixedSize(side, side);
			more_btn->setFixedSize(side, side);
		}
		QString hint_text = t("Pair.Hint").toHtmlEscaped();
		if (!pair.verify_url.empty())
			hint_text += QString(" <a href=\"%1\">%2</a>")
					     .arg(QString::fromStdString(pair.verify_url).toHtmlEscaped(),
						  t("Pair.OpenAgain").toHtmlEscaped());
		// Той самий текст раз на 0,5 с не переписуємо: setText скидав би наведення на посилання.
		if (hint->text() != hint_text)
			hint->setText(hint_text);
		code->setText(QString::fromStdString(pair.user_code));
		code->setVisible(!pair.user_code.empty());
		hint->setVisible(!pair.user_code.empty());
		connect_btn->setVisible(!pair.active && (!linked || state == LinkState::Rejected));
		here_btn->setVisible(!pair.active && state == LinkState::Replaced);
		cancel_btn->setVisible(pair.active);
		linked_row->setVisible(header);
		refresh_btn->setVisible(!g_no_browser);
		QString url = QString::fromStdString(update_url());
		update->setVisible(!url.isEmpty());
		update->setText(QString("<a href=\"%1\">%2</a>").arg(url.toHtmlEscaped(), t("Update.Available")));

		drive_panel(g_main, linked, state);
		for (auto &entry : g_extra)
			drive_panel(entry.second, linked, state);
		filler->setVisible(!(linked && g_main.browser));
	};

	QObject::connect(connect_btn, &QPushButton::clicked, [=] {
		pair_begin();
		refresh();
	});
	QObject::connect(cancel_btn, &QPushButton::clicked, [=] {
		pair_cancel();
		refresh();
	});
	QObject::connect(refresh_btn, &QPushButton::clicked, [] { reload_all(); });
	QObject::connect(here_btn, &QPushButton::clicked, [=] {
		relay().reconnect();
		refresh();
	});
	QObject::connect(more_btn, &QPushButton::clicked, [=] {
		// Правим краєм до кнопки: док часто стоїть біля краю вікна OBS.
		QPoint at(more_btn->width() - more_menu->sizeHint().width(), more_btn->height());
		more_menu->exec(more_btn->mapToGlobal(at));
	});
	QObject::connect(diag_action, &QAction::triggered, [] {
		QGuiApplication::clipboard()->setText(QString::fromStdString(diagnostics_text()));
		show_note(g_main, t("Dock.DiagnosticsCopied"));
		QTimer::singleShot(3000, dock_callbacks(), [] {
			if (g_main.note && g_main.note->text() == t("Dock.DiagnosticsCopied").toHtmlEscaped())
				show_note(g_main, "");
		});
	});
	QObject::connect(brand_btn, &QPushButton::clicked,
			 [] { QDesktopServices::openUrl(QUrl("https://ebot.live/widgets?tab=obs")); });
	QObject::connect(disconnect_action, &QAction::triggered, [=] {
		// Повернути — лише новою прив'язкою, тож питаємо. Кнопки — з назвами дії,
		// Enter і Esc — «Скасувати»: QMessageBox::question ставив «Yes» за
		// замовчуванням і англійські Yes/No (OBS сам задає тексти через OBSMessageBox).
		QMessageBox box(QMessageBox::Question, t("Disconnect.ConfirmTitle"), t("Disconnect.ConfirmText"),
				QMessageBox::NoButton, root);
		QPushButton *confirm = box.addButton(t("Disconnect.Confirm"), QMessageBox::DestructiveRole);
		QPushButton *cancel = box.addButton(t("Button.Cancel"), QMessageBox::RejectRole);
		box.setDefaultButton(cancel);
		box.setEscapeButton(cancel);
		box.exec();
		if (box.clickedButton() != confirm)
			return;
		clear_config();
		set_channel_name("");
		relay().set_token("");
		refresh();
	});

	auto *timer = new QTimer(root);
	QObject::connect(timer, &QTimer::timeout, root, refresh);
	QObject::connect(timer, &QTimer::timeout, root, [] { live_rects_refresh(); });
	refresh(); // без цього на старті на мить блимали всі кнопки разом
	timer->start(500);

	// Перевірка оновлень раз на добу: на старті вона вже йде (post_load), а OBS
	// часто працює днями — нову версію інакше видно лише після перезапуску.
	auto *update_timer = new QTimer(root);
	QObject::connect(update_timer, &QTimer::timeout, root, [] { check_update_async(); });
	update_timer->start(UPDATE_CHECK_INTERVAL_MS);

	obs_frontend_add_dock_by_id("ebot-dock", obs_module_text("Dock.Title"), root);
	for (const std::string &tab : g_prefs.docks)
		add_extra_dock(tab);
}

void dock_frontend_ready()
{
	g_frontend_ready = true; // таймер дока сам відкриє доки, якщо канал прив'язано
	// OBS розставляє доки (restoreState) ще до FINISHED_LOADING і ховає від'єднаний док,
	// збережений схованим: окремий док пропадав після перезапуску, і стример знову тиснув
	// «⋯ → Окремий док» (05.12.2026). Список «Окремий док» головніший: ✕ ховає до перезапуску,
	// прибрати док назовсім — зняти галочку в меню.
	for (auto &entry : g_extra) {
		QDockWidget *dock = dock_of(entry.second.root);
		if (!dock || !dock->isHidden())
			continue;
		obs_log(LOG_INFO, "dock %s was restored hidden by OBS: showing it", dock_id(entry.first).c_str());
		dock->setVisible(true);
	}
}

void dock_theme_changed()
{
	if (g_main.loaded)
		load_panel(g_main);
	for (auto &entry : g_extra)
		if (entry.second.loaded)
			load_panel(entry.second);
}

void dock_shutdown()
{
	// Порядок — як у самого OBS (BrowserDock::closeEvent, DestroyPanelCookieManager,
	// delete cef): закрити й знищити браузери, скинути й знищити сховище cookies,
	// знищити QCef. Живе сховище cookies на момент вивантаження obs-browser — це
	// CHECK у CEF і падіння OBS при закритті (crash 11.10.2026, libcef 80000003).
	g_frontend_ready = false;
	close_browser(g_main);
	for (auto &entry : g_extra)
		close_browser(entry.second);
	if (g_cookies) {
		g_cookies->FlushStore();
		delete g_cookies;
		g_cookies = nullptr;
	}
	delete g_cef;
	g_cef = nullptr;
}

} // namespace ebot
