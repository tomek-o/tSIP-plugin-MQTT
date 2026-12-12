#include "Mqtt.h"
#include "Host.h"

#include <ws2tcpip.h>
#include <algorithm>
#include <cstdio>

namespace
{
const size_t MAX_PAYLOAD = 256 * 1024;		///< larger event messages are dropped (not sent)
const size_t MAX_QUEUE_BYTES = 16 * 1024 * 1024;	///< ... or when the queue holds this much data
const size_t MAX_QUEUE = 1000;				///< oldest messages are dropped when broker is unreachable
const DWORD IO_TIMEOUT_MS = 10000;
const DWORD WAIT_DELAY_MS = 200;
const DWORD CONNECT_TIMEOUT_MS = 10000;
const size_t MAX_INCOMING = 64 * 1024;		///< only CONNACK / PINGRESP / PUBACK are expected from the broker
const int MAX_DELIVERY_FAILURES = 3;
const size_t MAX_MQTT_STRING = 65535;

void EncodeRemaining(std::vector<unsigned char> &out, size_t len)
{
	do
	{
		unsigned char b = static_cast<unsigned char>(len % 128);
		len /= 128;
		if (len > 0)
			b |= 0x80;
		out.push_back(b);
	} while (len > 0);
}

void AppendUint16(std::vector<unsigned char> &out, unsigned int v)
{
	out.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
	out.push_back(static_cast<unsigned char>(v & 0xFF));
}

void AppendString(std::vector<unsigned char> &out, const std::string &s)
{
	AppendUint16(out, static_cast<unsigned int>(s.size()));
	out.insert(out.end(), s.begin(), s.end());
}

std::string ComputerName(void)
{
	char buf[MAX_COMPUTERNAME_LENGTH + 1] = {0};
	DWORD len = sizeof(buf);
	if (!GetComputerNameA(buf, &len))
		return "host";
	return buf;
}
}

MqttPublisher::MqttPublisher(void):
	dropped(0),
	thread(NULL),
	started(false),
	stopping(0),
	connected(0),
	sock(INVALID_SOCKET),
	nextPacketId(1),
	lastSend(0),
	pingSentAt(0),
	pingPending(false),
	wsaStarted(false),
	useTls(false)
{
	InitializeCriticalSection(&cs);
	wake = CreateEvent(NULL, FALSE, FALSE, NULL);
	stopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
}

MqttPublisher::~MqttPublisher(void)
{
	Stop();
	if (thread)		// Stop() gave up on a stuck worker: last chance for it to end before its members are freed
	{
		WaitForSingleObject(thread, 3000);
		CloseHandle(thread);
		thread = NULL;
	}
	CloseHandle(wake);
	CloseHandle(stopEvent);
	DeleteCriticalSection(&cs);
}

bool MqttPublisher::Start(const Config &c)
{
	if (started)
		return true;
	if (thread)
	{
		// a previous worker did not stop in time: never run two workers on the same state
		if (WaitForSingleObject(thread, 0) != WAIT_OBJECT_0)
		{
			HostLog("previous worker thread is still running - cannot start yet");
			return false;
		}
		CloseHandle(thread);
		thread = NULL;
	}
	cfg = c;
	if (cfg.clientId.empty())
		cfg.clientId = "tsip-" + ComputerName();
	if (cfg.clientId.size() > MAX_MQTT_STRING || cfg.topicPrefix.size() + 8 > MAX_MQTT_STRING ||
		cfg.username.size() > MAX_MQTT_STRING || cfg.password.size() > MAX_MQTT_STRING)
	{
		HostLog("client ID, topic prefix, user name or password is longer than 65535 bytes");
		return false;
	}

	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
	{
		HostLog("WSAStartup failed");
		return false;
	}
	wsaStarted = true;
	ResetEvent(stopEvent);
	InterlockedExchange(&stopping, 0);
	started = true;
	thread = CreateThread(NULL, 0, ThreadProc, this, 0, NULL);
	if (!thread)
	{
		HostLog("cannot start worker thread");
		started = false;
		WSACleanup();
		wsaStarted = false;
		return false;
	}
	return true;
}

