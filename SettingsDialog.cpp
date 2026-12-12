#include <winsock2.h>		// before windows.h (Mqtt.h needs it for the connection test)

#include "SettingsDialog.h"

#include "Busy.h"
#include "Mqtt.h"

#include <commctrl.h>
#include <commdlg.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

namespace
{

enum
{
	IDC_STATUS = 1001,
	IDC_HOST,
	IDC_PORT,
	IDC_USER,
	IDC_PASSWORD,
	IDC_CLIENTID,
	IDC_PREFIX,
	IDC_QOS,
	IDC_RETAIN,
	IDC_KEEPALIVE,
	IDC_EVENTS,
	IDC_TLS,
	IDC_VERIFY,
	IDC_CAFILE,
	IDC_BROWSE,
	IDC_TEST,
	IDC_TEST_RESULT
};

// predefined window class atoms for dialog templates
enum
{
	CLS_BUTTON = 0x0080,
	CLS_EDIT = 0x0081,
	CLS_STATIC = 0x0082
};

/** \brief tSIP events forwarded to plugins (plugin interface v2, OnEvent) - resolve_name is never forwarded */
struct KnownEvent
{
	const wchar_t *name;
	const wchar_t *description;
};

const KnownEvent knownEvents[] = {
	{L"call_state", L"calls"},
	{L"registration", L"account registration state"},
	{L"mwi", L"message waiting indication (voicemail)"},
	{L"presence", L"own presence published or withdrawn"},
};
const size_t knownCount = sizeof(knownEvents) / sizeof(knownEvents[0]);

/** \brief Keep-alive presets (seconds); any value 5..3600 can also be typed */
const wchar_t *const keepAlivePresets_[] = {L"15", L"30", L"60", L"120", L"300", L"600", L"1800", L"3600"};
const size_t keepAlivePresets = sizeof(keepAlivePresets_) / sizeof(keepAlivePresets_[0]);

/** \brief In-memory DLGTEMPLATE builder */
class DialogTemplate
{
public:
	DialogTemplate(const wchar_t *title, short cx, short cy)
	{
		AddDword(WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT | DS_CENTER);
		AddDword(0);
		countPos = data.size();
		AddWord(0);
		AddWord(0);
		AddWord(0);
		AddWord(cx);
		AddWord(cy);
		AddWord(0);
		AddWord(0);
		AddString(title);
		AddWord(8);
		AddString(L"MS Shell Dlg");
	}

	/** \brief Control of a predefined class (button, edit, static) */
	void AddItem(WORD cls, DWORD style, short x, short y, short cx, short cy, WORD id, const wchar_t *text)
	{
		AddItemHeader(style, x, y, cx, cy, id);
		AddWord(0xFFFF);
		AddWord(cls);
		AddString(text);
		AddWord(0);
	}

	/** \brief Control of a class given by name (SysListView32, ComboBox) */
	void AddItemNamed(const wchar_t *cls, DWORD style, short x, short y, short cx, short cy, WORD id)
	{
		AddItemHeader(style, x, y, cx, cy, id);
		AddString(cls);
		AddString(L"");
		AddWord(0);
	}

	LPCDLGTEMPLATEW Get(void) const
	{
		return reinterpret_cast<LPCDLGTEMPLATEW>(&data[0]);
	}

private:
	std::vector<WORD> data;
	size_t countPos;

	void AddItemHeader(DWORD style, short x, short y, short cx, short cy, WORD id)
	{
		if (data.size() % 2)
			AddWord(0);
		AddDword(style | WS_CHILD | WS_VISIBLE);
		AddDword(0);
		AddWord(x);
		AddWord(y);
		AddWord(cx);
		AddWord(cy);
		AddWord(id);
		data[countPos]++;
	}
	void AddWord(WORD w)
	{
		data.push_back(w);
	}
	void AddDword(DWORD d)
	{
		AddWord(LOWORD(d));
		AddWord(HIWORD(d));
	}
	void AddString(const wchar_t *s)
	{
		while (*s)
			AddWord(*s++);
		AddWord(0);
	}
};

struct Context
{
	Config *cfg;
	std::string status;
	/// event name for each row of the list (known events, then custom names from the config)
	std::vector<std::string> rowEvents;
};

std::wstring ToWide(const std::string &utf8)
{
	int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, NULL, 0);
	if (len <= 1)
		return std::wstring();
	std::wstring w(len, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &w[0], len);
	w.resize(len - 1);
	return w;
}

