// A stand-in for the panel DLL without Qt, for the tests of the plugin: the plain C interface and a record of the calls.
#include <cstdlib>

#include "../ntj_panel_api.h"

#define STUB_EXPORT extern "C" __attribute__((visibility("default")))

static ntj_panel_host g_host;
static void (*g_log)(const char *) = nullptr;
static int g_widget; // stands for the QWidget

static void note(const char *what)
{
	if (g_log)
		g_log(what);
}

STUB_EXPORT uint32_t ntj_panel_abi(void)
{
	const char *other = std::getenv("NTJ_STUB_ABI");
	return other ? static_cast<uint32_t>(std::atoi(other)) : NTJ_PANEL_ABI;
}
STUB_EXPORT void *ntj_panel_create(const ntj_panel_host *host)
{
	note("create");
	if (!host || host->abi != NTJ_PANEL_ABI || host->size != sizeof(*host))
		return nullptr;
	g_host = *host;
	return &g_widget;
}
STUB_EXPORT void ntj_panel_detach(void)
{
	note("detach");
	g_host = ntj_panel_host();
}

// ---- what the test calls
STUB_EXPORT void stub_set_log(void (*log)(const char *))
{
	g_log = log;
}
STUB_EXPORT const ntj_panel_host *stub_host(void)
{
	return &g_host;
}
STUB_EXPORT void *stub_widget(void)
{
	return &g_widget;
}
