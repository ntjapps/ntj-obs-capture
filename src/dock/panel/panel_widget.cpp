#include "panel_widget.hpp"

#include <QBoxLayout>
#include <QDockWidget>
#include <QFontInfo>
#include <QFontMetrics>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>

#include <cstring>

namespace ntj {
namespace panel {

Colours colours_of(int level)
{
	switch (level) {
	case NTJ_GOOD:
		return {"#1b6e2e", "#ffffff"};
	case NTJ_BUSY:
		return {"#1a5a9e", "#ffffff"};
	case NTJ_WARN:
		return {"#ffc233", "#161616"};
	case NTJ_BAD:
		return {"#b3261e", "#ffffff"};
	default:
		return {"#4a5058", "#ffffff"};
	}
}

Colours colours_of_codec(int kind)
{
	switch (kind) {
	case NTJ_CODEC_H265:
		return {"#1b6e2e", "#ffffff"};
	case NTJ_CODEC_H264:
		return {"#1a5a9e", "#ffffff"};
	default:
		return {"#4a5058", "#ffffff"};
	}
}

namespace {

const char *kStop = "Stop";
const char *kConfirm = "Press again to stop";

template<size_t N> QString text_of(const char (&field)[N])
{
	const void *end = std::memchr(field, 0, N);
	return QString::fromUtf8(field, end ? static_cast<qsizetype>(static_cast<const char *>(end) - field)
					    : static_cast<qsizetype>(N));
}

// A label wraps only between words. In a long word (a name without spaces) places to wrap are put in, so that the
// panel stays narrow.
QString wrappable(const QString &text)
{
	QString out;
	int run = 0;
	for (const QChar c : text) {
		if (c.isSpace()) {
			run = 0;
		} else if (++run > 10 && !c.isLowSurrogate() && !c.isMark()) {
			out += QChar(0x200B); // a space of no width
			run = 1;
		}
		out += c;
	}
	return out;
}

void set_text(QLabel *label, const QString &text)
{
	const QString t = wrappable(text);
	if (label->text() != t)
		label->setText(t);
}

void set_style(QWidget *widget, const QString &style)
{
	if (widget->styleSheet() != style)
		widget->setStyleSheet(style);
}

QString coloured(const Colours &c, const char *extra)
{
	return QStringLiteral("QLabel { background-color: %1; color: %2; border-radius: 4px; %3 }")
		.arg(QLatin1String(c.back), QLatin1String(c.text), QLatin1String(extra));
}

QLabel *new_label(QWidget *parent, const char *name)
{
	auto *label = new QLabel(parent);
	label->setObjectName(QLatin1String(name));
	label->setTextFormat(Qt::PlainText); // names and messages are not trusted
	label->setWordWrap(true);
	label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	return label;
}

// A small round label at the end of the line with the name: another shape than the word of the state below it.
QLabel *new_codec_label(QWidget *parent)
{
	auto *label = new QLabel(parent);
	label->setObjectName(QStringLiteral("ntj-row-codec"));
	label->setTextFormat(Qt::PlainText);
	label->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
	QFont bold;
	bold.setBold(true);
	label->setFont(bold);
	label->setVisible(false);
	return label;
}

QPushButton *new_button(QWidget *parent, const char *name, const char *text)
{
	auto *button = new QPushButton(QString::fromUtf8(text), parent);
	button->setObjectName(QLatin1String(name));
	button->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
	button->setMinimumHeight(36);
	// a click must not leave the focus here: the space bar, often a hotkey, would press the button again
	button->setFocusPolicy(Qt::TabFocus);
	button->setAutoDefault(false);
	button->setDefault(false);
	button->setAutoRepeat(false);
	return button;
}

} // namespace

Panel::Panel(const ntj_panel_host &host) : host_(host)
{
	setObjectName(QStringLiteral("ntj-panel"));
	auto *top = new QVBoxLayout(this);
	top->setContentsMargins(6, 6, 6, 6);
	top->setSpacing(6);

	badge_ = new_label(this, "ntj-badge");
	badge_->setAlignment(Qt::AlignCenter);
	summary_ = new_label(this, "ntj-summary");
	warning_ = new_label(this, "ntj-warning");
	warning_->setVisible(false);
	top->addWidget(badge_);
	top->addWidget(summary_);
	top->addWidget(warning_);

	auto *scroll = new QScrollArea(this);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setWidgetResizable(true);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	scroll->setMinimumHeight(60);
	auto *content = new QWidget(scroll);
	auto *list = new QVBoxLayout(content);
	list->setContentsMargins(0, 0, 0, 0);
	list->setSpacing(8);
	for (Row &row : rows_) {
		row.box = new QWidget(content);
		row.box->setObjectName(QStringLiteral("ntj-row"));
		auto *lines = new QVBoxLayout(row.box);
		lines->setContentsMargins(0, 0, 0, 0);
		lines->setSpacing(2);
		row.name = new_label(row.box, "ntj-row-name");
		// not a style sheet: a widget with one of its own keeps the text colour of the theme it was made in
		QFont bold;
		bold.setBold(true);
		row.name->setFont(bold);
		row.state = new_label(row.box, "ntj-row-state");
		row.detail = new_label(row.box, "ntj-row-detail");
		row.level = row.kind = -1;
		row.codec = new_codec_label(row.box);
		auto *head = new QHBoxLayout;
		head->setSpacing(6);
		head->addWidget(row.name, 1);
		head->addWidget(row.codec, 0, Qt::AlignTop);
		lines->addLayout(head);
		lines->addWidget(row.state);
		lines->addWidget(row.detail);
		row.box->setVisible(false);
		list->addWidget(row.box);
	}
	list->addStretch(1);
	scroll->setWidget(content);
	content->setAutoFillBackground(false); // the theme's own background shows through
	scroll->viewport()->setAutoFillBackground(false);
	top->addWidget(scroll, 1);

	note_ = new_label(this, "ntj-note");
	top->addWidget(note_);

	buttons_ = new QBoxLayout(QBoxLayout::LeftToRight);
	buttons_->setSpacing(6);
	start_ = new_button(this, "ntj-start", "Start");
	stop_ = new_button(this, "ntj-stop", kStop);
	settings_ = new_button(this, "ntj-settings", "Settings");
	start_->setEnabled(false);
	stop_->setEnabled(false);
	buttons_->addWidget(start_);
	buttons_->addWidget(stop_);
	top->addLayout(buttons_);
	top->addWidget(settings_);

	timer_ = new QTimer(this);
	timer_->setTimerType(Qt::CoarseTimer);
	timer_->setInterval(1000);
	disarm_timer_ = new QTimer(this);
	disarm_timer_->setSingleShot(true);

	QObject::connect(timer_, &QTimer::timeout, this, [this] { tick(); });
	QObject::connect(disarm_timer_, &QTimer::timeout, this, [this] { disarm(); });
	QObject::connect(start_, &QPushButton::clicked, this, [this] { press_start(); });
	QObject::connect(stop_, &QPushButton::clicked, this, [this] { press_stop(); });
	QObject::connect(settings_, &QPushButton::clicked, this, [this] { press_settings(); });

	set_badge(QStringLiteral("Waiting for the plugin"), NTJ_NEUTRAL);
	last_good_.start();
}

QSize Panel::sizeHint() const
{
	return QSize(260, 440);
}

void Panel::detach()
{
	attached_ = false;
	timer_->stop();
	disarm();
}

void Panel::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	// a dock that comes to the front of its tabs is read at once
	QDockWidget *dock = qobject_cast<QDockWidget *>(parentWidget());
	if (dock && dock != dock_) {
		dock_ = dock;
		QObject::connect(dock, &QDockWidget::visibilityChanged, this, [this](bool visible) {
			if (visible && isVisible())
				read();
		});
	}
	if (!attached_)
		return;
	timer_->start();
	read();
}

void Panel::hideEvent(QHideEvent *event)
{
	timer_->stop();
	disarm();
	QWidget::hideEvent(event);
}

void Panel::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);
	// side by side only when the longer text of the Stop button fits into half of the width
	const int half = stop_->fontMetrics().horizontalAdvance(QString::fromUtf8(kConfirm)) + 12;
	const bool stack = width() < kStackBelow || width() < 2 * half + 18;
	const QBoxLayout::Direction want = stack ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight;
	if (buttons_->direction() != want)
		buttons_->setDirection(want);
}

