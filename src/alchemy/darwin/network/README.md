# Network

CFNetwork, Foundation's URL loading, Bonjour and Network.framework.

- **Covers:** network NSURLs (every scheme except file:) and the CFURL
  functions for them; NSURLRequest, NSURLResponse and NSURLSession data,
  upload and download tasks; cookies; CFNetwork proxies (PAC through the
  host's autoproxy) and CFHTTPMessage; CFSocket over guest sockets; libresolv's
  res_9_n* queries; dns_sd and NSNetService over the host `dns_sd` area;
  Network.framework's nw_path_monitor over the host's adapters
  (network_framework.cpp); NSOperationQueue for block operations.
- **Host dependencies:** the host `http` area (requests, PAC; WinHTTP on
  Windows, `libcurl` + GSettings/PAC on Linux), `dns_sd` (Bonjour; Windows
  DNS-SD client on Windows, `getaddrinfo` + runtime-loaded Avahi on Linux),
  `time` (timers), and `net` (interfaces, DNS configuration and sockets for
  libresolv). Every request passes the ALCHEMY_NETWORK policy.
- **Custom URL schemes** use the session's `protocolClasses`. The shared
  session checks `NSURLProtocol` registrations in reverse registration order.
  A request fails if no protocol accepts it and no host transport supports
  its scheme. Stream and WebSocket tasks use guest TCP sockets.
- **Registration:** `install_network`, after `install_security`. File URLs
  stay with CoreFoundation and Foundation. Network URLs are layered over
  their exports through CoreFoundation's extension points (see
  ../corefoundation/README.md): `extend` for the CFURL functions CoreFoundation
  implements (domain "network URLs"), and `extend_url_strings` for
  +[NSURL URLWithString:] / -initWithString: (domain "URL schemes other than
  file:, and non-strings"). The CFURL functions CoreFoundation lacks are
  this provider's own exports.
- **Tests:** `tests/` (alchemy_gui_network, alchemy_gui_bonjour_fixture).

## Relative URLs

For network URLs, `NSURL` retains the escaped reference and its absolute base.
Requests use the resolved target. `CFURLGetString`, `CFURLGetBytes` and the
CFURL path and byte range functions use the reference. To inspect the resolved
form, call `CFURLCopyAbsoluteURL` first. `NSURLComponents` supports either form
through its `resolvingAgainstBaseURL` argument.

The `encodingInvalidCharacters` option on `NSURL` and `NSURLComponents`
can reject invalid escapes or percent-encode them. `CFURLCreateWithString`
requires an escaped reference. `CFURLCreateWithBytes` can repair malformed
escapes and spaces when building the URL string. Query items preserve
duplicates, absent values, empty values and literal plus signs. An absent
query returns nil, while an empty query returns an empty array.

File URLs still resolve to absolute paths and lose their base. Host names
do not undergo IDNA conversion. The guest SDK fixtures
[text_pipeline.m](../../../../tests/sdk/text_pipeline.m) and
[cf_urls.c](../../../../tests/sdk/cf_urls.c) exercise relative URLs without
opening a connection.
