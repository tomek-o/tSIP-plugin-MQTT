#include "Tls.h"

#include <wincrypt.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace
{
const wchar_t *kProvider = L"Microsoft Unified Security Protocol Provider";
const size_t kRecvChunk = 16384;
const size_t kHandshakeBuffer = 65536;

std::wstring ToWide(const std::string &s)
{
	return std::wstring(s.begin(), s.end());	// host names are ASCII
}

/** \brief Certificate chain / policy error as text */
std::string CertError(DWORD code)
{
	char buf[128];
	switch (code)
	{
	case 0x800B0109UL:	// CERT_E_UNTRUSTED_ROOT
		return "broker certificate is not trusted (install its CA in the Windows trust store or set the CA file, or turn off certificate verification)";
	case 0x800B010FUL:	// CERT_E_CN_NO_MATCH
		return "broker certificate name does not match the host name";
	case 0x800B0101UL:	// CERT_E_EXPIRED
		return "broker certificate has expired";
	case 0x800B010CUL:	// CERT_E_PURPOSE: not a server certificate
		return "broker certificate is not valid for server authentication";
	default:
		snprintf(buf, sizeof(buf), "certificate check failed (0x%08lX)", static_cast<unsigned long>(code));
		return buf;
	}
}

/** \brief CA file (PEM with one or more certificates, or one DER certificate) -> chain engine that trusts only these */
bool BuildCaEngine(const std::string &caFile, HCERTSTORE &store, HCERTCHAINENGINE &engine, std::string &error)
{
	const int wlen = MultiByteToWideChar(CP_UTF8, 0, caFile.c_str(), -1, NULL, 0);
	std::wstring wpath(wlen > 0 ? wlen : 1, L'\0');
	if (wlen > 0)
		MultiByteToWideChar(CP_UTF8, 0, caFile.c_str(), -1, &wpath[0], wlen);
	FILE *f = _wfopen(wpath.c_str(), L"rb");
	if (!f)
	{
		error = "CA file not found: " + caFile;
		return false;
	}
	std::string text;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		text.append(buf, n);
	fclose(f);

	store = CertOpenStore(CERT_STORE_PROV_MEMORY, X509_ASN_ENCODING, 0, 0, NULL);
	if (!store)
	{
		error = "cannot create certificate store";
		return false;
	}
	int added = 0;
	const std::string beginMark = "-----BEGIN CERTIFICATE-----";
	const std::string endMark = "-----END CERTIFICATE-----";
	if (text.find(beginMark) == std::string::npos)
	{
		// DER
		if (CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, reinterpret_cast<const BYTE *>(text.data()),
			static_cast<DWORD>(text.size()), CERT_STORE_ADD_ALWAYS, NULL))
			added++;
	}
	else
	{
		size_t pos = 0;
		while ((pos = text.find(beginMark, pos)) != std::string::npos)
		{
			const size_t end = text.find(endMark, pos);
			if (end == std::string::npos)
				break;
			const std::string block = text.substr(pos, end + endMark.size() - pos);
			DWORD len = 0;
			if (CryptStringToBinaryA(block.c_str(), 0, CRYPT_STRING_BASE64HEADER, NULL, &len, NULL, NULL) && len > 0)
			{
				std::vector<BYTE> der(len);
				if (CryptStringToBinaryA(block.c_str(), 0, CRYPT_STRING_BASE64HEADER, &der[0], &len, NULL, NULL) &&
					CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, &der[0], len, CERT_STORE_ADD_ALWAYS, NULL))
					added++;
			}
			pos = end + endMark.size();
		}
	}
	if (added == 0)
	{
		error = "no certificate found in CA file " + caFile;
		CertCloseStore(store, 0);
		store = NULL;
		return false;
	}

	CERT_CHAIN_ENGINE_CONFIG cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.cbSize = sizeof(cfg);
	cfg.hExclusiveRoot = store;
	if (!CertCreateCertificateChainEngine(&cfg, &engine))
	{
		error = "cannot create certificate chain engine";
		CertCloseStore(store, 0);
		store = NULL;
		return false;
	}
	return true;
}

