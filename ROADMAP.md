# Roadmap

Open work, the most useful first. Blood's `http.Client` decides what a request can say, so each item is a setting of `curl.Config` with its row in the README's table.

- [ ] Unix sockets: a setting with the path of a socket that every request goes to, for daemons such as Docker's.
  - A GET and a POST reach a server on a Unix socket, alone and in `execute_all`, and the second request uses the connection of the first.
  - `http://` works without `allow_http`, because nothing leaves the machine, and the check for private addresses does not apply. The host in the URL only goes into the `Host` header.
  - A path that nobody listens on, or that is too long for the system, fails as `RequestError.Connect` and is named in the message.
  - The README no longer lists Unix sockets under "Limits".
- [ ] Fixed addresses: a setting with pairs of a host and the address to dial for it, for a server that DNS does not point to yet.
  - `https://example.test/` reaches a loopback server that the setting names, and the certificate is checked for `example.test`. `scripts/tls-test.sh` shows it.
  - The address is judged like one from DNS: a private one needs `allow_private_ips`.
  - A host that is not in the list is looked up as before.
- [ ] Pinned public keys: a setting with the SHA-256 hashes of the keys that a server may have, in addition to the check of its certificate.
  - `scripts/tls-test.sh` shows a server whose key is in the list, one whose key is not, and one whose key is in the list but whose certificate has expired. Only the first gets the request, and the second fails with `RequestError.Tls` and a message about the pin.
  - A malformed hash fails every request and names the setting.
- [ ] HTTP/2 without TLS, for servers that speak nothing else, such as gRPC services inside a cluster.
  - Requests to `nghttpd --no-tls` on loopback go out as HTTP/2 from the first byte, and several in `execute_all` share one connection.
  - `https://` URLs behave as with `.Auto`.
- [ ] How long an idle connection is kept: 90 seconds now, with no way to change it.
  - A setting in seconds, where 0 keeps none. The default stays 90.
  - Tests jump the clock and never wait.

## Not here

WebSockets and streaming uploads need a change in Blood's `http.Client` first. The libcurl that comes with macOS has no HTTP/3.
