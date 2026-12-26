# Changelog

## Unreleased

## 0.1.0 - 2026-12-25

Tested with Blood 0.0.23.

### Added

- `curl.Client`, an `http.Client` on the system's libcurl that accepts `https` and public addresses only, and `curl.ClientWith` for other settings. The bundles `curl.Host` and `curl.System` have what a `main` needs for each.
- TLS 1.2 and 1.3, with the system's certificate authorities or a file of your own, and client certificates.
- HTTP/2 when a server offers it, and connections that are used again. A `POST` that the server may have received is not sent twice, unless the server says that it did not look at it, and `Connection: close` gives a request a connection of its own.
- HTTP, HTTPS and SOCKS proxies, set by hand or taken from the environment.
- Streamed response bodies, and `execute_all` with up to 64 connections to a server.
- Source and compiled `fetch` and `fetch-proxied` examples for macOS and Linux. The examples report connection errors on stderr without printing the request URL.