/** \brief Chain to the Windows trust store (or to the CA file) and SSL policy check for the host name (independent of Schannel's check) */
bool VerifyServerCertificate(PCCERT_CONTEXT cert, const std::string &host, HCERTCHAINENGINE engine, std::string &error)
{
	CERT_CHAIN_PARA para;
	memset(&para, 0, sizeof(para));
	para.cbSize = sizeof(para);
	PCCERT_CHAIN_CONTEXT chain = NULL;
	if (!CertGetCertificateChain(engine, cert, NULL, cert->hCertStore, &para, 0, NULL, &chain))
	{
		error = "broker certificate chain could not be built";
		return false;
	}

	const std::wstring serverName = ToWide(host);
	SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl;
	memset(&ssl, 0, sizeof(ssl));
	ssl.cbSize = sizeof(ssl);
	ssl.dwAuthType = AUTHTYPE_SERVER;
	ssl.pwszServerName = const_cast<wchar_t *>(serverName.c_str());

	CERT_CHAIN_POLICY_PARA policy;
	memset(&policy, 0, sizeof(policy));
	policy.cbSize = sizeof(policy);
	policy.pvExtraPolicyPara = &ssl;

	CERT_CHAIN_POLICY_STATUS status;
	memset(&status, 0, sizeof(status));
	status.cbSize = sizeof(status);

	const BOOL ok = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &policy, &status);
	if (!ok || status.dwError != 0)
	{
		error = CertError(ok ? status.dwError : GetLastError());
		CertFreeCertificateChain(chain);
		return false;
	}
	// the policy check alone is not enough everywhere: look at the chain trust as well
	const DWORD trust = chain->TrustStatus.dwErrorStatus;
	CertFreeCertificateChain(chain);
	// a partial chain: the root certificate is not in the trust store (same practical result as untrusted root)
	if (trust & (CERT_TRUST_IS_UNTRUSTED_ROOT | CERT_TRUST_IS_PARTIAL_CHAIN))
	{
		error = CertError(0x800B0109UL);
		return false;
	}
	if (trust & CERT_TRUST_IS_NOT_TIME_VALID)
	{
		error = CertError(0x800B0101UL);
		return false;
	}
	if (trust & (CERT_TRUST_IS_REVOKED | CERT_TRUST_IS_NOT_VALID_FOR_USAGE | CERT_TRUST_IS_CYCLIC))
	{
		error = "broker certificate chain is not valid";
		return false;
	}
	return true;
}

/** \brief SSPI status as text, with the common certificate problems explained */
std::string SspiError(SECURITY_STATUS st)
{
	const unsigned long code = static_cast<unsigned long>(st);
	char buf[128];
	switch (code)
	{
	case 0x80090325UL:	// SEC_E_UNTRUSTED_ROOT
		return "broker certificate is not trusted (install its CA in the Windows trust store or set the CA file, or turn off certificate verification)";
	case 0x80090322UL:	// SEC_E_WRONG_PRINCIPAL
		return "broker certificate does not match the host name";
	case 0x800B0101UL:	// CERT_E_EXPIRED
		return "broker certificate has expired";
	case 0x800B010FUL:	// CERT_E_CN_NO_MATCH
		return "broker certificate name does not match the host name";
	default:
		snprintf(buf, sizeof(buf), "TLS error 0x%08lX", code);
		return buf;
	}
}
}

TlsSession::TlsSession(void): haveCred(false), haveCtx(false), plainPos(0)
{
	memset(&cred, 0, sizeof(cred));
	memset(&ctx, 0, sizeof(ctx));
	memset(&sizes, 0, sizeof(sizes));
}

TlsSession::~TlsSession(void)
{
	Close();
}

void TlsSession::Close(void)
{
	if (haveCtx)
	{
		DeleteSecurityContext(&ctx);
		haveCtx = false;
	}
	if (haveCred)
	{
		FreeCredentialsHandle(&cred);
		haveCred = false;
	}
	encrypted.clear();
	plain.clear();
	plainPos = 0;
}

bool TlsSession::SendRaw(SOCKET s, const unsigned char *data, size_t n, std::string &error)
{
	size_t off = 0;
	while (off < n)
	{
		const int w = send(s, reinterpret_cast<const char *>(data + off), static_cast<int>(n - off), 0);
		if (w <= 0)
		{
			error = "send failed";
			return false;
		}
		off += static_cast<size_t>(w);
	}
	return true;
}

/** \brief Append whatever the socket delivers. Returns recv() result: >0 bytes, 0 closed, <0 error */
bool TlsSession::RecvRaw(SOCKET s, std::vector<unsigned char> &dst, std::string &error)
{
	unsigned char tmp[kRecvChunk];
	const int r = recv(s, reinterpret_cast<char *>(tmp), sizeof(tmp), 0);
	if (r > 0)
	{
		dst.insert(dst.end(), tmp, tmp + r);
		return true;
	}
	error = (r == 0) ? "connection closed by broker" : "receive failed or timed out";
	return false;
}