void Panel::tick()
{
	// nothing is read for a panel that nobody sees: OBS minimized, or the dock behind another tab
	if (!isVisible() || window()->isMinimized() || visibleRegion().isEmpty())
		return;
	read();
}

void Panel::read()
{
	if (!attached_)
		return;
	ntj_panel_state s;
	std::memset(&s, 0, sizeof(s));
	s.size = sizeof(s);
	int32_t filled = 0;
	try {
		filled = host_.read(host_.ctx, &s);
	} catch (...) {
		filled = 0;
	}
	// an older plugin fills less: the rest stays 0
	if (filled == 1 && s.size >= NTJ_PANEL_STATE_FIRST && s.size <= sizeof(s)) {
		last_good_.start();
		apply(s);
	} else if (last_good_.elapsed() > kStaleMs) {
		show_stale();
	}
}

void Panel::set_badge(const QString &text, int level)
{
	set_text(badge_, text);
	if (level == badge_level_)
		return;
	badge_level_ = level;
	const double size = QFontInfo(font()).pointSizeF();
	const QString css = QStringLiteral("padding: 8px; font-weight: bold; font-size: %1pt;")
				    .arg(static_cast<int>((size > 0 ? size : 10.0) * 1.6 + 0.5));
	const QByteArray extra = css.toLatin1();
	set_style(badge_, coloured(colours_of(level), extra.constData()));
}