void MqttPublisher::Stop(void)
{
	if (!started)
		return;
	started = false;
	InterlockedExchange(&stopping, 1);
	SetEvent(stopEvent);
	SetEvent(wake);
	// the worker may be sending the "offline" status; if it is not done quickly, break its network I/O
	// (Stop runs on the GUI thread and must not block for long)
	if (WaitForSingleObject(thread, 2000) == WAIT_TIMEOUT)
	{
		EnterCriticalSection(&cs);
		if (sock != INVALID_SOCKET)
			shutdown(sock, SD_BOTH);
		LeaveCriticalSection(&cs);
		if (WaitForSingleObject(thread, 3000) == WAIT_TIMEOUT)
		{
			// still stuck (e.g. in name resolution): keep the handle so Start() refuses to run a second worker
			HostLog("worker thread did not stop in time");
			return;
		}
	}
	CloseHandle(thread);
	thread = NULL;

	EnterCriticalSection(&cs);
	queue.clear();
	LeaveCriticalSection(&cs);
	if (wsaStarted)
	{
		WSACleanup();
		wsaStarted = false;
	}
}

void MqttPublisher::Publish(const std::string &topic, const std::string &payload)
{
	Message m;
	m.topic = topic;
	m.payload = payload;
	m.retain = cfg.retain;
	m.failures = 0;

	EnterCriticalSection(&cs);
	queue.push_back(m);
	bool overflow = false;
	size_t bytes = 0;
	for (size_t i = 0; i < queue.size(); i++)
		bytes += queue[i].payload.size() + queue[i].topic.size();
	while (queue.size() > 1 && (queue.size() > MAX_QUEUE || bytes > MAX_QUEUE_BYTES))
	{
		bytes -= queue.front().payload.size() + queue.front().topic.size();
		queue.pop_front();
		overflow = true;
	}
	if (overflow && (dropped++ % 100 == 0))
		HostLog("queue full (broker unreachable?), oldest messages dropped: %lu", dropped);
	LeaveCriticalSection(&cs);
	SetEvent(wake);
}

bool MqttPublisher::IsConnected(void) const
{
	return connected != 0;
}

std::string MqttPublisher::Status(void)
{
	if (connected)
		return "connected to " + cfg.brokerHost + ":" + std::to_string(cfg.brokerPort) + (useTls ? " (TLS)" : "");
	EnterCriticalSection(&cs);
	std::string e = lastError.empty() ? "not connected" : lastError;
	LeaveCriticalSection(&cs);
	return e;
}

std::string MqttPublisher::StatusTopic(void) const
{
	return cfg.topicPrefix + "/status";
}

void MqttPublisher::SetError(const std::string &text)
{
	EnterCriticalSection(&cs);
	lastError = text;
	LeaveCriticalSection(&cs);
}

DWORD WINAPI MqttPublisher::ThreadProc(LPVOID param)
{
	static_cast<MqttPublisher *>(param)->Run();
	return 0;
}

void MqttPublisher::Run(void)
{
	DWORD backoffMs = 1000;
	while (!stopping)
	{
		if (!Connect())
		{
			HostLog("%s - retry in %lu s", Status().c_str(), backoffMs / 1000);
			WaitForSingleObject(stopEvent, backoffMs);
			backoffMs = std::min<DWORD>(backoffMs * 2, 60000);
			continue;
		}
		const DWORD connectedAt = GetTickCount();
		const bool clean = Session();
		if (!clean)
			HostLog("connection lost: %s", Status().c_str());
		CloseSocket(clean);
		InterlockedExchange(&connected, 0);
		if (!clean && !stopping)
		{
			// a connection that dies right away (same client ID used elsewhere, broker rejecting us)
			// must not turn into a tight reconnect loop: back off unless it was stable for a while
			if (GetTickCount() - connectedAt > 30000)
				backoffMs = 1000;
			else
				backoffMs = std::min<DWORD>(backoffMs * 2, 60000);
			WaitForSingleObject(stopEvent, backoffMs);
		}
		else
			backoffMs = 1000;
	}
}