bool TlsSession::Connect(SOCKET s, const std::string &host, bool verify, const std::string &caFile, std::string &error)
{
	Close();

	SCHANNEL_CRED sc;
	memset(&sc, 0, sizeof(sc));
	sc.dwVersion = SCHANNEL_CRED_VERSION;
	// protocol versions 0: system default (TLS 1.2 and 1.3 where the system supports them)
	const bool customCa = verify && !caFile.empty();
	sc.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | ((verify && !customCa) ? SCH_CRED_AUTO_CRED_VALIDATION : SCH_CRED_MANUAL_CRED_VALIDATION);

	TimeStamp expiry;
	SECURITY_STATUS st = AcquireCredentialsHandleW(NULL, const_cast<wchar_t *>(kProvider), SECPKG_CRED_OUTBOUND,
		NULL, &sc, NULL, NULL, &cred, &expiry);
	if (st != SEC_E_OK)
	{
		error = SspiError(st);
		return false;
	}
	haveCred = true;

	const DWORD req = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_STREAM |
		((verify && !customCa) ? 0 : ISC_REQ_MANUAL_CRED_VALIDATION);
	std::wstring target = ToWide(host);
	std::vector<unsigned char> in;	// server bytes for the next InitializeSecurityContext
	bool first = true;

	for (;;)
	{
		std::vector<unsigned char> out(kHandshakeBuffer);

		SecBuffer inBufs[2];
		inBufs[0].BufferType = SECBUFFER_TOKEN;
		inBufs[0].cbBuffer = static_cast<unsigned long>(in.size());
		inBufs[0].pvBuffer = in.empty() ? NULL : &in[0];
		inBufs[1].BufferType = SECBUFFER_EMPTY;
		inBufs[1].cbBuffer = 0;
		inBufs[1].pvBuffer = NULL;
		SecBufferDesc inDesc = {SECBUFFER_VERSION, 2, inBufs};

		SecBuffer outBuf;
		outBuf.BufferType = SECBUFFER_TOKEN;
		outBuf.cbBuffer = static_cast<unsigned long>(out.size());
		outBuf.pvBuffer = &out[0];
		SecBufferDesc outDesc = {SECBUFFER_VERSION, 1, &outBuf};

		DWORD attrs = 0;
		if (first)
		{
			st = InitializeSecurityContextW(&cred, NULL, &target[0], req, 0, SECURITY_NATIVE_DREP,
				NULL, 0, &ctx, &outDesc, &attrs, &expiry);
			haveCtx = true;
			first = false;
		}
		else
		{
			st = InitializeSecurityContextW(&cred, &ctx, NULL, req, 0, SECURITY_NATIVE_DREP,
				&inDesc, 0, NULL, &outDesc, &attrs, &expiry);
		}

		if (st != SEC_E_OK && st != SEC_I_CONTINUE_NEEDED && st != SEC_E_INCOMPLETE_MESSAGE)
		{
			error = SspiError(st);
			return false;
		}
		if (outBuf.cbBuffer > 0 && !SendRaw(s, &out[0], outBuf.cbBuffer, error))
			return false;

		// data after the handshake message belongs to the encrypted stream: it is at the end of the input
		std::vector<unsigned char> extra;
		if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0)
			extra.assign(in.end() - static_cast<std::ptrdiff_t>(inBufs[1].cbBuffer), in.end());

		if (st != SEC_E_INCOMPLETE_MESSAGE)
			in = extra;		// incomplete: keep everything and append more below

		if (st == SEC_E_OK)
			break;
		if (st == SEC_E_INCOMPLETE_MESSAGE || in.empty())
		{
			if (!RecvRaw(s, in, error))
				return false;
		}
	}

	st = QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes);
	if (st != SEC_E_OK)
	{
		error = SspiError(st);
		return false;
	}

	if (verify)
	{
		PCCERT_CONTEXT remote = NULL;
		st = QueryContextAttributesW(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &remote);
		if (st != SEC_E_OK || !remote)
		{
			error = "broker sent no certificate";
			return false;
		}
		bool ok;
		HCERTSTORE caStore = NULL;
		HCERTCHAINENGINE engine = NULL;
		if (customCa)
			ok = BuildCaEngine(caFile, caStore, engine, error) && VerifyServerCertificate(remote, host, engine, error);
		else
			ok = VerifyServerCertificate(remote, host, NULL, error);
		if (engine)
			CertFreeCertificateChainEngine(engine);
		if (caStore)
			CertCloseStore(caStore, 0);
		CertFreeCertificateContext(remote);
		if (!ok)
			return false;
	}
	encrypted = in;
	plain.clear();
	plainPos = 0;
	return true;
}

