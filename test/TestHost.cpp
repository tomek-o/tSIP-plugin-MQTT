/** \file
	\brief Test host for MQTT plugin - loads MQTT.dll like tSIP (plugin interface v2) and sends fake events

	Usage: TestHost.exe <path to MQTT.dll> [events to send, default 3]
	Current directory is reported as tSIP profile directory - MQTT.cfg is read/created there.
	Sends call_state and registration events, plus one resolve_name (must NOT be published),
	then Stop() - the plugin must publish "offline" and disconnect.
*/

#include "tSIP_plugin_v2.h"

#include <windows.h>
#include <commctrl.h>
#include <cstdio>
#include <cwchar>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{
const struct TSIP_HOST_API *g_host = NULL;

void TSIP_V2_CALL HostLogFn(void *, const char *text)
{
	fputs(text, stdout);
	fflush(stdout);
}

int TSIP_V2_CALL HostInvokeFn(void *, const char *method, const char *, char **jsonResult)
{
	if (!jsonResult)
		return TSIP_ERR_INVALID_ARG;
	*jsonResult = NULL;
	if (strcmp(method, "GetAppInfo") != 0)
		return TSIP_ERR_UNKNOWN_METHOD;
	char dir[MAX_PATH] = {0};
	GetCurrentDirectoryA(sizeof(dir), dir);
	std::string escaped;
	for (const char *c = dir; *c; c++)
	{
		if (*c == '\\')
			escaped += "\\\\";		// JSON escape for one backslash
		else
			escaped += *c;
	}
	std::string json = "{\"profileDir\":\"" + escaped + "\\\\\"}";
	char *out = static_cast<char *>(malloc(json.size() + 1));
	memcpy(out, json.c_str(), json.size() + 1);
	*jsonResult = out;
	return TSIP_OK;
}

void TSIP_V2_CALL HostFreeFn(void *, void *ptr)
{
	free(ptr);
}
}

/** \brief "settings" mode: fill the settings window like a user would and press OK */
/** \brief env helpers for "settings-test" mode: fill fields, press Test, write the result text to a file */
void SetFromEnv(HWND dlg, int id, const char *name)
{
	const char *v = getenv(name);
	if (!v)
		return;
	wchar_t w[512];
	MultiByteToWideChar(CP_UTF8, 0, v, -1, w, 512);
	SetDlgItemTextW(dlg, id, w);
}

DWORD WINAPI TestModeFiller(LPVOID)
{
	HWND dlg = NULL;
	for (int i = 0; i < 100 && !dlg; i++)
	{
		Sleep(100);
		dlg = FindWindowW(NULL, L"MQTT plugin settings");
	}
	if (!dlg)
		return 1;
	Sleep(300);
	SetFromEnv(dlg, 1002, "TSIP_HOST");			// IDC_HOST
	SetFromEnv(dlg, 1003, "TSIP_PORT");			// IDC_PORT
	SetFromEnv(dlg, 1004, "TSIP_USER");			// IDC_USER
	SetFromEnv(dlg, 1005, "TSIP_PASS");			// IDC_PASSWORD
	SetFromEnv(dlg, 1014, "TSIP_CAFILE");		// IDC_CAFILE
	CheckDlgButton(dlg, 1012, getenv("TSIP_TLS") && atoi(getenv("TSIP_TLS")) ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(dlg, 1013, getenv("TSIP_VERIFY") && atoi(getenv("TSIP_VERIFY")) ? BST_CHECKED : BST_UNCHECKED);
	Sleep(200);
	PostMessageW(dlg, WM_COMMAND, MAKEWPARAM(1016, BN_CLICKED), 0);	// IDC_TEST
	wchar_t text[512] = {0};
	for (int i = 0; i < 300; i++)				// up to 30 s
	{
		Sleep(100);
		GetDlgItemTextW(dlg, 1017, text, 512);	// IDC_TEST_RESULT
		if (wcscmp(text, L"Testing...") != 0 && text[0] != 0)
			break;
	}
	char utf8[1024] = {0};
	WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof(utf8), NULL, NULL);
	if (const char *out = getenv("TSIP_RESULT"))
	{
		FILE *f = fopen(out, "w");
		if (f)
		{
			fputs(utf8, f);
			fclose(f);
		}
	}
	PostMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
	return 0;
}

