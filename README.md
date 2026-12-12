# tSIP MQTT plugin

MQTT publisher: forwards tSIP events to an MQTT broker.

- every event `<name>` (e.g. `call_state`, `registration`) is published to `<topicPrefix>/<name>`
  with the event JSON as payload, unchanged
- `<topicPrefix>/status` is retained: `online` after connect, `offline` on clean stop;
  the broker publishes `offline` as last-will if the connection drops

## Settings window

Open from tSIP: Settings / Plugins. Values are saved to `MQTT.cfg` in tSIP profile directory.

![MQTT plugin settings](docs/settings.png)

## Configuration

| key | default | meaning |
|---|---|---|
| `brokerHost` | `""` | broker address; empty = plugin stays idle |
| `brokerPort` | `1883` | TCP port: 1883 plain, 8883 usually for TLS |
| `tls` | `false` | MQTT over TLS (Windows Schannel, no extra DLLs) |
| `verifyCertificate` | `true` | TLS: check broker certificate (trust, host name); `false` accepts any certificate |
| `caFile` | `""` | TLS: CA certificate (PEM or DER) to trust; empty = Windows trust store |
| `username` / `password` | `""` | optional; password sent only if username is set |
| `clientId` | `""` | empty = `tsip-<computer name>` |
| `topicPrefix` | `tsip` | no `+` or `#` allowed |
| `qos` | `0` | 0 or 1 (1 waits for PUBACK) |
| `retain` | `false` | retain flag for event messages |
| `keepAlive` | `60` | seconds, 5..3600 |
| `events` | `[]` | event names to publish; empty = all |

The password is stored encrypted with DPAPI (`passwordDpapi`), for the Windows user who saved it.
A password typed by hand into `MQTT.cfg` in plain text is encrypted on the next start.
If the file was copied to another Windows user, that user has to enter the password again.
Use a broker account with publish-only rights on the prefix topics.

### TLS

- Set `tls` to `true` and the broker port (usually 8883).
- With `verifyCertificate` on, the broker certificate is checked against the Windows trust store.
  For a private broker CA, either install the CA in the Windows trust store (certmgr.msc) or point
  `caFile` at the CA certificate. With `caFile` set, only that CA is trusted.
- The host name must match the certificate. Connecting by IP address needs an IP entry in the certificate.
- `verifyCertificate: false` accepts any certificate and is only for testing.

### Test connection

The settings window has a "Test connection" button. It connects with the values currently in the
window (TLS, certificate check, CONNECT with credentials) and reports the result. It publishes nothing
and uses its own client ID (`<clientId>-test`), so it does not take over a running session.

## Behaviour

- Connection runs on a worker thread; `OnEvent` only queues messages, it never waits on the network.
- Reconnect with backoff 1 s … 60 s.
- Queue holds up to 1000 messages while the broker is unreachable; oldest are dropped first.
- Payloads over 256 KB are not sent.
- Keep-alive: PINGREQ at half of `keepAlive`; no PINGRESP within `keepAlive` closes the connection.

## Build

Cross build on Linux (MinGW-w64 i686): `./build_linux.sh` -> `bin/Release/MQTT.dll`.
Expects the tSIP source tree as the sibling directory `../tSIP` (`jsoncpp`, `tSIP/phone`).
Copy the DLL to `<tSIP>/Release_Build/phone`.

Tested against Mosquitto (plain, TLS with and without verification, CA file, password).