bool TlsSession::SendAll(SOCKET s, const unsigned char *data, size_t n, std::string &error)
{
	if (!haveCtx)
	{
		error = "TLS not connected";
		return false;
	}
	const size_t maxChunk = sizes.cbMaximumMessage;
	size_t off = 0;
	while (off < n)
	{
		const size_t chunk = std::min(n - off, maxChunk);
		std::vector<unsigned char> buf(sizes.cbHeader + chunk + sizes.cbTrailer);
		memcpy(&buf[sizes.cbHeader], data + off, chunk);

		SecBuffer bufs[4];
		bufs[0].BufferType = SECBUFFER_STREAM_HEADER;
		bufs[0].cbBuffer = sizes.cbHeader;
		bufs[0].pvBuffer = &buf[0];
		bufs[1].BufferType = SECBUFFER_DATA;
		bufs[1].cbBuffer = static_cast<unsigned long>(chunk);
		bufs[1].pvBuffer = &buf[sizes.cbHeader];
		bufs[2].BufferType = SECBUFFER_STREAM_TRAILER;
		bufs[2].cbBuffer = sizes.cbTrailer;
		bufs[2].pvBuffer = &buf[sizes.cbHeader + chunk];
		bufs[3].BufferType = SECBUFFER_EMPTY;
		bufs[3].cbBuffer = 0;
		bufs[3].pvBuffer = NULL;
		SecBufferDesc desc = {SECBUFFER_VERSION, 4, bufs};

		const SECURITY_STATUS st = EncryptMessage(&ctx, 0, &desc, 0);
		if (st != SEC_E_OK)
		{
			error = SspiError(st);
			return false;
		}
		const size_t total = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
		if (!SendRaw(s, &buf[0], total, error))
			return false;
		off += chunk;
	}
	return true;
}

bool TlsSession::HasBufferedData(void) const
{
	return plainPos < plain.size();
}

int TlsSession::Recv(SOCKET s, unsigned char *buf, size_t n, std::string &error)
{
	if (!haveCtx)
	{
		error = "TLS not connected";
		return -1;
	}
	for (;;)
	{
		if (plainPos < plain.size())
		{
			const size_t k = std::min(n, plain.size() - plainPos);
			memcpy(buf, &plain[plainPos], k);
			plainPos += k;
			if (plainPos == plain.size())
			{
				plain.clear();
				plainPos = 0;
			}
			return static_cast<int>(k);
		}

		if (!encrypted.empty())
		{
			SecBuffer bufs[4];
			bufs[0].BufferType = SECBUFFER_DATA;
			bufs[0].cbBuffer = static_cast<unsigned long>(encrypted.size());
			bufs[0].pvBuffer = &encrypted[0];
			bufs[1].BufferType = SECBUFFER_EMPTY;
			bufs[1].cbBuffer = 0;
			bufs[1].pvBuffer = NULL;
			bufs[2].BufferType = SECBUFFER_EMPTY;
			bufs[2].cbBuffer = 0;
			bufs[2].pvBuffer = NULL;
			bufs[3].BufferType = SECBUFFER_EMPTY;
			bufs[3].cbBuffer = 0;
			bufs[3].pvBuffer = NULL;
			SecBufferDesc desc = {SECBUFFER_VERSION, 4, bufs};

			const SECURITY_STATUS st = DecryptMessage(&ctx, &desc, 0, NULL);
			if (st == SEC_E_INCOMPLETE_MESSAGE)
			{
				// need the rest of the record: fall through to recv below
			}
			else if (st == SEC_I_CONTEXT_EXPIRED)
			{
				return 0;
			}
			else if (st != SEC_E_OK)
			{
				error = SspiError(st);		// includes renegotiation requests, not supported
				return -1;
			}
			else
			{
				const unsigned char *dataPtr = NULL;
				size_t dataLen = 0;
				std::vector<unsigned char> rest;
				for (int i = 0; i < 4; i++)
				{
					if (bufs[i].BufferType == SECBUFFER_DATA)
					{
						dataPtr = static_cast<const unsigned char *>(bufs[i].pvBuffer);
						dataLen = bufs[i].cbBuffer;
					}
					else if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer > 0)
					{
						const unsigned char *p = static_cast<const unsigned char *>(bufs[i].pvBuffer);
						rest.assign(p, p + bufs[i].cbBuffer);
					}
				}
				if (dataPtr)
					plain.assign(dataPtr, dataPtr + dataLen);
				else
					plain.clear();
				plainPos = 0;
				encrypted = rest;
				continue;	// copy the decrypted data (or decrypt what is left, if this record had none)
			}
		}

		if (!RecvRaw(s, encrypted, error))
			return 0 == error.compare("connection closed by broker") ? 0 : -1;
	}
}