std::string GetTextUtf8(HWND dlg, int id)
{
	HWND wnd = GetDlgItem(dlg, id);
	int len = GetWindowTextLengthW(wnd);
	std::wstring w(len + 1, L'\0');
	GetWindowTextW(wnd, &w[0], len + 1);
	w.resize(len);
	if (w.empty())
		return std::string();
	int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, NULL, 0, NULL, NULL);
	std::string s(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, NULL, NULL);
	s.resize(n - 1);
	return s;
}

std::string Trim(const std::string &s)
{
	size_t b = s.find_first_not_of(" \t");
	if (b == std::string::npos)
		return std::string();
	size_t e = s.find_last_not_of(" \t");
	return s.substr(b, e - b + 1);
}

void SetText(HWND dlg, int id, const std::string &utf8)
{
	SetDlgItemTextW(dlg, id, ToWide(utf8).c_str());
}

/** \brief Event names are ASCII */
std::string KnownName(size_t i)
{
	std::string s;
	for (const wchar_t *c = knownEvents[i].name; *c; c++)
		s += static_cast<char>(*c);
	return s;
}

bool IsKnownEvent(const std::string &name)
{
	for (size_t i = 0; i < knownCount; i++)
		if (KnownName(i) == name)
			return true;
	return false;
}

/** \brief Fill the checklist: all known events (checked if the config is empty = all, or listed),
	then custom names from the config that are not known (always checked) */
void FillEvents(HWND dlg, Context *ctx)
{
	HWND list = GetDlgItem(dlg, IDC_EVENTS);
	ListView_SetExtendedListViewStyle(list, LVS_EX_CHECKBOXES);

	LVCOLUMNW col;
	memset(&col, 0, sizeof(col));
	col.mask = LVCF_TEXT | LVCF_WIDTH;
	col.cx = 300;		// pixels: list is 210 dialog units wide, text is longer than that - clipped at the edge
	col.pszText = const_cast<wchar_t *>(L"Event");
	SendMessageW(list, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&col));

	const std::vector<std::string> &selected = ctx->cfg->events;
	const bool all = selected.empty();

	for (size_t i = 0; i < knownCount; i++)
	{
		const std::string name = KnownName(i);
		std::wstring text = std::wstring(knownEvents[i].name) + L"  -  " + knownEvents[i].description;
		const bool checked = all || std::find(selected.begin(), selected.end(), name) != selected.end();
		LVITEMW it;
		memset(&it, 0, sizeof(it));
		it.mask = LVIF_TEXT;
		it.iItem = static_cast<int>(ctx->rowEvents.size());
		it.pszText = const_cast<wchar_t *>(text.c_str());
		SendMessageW(list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&it));
		ListView_SetCheckState(list, it.iItem, checked ? TRUE : FALSE);
		ctx->rowEvents.push_back(name);
	}

	for (size_t i = 0; i < selected.size(); i++)
	{
		if (IsKnownEvent(selected[i]))
			continue;
		std::wstring text = ToWide(selected[i]) + L"  -  custom event name";
		LVITEMW it;
		memset(&it, 0, sizeof(it));
		it.mask = LVIF_TEXT;
		it.iItem = static_cast<int>(ctx->rowEvents.size());
		it.pszText = const_cast<wchar_t *>(text.c_str());
		SendMessageW(list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&it));
		ListView_SetCheckState(list, it.iItem, TRUE);
		ctx->rowEvents.push_back(selected[i]);
	}
}

/** \brief Checked rows -> config list. All known events checked (and no custom ones): empty list = all */
bool CollectEvents(HWND dlg, const Context *ctx, std::vector<std::string> &out)
{
	HWND list = GetDlgItem(dlg, IDC_EVENTS);
	std::vector<std::string> checked;
	for (size_t i = 0; i < ctx->rowEvents.size(); i++)
	{
		if (ListView_GetCheckState(list, static_cast<int>(i)))
			checked.push_back(ctx->rowEvents[i]);
	}
	if (checked.empty())
		return false;

	bool everyKnown = true;
	for (size_t i = 0; i < knownCount; i++)
	{
		const std::string name = KnownName(i);
		if (std::find(checked.begin(), checked.end(), name) == checked.end())
			everyKnown = false;
	}
	bool custom = false;
	for (size_t i = 0; i < checked.size(); i++)
		if (!IsKnownEvent(checked[i]))
			custom = true;

	out = (everyKnown && !custom) ? std::vector<std::string>() : checked;
	return true;
}