bool MqttPublisher::Dial(void)
{
	const std::string portStr = std::to_string(cfg.brokerPort);
	addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;
	addrinfo *res = NULL;
	if (getaddrinfo(cfg.brokerHost.c_str(), portStr.c_str(), &hints, &res) != 0 || !res)
	{
		SetError("cannot resolve " + cfg.brokerHost);
		return false;
	}
	SOCKET s = INVALID_SOCKET;
	for (addrinfo *ai = res; ai && s == INVALID_SOCKET; ai = ai->ai_next)
	{
		SOCKET t = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (t == INVALID_SOCKET)
			continue;
		if (ConnectInterruptible(t, ai->ai_addr, static_cast<int>(ai->ai_addrlen)))
			s = t;
		else
			closesocket(t);
	}
	freeaddrinfo(res);
	if (s == INVALID_SOCKET)
	{
		SetError("cannot connect to " + cfg.brokerHost + ":" + portStr);
		return false;
	}

	const DWORD tmo = IO_TIMEOUT_MS;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tmo), sizeof(tmo));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tmo), sizeof(tmo));
	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));

	EnterCriticalSection(&cs);
	sock = s;
	LeaveCriticalSection(&cs);

	if (cfg.tls)
	{
		std::string err;
		if (!tlsSession.Connect(s, cfg.brokerHost, cfg.verifyCertificate, cfg.caFile, err))
		{
			SetError("TLS: " + err);
			return false;
		}
		useTls = true;
	}
	return true;
}

/** \brief connect() with a timeout that also ends when the plugin is stopped (plain connect() can block ~20 s) */
bool MqttPublisher::ConnectInterruptible(SOCKET t, const sockaddr *addr, int addrLen)
{
	u_long nonBlocking = 1;
	ioctlsocket(t, FIONBIO, &nonBlocking);
	bool ok = false;
	if (connect(t, addr, addrLen) == 0)
		ok = true;
	else if (WSAGetLastError() == WSAEWOULDBLOCK)
	{
		for (DWORD waited = 0; waited < CONNECT_TIMEOUT_MS && !stopping; waited += 100)
		{
			fd_set ws, es;
			FD_ZERO(&ws);
			FD_ZERO(&es);
			FD_SET(t, &ws);
			FD_SET(t, &es);
			timeval tv = {0, 100000};
			const int r = select(0, NULL, &ws, &es, &tv);
			if (r > 0)
			{
				ok = FD_ISSET(t, &ws) != 0 && !FD_ISSET(t, &es);
				break;
			}
			if (r < 0)
				break;
		}
	}
	nonBlocking = 0;
	ioctlsocket(t, FIONBIO, &nonBlocking);
	return ok;
}

/** \brief MQTT CONNECT and CONNACK on an open connection (after Dial). Errors are set with SetError. */
bool MqttPublisher::Handshake(bool withWill)
{
	const bool hasUser = !cfg.username.empty();
	unsigned char flags = 0x02;					// clean session
	if (withWill)
		flags |= 0x04 | 0x20;					// will flag, will retain (will QoS 0)
	if (hasUser)
	{
		flags |= 0x80;
		if (!cfg.password.empty())
			flags |= 0x40;
	}
	std::vector<unsigned char> body;
	AppendString(body, "MQTT");
	body.push_back(4);							// protocol level 3.1.1
	body.push_back(flags);
	AppendUint16(body, cfg.keepAlive);
	AppendString(body, cfg.clientId);
	if (withWill)
	{
		AppendString(body, StatusTopic());
		AppendString(body, "offline");
	}
	if (hasUser)
	{
		AppendString(body, cfg.username);
		if (!cfg.password.empty())
			AppendString(body, cfg.password);
	}
	std::vector<unsigned char> packet;
	packet.push_back(0x10);
	EncodeRemaining(packet, body.size());
	packet.insert(packet.end(), body.begin(), body.end());
	if (!SendAll(packet))
		return false;

	unsigned char type = 0;
	std::vector<unsigned char> ack;
	if (!ReadPacket(type, ack))
	{
		SetError("no CONNACK from broker");
		return false;
	}
	if (type != 0x20 || ack.size() != 2)
	{
		SetError("unexpected reply to CONNECT");
		return false;
	}
	if (ack[1] != 0)
	{
		char buf[96];
		snprintf(buf, sizeof(buf), "broker refused connection, return code %u%s", static_cast<unsigned>(ack[1]),
			ack[1] == 4 || ack[1] == 5 ? " (user name or password)" : "");
		SetError(buf);
		return false;
	}
	return true;
}

