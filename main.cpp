/** \file
	\brief tSIP MQTT plugin - plugin interface v2 entry point

	Publisher only: forwards tSIP events (call_state, registration, ...) as MQTT messages
	to <topicPrefix>/<event>, with a retained <topicPrefix>/status online/offline message.
	See README.md.
*/

#include "Config.h"
#include "Host.h"
#include "Mqtt.h"
#include "SettingsDialog.h"
#include "tSIP_plugin_v2.h"

#include <json/json.h>
#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace
{

const struct TSIP_HOST_API *host = NULL;

/** \brief Config file location: tSIP profile directory (as reported by host), else next to the DLL */
/** \brief Invoke a parameterless host method (e.g. RestartPlugin) from the main thread */
int HostInvokeMethod(const char *method)
{
	const struct TSIP_HOST_API *h = host;
	if (!h || !TSIP_HOST_HAS(h, Invoke) || !h->Invoke)
		return TSIP_ERR_NOT_AVAILABLE;
	char *res = NULL;
	const int status = h->Invoke(h->cookie, method, "{}", &res);
	if (res && TSIP_HOST_HAS(h, Free) && h->Free)
		h->Free(h->cookie, res);
	return status;
}

std::string DetermineConfigPath(void)
{
	const struct TSIP_HOST_API *h = host;
	if (h && TSIP_HOST_HAS(h, Invoke) && h->Invoke)
	{
		char *res = NULL;
		if (h->Invoke(h->cookie, "GetAppInfo", "{}", &res) == TSIP_OK && res)
		{
			Json::Value v;
			Json::Reader reader;
			std::string dir;
			if (reader.parse(res, v) && v["profileDir"].isString())
				dir = v["profileDir"].asString();		// UTF-8, used with wide file APIs
			if (TSIP_HOST_HAS(h, Free) && h->Free)
				h->Free(h->cookie, res);
			if (!dir.empty())
				return dir + "\\MQTT.cfg";
		}
	}
	wchar_t path[MAX_PATH] = {0};
	HMODULE self = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(&DetermineConfigPath), &self);
	GetModuleFileNameW(self, path, MAX_PATH - 5);
	std::wstring p = path;
	size_t dot = p.find_last_of(L'.');
	if (dot != std::wstring::npos)
		p.erase(dot);
	p += L".cfg";
	const int len = WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, NULL, 0, NULL, NULL);
	std::string out(len > 1 ? len : 1, '\0');
	if (len > 1)
		WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, &out[0], len, NULL, NULL);
	out.resize(len > 1 ? len - 1 : 0);
	return out;
}

class Plugin
{
public:
	Plugin(void): started(false), running(false)
	{}

	int Start(void)
	{
		started = true;
		configPath = DetermineConfigPath();
		config = Config();
		const int loadStatus = config.Load(configPath);
		if (loadStatus == Config::LOAD_INVALID)
		{
			HostLog("config file %s is invalid (not a JSON object?) - fix or delete it", configPath.c_str());
			return -1;
		}
		if (loadStatus == Config::LOAD_NOT_FOUND)
		{
			if (config.Save(configPath) != 0)
				HostLog("failed to save config to %s", configPath.c_str());
			else
				HostLog("created %s - set brokerHost to start publishing", configPath.c_str());
		}
		if (config.plainPasswordFound && config.Save(configPath) == 0)
			HostLog("password in %s was plain text - now stored encrypted for this Windows user", configPath.c_str());
		if (config.passwordUnreadable)
			HostLog("stored password cannot be decrypted (other Windows user?) - enter it again in settings");
		if (config.brokerHost.empty())
		{
			HostLog("no brokerHost in %s - plugin idle", configPath.c_str());
			return 0;
		}

		if (!publisher.Start(config))
		{
			HostLog("not started - see messages above");
			return -1;
		}
		running = true;
		HostLog("publishing to %s:%u%s, topics %s/<event> and %s/status", config.brokerHost.c_str(),
			config.brokerPort, config.tls ? " (TLS)" : "", config.topicPrefix.c_str(), config.topicPrefix.c_str());
		return 0;
	}

	int Stop(void)
	{
		started = false;
		running = false;
		publisher.Stop();
		return 0;
	}

