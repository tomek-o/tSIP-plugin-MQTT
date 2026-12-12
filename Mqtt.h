/** \file
	\brief Minimal MQTT 3.1.1 publisher client (Winsock, no TLS): one worker thread, connection with
	reconnect and keep-alive, QoS 0 / 1, last-will "offline" status
*/
#ifndef MqttH
#define MqttH

#include <winsock2.h>
#include <windows.h>

#include "Config.h"
#include "Tls.h"

#include <deque>
#include <string>
#include <vector>

class MqttPublisher
{
public:
	MqttPublisher(void);
	~MqttPublisher(void);

	/** \brief Start worker thread (no network I/O in the calling thread)
		\return false: not started (reason logged) */
	bool Start(const Config &cfg);
	/** \brief Publish "offline" status, disconnect and join worker thread (waits up to ~10 s) */
	void Stop(void);
	/** \brief Queue message (any thread, does not block on network) */
	void Publish(const std::string &topic, const std::string &payload);

	bool IsConnected(void) const;
	/** \brief "connected", or the last error (e.g. "connection refused") */
	std::string Status(void);

	/** \brief Test the connection settings (connect, TLS, MQTT CONNECT, DISCONNECT); publishes nothing.
	\return false: error text in error */
	static bool TestConnection(const Config &cfg, std::string &error);

private:
	struct Message
	{
		std::string topic;
		std::string payload;
		bool retain;
		int failures;		///< failed delivery attempts (a message the broker keeps rejecting is dropped)
	};

	static DWORD WINAPI ThreadProc(LPVOID param);
	void Run(void);
	bool Connect(void);
	bool Dial(void);
	bool ConnectInterruptible(SOCKET t, const sockaddr *addr, int addrLen);
	bool Handshake(bool withWill);
	bool Session(void);
	void CloseSocket(bool clean);
	bool PublishMessage(const Message &m);
	bool SendAll(const std::vector<unsigned char> &data);
	bool RecvExact(unsigned char *buf, size_t n);
	bool ReadPacket(unsigned char &type, std::vector<unsigned char> &body);
	bool DataAvailable(void);
	void SetError(const std::string &text);
	std::string StatusTopic(void) const;

	Config cfg;
	CRITICAL_SECTION cs;		///< protects queue, sock, lastError
	std::deque<Message> queue;
	unsigned long dropped;
	HANDLE wake;				///< auto-reset: new message queued
	HANDLE stopEvent;			///< manual-reset: plugin stopping
	HANDLE thread;
	bool started;
	volatile LONG stopping;
	volatile LONG connected;
	SOCKET sock;
	std::string lastError;
	unsigned short nextPacketId;
	DWORD lastSend;
	DWORD pingSentAt;
	bool pingPending;
	bool wsaStarted;
	TlsSession tlsSession;	///< used when cfg.tls: encrypts all traffic on sock
	bool useTls;
};

#endif