/** \brief Connect for publishing: Dial, Handshake with last will, then announce "online" */
bool MqttPublisher::Connect(void)
{
	if (!Dial() || !Handshake(true))
	{
		CloseSocket(false);
		return false;
	}

	InterlockedExchange(&connected, 1);
	SetError("");
	pingPending = false;
	HostLog("connected to %s:%u as %s", cfg.brokerHost.c_str(), cfg.brokerPort, cfg.clientId.c_str());

	Message online;
	online.failures = 0;
	online.topic = StatusTopic();
	online.payload = "online";
	online.retain = true;
	if (!PublishMessage(online))
	{
		CloseSocket(false);
		InterlockedExchange(&connected, 0);
		return false;
	}
	return true;
}

/** \brief One-off test of the settings: connect, MQTT CONNECT, DISCONNECT. Publishes nothing.
	\return false: error text in error
*/
bool MqttPublisher::TestConnection(const Config &c, std::string &error)
{
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
	{
		error = "WSAStartup failed";
		return false;
	}
	bool ok = false;
	{
		MqttPublisher p;
		p.cfg = c;
		// own client ID: the test must not take over the session of the running plugin
		p.cfg.clientId = (c.clientId.empty() ? "tsip-" + ComputerName() : c.clientId) + "-test";
		if (p.Dial() && p.Handshake(false))
		{
			const unsigned char disconnect[2] = {0xE0, 0x00};
			p.SendAll(std::vector<unsigned char>(disconnect, disconnect + 2));
			ok = true;
		}
		if (!ok)
			error = p.Status();
		p.CloseSocket(false);
	}
	WSACleanup();
	return ok;
}

/** \brief Publish queued messages and keep the connection alive
	\return true: stopping requested (clean), false: connection lost
*/
bool MqttPublisher::Session(void)
{
	while (!stopping)
	{
		// anything from the broker is PINGRESP (or PUBACK for a message we are not waiting for)
		if (DataAvailable())
		{
			unsigned char type = 0;
			std::vector<unsigned char> body;
			if (!ReadPacket(type, body))
			{
				SetError("connection closed by broker");
				return false;
			}
		}

		Message m;
		m.failures = 0;
		bool have = false;
		EnterCriticalSection(&cs);
		if (!queue.empty())
		{
			m = queue.front();
			queue.pop_front();
			have = true;
		}
		LeaveCriticalSection(&cs);

		if (have)
		{
			if (!PublishMessage(m))
			{
				// keep the message for the next connection, but not forever: a message the broker
				// rejects by closing the connection would otherwise block all later ones
				if (++m.failures < MAX_DELIVERY_FAILURES)
				{
					EnterCriticalSection(&cs);
					queue.push_front(m);
					LeaveCriticalSection(&cs);
				}
				else
					HostLog("message on %s dropped after %d failed attempts", m.topic.c_str(), m.failures);
				return false;
			}
			continue;
		}

		const DWORD now = GetTickCount();
		if (pingPending && now - pingSentAt > cfg.keepAlive * 1000)
		{
			SetError("no PINGRESP from broker");
			return false;
		}
		if (!pingPending && now - lastSend >= cfg.keepAlive * 500)
		{
			const unsigned char pingreq[2] = {0xC0, 0x00};
			if (!SendAll(std::vector<unsigned char>(pingreq, pingreq + 2)))
				return false;
			pingPending = true;
			pingSentAt = now;
		}
		WaitForSingleObject(wake, WAIT_DELAY_MS);
	}
	return true;
}

/** \brief Send DISCONNECT (clean, after "offline" status) if connected, close socket */
void MqttPublisher::CloseSocket(bool clean)
{
	EnterCriticalSection(&cs);
	const bool open = sock != INVALID_SOCKET;
	LeaveCriticalSection(&cs);
	if (!open)
		return;

	if (clean && connected)
	{
		Message offline;
		offline.failures = 0;
		offline.topic = StatusTopic();
		offline.payload = "offline";
		offline.retain = true;
		if (PublishMessage(offline))
		{
			const unsigned char disconnect[2] = {0xE0, 0x00};
			SendAll(std::vector<unsigned char>(disconnect, disconnect + 2));
		}
	}

	EnterCriticalSection(&cs);
	SOCKET s = sock;
	sock = INVALID_SOCKET;
	LeaveCriticalSection(&cs);
	tlsSession.Close();
	useTls = false;
	closesocket(s);
	InterlockedExchange(&connected, 0);
}

