/** \file
	\brief Plugin configuration, stored as JSON (MQTT.cfg) in tSIP profile directory
*/
#ifndef ConfigH
#define ConfigH

#include <string>
#include <vector>

struct Config
{
	std::string brokerHost;		///< broker host name or address; empty: plugin stays idle
	unsigned int brokerPort;	///< TCP port, 1883 (MQTT without TLS)
	std::string username;		///< optional
	std::string password;		///< optional, sent only when username is set; stored encrypted (DPAPI, current Windows user)
	std::string clientId;		///< empty: "tsip-<computer name>"
	std::string topicPrefix;	///< events -> <prefix>/<event name>, status -> <prefix>/status
	unsigned int qos;			///< 0 or 1
	bool retain;				///< retain flag of event messages (status is always retained)
	unsigned int keepAlive;		///< seconds, PINGREQ sent at half of it
	bool tls;					///< MQTT over TLS (Windows Schannel); false: plain TCP
	bool verifyCertificate;		///< TLS: check broker certificate (host name and trust)
	std::string caFile;			///< TLS: CA certificate file (PEM or DER) to trust; empty: Windows trust store
	std::vector<std::string> events;	///< tSIP event names to publish; empty: all events

	// set by Load()
	bool plainPasswordFound;	///< file held a plain-text password (re-saved encrypted by the plugin)
	bool passwordUnreadable;	///< stored password cannot be decrypted (e.g. another Windows user)

	Config(void);

	enum LoadStatus {
		LOAD_OK = 0,
		LOAD_NOT_FOUND = -1,
		LOAD_INVALID = -2
	};
	int Load(const std::string &path);
	int Save(const std::string &path) const;
};

#endif