/** \brief Enable the TLS options only where they apply */
void UpdateEnables(HWND dlg)
{
	const bool tls = IsDlgButtonChecked(dlg, IDC_TLS) == BST_CHECKED;
	const bool verify = IsDlgButtonChecked(dlg, IDC_VERIFY) == BST_CHECKED;
	EnableWindow(GetDlgItem(dlg, IDC_VERIFY), tls);
	EnableWindow(GetDlgItem(dlg, IDC_CAFILE), tls && verify);
	EnableWindow(GetDlgItem(dlg, IDC_BROWSE), tls && verify);
}

/** \brief Read and check the dialog fields into c. requireEvents: at least one event must be checked.
	Shows a message and returns false on the first problem. */
bool ReadFields(HWND dlg, Config &c, bool requireEvents)
{
	const std::string host = Trim(GetTextUtf8(dlg, IDC_HOST));
	const std::string portText = Trim(GetTextUtf8(dlg, IDC_PORT));
	char *end = NULL;
	long port = strtol(portText.c_str(), &end, 10);
	if (portText.empty() || *end != '\0' || port < 1 || port > 65535)
	{
		MessageBoxW(dlg, L"Broker port: enter a number 1..65535.", L"MQTT", MB_ICONWARNING);
		return false;
	}

	const std::string keepText = Trim(GetTextUtf8(dlg, IDC_KEEPALIVE));
	long keepAlive = strtol(keepText.c_str(), &end, 10);
	if (keepText.empty() || *end != '\0' || keepAlive < 5 || keepAlive > 3600)
	{
		MessageBoxW(dlg, L"Keep-alive: enter seconds 5..3600 (or choose from the list).", L"MQTT", MB_ICONWARNING);
		return false;
	}

	std::string prefix = Trim(GetTextUtf8(dlg, IDC_PREFIX));
	while (!prefix.empty() && prefix[prefix.size() - 1] == '/')
		prefix.erase(prefix.size() - 1);
	if (prefix.empty() || prefix.find_first_of("+#") != std::string::npos)
	{
		MessageBoxW(dlg, L"Topic prefix: enter a topic such as tsip (no + or # characters).", L"MQTT", MB_ICONWARNING);
		return false;
	}

	const std::string user = Trim(GetTextUtf8(dlg, IDC_USER));
	const std::string password = GetTextUtf8(dlg, IDC_PASSWORD);
	if (!password.empty() && user.empty())
	{
		MessageBoxW(dlg, L"Password is sent only together with a user name - enter the user name too.", L"MQTT", MB_ICONWARNING);
		return false;
	}

	const std::string caFile = Trim(GetTextUtf8(dlg, IDC_CAFILE));
	if (!caFile.empty() && IsDlgButtonChecked(dlg, IDC_TLS) == BST_CHECKED && IsDlgButtonChecked(dlg, IDC_VERIFY) == BST_CHECKED)
	{
		const std::wstring wpath = ToWide(caFile);
		if (GetFileAttributesW(wpath.c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			MessageBoxW(dlg, L"CA file: the file does not exist.", L"MQTT", MB_ICONWARNING);
			return false;
		}
	}

	if (requireEvents)
	{
		Context *ctx = reinterpret_cast<Context*>(GetWindowLongPtr(dlg, GWLP_USERDATA));
		std::vector<std::string> events;
		if (!CollectEvents(dlg, ctx, events))
		{
			MessageBoxW(dlg, L"Check at least one event to publish.", L"MQTT", MB_ICONWARNING);
			return false;
		}
		c.events = events;
	}

	c.brokerHost = host;
	c.brokerPort = static_cast<unsigned int>(port);
	c.username = user;
	c.password = password;
	c.clientId = Trim(GetTextUtf8(dlg, IDC_CLIENTID));
	c.topicPrefix = prefix;
	c.qos = IsDlgButtonChecked(dlg, IDC_QOS) == BST_CHECKED ? 1 : 0;
	c.retain = IsDlgButtonChecked(dlg, IDC_RETAIN) == BST_CHECKED;
	c.keepAlive = static_cast<unsigned int>(keepAlive);
	c.tls = IsDlgButtonChecked(dlg, IDC_TLS) == BST_CHECKED;
	c.verifyCertificate = IsDlgButtonChecked(dlg, IDC_VERIFY) == BST_CHECKED;
	c.caFile = caFile;
	return true;
}

void BrowseCa(HWND dlg)
{
	wchar_t file[MAX_PATH] = {0};
	const std::wstring current = ToWide(GetTextUtf8(dlg, IDC_CAFILE));
	wcsncpy(file, current.c_str(), MAX_PATH - 1);

	OPENFILENAMEW ofn;
	memset(&ofn, 0, sizeof(ofn));
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = dlg;
	ofn.lpstrFilter = L"Certificates (*.pem;*.crt;*.cer;*.der)\0*.pem;*.crt;*.cer;*.der\0All files (*.*)\0*.*\0";
	ofn.lpstrFile = file;
	ofn.nMaxFile = MAX_PATH;
	ofn.lpstrTitle = L"CA certificate of the broker";
	ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
	if (GetOpenFileNameW(&ofn))
		SetDlgItemTextW(dlg, IDC_CAFILE, file);
}

/** \brief Connect with the values from the dialog (worker thread, window stays responsive) and report */
void TestConnection(HWND dlg)
{
	Config c;
	if (!ReadFields(dlg, c, false))
		return;
	SetText(dlg, IDC_TEST_RESULT, "Testing...");
	UpdateWindow(GetDlgItem(dlg, IDC_TEST_RESULT));

	std::string error;
	const std::string failure = Busy::Run(dlg, [&]() {
		return MqttPublisher::TestConnection(c, error) ? std::string() : (error.empty() ? std::string("failed") : error);
	});

	std::string text;
	if (failure.empty())
	{
		text = "Connected to " + c.brokerHost + ":" + std::to_string(c.brokerPort);
		if (!c.tls)
			text += " (plain TCP)";
		else
			text += c.verifyCertificate ? " (TLS, certificate verified)" : " (TLS, certificate NOT verified)";
	}
	else
	{
		text = "Failed: " + failure;
	}
	SetText(dlg, IDC_TEST_RESULT, text);
}

INT_PTR CALLBACK DlgProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
	case WM_INITDIALOG: {
		Context *ctx = reinterpret_cast<Context*>(lParam);
		SetWindowLongPtr(dlg, GWLP_USERDATA, lParam);
		const Config &c = *ctx->cfg;
		SetText(dlg, IDC_STATUS, ctx->status);
		SetText(dlg, IDC_HOST, c.brokerHost);
		wchar_t buf[32];
		swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%u", c.brokerPort);
		SetDlgItemTextW(dlg, IDC_PORT, buf);
		SetText(dlg, IDC_USER, c.username);
		SetText(dlg, IDC_PASSWORD, c.password);
		SetText(dlg, IDC_CLIENTID, c.clientId);
		SetText(dlg, IDC_PREFIX, c.topicPrefix);
		CheckDlgButton(dlg, IDC_QOS, c.qos == 1 ? BST_CHECKED : BST_UNCHECKED);
		CheckDlgButton(dlg, IDC_RETAIN, c.retain ? BST_CHECKED : BST_UNCHECKED);
		for (size_t i = 0; i < keepAlivePresets; i++)
			SendDlgItemMessageW(dlg, IDC_KEEPALIVE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(keepAlivePresets_[i]));
		swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%u", c.keepAlive);
		SetDlgItemTextW(dlg, IDC_KEEPALIVE, buf);
		CheckDlgButton(dlg, IDC_TLS, c.tls ? BST_CHECKED : BST_UNCHECKED);
		CheckDlgButton(dlg, IDC_VERIFY, c.verifyCertificate ? BST_CHECKED : BST_UNCHECKED);
		SetText(dlg, IDC_CAFILE, c.caFile);
		UpdateEnables(dlg);
		FillEvents(dlg, ctx);
		return TRUE;
	}
	case WM_COMMAND: {
		const WORD id = LOWORD(wParam);
		const bool clicked = HIWORD(wParam) == BN_CLICKED;
		if ((id == IDC_TLS || id == IDC_VERIFY) && clicked)
		{
			UpdateEnables(dlg);
			return TRUE;
		}
		if (id == IDC_BROWSE)
		{
			BrowseCa(dlg);
			return TRUE;
		}
		if (id == IDC_TEST)
		{
			TestConnection(dlg);
			return TRUE;
		}
		if (id == IDOK)
		{
			Context *ctx = reinterpret_cast<Context*>(GetWindowLongPtr(dlg, GWLP_USERDATA));
			Config c;
			if (!ReadFields(dlg, c, true))
				return TRUE;
			if (c.tls && !c.verifyCertificate &&
				MessageBoxW(dlg, L"Broker certificate will not be checked: anybody on the network path can impersonate the broker "
					L"and read or change the traffic.\n\nContinue?", L"MQTT", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
				return TRUE;
			*ctx->cfg = c;
			EndDialog(dlg, IDOK);
			return TRUE;
		}
		if (id == IDCANCEL)
		{
			EndDialog(dlg, IDCANCEL);
			return TRUE;
		}
		break;
	}
	}
	return FALSE;
}

}	// namespace

