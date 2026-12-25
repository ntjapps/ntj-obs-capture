// Test only, never shipped: an OBS module that works the side panel in a real OBS as a person would, and saves
// pictures of it. try-in-obs.ps1 (Windows) and packaging/try_in_obs.py (Linux, macOS) start OBS with it and read what it wrote.
//
//   NTJ_TRY_DOCK    id of the dock
//   NTJ_TRY_SCRIPT  the steps, one on a line
//   NTJ_TRY_OUT     folder for result.txt and the pictures
//
// It takes what it needs from the libraries of OBS by name, so it needs no header and no library of OBS.
#include <QApplication>
#include <QDialog>
#include <QDir>
#include <QDockWidget>
#include <QFile>
#include <QLabel>
#include <QMainWindow>
#include <QPointer>
#include <QPushButton>
#include <QStringList>
#include <QTimer>

#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

// enum obs_frontend_event of OBS 32 and 33
constexpr int kFinishedLoading = 26;
constexpr int kExit = 17;
constexpr uint32_t kObsVersion = 32u << 24;        // the oldest OBS this is tried in
constexpr int kLogInfo = 300;                      // LOG_INFO of libobs

using EventFn = void (*)(int event, void *data);
void (*add_event_callback)(EventFn, void *) = nullptr;
void (*remove_event_callback)(EventFn, void *) = nullptr;
void *(*get_main_window)() = nullptr;
void (*obs_log)(int, const char *, ...) = nullptr;

#ifdef _WIN32
void *find(const char *name)
{
	for (const wchar_t *dll : {L"obs-frontend-api.dll", L"obs.dll"}) {
		HMODULE module = GetModuleHandleW(dll);
		if (FARPROC f = module ? GetProcAddress(module, name) : nullptr)
			return reinterpret_cast<void *>(f);
	}
	return nullptr;
}
#define DRIVER_EXPORT extern "C" __declspec(dllexport)
#else
void *find(const char *name)
{
	return dlsym(RTLD_DEFAULT, name);
}
#define DRIVER_EXPORT extern "C" __attribute__((visibility("default")))
#endif

template<class F> bool take(const char *name, F &out)
{
	out = reinterpret_cast<F>(find(name));
	return out != nullptr;
}

struct Driver {
	QStringList steps;
	QString out, dock_id;
	qsizetype next = 0;
	QList<QPointer<QWidget>> dialogs_before;

	void note(const QString &line)
	{
		QFile f(out + QStringLiteral("/result.txt"));
		if (f.open(QIODevice::Append | QIODevice::Text))
			f.write(line.toUtf8() + '\n');
		if (obs_log)
			obs_log(kLogInfo, "[obs_driver] %s", line.toUtf8().constData());
	}
	void verdict(bool ok, const QString &step, const QString &got)
	{
		note(ok ? QStringLiteral("ok: %1").arg(step)
			: QStringLiteral("FAIL: %1 (got '%2')").arg(step, got));
	}

	static QMainWindow *main_window() { return static_cast<QMainWindow *>(get_main_window()); }
	QDockWidget *dock() const { return main_window()->findChild<QDockWidget *>(dock_id); }
	QWidget *panel() const
	{
		QDockWidget *d = dock();
		return d ? d->widget() : nullptr;
	}
	QPushButton *button(const QString &name) const
	{
		return panel() ? panel()->findChild<QPushButton *>(QStringLiteral("ntj-") + name) : nullptr;
	}
	// the text of a label of the panel, or of all of its rows; "" when it is not shown
	QString text(const QString &name) const
	{
		QString all;
		if (!panel())
			return all;
		for (QLabel *l : panel()->findChildren<QLabel *>()) {
			const QString of = l->objectName();
			const bool wanted = name == QStringLiteral("rows") ? of.startsWith(QStringLiteral("ntj-row"))
					    : name == QStringLiteral("all") ? true
									    : of == QStringLiteral("ntj-") + name;
			if (wanted && l->isVisibleTo(panel()))
				all += l->text().remove(QChar(0x200B)) + QLatin1Char('\n');
		}
		return all.trimmed();
	}
	static QList<QWidget *> dialogs()
	{
		QList<QWidget *> list;
		for (QWidget *w : QApplication::topLevelWidgets()) {
			if (w->isVisible() && qobject_cast<QDialog *>(w))
				list.append(w);
		}
		return list;
	}
	void save(const QString &name, QWidget *w)
	{
		const bool ok = w && w->grab().save(out + QLatin1Char('/') + name + QStringLiteral(".png"));
		verdict(ok, QStringLiteral("picture ") + name, QStringLiteral("not saved"));
	}

	void run()
	{
		if (next >= steps.size()) {
			note(QStringLiteral("done"));
			return;
		}
		const QString step = steps[next++].trimmed();
		int pause = 200;
		if (!step.isEmpty() && !step.startsWith(QLatin1Char('#')))
			pause = one(step);
		if (pause >= 0)
			QTimer::singleShot(pause, main_window(), [this] { run(); });
	}