void Panel::show_stale()
{
	set_badge(QStringLiteral("State not up to date"), NTJ_WARN);
}

void Panel::apply(const ntj_panel_state &s)
{
	set_badge(text_of(s.headline), s.level);

	const QString summary = text_of(s.summary);
	set_text(summary_, summary);
	summary_->setVisible(!summary.isEmpty());

	const QString warning = text_of(s.warning);
	set_text(warning_, warning);
	const int warning_level = s.level == NTJ_BAD ? NTJ_BAD : NTJ_WARN;
	if (warning_level != warning_level_) {
		warning_level_ = warning_level;
		set_style(warning_, coloured(colours_of(warning_level), "padding: 6px; font-weight: bold;"));
	}
	warning_->setVisible(!warning.isEmpty());

	const uint32_t count = s.row_count < NTJ_PANEL_ROWS ? s.row_count : NTJ_PANEL_ROWS;
	for (uint32_t i = 0; i < NTJ_PANEL_ROWS; i++) {
		Row &row = rows_[i];
		if (i >= count) {
			row.box->setVisible(false);
			continue;
		}
		set_text(row.name, text_of(s.rows[i].name));
		set_text(row.state, text_of(s.rows[i].state));
		const QString detail = text_of(s.rows[i].detail);
		set_text(row.detail, detail);
		row.detail->setVisible(!detail.isEmpty());
		if (row.level != s.rows[i].level) {
			row.level = s.rows[i].level;
			set_style(row.state, coloured(colours_of(row.level), "padding: 2px 6px; font-weight: bold;"));
		}
		const QString codec = text_of(s.codecs[i].name);
		const bool has_codec = s.codecs[i].kind != NTJ_CODEC_NONE && !codec.isEmpty();
		if (has_codec) {
			if (row.kind != s.codecs[i].kind) {
				row.kind = s.codecs[i].kind;
				set_style(row.codec, coloured(colours_of_codec(row.kind),
							      "padding: 1px 7px; border: 1px solid #ffffff; border-radius: 8px;"));
			}
			// never so wide that the name has no room
			const QFontMetrics metrics = row.codec->fontMetrics();
			const QString fitting =
				metrics.elidedText(codec, Qt::ElideRight, metrics.horizontalAdvance(QStringLiteral("MMMMMM")));
			if (row.codec->text() != fitting)
				row.codec->setText(fitting);
		}
		row.codec->setVisible(has_codec);
		row.box->setVisible(true);
	}

	const QString note = text_of(s.note);
	set_text(note_, note);
	note_->setVisible(!note.isEmpty());

	start_->setEnabled(s.can_start != 0);
	can_stop_ = s.can_stop != 0;
	if (!can_stop_)
		disarm();
	stop_->setEnabled(can_stop_);
}

// The call comes after the button's own code has returned: it may open a window.
void Panel::call(void (*ntj_panel_host::*what)(void *), bool then_read)
{
	QTimer::singleShot(0, this, [this, what, then_read] {
		if (!attached_)
			return;
		const QPointer<QWidget> alive(this);
		try {
			(host_.*what)(host_.ctx);
		} catch (...) {
		}
		if (then_read && alive)
			read();
	});
}

void Panel::press_start()
{
	if (!attached_)
		return;
	start_->setEnabled(false); // until the next state says otherwise
	call(&ntj_panel_host::start, true);
}

void Panel::press_stop()
{
	if (!attached_ || !can_stop_)
		return;
	if (!armed_) {
		armed_ = true;
		armed_at_.start();
		disarm_timer_->start(kArmMs);
		stop_->setText(QString::fromUtf8(kConfirm));
		set_style(stop_, QStringLiteral("QPushButton { background-color: %1; color: %2; font-weight: bold; }")
					 .arg(QLatin1String(colours_of(NTJ_BAD).back),
					      QLatin1String(colours_of(NTJ_BAD).text)));
		return;
	}
	if (armed_at_.elapsed() < kConfirmMs) // a double click does not stop
		return;
	disarm();
	call(&ntj_panel_host::stop, true);
}

void Panel::press_settings()
{
	if (attached_)
		call(&ntj_panel_host::open_settings, false);
}

void Panel::disarm()
{
	if (!armed_)
		return;
	armed_ = false;
	disarm_timer_->stop();
	stop_->setText(QString::fromUtf8(kStop));
	set_style(stop_, QString());
}

} // namespace panel
} // namespace ntj