bool SettingsDialog::Show(HWND parent, Config &cfg, const std::string &status)
{
	INITCOMMONCONTROLSEX icc;
	icc.dwSize = sizeof(icc);
	icc.dwICC = ICC_LISTVIEW_CLASSES;
	InitCommonControlsEx(&icc);

	DialogTemplate t(L"MQTT plugin settings", 340, 336);
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 6, 324, 10, IDC_STATUS, L"");
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 22, 110, 10, 0, L"Broker host:");
	t.AddItem(CLS_EDIT, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 122, 20, 128, 12, IDC_HOST, L"");
	t.AddItem(CLS_STATIC, SS_LEFT, 256, 22, 22, 10, 0, L"Port:");
	t.AddItem(CLS_EDIT, ES_AUTOHSCROLL | ES_NUMBER | WS_BORDER | WS_TABSTOP, 280, 20, 52, 12, IDC_PORT, L"");
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 38, 110, 10, 0, L"User name (empty: none):");
	t.AddItem(CLS_EDIT, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 122, 36, 210, 12, IDC_USER, L"");
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 54, 110, 10, 0, L"Password:");
	t.AddItem(CLS_EDIT, ES_AUTOHSCROLL | ES_PASSWORD | WS_BORDER | WS_TABSTOP, 122, 52, 210, 12, IDC_PASSWORD, L"");
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 70, 110, 10, 0, L"Client ID (empty: automatic):");
	t.AddItem(CLS_EDIT, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 122, 68, 210, 12, IDC_CLIENTID, L"");
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 86, 110, 10, 0, L"Topic prefix:");
	t.AddItem(CLS_EDIT, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 122, 84, 210, 12, IDC_PREFIX, L"");
	t.AddItem(CLS_BUTTON, BS_AUTOCHECKBOX | WS_TABSTOP, 122, 102, 210, 12, IDC_QOS, L"QoS 1 (wait for broker acknowledgement)");
	t.AddItem(CLS_BUTTON, BS_AUTOCHECKBOX | WS_TABSTOP, 122, 118, 210, 12, IDC_RETAIN, L"Retain event messages");
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 136, 110, 10, 0, L"Keep-alive (seconds):");
	// editable dropdown: presets, other values (5..3600) can be typed
	t.AddItemNamed(L"ComboBox", CBS_DROPDOWN | WS_VSCROLL | WS_TABSTOP, 122, 134, 60, 100, IDC_KEEPALIVE);
	t.AddItem(CLS_BUTTON, BS_AUTOCHECKBOX | WS_TABSTOP, 122, 152, 210, 12, IDC_TLS, L"Use TLS (MQTT over TLS, usually port 8883)");
	t.AddItem(CLS_BUTTON, BS_AUTOCHECKBOX | WS_TABSTOP, 122, 167, 210, 12, IDC_VERIFY, L"Verify broker certificate (off: accept any, testing only)");
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 186, 110, 10, 0, L"CA file (optional):");
	t.AddItem(CLS_EDIT, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 122, 184, 170, 12, IDC_CAFILE, L"");
	t.AddItem(CLS_BUTTON, BS_PUSHBUTTON | WS_TABSTOP, 296, 183, 36, 14, IDC_BROWSE, L"Browse...");
	t.AddItemNamed(L"SysListView32", LVS_REPORT | LVS_SINGLESEL | WS_BORDER | WS_TABSTOP, 122, 202, 210, 56, IDC_EVENTS);
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 206, 110, 10, 0, L"Events to publish:");
	t.AddItem(CLS_STATIC, SS_LEFT, 8, 262, 324, 28, 0,
		L"Events go to <topic prefix>/<event>, status to <topic prefix>/status. "
		L"The password is stored encrypted for the current Windows user. "
		L"CA file empty: the broker certificate must be trusted by Windows (certmgr.msc).");
	t.AddItem(CLS_BUTTON, BS_PUSHBUTTON | WS_TABSTOP, 8, 296, 90, 14, IDC_TEST, L"Test connection");
	t.AddItem(CLS_STATIC, SS_LEFT, 104, 296, 228, 24, IDC_TEST_RESULT, L"");
	t.AddItem(CLS_BUTTON, BS_DEFPUSHBUTTON | WS_TABSTOP, 228, 318, 50, 14, IDOK, L"OK");
	t.AddItem(CLS_BUTTON, BS_PUSHBUTTON | WS_TABSTOP, 282, 318, 50, 14, IDCANCEL, L"Cancel");

	Context ctx;
	ctx.cfg = &cfg;
	ctx.status = status;
	return DialogBoxIndirectParamW(GetModuleHandleW(NULL), t.Get(), parent, DlgProc, reinterpret_cast<LPARAM>(&ctx)) == IDOK;
}
