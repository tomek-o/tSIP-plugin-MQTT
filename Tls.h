/** \file
	\brief TLS client session for the MQTT client, on Windows Schannel (SSPI): no extra DLLs.
	Works on an already connected socket; blocking calls, used from the MQTT worker thread only.
*/
#ifndef TlsH
#define TlsH

#include <winsock2.h>
#include <windows.h>

#define SECURITY_WIN32
#include <security.h>
#include <schannel.h>

#include <string>
#include <vector>

class TlsSession
{
public:
	TlsSession(void);
	~TlsSession(void);

	/** \brief TLS handshake with the server on connected socket s
		\param host host name (SNI and certificate name check; IP address also works)
		\param verify check certificate chain and host name; false: accept any certificate
			(no protection against impersonation)
		\param caFile CA certificate(s) to trust (PEM or DER); empty: Windows trust store
		\return false: error text in error
	*/
	bool Connect(SOCKET s, const std::string &host, bool verify, const std::string &caFile, std::string &error);

	/** \brief Encrypt and send all data */
	bool SendAll(SOCKET s, const unsigned char *data, size_t n, std::string &error);

	/** \brief Receive decrypted data, at least one byte unless closed
		\return bytes (> 0), 0: connection closed, -1: error (text in error)
	*/
	int Recv(SOCKET s, unsigned char *buf, size_t n, std::string &error);

	/** \brief Decrypted data already received and not yet read */
	bool HasBufferedData(void) const;

	/** \brief Release security context and credentials (safe to call any time) */
	void Close(void);

private:
	bool RecvRaw(SOCKET s, std::vector<unsigned char> &dst, std::string &error);
	static bool SendRaw(SOCKET s, const unsigned char *data, size_t n, std::string &error);

	CredHandle cred;
	CtxtHandle ctx;
	bool haveCred;
	bool haveCtx;
	SecPkgContext_StreamSizes sizes;
	std::vector<unsigned char> encrypted;	///< received bytes not yet decrypted
	std::vector<unsigned char> plain;		///< decrypted bytes not yet read
	size_t plainPos;
};

#endif