	void OnEvent(const char *type, const char *json)
	{
		if (!running || !type || !json)
			return;
		if (strcmp(type, "resolve_name") == 0)		// name provider request, not an event for the broker
			return;
		if (!config.events.empty() &&
			std::find(config.events.begin(), config.events.end(), std::string(type)) == config.events.end())
			return;
		publisher.Publish(config.topicPrefix + "/" + type, json);
	}

	void ShowSettings(HWND parent)
	{
		if (configPath.empty())
			configPath = DetermineConfigPath();
		Config cfg;
		if (cfg.Load(configPath) == Config::LOAD_INVALID)
		{
			if (MessageBoxA(parent, ("Config file " + configPath + " is invalid.\n\nEdit default settings and overwrite it?").c_str(),
				"MQTT plugin settings", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
				return;
			cfg = Config();
		}
		const std::string status = started ? publisher.Status() : "Not running (set broker host and save to start).";
		if (!SettingsDialog::Show(parent, cfg, status))
			return;
		if (cfg.Save(configPath) != 0)
		{
			MessageBoxA(parent, ("Failed to save " + configPath).c_str(), "MQTT plugin settings", MB_ICONERROR);
			return;
		}
		HostLog("settings saved to %s", configPath.c_str());
		if (started && HostInvokeMethod("RestartPlugin") != TSIP_OK)
			MessageBoxA(parent, "Settings saved. Disable and enable the plugin to apply them.", "MQTT plugin settings", MB_ICONINFORMATION);
	}

private:
	bool started;
	bool running;
	Config config;
	std::string configPath;
	MqttPublisher publisher;
};

Plugin plugin;

const char* TSIP_V2_CALL GetMetadata(void)
{
	return "{\"name\":\"MQTT\",\"version\":\"0.1\","
		"\"description\":\"Publishes tSIP events (calls, registration, ...) to an MQTT broker\"}";
}

int TSIP_V2_CALL Start(void)
{
	return plugin.Start();
}

int TSIP_V2_CALL Stop(void)
{
	return plugin.Stop();
}

void TSIP_V2_CALL Shutdown(void)
{
	plugin.Stop();		// no-op if already stopped; keeps ~MqttPublisher from joining a worker under the loader lock
	host = NULL;
}

void TSIP_V2_CALL OnEvent(const char *type, const char *json)
{
	plugin.OnEvent(type, json);
}

void TSIP_V2_CALL ShowSettings(void *parentHwnd)
{
	plugin.ShowSettings(static_cast<HWND>(parentHwnd));
}

}	// namespace


void HostLog(const char *fmt, ...)
{
	const struct TSIP_HOST_API *h = host;
	if (!h || !TSIP_HOST_HAS(h, Log) || !h->Log)
		return;
	char buf[2048] = "MQTT: ";
	const size_t prefix = strlen(buf);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf + prefix, sizeof(buf) - prefix - 2, fmt, ap);
	va_end(ap);
	buf[sizeof(buf) - 2] = '\0';
	strcat(buf, "\n");
	h->Log(h->cookie, buf);
}

extern "C" __declspec(dllexport) int TSIP_V2_CALL tSipPluginAutoload(void)
{
	return 0;		// not enabled automatically: needs brokerHost
}

extern "C" __declspec(dllexport) int TSIP_V2_CALL tSipPluginInit(const struct TSIP_HOST_API *hostApi, struct TSIP_PLUGIN_API *plugin)
{
	if (hostApi == NULL || plugin == NULL)
		return -1;
	if (!TSIP_HOST_HAS(hostApi, Log) || !TSIP_HOST_HAS(hostApi, Invoke) || !TSIP_HOST_HAS(hostApi, Free))
		return -2;
	host = hostApi;

	if (TSIP_PLUGIN_HAS(plugin, GetMetadata))
		plugin->GetMetadata = GetMetadata;
	if (TSIP_PLUGIN_HAS(plugin, Start))
		plugin->Start = Start;
	if (TSIP_PLUGIN_HAS(plugin, Stop))
		plugin->Stop = Stop;
	if (TSIP_PLUGIN_HAS(plugin, Shutdown))
		plugin->Shutdown = Shutdown;
	if (TSIP_PLUGIN_HAS(plugin, OnEvent))
		plugin->OnEvent = OnEvent;
	if (TSIP_PLUGIN_HAS(plugin, ShowSettings))
		plugin->ShowSettings = ShowSettings;
	return 0;
}
