#include "Config.h"

#include <json/json.h>
#include <windows.h>
#include <wincrypt.h>

#include <cstdio>
#include <cstring>
#include <vector>
#include <fstream>
#include <sstream>

namespace
{
const char ENTROPY[] = "tSIP-plugin-MQTT";

std::wstring Widen(const std::string &utf8)
{
	const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, NULL, 0);
	if (len <= 1)
		return std::wstring();
	std::wstring w(len, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &w[0], len);
	w.resize(len - 1);
	return w;
}

/** \brief Base64 text of DPAPI-encrypted password ("" for empty password) */
std::string ProtectPassword(const std::string &plain)
{
	if (plain.empty())
		return std::string();
	DATA_BLOB in, out, entropy;
	in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
	in.cbData = static_cast<DWORD>(plain.size());
	entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(ENTROPY));
	entropy.cbData = sizeof(ENTROPY) - 1;
	if (!CryptProtectData(&in, L"tSIP MQTT plugin", &entropy, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out))
		return std::string();
	DWORD len = 0;
	std::string b64;
	if (CryptBinaryToStringA(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, NULL, &len) && len > 0)
	{
		b64.resize(len);
		CryptBinaryToStringA(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &b64[0], &len);
		b64.resize(strlen(b64.c_str()));
	}
	SecureZeroMemory(out.pbData, out.cbData);
	LocalFree(out.pbData);
	return b64;
}

/** \brief Plain password from the DPAPI text; "" if it cannot be decrypted by this Windows user */
std::string UnprotectPassword(const std::string &b64)
{
	if (b64.empty())
		return std::string();
	DWORD len = 0;
	if (!CryptStringToBinaryA(b64.c_str(), 0, CRYPT_STRING_BASE64, NULL, &len, NULL, NULL))
		return std::string();
	std::vector<BYTE> bin(len);
	if (!CryptStringToBinaryA(b64.c_str(), 0, CRYPT_STRING_BASE64, &bin[0], &len, NULL, NULL))
		return std::string();
	DATA_BLOB in, out, entropy;
	in.pbData = &bin[0];
	in.cbData = len;
	entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(ENTROPY));
	entropy.cbData = sizeof(ENTROPY) - 1;
	if (!CryptUnprotectData(&in, NULL, &entropy, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out))
		return std::string();
	std::string plain(reinterpret_cast<char*>(out.pbData), out.cbData);
	SecureZeroMemory(out.pbData, out.cbData);
	LocalFree(out.pbData);
	return plain;
}
}

Config::Config(void):
	brokerPort(1883),
	topicPrefix("tsip"),
	qos(0),
	retain(false),
	keepAlive(60),
	tls(false),
	verifyCertificate(true),
	plainPasswordFound(false),
	passwordUnreadable(false)
{}

int Config::Load(const std::string &path)
{
	FILE *f = _wfopen(Widen(path).c_str(), L"rb");		// path is UTF-8
	if (!f)
		return LOAD_NOT_FOUND;
	std::string text;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		text.append(buf, n);
	fclose(f);
	Json::Value root;
	Json::Reader reader;
	if (!reader.parse(text, root) || !root.isObject())
		return LOAD_INVALID;

	if (root["brokerHost"].isString())
		brokerHost = root["brokerHost"].asString();
	if (root["brokerPort"].isInt() && root["brokerPort"].asInt() > 0 && root["brokerPort"].asInt() <= 65535)
		brokerPort = static_cast<unsigned int>(root["brokerPort"].asInt());
	if (root["username"].isString())
		username = root["username"].asString();
	plainPasswordFound = false;
	passwordUnreadable = false;
	password.clear();
	if (root["passwordDpapi"].isString())
	{
		const std::string stored = root["passwordDpapi"].asString();
		password = UnprotectPassword(stored);
		passwordUnreadable = password.empty() && !stored.empty();
	}
	else if (root["password"].isString())
	{
		password = root["password"].asString();		// plain text written by hand: encrypted on the next save
		plainPasswordFound = !password.empty();
	}
	if (root["caFile"].isString())
		caFile = root["caFile"].asString();
	if (root["clientId"].isString())
		clientId = root["clientId"].asString();
	if (root["topicPrefix"].isString())
	{
		std::string p = root["topicPrefix"].asString();
		while (!p.empty() && p[p.size() - 1] == '/')
			p.erase(p.size() - 1);
		// wildcards are not allowed in topic names
		if (!p.empty() && p.find_first_of("+#") == std::string::npos)
			topicPrefix = p;
	}
	if (root["qos"].isInt() && (root["qos"].asInt() == 0 || root["qos"].asInt() == 1))
		qos = static_cast<unsigned int>(root["qos"].asInt());
	if (root["retain"].isBool())
		retain = root["retain"].asBool();
	if (root["tls"].isBool())
		tls = root["tls"].asBool();
	if (root["verifyCertificate"].isBool())
		verifyCertificate = root["verifyCertificate"].asBool();
	if (root["keepAlive"].isInt() && root["keepAlive"].asInt() >= 5 && root["keepAlive"].asInt() <= 3600)
		keepAlive = static_cast<unsigned int>(root["keepAlive"].asInt());

	events.clear();
	const Json::Value &ev = root["events"];
	if (ev.isArray())
	{
		for (unsigned int i = 0; i < ev.size(); i++)
		{
			if (ev[i].isString() && !ev[i].asString().empty())
				events.push_back(ev[i].asString());
		}
	}
	return LOAD_OK;
}

int Config::Save(const std::string &path) const
{
	Json::Value root(Json::objectValue);
	root["brokerHost"] = brokerHost;
	root["brokerPort"] = brokerPort;
	root["username"] = username;
	const std::string protectedPassword = ProtectPassword(password);
	if (!password.empty() && protectedPassword.empty())
		return -1;		// never replace a password with an empty value because encryption failed
	root["passwordDpapi"] = protectedPassword;
	root["caFile"] = caFile;
	root["clientId"] = clientId;
	root["topicPrefix"] = topicPrefix;
	root["qos"] = qos;
	root["retain"] = retain;
	root["keepAlive"] = keepAlive;
	root["tls"] = tls;
	root["verifyCertificate"] = verifyCertificate;
	Json::Value ev(Json::arrayValue);
	for (size_t i = 0; i < events.size(); i++)
		ev.append(events[i]);
	root["events"] = ev;

	Json::StyledWriter writer;
	std::string text = writer.write(root);
	const std::wstring target = Widen(path);
	const std::wstring tmp = target + L".tmp";
	FILE *f = _wfopen(tmp.c_str(), L"wb");
	if (!f)
		return -1;
	const size_t written = fwrite(text.data(), 1, text.size(), f);
	const bool closed = fclose(f) == 0;
	if (written != text.size() || !closed || !MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(tmp.c_str());
		return -1;
	}
	return 0;
}
