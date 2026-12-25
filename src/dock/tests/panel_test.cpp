// The panel with a stand-in for the plugin, without a screen (QT_QPA_PLATFORM=offscreen).
//   panel_test [folder for pictures of the panel]
#include <QApplication>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QLabel>
#include <QMainWindow>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QStyleFactory>
#include <QThread>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include "../panel/panel_widget.hpp"
#include "check.hpp"

extern "C" {
uint32_t ntj_panel_abi(void);
void *ntj_panel_create(const ntj_panel_host *host);
void ntj_panel_detach(void);
}

namespace {

struct Fake {
	ntj_panel_state state = {};
	int reads = 0, starts = 0, stops = 0, settings = 0;
	bool busy = false, throws = false;
	uint32_t size = sizeof(ntj_panel_state); // how much of the state the plugin knows
};
Fake g;

int32_t fake_read(void *ctx, ntj_panel_state *out)
{
	Fake *f = static_cast<Fake *>(ctx);
	f->reads++;
	if (f->throws)
		throw std::runtime_error("read");
	if (f->busy)
		return 0;
	std::memcpy(static_cast<void *>(out), &f->state, f->size < sizeof(*out) ? f->size : sizeof(*out));
	out->size = f->size;
	return 1;
}
void fake_start(void *ctx)
{
	static_cast<Fake *>(ctx)->starts++;
}
void fake_stop(void *ctx)
{
	static_cast<Fake *>(ctx)->stops++;
}
void fake_settings(void *ctx)
{
	static_cast<Fake *>(ctx)->settings++;
}

ntj_panel_host make_host()
{
	ntj_panel_host h = {};
	h.abi = NTJ_PANEL_ABI;
	h.size = sizeof(h);
	h.ctx = &g;
	h.read = fake_read;
	h.start = fake_start;
	h.stop = fake_stop;
	h.open_settings = fake_settings;
	return h;
}

template<size_t N> void set(char (&field)[N], const char *text)
{
	std::snprintf(field, N, "%s", text);
}

void idle_state()
{
	g.state = ntj_panel_state();
	g.state.level = NTJ_NEUTRAL;
	set(g.state.headline, "Not sending");
	set(g.state.note, "Stills: nothing to report");
	g.state.can_start = 1;
}

void live_state(int rows)
{
	g.state = ntj_panel_state();
	g.state.level = NTJ_GOOD;
	set(g.state.headline, "LIVE");
	set(g.state.summary, "1080x1920, 30 fps, x264 (software)");
	set(g.state.note, "Stills: nothing to report");
	g.state.can_stop = 1;
	g.state.row_count = static_cast<uint32_t>(rows);
	static const char *const words[] = {"Live", "Connecting", "Reconnecting", "Failed"};
	static const int levels[] = {NTJ_GOOD, NTJ_BUSY, NTJ_WARN, NTJ_BAD};
	for (int i = 0; i < rows; i++) {
		ntj_panel_row &r = g.state.rows[i];
		r.level = levels[i % 4];
		std::snprintf(r.name, sizeof(r.name), "Destination %d", i + 1);
		set(r.state, words[i % 4]);
		set(r.detail, "Vertical picture");
	}
}

void wait(int ms)
{
	QElapsedTimer t;
	t.start();
	do {
		QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
		QThread::msleep(5);
	} while (t.elapsed() < ms);
}

QLabel *label(QWidget *panel, const char *name)
{
	return panel->findChild<QLabel *>(QLatin1String(name));
}
QPushButton *button(QWidget *panel, const char *name)
{
	return panel->findChild<QPushButton *>(QLatin1String(name));
}
// without the places to wrap that the panel puts into long words
QString shown(QLabel *l)
{
	return l->text().remove(QChar(0x200B));
}
// hides and shows it again: the panel reads at once
void reread(QWidget *panel)
{
	panel->hide();
	panel->show();
	wait(60);
}

double channel(int v)
{
	const double c = v / 255.0;
	return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}
double luminance(const char *hex)
{
	const long v = std::strtol(hex + 1, nullptr, 16);
	return 0.2126 * channel((v >> 16) & 255) + 0.7152 * channel((v >> 8) & 255) + 0.0722 * channel(v & 255);
}

// every visible label and button lies within the width of the panel
bool fits(QWidget *panel)
{
	for (QWidget *w : panel->findChildren<QWidget *>()) {
		if (!w->isVisible() || !(qobject_cast<QLabel *>(w) || qobject_cast<QPushButton *>(w)))
			continue;
		const QPoint p = w->mapTo(panel, QPoint(0, 0));
		if (p.x() < 0 || p.x() + w->width() > panel->width())
			return false;
	}
	return true;
}

void palette(bool dark)
{
	QPalette p;
	if (dark) {
		p = QPalette(QColor(0x2b, 0x2e, 0x38), QColor(0x1d, 0x1f, 0x26));
		p.setColor(QPalette::WindowText, Qt::white);
		p.setColor(QPalette::ButtonText, Qt::white);
		p.setColor(QPalette::Text, Qt::white);
	} else {
		p = QPalette(QColor(0xe5, 0xe5, 0xe5), QColor(0xf4, 0xf4, 0xf4));
		p.setColor(QPalette::WindowText, Qt::black);
		p.setColor(QPalette::ButtonText, Qt::black);
		p.setColor(QPalette::Text, Qt::black);
	}
	QApplication::setPalette(p);
}

double contrast_of(const ntj::panel::Colours &c)
{
	const double a = luminance(c.back), b = luminance(c.text);
	return (std::fmax(a, b) + 0.05) / (std::fmin(a, b) + 0.05);
}

void codec(int row, int kind, const char *name)
{
	g.state.codecs[row].kind = kind;
	set(g.state.codecs[row].name, name);
}

void test_colours()
{
	for (int level = NTJ_NEUTRAL; level <= NTJ_BAD; level++) {
		const ntj::panel::Colours c = ntj::panel::colours_of(level);
		DOCK_CHECK(contrast_of(c) >= 4.5);
	}
	for (int kind = NTJ_CODEC_OTHER; kind <= NTJ_CODEC_H265; kind++)
		DOCK_CHECK(contrast_of(ntj::panel::colours_of_codec(kind)) >= 4.5);
}

// H.265 is green, H.264 blue, everything else grey; the name is always there, and no label without a codec in use.
void test_codecs(QWidget *panel)
{
	const QColor green(QLatin1String(ntj::panel::colours_of_codec(NTJ_CODEC_H265).back));
	const QColor blue(QLatin1String(ntj::panel::colours_of_codec(NTJ_CODEC_H264).back));
	const QColor grey(QLatin1String(ntj::panel::colours_of_codec(NTJ_CODEC_OTHER).back));
	DOCK_CHECK(green.green() > green.red() + 60 && green.green() > green.blue() + 60);
	DOCK_CHECK(blue.blue() > blue.red() + 60 && blue.blue() > blue.green() + 60);
	DOCK_CHECK(std::abs(grey.red() - grey.blue()) < 20 && std::abs(grey.red() - grey.green()) < 20);

	live_state(4);
	codec(0, NTJ_CODEC_H265, "H.265");
	codec(1, NTJ_CODEC_H264, "H.264");
	codec(2, NTJ_CODEC_OTHER, "AV1");
	for (int width : {180, 400}) {
		panel->resize(width, 640);
		reread(panel);
		DOCK_CHECK(fits(panel));
		const QList<QLabel *> labels = panel->findChildren<QLabel *>(QStringLiteral("ntj-row-codec"));
		DOCK_CHECK(labels.size() == 8);
		if (labels.size() != 8)
			return;
		static const char *const names[] = {"H.265", "H.264", "AV1"};
		const QColor colours[] = {green, blue, grey};
		for (int i = 0; i < 3; i++) {
			DOCK_CHECK(labels[i]->isVisible() && labels[i]->text() == QLatin1String(names[i]));
			DOCK_CHECK(labels[i]->width() >= labels[i]->sizeHint().width()); // nothing is cut
			// what is really drawn, between the edge and the text
			const QImage drawn = labels[i]->grab().toImage();
			DOCK_CHECK(drawn.pixelColor(static_cast<int>(4 * drawn.devicePixelRatio()), drawn.height() / 2) == colours[i]);
		}
		DOCK_CHECK(!labels[3]->isVisible());
	}

	codec(0, NTJ_CODEC_H264, "H.264"); // another encoder after a new start
	codec(1, NTJ_CODEC_NONE, "");
	codec(2, 99, "WWWWWWWWWWWWWWWWWWWWWWWWWWW");
	panel->resize(180, 640);
	reread(panel);
	const QList<QLabel *> labels = panel->findChildren<QLabel *>(QStringLiteral("ntj-row-codec"));
	DOCK_CHECK(labels[0]->text() == QStringLiteral("H.264") && labels[0]->styleSheet().contains(blue.name()));
	DOCK_CHECK(!labels[1]->isVisible());
	DOCK_CHECK(labels[2]->isVisible() && labels[2]->styleSheet().contains(grey.name()) && fits(panel));

	// a plugin that is older than the panel says nothing about codecs, everything else is shown
	g.size = NTJ_PANEL_STATE_FIRST;
	reread(panel);
	DOCK_CHECK(shown(label(panel, "ntj-badge")) == QStringLiteral("LIVE"));
	for (QLabel *l : labels)
		DOCK_CHECK(!l->isVisible());
	g.size = sizeof(ntj_panel_state);
	reread(panel);
	DOCK_CHECK(labels[0]->isVisible());
}

void test_create_refused()
{
	ntj_panel_host h = make_host();
	DOCK_CHECK(ntj_panel_create(nullptr) == nullptr);
	h.abi = NTJ_PANEL_ABI + 1;
	DOCK_CHECK(ntj_panel_create(&h) == nullptr);
	h = make_host();
	h.size = sizeof(h) - 8;
	DOCK_CHECK(ntj_panel_create(&h) == nullptr);
	h = make_host();
	h.stop = nullptr;
	DOCK_CHECK(ntj_panel_create(&h) == nullptr);
	h = make_host();
	void *off_thread = &h;
	std::thread([&] { off_thread = ntj_panel_create(&h); }).join();
	DOCK_CHECK(off_thread == nullptr);
}

void test_reading(QWidget *panel)
{
	idle_state();
	g.reads = 0;
	wait(2500);
	DOCK_CHECK(g.reads == 0); // never shown: nothing is read
	panel->resize(260, 500);
	panel->show();
	wait(100);
	DOCK_CHECK(g.reads == 1); // at once
	wait(3000);
	DOCK_CHECK(g.reads >= 3 && g.reads <= 5); // about one a second
	panel->hide();
	const int before = g.reads;
	wait(2500);
	DOCK_CHECK(g.reads == before);
	panel->show();
	wait(100);
}

void test_states(QWidget *panel)
{
	static const int levels[] = {NTJ_NEUTRAL, NTJ_GOOD, NTJ_BUSY, NTJ_WARN, NTJ_BAD};
	for (int level : levels) {
		idle_state();
		g.state.level = level;
		set(g.state.headline, "WORD");
		set(g.state.warning, level >= NTJ_WARN ? "something is wrong" : "");
		reread(panel);
		QLabel *badge = label(panel, "ntj-badge"), *warning = label(panel, "ntj-warning");
		DOCK_CHECK(shown(badge) == QStringLiteral("WORD"));
		DOCK_CHECK(badge->styleSheet().contains(QLatin1String(ntj::panel::colours_of(level).back)));
		DOCK_CHECK(warning->isVisible() == (level >= NTJ_WARN));
		if (level >= NTJ_WARN)
			DOCK_CHECK(warning->styleSheet().contains(QLatin1String(ntj::panel::colours_of(level).back)));
	}
}

void test_sizes(QWidget *panel)
{
	live_state(8);
	g.state.level = NTJ_WARN;
	const char *html = "<b>bold</b><img src=x>";
	set(g.state.rows[0].name, html);
	set(g.state.rows[1].name, "AVeryLongNameWithoutAnySpaceThatMustNotMakeThePanelWideAtAll");
	set(g.state.warning, "Not applied yet: size, frame rate. Press Stop, then Start.");
	for (int width : {180, 400}) {
		panel->resize(width, 600);
		reread(panel);
		DOCK_CHECK(panel->width() == width); // the panel does not force itself wider
		DOCK_CHECK(fits(panel));
		QPushButton *start = button(panel, "ntj-start"), *stop = button(panel, "ntj-stop");
		DOCK_CHECK((stop->y() > start->y()) == (width == 180));
		DOCK_CHECK((stop->y() == start->y()) == (width == 400));
		DOCK_CHECK(start->height() >= 36 && stop->height() >= 36 && button(panel, "ntj-settings")->height() >= 36);
	}
	const QList<QLabel *> names = panel->findChildren<QLabel *>(QStringLiteral("ntj-row-name"));
	DOCK_CHECK(names.size() == 8);
	if (names.size() == 8) {
		DOCK_CHECK(shown(names[0]) == QLatin1String(html)); // as text, not as HTML
		DOCK_CHECK(names[0]->textFormat() == Qt::PlainText);
		for (QLabel *n : names)
			DOCK_CHECK(n->isVisibleTo(panel));
	}
	live_state(1);
	reread(panel);
	DOCK_CHECK(names.size() == 8 && !names[1]->isVisibleTo(panel));
}

void mouse(QPushButton *b, QEvent::Type type)
{
	const QPointF at(b->width() / 2.0, b->height() / 2.0);
	QMouseEvent e(type, at, b->mapToGlobal(at), Qt::LeftButton,
		      type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
	QCoreApplication::sendEvent(b, &e);
}

void test_stop(QWidget *panel)
{
	live_state(2);
	panel->resize(260, 500);
	reread(panel);
	QPushButton *stop = button(panel, "ntj-stop");
	g.stops = 0;
	const QString plain = stop->text();
	DOCK_CHECK(plain == QStringLiteral("Stop") && stop->isEnabled());

	stop->click();
	wait(200);
	DOCK_CHECK(g.stops == 0 && stop->text() == QStringLiteral("Press again to stop"));
	stop->click(); // too soon: not a second press
	wait(100);
	DOCK_CHECK(g.stops == 0);
	wait(400);
	stop->click();
	wait(100);
	DOCK_CHECK(g.stops == 1 && stop->text() == plain);

	// a real double click: press, release, double click, release
	g.stops = 0;
	mouse(stop, QEvent::MouseButtonPress);
	mouse(stop, QEvent::MouseButtonRelease);
	wait(80);
	mouse(stop, QEvent::MouseButtonDblClick);
	mouse(stop, QEvent::MouseButtonRelease);
	wait(700);
	DOCK_CHECK(g.stops == 0 && stop->text() == QStringLiteral("Press again to stop"));

	// it goes back by itself
	wait(4000);
	DOCK_CHECK(stop->text() == plain);
	stop->click();
	wait(100);
	DOCK_CHECK(g.stops == 0); // the first press again

	// nothing to stop any more: it goes back at once
	g.state.can_stop = 0;
	wait(1300);
	DOCK_CHECK(stop->text() == plain && !stop->isEnabled());
	stop->click();
	wait(100);
	DOCK_CHECK(g.stops == 0);

	// hidden: it goes back
	g.state.can_stop = 1;
	reread(panel);
	stop->click();
	panel->hide();
	DOCK_CHECK(stop->text() == plain);
	panel->show();
	wait(600);
	stop->click();
	wait(100);
	DOCK_CHECK(g.stops == 0);
	panel->hide();
	panel->show();
	DOCK_CHECK(stop->focusPolicy() == Qt::TabFocus && !stop->autoRepeat() && !stop->autoDefault());
}

void test_start_and_settings(QWidget *panel)
{
	idle_state();
	reread(panel);
	QPushButton *start = button(panel, "ntj-start"), *stop = button(panel, "ntj-stop");
	DOCK_CHECK(start->isEnabled() && !stop->isEnabled());
	g.starts = 0;
	const int reads = g.reads;
	start->click();
	DOCK_CHECK(g.starts == 0 && !start->isEnabled()); // the call comes after the button's own code
	start->click();
	wait(100);
	DOCK_CHECK(g.starts == 1 && g.reads > reads && start->isEnabled());
	g.state.can_start = 0;
	reread(panel);
	DOCK_CHECK(!start->isEnabled());
	start->click();
	wait(100);
	DOCK_CHECK(g.starts == 1);
	g.settings = 0;
	button(panel, "ntj-settings")->click();
	wait(100);
	DOCK_CHECK(g.settings == 1);
}

void test_busy(QWidget *panel)
{
	live_state(2);
	reread(panel);
	QLabel *badge = label(panel, "ntj-badge");
	g.busy = true;
	wait(3000);
	DOCK_CHECK(shown(badge) == QStringLiteral("LIVE")); // the old picture stays
	wait(3500);
	DOCK_CHECK(shown(badge) == QStringLiteral("State not up to date"));
	DOCK_CHECK(badge->styleSheet().contains(QLatin1String(ntj::panel::colours_of(NTJ_WARN).back)));
	DOCK_CHECK(label(panel, "ntj-row-name")->isVisibleTo(panel));
	g.busy = false;
	wait(1500);
	DOCK_CHECK(shown(badge) == QStringLiteral("LIVE"));
	g.throws = true; // no exception gets through the panel
	reread(panel);
	DOCK_CHECK(shown(badge) == QStringLiteral("LIVE"));
	g.throws = false;
}

// A dock behind another tab and a minimized window are not read.
void test_docked()
{
	ntj_panel_host h = make_host();
	idle_state();
	QMainWindow window;
	window.resize(900, 700);
	auto *mine = new QDockWidget(&window);
	auto *other = new QDockWidget(&window);
	QWidget *panel = static_cast<QWidget *>(ntj_panel_create(&h));
	DOCK_CHECK(panel != nullptr);
	if (!panel)
		return;
	mine->setWidget(panel);
	other->setWidget(new QLabel(QStringLiteral("other"), other));
	window.addDockWidget(Qt::RightDockWidgetArea, mine);
	window.addDockWidget(Qt::RightDockWidgetArea, other);
	window.tabifyDockWidget(mine, other);
	window.show();
	mine->raise();
	wait(300);
	g.reads = 0;
	wait(2200);
	DOCK_CHECK(g.reads >= 1);
	other->raise();
	wait(300);
	g.reads = 0;
	wait(2500);
	DOCK_CHECK(g.reads == 0);
	mine->raise();
	wait(150);
	DOCK_CHECK(g.reads >= 1); // at once when it comes to the front
	window.setWindowState(Qt::WindowMinimized);
	wait(200);
	g.reads = 0;
	wait(2500);
	DOCK_CHECK(g.reads == 0);
	window.setWindowState(Qt::WindowNoState);
	wait(1500);
	DOCK_CHECK(g.reads >= 1);

	// detach while the dock holds it: nothing more is read or called, and OBS deletes it later
	QPointer<QWidget> alive(panel);
	ntj_panel_detach();
	DOCK_CHECK(!alive.isNull());
	g.reads = g.starts = g.stops = g.settings = 0;
	button(panel, "ntj-settings")->click();
	panel->hide();
	panel->show();
	wait(1500);
	DOCK_CHECK(g.reads == 0 && g.settings == 0);
	ntj_panel_detach(); // twice is harmless
}

void test_life()
{
	ntj_panel_host h = make_host();
	idle_state();
	QPointer<QWidget> loose(static_cast<QWidget *>(ntj_panel_create(&h)));
	DOCK_CHECK(!loose.isNull());
	ntj_panel_detach(); // nobody owns it: it is deleted
	DOCK_CHECK(loose.isNull());

	auto owner = std::make_unique<QWidget>();
	QPointer<QWidget> owned(static_cast<QWidget *>(ntj_panel_create(&h)));
	DOCK_CHECK(!owned.isNull());
	if (owned.isNull())
		return;
	owned->setParent(owner.get());
	owner.reset(); // the dock and its widget are gone before the plugin says goodbye
	DOCK_CHECK(owned.isNull());
	ntj_panel_detach();
}

// The labels without colours of their own follow a theme that changes while the panel is there.
void test_theme(QWidget *panel)
{
	for (bool dark : {true, false, true}) {
		palette(dark);
		live_state(2);
		reread(panel);
		const QColor want = dark ? QColor(Qt::white) : QColor(Qt::black);
		for (const char *name : {"ntj-summary", "ntj-note", "ntj-row-name", "ntj-row-detail"}) {
			QLabel *l = label(panel, name);
			DOCK_CHECK(l->styleSheet().isEmpty());
			DOCK_CHECK(l->palette().color(QPalette::WindowText) == want);
		}
		DOCK_CHECK(label(panel, "ntj-row-name")->font().bold());
	}
}

void pictures(QWidget *panel, const QString &dir)
{
	QDir().mkpath(dir);
	auto save = [&](const char *what) {
		DOCK_CHECK(panel->grab().save(QStringLiteral("%1/panel-%2.png").arg(dir, QLatin1String(what))));
	};
	for (bool dark : {true, false}) {
		palette(dark);
		for (int width : {180, 340}) {
			live_state(4);
			codec(0, NTJ_CODEC_H265, "H.265");
			codec(1, NTJ_CODEC_H264, "H.264");
			codec(2, NTJ_CODEC_OTHER, "AV1");
			g.state.level = NTJ_WARN;
			set(g.state.warning, "Not applied yet: size. Press Stop, then Start.");
			panel->resize(width, 640);
			reread(panel);
			save(QStringLiteral("%1-live-%2")
				     .arg(dark ? QStringLiteral("dark") : QStringLiteral("light"))
				     .arg(width)
				     .toLatin1()
				     .constData());
		}
		button(panel, "ntj-stop")->click(); // armed
		save(dark ? "dark-press-again" : "light-press-again");
		idle_state();
		g.state.level = NTJ_BAD;
		set(g.state.warning, "No destination is switched on");
		reread(panel);
		save(dark ? "dark-refused" : "light-refused");
	}
}

} // namespace

int main(int argc, char **argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0); // Microsoft's runtime refuses line buffering with no buffer
	const ntj_panel_host before = make_host();
	DOCK_CHECK(ntj_panel_create(&before) == nullptr); // no application yet
	DOCK_CHECK(ntj_panel_abi() == NTJ_PANEL_ABI);

	QApplication app(argc, argv);
	QApplication::setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
	palette(true);
	test_colours();
	test_create_refused();
	{
		ntj_panel_host h = make_host();
		std::unique_ptr<QWidget> panel(static_cast<QWidget *>(ntj_panel_create(&h)));
		DOCK_CHECK(panel != nullptr);
		if (!panel)
			return dock_check::result("panel_test");
		test_reading(panel.get());
		test_states(panel.get());
		test_sizes(panel.get());
		test_codecs(panel.get());
		test_stop(panel.get());
		test_start_and_settings(panel.get());
		test_busy(panel.get());
		test_theme(panel.get());
		if (argc > 1)
			pictures(panel.get(), QString::fromLocal8Bit(argv[1]));
	} // deleted by its owner; the panel DLL notices
	ntj_panel_detach();
	test_docked();
	test_life();
	return dock_check::result("panel_test");
}