	// Returns how long to wait before the next step, -1 after "close".
	int one(const QString &step)
	{
		const QStringList words = step.split(QLatin1Char(' '), Qt::SkipEmptyParts);
		const QString what = words.value(0), arg = words.value(1);
		const QString rest = step.section(QLatin1Char(' '), 2, -1, QString::SectionSkipEmpty);
		if (what == QStringLiteral("wait"))
			return arg.toInt();
		if (what == QStringLiteral("close")) {
			note(QStringLiteral("done"));
			QTimer::singleShot(0, main_window(), [] { main_window()->close(); });
			return -1;
		}
		if (what == QStringLiteral("no-dock")) {
			verdict(!dock(), step, QStringLiteral("there is a dock"));
			return 200;
		}
		QDockWidget *d = dock();
		if (!d) {
			verdict(false, step, QStringLiteral("no dock"));
			return 200;
		}
		if (what == QStringLiteral("dock")) { // what OBS does with a dock that it sees for the first time
			note(QStringLiteral("dock: title='%1' floating=%2 visible=%3")
				     .arg(d->windowTitle())
				     .arg(d->isFloating() ? 1 : 0)
				     .arg(d->isVisible() ? 1 : 0));
		} else if (what == QStringLiteral("show-dock")) { // as ticking it in the Docks menu and dragging it
			main_window()->addDockWidget(Qt::RightDockWidgetArea, d);
			d->setFloating(false);
			d->setVisible(true);
			d->raise();
			main_window()->resizeDocks({d}, {320}, Qt::Horizontal);
		} else if (what == QStringLiteral("place")) {
			const QRect g = d->geometry();
			note(QStringLiteral("place: area=%1 floating=%2 visible=%3 x=%4 y=%5 width=%6 height=%7")
				     .arg(static_cast<int>(main_window()->dockWidgetArea(d)))
				     .arg(d->isFloating() ? 1 : 0)
				     .arg(d->isVisible() ? 1 : 0)
				     .arg(g.x())
				     .arg(g.y())
				     .arg(g.width())
				     .arg(g.height()));
		} else if (what == QStringLiteral("grab")) {
			save(arg + QStringLiteral("-panel"), d);
			save(arg + QStringLiteral("-window"), main_window());
		} else if (what == QStringLiteral("click")) {
			QPushButton *b = button(arg);
			verdict(b && b->isEnabled(), step, b ? QStringLiteral("disabled") : QStringLiteral("no button"));
			dialogs_before.clear();
			for (QWidget *w : dialogs())
				dialogs_before.append(w);
			if (b)
				b->click();
		} else if (what == QStringLiteral("expect-button")) {
			QPushButton *b = button(arg);
			const QString got = b ? b->text() : QString();
			verdict(got == rest, step, got);
		} else if (what == QStringLiteral("expect")) { // expect badge|summary|warning|note|rows TEXT
			const QString got = text(arg);
			verdict(!rest.isEmpty() && got.contains(rest), step, got);
		} else if (what == QStringLiteral("no-text")) {
			const QString got = text(QStringLiteral("all"));
			verdict(!arg.isEmpty() && !got.contains(arg), step, got);
		} else if (what == QStringLiteral("dialog")) { // a window that the last click opened
			QWidget *found = nullptr;
			for (QWidget *w : dialogs()) {
				if (!dialogs_before.contains(w))
					found = w;
			}
			verdict(found != nullptr, step, QStringLiteral("no new window"));
			if (found) {
				note(QStringLiteral("window: '%1'").arg(found->windowTitle()));
				save(arg, found);
				found->close();
			}
		} else {
			verdict(false, step, QStringLiteral("unknown step"));
		}
		return 500;
	}
};

Driver *g_driver = nullptr;

void on_event(int event, void *)
{
	if (event == kExit) {
		if (g_driver)
			g_driver->note(QStringLiteral("exit event"));
		remove_event_callback(on_event, nullptr);
		return;
	}
	if (event != kFinishedLoading || g_driver)
		return;
	g_driver = new Driver; // lives until OBS ends
	g_driver->out = qEnvironmentVariable("NTJ_TRY_OUT");
	g_driver->dock_id = qEnvironmentVariable("NTJ_TRY_DOCK");
	QDir().mkpath(g_driver->out);
	QFile script(qEnvironmentVariable("NTJ_TRY_SCRIPT"));
	if (!script.open(QIODevice::ReadOnly | QIODevice::Text)) {
		g_driver->note(QStringLiteral("FAIL: no script"));
		return;
	}
	g_driver->steps = QString::fromUtf8(script.readAll()).split(QLatin1Char('\n'));
	QTimer::singleShot(3000, Driver::main_window(), [] { g_driver->run(); });
}

} // namespace

DRIVER_EXPORT void obs_module_set_pointer(void *) {}
DRIVER_EXPORT uint32_t obs_module_ver(void)
{
	return kObsVersion;
}
DRIVER_EXPORT bool obs_module_load(void)
{
	return take("obs_frontend_add_event_callback", add_event_callback) &&
	       take("obs_frontend_remove_event_callback", remove_event_callback) &&
	       take("obs_frontend_get_main_window", get_main_window) &&
	       take("blog", obs_log);
}
DRIVER_EXPORT void obs_module_post_load(void)
{
	add_event_callback(on_event, nullptr);
}