DWORD WINAPI SettingsFiller(LPVOID)
{
	HWND dlg = NULL;
	for (int i = 0; i < 100 && !dlg; i++)
	{
		Sleep(100);
		dlg = FindWindowW(NULL, L"MQTT plugin settings");
	}
	if (!dlg)
	{
		printf("settings window not found\n");
		return 1;
	}
	printf("settings window found\n");
	Sleep(500);
	if (getenv("NO_FILL"))		// show the values from MQTT.cfg as they are (documentation screenshot)
		return 0;
	SetDlgItemTextW(dlg, 1002, L"127.0.0.1");		// IDC_HOST
	SetDlgItemTextW(dlg, 1003, L"1883");			// IDC_PORT
	SetDlgItemTextW(dlg, 1007, L"tsip-settings");	// IDC_PREFIX
	SetDlgItemTextW(dlg, 1010, L"120");				// IDC_KEEPALIVE
	// IDC_EVENTS (checklist): rows 0..3 = call_state, registration, mwi, presence
	HWND list = GetDlgItem(dlg, 1011);
	ListView_SetCheckState(list, 1, FALSE);
	ListView_SetCheckState(list, 2, FALSE);
	ListView_SetCheckState(list, 3, TRUE);
	CheckDlgButton(dlg, 1008, BST_CHECKED);			// IDC_QOS
	CheckDlgButton(dlg, 1009, BST_CHECKED);			// IDC_RETAIN
	CheckDlgButton(dlg, 1012, BST_CHECKED);			// IDC_TLS (verify stays on: default)
	Sleep(300);
	if (getenv("NO_OK"))		// keep the window open for a screenshot
		return 0;
	PostMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2)
	{
		fprintf(stderr, "usage: TestHost.exe <MQTT.dll> [events]\n");
		return 2;
	}
	const bool settingsMode = (argc > 2 && strcmp(argv[2], "settings") == 0);
	const int events = (argc > 2 && !settingsMode) ? atoi(argv[2]) : 3;

	static TSIP_HOST_API host;
	memset(&host, 0, sizeof(host));
	host.size = sizeof(host);
	host.Log = HostLogFn;
	host.Invoke = HostInvokeFn;
	host.Free = HostFreeFn;
	g_host = &host;

	HMODULE mod = LoadLibraryA(argv[1]);
	if (!mod)
	{
		fprintf(stderr, "LoadLibrary failed: %lu\n", GetLastError());
		return 1;
	}
	typedef int (TSIP_V2_CALL *pfInit)(const struct TSIP_HOST_API *, struct TSIP_PLUGIN_API *);
	pfInit init = reinterpret_cast<pfInit>(GetProcAddress(mod, TSIP_PLUGIN_INIT_NAME));
	if (!init)
	{
		fprintf(stderr, "tSipPluginInit not exported\n");
		return 1;
	}
	static TSIP_PLUGIN_API plugin;
	memset(&plugin, 0, sizeof(plugin));
	plugin.size = sizeof(plugin);
	if (init(&host, &plugin) != 0)
	{
		fprintf(stderr, "tSipPluginInit failed\n");
		return 1;
	}
	printf("metadata: %s\n", plugin.GetMetadata());

	if (settingsMode)
	{
		// dialog is modal: fill it from another thread, then ShowSettings() returns after OK
		CreateThread(NULL, 0, getenv("TSIP_TEST_MODE") ? TestModeFiller : SettingsFiller, NULL, 0, NULL);
		plugin.ShowSettings(NULL);
		printf("settings dialog closed\n");
		Sleep(500);
		plugin.Stop();
		plugin.Shutdown();
		FreeLibrary(mod);
		return 0;
	}

	if (plugin.Start() != 0)
	{
		fprintf(stderr, "Start failed\n");
		return 1;
	}
	Sleep(1500);	// give the worker thread time to connect

	for (int i = 0; i < events; i++)
	{
		char json[256];
		snprintf(json, sizeof(json), "{\"uid\":%d,\"state\":\"CONFIRMED\",\"peer\":\"1002\"}", i + 1);
		plugin.OnEvent("call_state", json);
		plugin.OnEvent("registration", "{\"accountId\":0,\"registered\":true}");
		Sleep(200);
	}
	plugin.OnEvent("resolve_name", "{\"requestId\":1,\"peer\":\"1002\"}");	// must not be published
	Sleep(1000);

	printf("stopping\n");
	plugin.Stop();
	plugin.Shutdown();
	FreeLibrary(mod);
	printf("done\n");
	return 0;
}
