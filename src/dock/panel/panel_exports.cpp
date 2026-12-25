// The three functions that the plugin looks for. Nothing else is exported, and no exception gets out.
#include <QApplication>
#include <QPointer>
#include <QThread>

#include "panel_widget.hpp"

#ifdef _WIN32
#define NTJ_PANEL_EXPORT extern "C" __declspec(dllexport)
#else
#define NTJ_PANEL_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {
QPointer<QWidget> g_panel; // empty again when OBS has deleted the widget
}

NTJ_PANEL_EXPORT void ntj_panel_detach(void)
{
	try {
		if (!g_panel)
			return;
		auto *panel = static_cast<ntj::panel::Panel *>(g_panel.data());
		g_panel.clear();
		panel->detach();
		if (!panel->parentWidget()) // nobody else will delete it
			delete panel;
	} catch (...) {
	}
}

NTJ_PANEL_EXPORT uint32_t ntj_panel_abi(void)
{
	return NTJ_PANEL_ABI;
}

NTJ_PANEL_EXPORT void *ntj_panel_create(const ntj_panel_host *host)
{
	try {
		if (!host || host->abi != NTJ_PANEL_ABI || host->size != sizeof(ntj_panel_host) || !host->read ||
		    !host->start || !host->stop || !host->open_settings)
			return nullptr;
		auto *app = qobject_cast<QApplication *>(QCoreApplication::instance());
		if (!app || QThread::currentThread() != app->thread())
			return nullptr;
		ntj_panel_detach();
		auto *panel = new ntj::panel::Panel(*host);
		g_panel = panel;
		return static_cast<void *>(static_cast<QWidget *>(panel));
	} catch (...) {
		return nullptr;
	}
}