bool MqttPublisher::PublishMessage(const Message &m)
{
	if (m.payload.size() > MAX_PAYLOAD)
	{
		HostLog("message on %s too large (%lu bytes), not sent", m.topic.c_str(),
			static_cast<unsigned long>(m.payload.size()));
		return true;	// not a connection problem
	}
	const unsigned int qos = cfg.qos;
	const unsigned short id = nextPacketId;
	if (qos > 0)
		nextPacketId = (nextPacketId == 65535) ? 1 : static_cast<unsigned short>(nextPacketId + 1);

	std::vector<unsigned char> body;
	AppendString(body, m.topic);
	if (qos > 0)
		AppendUint16(body, id);
	body.insert(body.end(), m.payload.begin(), m.payload.end());

	std::vector<unsigned char> packet;
	packet.push_back(static_cast<unsigned char>(0x30 | (qos << 1) | (m.retain ? 1 : 0)));
	EncodeRemaining(packet, body.size());
	packet.insert(packet.end(), body.begin(), body.end());
	if (!SendAll(packet))
		return false;
	if (qos == 0)
		return true;

	// QoS 1: wait for PUBACK with our packet id (other packets are consumed and ignored)
	for (int i = 0; i < 100; i++)
	{
		unsigned char type = 0;
		std::vector<unsigned char> b;
		if (!ReadPacket(type, b))
			return false;
		if ((type & 0xF0) == 0x40 && b.size() == 2 && ((b[0] << 8) | b[1]) == id)
			return true;
	}
	SetError("no PUBACK from broker");
	return false;
}

bool MqttPublisher::SendAll(const std::vector<unsigned char> &data)
{
	if (useTls)
	{
		std::string err;
		if (!tlsSession.SendAll(sock, data.data(), data.size(), err))
		{
			SetError(err);
			return false;
		}
		lastSend = GetTickCount();
		return true;
	}
	size_t off = 0;
	while (off < data.size())
	{
		const int n = send(sock, reinterpret_cast<const char *>(&data[off]), static_cast<int>(data.size() - off), 0);
		if (n <= 0)
		{
			SetError("send failed");
			return false;
		}
		off += static_cast<size_t>(n);
	}
	lastSend = GetTickCount();
	return true;
}

bool MqttPublisher::RecvExact(unsigned char *buf, size_t n)
{
	size_t got = 0;
	while (got < n)
	{
		if (useTls)
		{
			std::string err;
			const int r = tlsSession.Recv(sock, buf + got, n - got, err);
			if (r <= 0)
			{
				SetError(r == 0 ? "connection closed by broker" : err);
				return false;
			}
			got += static_cast<size_t>(r);
			continue;
		}
		const int r = recv(sock, reinterpret_cast<char *>(buf + got), static_cast<int>(n - got), 0);
		if (r <= 0)
		{
			SetError(r == 0 ? "connection closed by broker" : "receive failed or timed out");
			return false;
		}
		got += static_cast<size_t>(r);
	}
	return true;
}

bool MqttPublisher::ReadPacket(unsigned char &type, std::vector<unsigned char> &body)
{
	unsigned char h = 0;
	if (!RecvExact(&h, 1))
		return false;
	type = h;

	size_t len = 0;
	size_t mult = 1;
	for (int i = 0;; i++)
	{
		if (i == 4)
		{
			SetError("malformed packet from broker");
			return false;
		}
		unsigned char b = 0;
		if (!RecvExact(&b, 1))
			return false;
		len += static_cast<size_t>(b & 0x7F) * mult;
		mult *= 128;
		if (!(b & 0x80))
			break;
	}
	if (len > MAX_INCOMING)
	{
		SetError("oversized packet from broker");
		return false;
	}

	body.resize(len);
	if (len > 0 && !RecvExact(&body[0], len))
		return false;
	pingPending = false;		// any packet from the broker shows that the connection is alive
	return true;
}

bool MqttPublisher::DataAvailable(void)
{
	if (useTls && tlsSession.HasBufferedData())
		return true;
	fd_set rs;
	FD_ZERO(&rs);
	FD_SET(sock, &rs);
	timeval tv = {0, 0};
	return select(0, &rs, NULL, NULL, &tv) > 0;
}
