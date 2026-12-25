// The side panel itself: it draws a snapshot and passes on three buttons. Qt Widgets only; no Q_OBJECT, so no moc.
#pragma once

#include <QElapsedTimer>
#include <QPointer>
#include <QWidget>

#include "../ntj_panel_api.h"

class QBoxLayout;
class QDockWidget;
class QLabel;
class QPushButton;
class QTimer;

namespace ntj {
namespace panel {

// The fixed colours of the state words, readable in a light and in a dark theme.
struct Colours {
	const char *back;
	const char *text;
};
Colours colours_of(int level);
Colours colours_of_codec(int kind); // H.265 green, H.264 blue, everything else grey

constexpr int kStaleMs = 5000;   // without a new state for this long: "State not up to date"
constexpr int kArmMs = 4000;     // how long "Press again to stop" stays
constexpr int kConfirmMs = 500;  // the second press counts only this long after the first
constexpr int kStackBelow = 240; // the buttons stack in a panel narrower than this

class Panel : public QWidget {
public:
	explicit Panel(const ntj_panel_host &host);
	void detach(); // no call into the host after this
	QSize sizeHint() const override;

protected:
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;

private:
	struct Row {
		QWidget *box;
		QLabel *name, *codec, *state, *detail;
		int level, kind;
	};

	void tick();
	void read();
	void apply(const ntj_panel_state &s);
	void show_stale();
	void set_badge(const QString &text, int level);
	void press_start();
	void press_stop();
	void press_settings();
	void disarm();
	void call(void (*ntj_panel_host::*what)(void *), bool then_read);

	ntj_panel_host host_;
	bool attached_ = true;
	QElapsedTimer last_good_, armed_at_;
	bool armed_ = false, can_stop_ = false;
	int badge_level_ = -1, warning_level_ = -1;
	QLabel *badge_, *summary_, *warning_, *note_;
	Row rows_[NTJ_PANEL_ROWS];
	QBoxLayout *buttons_;
	QPushButton *start_, *stop_, *settings_;
	QTimer *timer_, *disarm_timer_;
	QPointer<QDockWidget> dock_;
};

} // namespace panel
} // namespace ntj
